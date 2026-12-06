// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) DWC3 USB-C Direct controller behind Apple's AppleUSBXDCI & AppleUSBXHCI.
// Adapted cleanly from official upstream UniXNU-sheng/drivers/QcomDwc3/QcomDwc3.cpp for SM8850P (Gunyah EL2 safe).
#include "OriginalUsbXdciABI.h"
#include "OriginalUsbXhciABI.h"
#include "QcomUcsi.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
int iceland_eusb2_repeater_mode(bool host) __attribute__((weak_import));
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
extern volatile int native_legacy_pm_status;
volatile uint32_t native_usb_stats[54] = {};
}

namespace {
// SM8850P verified OPD2513 DT constants (dwc3@a600000, iommus=<apps_smmu 0x40 0>, hsphy@88e3000, ssphy@88e8000, GPIO 60, SPI IRQ 0x85).
constexpr uint64_t kCore        = 0x0a600000ULL;
constexpr uint64_t kAppleWindow = kCore + 0xc000ULL;
constexpr uint64_t kQscratch    = kCore + 0xf8800ULL;
constexpr uint64_t kGcc         = 0x00100000ULL;
constexpr uint64_t kTlmm        = 0x0f100000ULL;
constexpr uint64_t kSmmu        = 0x15000000ULL;
constexpr uint64_t kSmmuSize    = 0x00100000ULL;  // SM8850P: 128 pages + 81 banks = 0xd1000
constexpr uint32_t kIrq         = 133u + 32u;     // GIC SPI 0x85 (133) -> INTID 165
constexpr uint32_t kOrientGpio  = 60u;
constexpr uint32_t kSid         = 0x40u;          // live.dts:26643 iommus = <0x6a 0x40 0x00>

struct Region { IOMemoryMap *map = nullptr; volatile uint32_t *va = nullptr; };
Region gGcc, gScratch, gGlobals, gXhciRegs, gSmmu;
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
unsigned gSmmuBank = 0, gSmmuPages = 0;
QcomUcsi gUcsi = {};
bool gSuperSpeed = false;

void stage(int v) { native_usb_stats[0] = (uint32_t)v; }
inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

void vbusOverride(bool on) {
    if (!gScratch.va) return;
    volatile uint32_t *ss = gScratch.va + 0x30 / 4;
    volatile uint32_t *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = 1u << 24;
    const uint32_t hsBits = (1u << 20) | (1u << 28);
    if (on) { *ss = *ss | ssBits; *hs = *hs | hsBits; }
    else    { *ss = *ss & ~ssBits; *hs = *hs & ~hsBits; }
    barrier();
    native_usb_stats[10] = *hs;
}

void selectUtmiClock() {
    if (!gScratch.va) return;
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg | 1u | (1u << 3); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
}

bool readOrientation() {
    Region tlmm = {};
    if (!mapRegion(tlmm, kTlmm + (uint64_t)kOrientGpio * 0x1000ULL, 0x1000)) return false;
    bool rev = (tlmm.va[1] & 1u) != 0;
    tlmm.map->release();
    native_usb_stats[34] = rev ? 1u : 0u;
    return rev;
}
}  // namespace

class QcomDwc3Nub;
static QcomDwc3Nub *volatile gActiveNub = nullptr;
static bool gLineAttached = false;

class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;

    static void primary(void *) {
        QcomDwc3Nub *self = gActiveNub;
        native_usb_stats[11] = native_usb_stats[11] + 1;
        if (self && self->action) self->action(self->target, self->refcon, self, 0);
    }
    void unmask() { if (gActiveNub == this) armcpu_spi_mask(kIrq, !enabled); }

public:
    static void route(QcomDwc3Nub *nub) {
        armcpu_spi_mask(kIrq, true);
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        if (nub) nub->unmask();
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (action) return kIOReturnNoResources;
        target = owner; refcon = context; action = handler; enabled = false;
        __asm__ volatile("dmb ish" ::: "memory");
        if (!gLineAttached) {
            if (armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
                action = nullptr;
                return kIOReturnNoResources;
            }
            gLineAttached = true;
        }
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        action = nullptr; target = nullptr; refcon = nullptr;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = true;
        unmask();
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

static volatile bool gDeviceStackAllowed = true;

class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)
    uint32_t read(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4];
    }
    void write(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4] = value;
        barrier();
    }
public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }
    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }
    uint32_t XDCI_DESIRED_POWER() override { return gDeviceStackAllowed ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0; }
    IOReturn XDCI_POWER_ON() override {
        native_usb_stats[12] = native_usb_stats[12] + 1;
        vbusOverride(true);
        native_usb_stats[15] = read(0x70c);
        IOLog("iceland-usb: XDCI_POWER_ON #%u DSTS=0x%08x\n",
              (unsigned)native_usb_stats[12], (unsigned)native_usb_stats[15]);
        return kIOReturnSuccess;
    }
    IOReturn XDCI_POWER_OFF() override {
        native_usb_stats[13] = native_usb_stats[13] + 1;
        vbusOverride(false);
        return kIOReturnSuccess;
    }
    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1; fields[1] = 0; fields[2] = 4; fields[3] = 4;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = (uint32_t)result;
        if (result != kIOReturnSuccess) return result;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        const uint32_t gctl = read(0x110);
        fields[1] = gctl >> 19;
        write(0x110, (gctl & ~(3u << 12)) | (2u << 12));
        const uint32_t hw0 = read(0x140), hw6 = read(0x158), hw7 = read(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = (ram2 * mdwidth / 8 > 40) ? (ram2 * mdwidth / 8 - 40) / 1024 : 1;
        fields[2] = nump > 16 ? 16 : (nump ? nump : 1);
        native_usb_stats[2] = hw0; native_usb_stats[3] = read(0x14c); native_usb_stats[4] = hw7;
        write(0x200, read(0x200) & ~((1u << 6) | (1u << 8)));
        write(0x2c0, read(0x2c0) & ~(1u << 17));
        if (!gSuperSpeed) write(0x700, read(0x700) & ~7u);  // High-Speed safe takeover
        native_usb_stats[16] = read(0x700);
        native_usb_stats[17] = read(0x110);
        native_usb_stats[18] = read(0x200);
        IOLog("iceland-usb: XDCI_RESET ok hw0=0x%08x hw7=0x%08x DCFG=0x%08x GCTL=0x%08x GUSB2=0x%08x\n",
              hw0, hw7, (unsigned)native_usb_stats[16], (unsigned)native_usb_stats[17], (unsigned)native_usb_stats[18]);
        return result;
    }
    IOReturn cable(bool connected) { return changePowerStateTo(connected ? 4 : 0); }
    uint32_t XDCI_PERIODIC_USAGE() override {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0;
    }
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

class QcomDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(QcomDwc3Xhci)
public:
    uint32_t XHCI_DESIRED_POWER() override { return 3; }
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override { return 3; }
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override { return 3; }
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t low = at[0];
        return low | ((uint64_t)at[1] << 32);
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        at[1] = (uint32_t)(value >> 32);
        barrier();
        at[0] = (uint32_t)value;
        barrier();
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Xhci, AppleUSBXHCI)

static QcomDwc3Xdci *gController = nullptr;
static QcomDwc3Nub *gDeviceNub = nullptr, *gHostNub = nullptr;
static QcomDwc3Xhci *gHost = nullptr;
enum Role { kRoleNone, kRoleDevice, kRoleHost };
static IOLock *gRoleLock = nullptr;
static int gRoleWanted = kRoleNone, gRoleApplied = kRoleNone, gCoreRole = kRoleDevice;
static int gVbusOn = -1;
static bool gForceHost = false;

static void wantRole(int role) {
    if (!gRoleLock) return;
    IOLockLock(gRoleLock);
    gRoleWanted = role;
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
    IOLockUnlock(gRoleLock);
}

static void cableChanged() {
    int role = gVbusOn > 0 ? kRoleDevice : kRoleNone;
    if (gUcsi.status_valid) {
        role = kRoleNone;
        if (gUcsi.connected) {
            if (gUcsi.partner == kUcsiPartnerUfp || gUcsi.partner == kUcsiPartnerCableUfp) role = kRoleHost;
            else if (gUcsi.partner == kUcsiPartnerDfp && gUcsi.usb) role = kRoleDevice;
        }
    }
    if (gForceHost) role = kRoleHost;
    iceland_power_log("iceland-usb: cableChanged vbus=%d ucsi=(v=%d conn=%d usb=%d p=%d st=0x%x) force=%d -> role=%d\n",
                      gVbusOn, gUcsi.status_valid, gUcsi.connected, gUcsi.usb, gUcsi.partner, gUcsi.status, gForceHost ? 1 : 0, role);
    wantRole(role);
}

static void setCoreRole(int role) {
    if (gCoreRole == role || !gGlobals.va) return;
    volatile uint32_t *gctl = gGlobals.va + 0x110 / 4;
    QcomDwc3Nub::route(nullptr);
    *gctl = *gctl | (1u << 11); barrier(); IOSleep(80);
    *gctl = *gctl & ~(1u << 11); barrier();
    *gctl = (*gctl & ~(3u << 12)) | ((role == kRoleHost ? 1u : 2u) << 12); barrier();
    gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] & ~((1u << 6) | (1u << 8));
    gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] & ~(1u << 17);
    barrier();
    if (role == kRoleHost && !gSuperSpeed) selectUtmiClock();
    if (&iceland_eusb2_repeater_mode) (void)iceland_eusb2_repeater_mode(role == kRoleHost);
    gCoreRole = role;
    gDeviceStackAllowed = (role == kRoleDevice);
}

static void enterHost() {
    QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
    IODeviceMemory *range = IODeviceMemory::withRange(kCore, 0x8000);
    OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool done = false;
    if (nub && nub->init() && ranges && zero) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (nub->attach(IOService::getPlatform())) {
            nub->registerService();
            QcomDwc3Nub::route(nub);
            QcomDwc3Xhci *host = OSTypeAlloc(QcomDwc3Xhci);
            if (host && host->init() && host->attach(nub)) {
                done = host->start(nub);
                if (!done) host->detach(nub);
                else {
                    gHost = host;
                    IOSleep(300);
                    IOPMrootDomain *rd = IOService::getPMRootDomain();
                    IOWorkLoop *pmwl = rd ? rd->getIOPMWorkloop() : nullptr;
                    iceland_power_log("iceland-usb: PMRD rd=%p(pwr=%lu,des=%lu,cap=0x%lx) pmwl=%p(thr=%p) legacyPM=(stg=%u,calls=%u,cb=%u,ord=%u,st=0x%x)\n",
                                      rd, rd ? (unsigned long)rd->getPowerState() : 99UL,
                                      rd ? (unsigned long)rd->getDesiredPowerState() : 99UL,
                                      rd ? (unsigned long)rd->currentCapability() : 0UL,
                                      pmwl, pmwl ? pmwl->getThread() : nullptr,
                                      (unsigned)native_legacy_pm_stage, (unsigned)native_legacy_pm_calls,
                                      (unsigned)native_legacy_pm_callbacks, (unsigned)native_legacy_pm_ordinal,
                                      (unsigned)native_legacy_pm_status);
                    iceland_power_log("iceland-usb: AppleUSBXHCI PM hp=%p host=(pwr=%lu,des=%lu,cap=0x%lx)\n",
                                      host->getParentEntry(gIOPowerPlane),
                                      (unsigned long)host->getPowerState(), (unsigned long)host->getDesiredPowerState(),
                                      (unsigned long)host->currentCapability());
                }
            }
            OSSafeReleaseNULL(host);
        }
    }
    native_usb_stats[46] = (native_usb_stats[46] & 0xffff0000u) | (done ? 1u : 2u);
    IOLog("iceland-usb: AppleUSBXHCI host start=%u hcsparams1=0x%08x\n",
          done ? 1u : 0u, gXhciRegs.va ? gXhciRegs.va[1] : 0u);
    OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero);
    if (done) gHostNub = nub;
    else if (nub) { QcomDwc3Nub::route(nullptr); nub->terminate(kIOServiceSynchronous); nub->release(); }
}

static void roleThread(void *, wait_result_t) {
    for (;;) {
        IOLockLock(gRoleLock);
        while (gRoleWanted == gRoleApplied) IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
        const int role = gRoleWanted;
        IOLockUnlock(gRoleLock);
        if (role == kRoleHost) gDeviceStackAllowed = false;
        if (gRoleApplied == kRoleDevice && gController) {
            IOService::getResourceService()->removeProperty("AppleUSBCableType");
            const uint32_t before = native_usb_stats[13];
            native_usb_stats[20] = (uint32_t)gController->cable(false);
            for (unsigned i = 0; i < 200u && native_usb_stats[13] == before; ++i) IOSleep(10);
        } else if (gRoleApplied == kRoleHost && gHostNub) {
            gHostNub->terminate(kIOServiceSynchronous);
            gHostNub->release();
            gHostNub = nullptr; gHost = nullptr;
            QcomDwc3Nub::route(nullptr);
        }
        gRoleApplied = kRoleNone;
        if (role != kRoleNone) {
            setCoreRole(role);
            if (role == kRoleHost) {
                vbusOverride(false);
                enterHost();
            } else if (gController) {
                QcomDwc3Nub::route(gDeviceNub);
                IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
                native_usb_stats[20] = (uint32_t)gController->cable(true);
                IOLog("iceland-usb: device role active cable(true)=0x%x\n", (unsigned)native_usb_stats[20]);
            }
        }
        gRoleApplied = role;
        native_usb_stats[44] = (uint32_t)role | ((uint32_t)gRoleWanted << 8) | ((uint32_t)gCoreRole << 16);
    }
}

static void forceHostThread(void *seconds, wait_result_t) {
    IOSleep((uint32_t)reinterpret_cast<uintptr_t>(seconds) * 1000u);
    gForceHost = true;
    cableChanged();
}

static bool smmuIdentity() {
    if (!mapRegion(gSmmu, kSmmu, kSmmuSize)) return false;
    const uint32_t idr0 = gSmmu.va[0x20 / 4], idr1 = gSmmu.va[0x24 / 4];
    unsigned groups = idr0 & 255u;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || banks < 2u || banks > 128u || pages > 128u || (pages + banks) * 4096u > kSmmuSize) {
        iceland_power_log("iceland-usb: smmu0x40 bad geom groups=%u banks=%u pages=%u\n", groups, banks, pages);
        return false;
    }
    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    unsigned existingSlot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800 + 4 * i) / 4];
        if (!(smr & 0x80000000u)) {
            if (slot == 0xffffffffu) slot = i;
            continue;
        }
        const uint32_t s2cr = gSmmu.va[(0xc00 + 4 * i) / 4];
        if (((smr ^ kSid) & 0xffffu & ~((smr >> 16) & 0x7fffu)) == 0u) {
            existingSlot = i;
            iceland_power_log("iceland-usb: smmu0x40 reusing existing slot=%u smr=0x%x s2cr=0x%x\n", i, smr, s2cr);
        }
        if (((s2cr >> 16) & 3u) == 0u) used[(s2cr & 127u) / 64u] |= 1ull << ((s2cr & 127u) % 64u);
    }
    if (existingSlot != 0xffffffffu) slot = existingSlot;
    if (slot == 0xffffffffu) {
        iceland_power_log("iceland-usb: smmu0x40 no free SMR slot\n");
        return false;
    }
    // Keep last bank (banks - 1 = 80) reserved for Wi-Fi's shared bypass bank.
    unsigned bank = 0xffffffffu;
    for (unsigned b = banks - 1u; b-- > 0u;) {
        if ((used[b / 64u] >> (b % 64u)) & 1ull) continue;
        if (gSmmu.va[(pages + b) * 1024u] & 1u) continue;
        bank = b;
        break;
    }
    if (bank == 0xffffffffu) {
        iceland_power_log("iceland-usb: smmu0x40 no free context bank\n");
        return false;
    }
    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) {
        iceland_power_log("iceland-usb: smmu0x40 table alloc failed\n");
        return false;
    }
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // 1 GiB blocks for 2..64 GiB DRAM: AF, Inner Shareable, AP unprivileged RW, Normal WB (MAIR attr 0).
    for (uint64_t i = 2; i < 64; ++i) {
        table[i] = (i << 30) | (1ull << 10) | (3ull << 8) | (1ull << 6) | 1ull;
    }
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table); at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024u;
    constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28,
                       kCbTcr = 0x30, kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58,
                       kCbTlbiAsid = 0x610, kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;
    gSmmu.va[(0x1800 + 4 * bank) / 4] = 1u;                                    // CBA2R: AArch64
    gSmmu.va[(0x1000 + 4 * bank) / 4] = (1u << 16) | (0xfu << 12) | (3u << 8); // CBAR: S1 with S2 bypass
    cb[kCbTcr2 / 4] = 2u | (7u << 15);                                         // 40-bit output
    cb[kCbTcr / 4] = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);   // 64 GiB, WB IS walks, 4 KiB
    cb[kCbTtbr0 / 4] = (uint32_t)tablePa;
    cb[kCbTtbr0 / 4 + 1] = (uint32_t)(tablePa >> 32);
    cb[kCbTtbr1 / 4] = 0;
    cb[kCbTtbr1 / 4 + 1] = 0;
    cb[kCbMair0 / 4] = 0xffu;
    cb[kCbMair1 / 4] = 0;
    barrier();
    cb[kCbTlbiAsid / 4] = 0;
    cb[kCbTlbSync / 4] = 0;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);    // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;
    barrier();
    gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;
    barrier();
    native_usb_stats[7] = slot | (bank << 16);
    gSmmuBank = bank;
    gSmmuPages = pages;
    const bool ok = (cb[kCbSctlr / 4] & 1u) != 0 &&
                    (gSmmu.va[(0xc00 + 4 * slot) / 4] & 255u) == bank &&
                    gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid);
    iceland_power_log("iceland-usb: smmu0x40 identity %s slot=%u bank=%u tbl=0x%llx\n",
                      ok ? "OK" : "FAIL", slot, bank, (unsigned long long)tablePa);
    return ok;
}

static void ucsiStats() {
    native_usb_stats[40] = (uint32_t)gUcsi.state | (gUcsi.version << 16);
    native_usb_stats[41] = gUcsi.status;
    native_usb_stats[42] = gUcsi.cci;
    native_usb_stats[43] = gUcsi.changes | (gUcsi.errors << 16);
}

extern "C" void qcom_dwc3_vbus(int online) {
    gVbusOn = online != 0;
    cableChanged();
}

extern "C" uint32_t qcom_ucsi_start(uint8_t *out) {
    uint32_t n = ucsi_start(&gUcsi, out);
    ucsiStats();
    return n;
}
extern "C" uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t len, uint8_t *out) {
    // If an earlier UCSI command timed out (kUcsiFailed), recover automatically on any Type-C hot-plug notify!
    if (gUcsi.state == kUcsiFailed && len >= 12u &&
        ucsi_get32(data) == QCOM_UCSI_OWNER && ucsi_get32(data + 8u) == kUcsiOpNotify) {
        gUcsi.state = kUcsiReady;
        gUcsi.change_pending = 1;
        gUcsi.change_read = 0;
        gUcsi.polling = 0;
        gUcsi.polls = 0;
    }
    const uint32_t n = ucsi_receive(&gUcsi, data, len, out);
    ucsiStats();
    if (gUcsi.state == kUcsiReady && !n) cableChanged();
    return n;
}
extern "C" uint32_t qcom_ucsi_tick(uint8_t *out) {
    const uint32_t n = ucsi_tick(&gUcsi, out);
    ucsiStats();
    return n;
}
extern "C" bool qcom_ucsi_polling(void) { return gUcsi.polling != 0; }

extern "C" bool qcom_dwc3_bring_up(void) {
    stage(1);
    if (!mapRegion(gGcc, kGcc, 0x60000) ||
        !mapRegion(gScratch, kQscratch & ~0xfffULL, 0x1000) ||
        !mapRegion(gGlobals, kAppleWindow, 0x1000) ||
        !mapRegion(gXhciRegs, kCore, 0x1000)) {
        stage(-1);
        IOLog("iceland-usb: MMIO map failed\n");
        return false;
    }
    gScratch.va += (kQscratch & 0xfffu) / 4u;
    readOrientation();

    // Gunyah EL2 safe bring-up: verify/enable USB30_PRIM GDSC (0x39004) + USB3_PHY GDSC (0x50018)
    // and all USB30_PRIM GCC clock branches BEFORE touching 0x0a600000 (an unclocked DWC3 read stalls AXI -> 900E!).
    auto enableGdsc = [&](uint32_t off) -> bool {
        volatile uint32_t *r = gGcc.va + off / 4u;
        uint32_t v = *r;
        if (!(v & (1u << 31))) {
            *r = v & ~1u;
            barrier();
            for (unsigned t = 0; t < 200u; ++t) {
                v = *r;
                if (v & (1u << 31)) break;
                IODelay(50);
            }
        }
        return (v & (1u << 31)) != 0;
    };
    auto enableBranch = [&](uint32_t off, bool checkHalt) -> bool {
        volatile uint32_t *r = gGcc.va + off / 4u;
        if (!(*r & 1u)) { *r = *r | 1u; barrier(); }
        if (!checkHalt) return true;
        for (unsigned t = 0; t < 200u; ++t) {
            if ((*r & (1u << 31)) == 0u) return true;
            IODelay(20);
        }
        return (*r & (1u << 31)) == 0u;
    };
    const bool gdscUsb = enableGdsc(0x39004u);
    const bool gdscPhy = enableGdsc(0x50018u);
    const bool clkCfg  = enableBranch(0x39090u, true);  // gcc_cfg_noc_usb3_prim_axi_clk
    const bool clkAgg  = enableBranch(0x39094u, true);  // gcc_aggre_usb3_prim_axi_clk
    const bool clkMst  = enableBranch(0x39018u, true);  // gcc_usb30_prim_master_clk
    enableBranch(0x39028u, false);                      // gcc_usb30_prim_sleep_clk
    enableBranch(0x3902cu, false);                      // gcc_usb30_prim_mock_utmi_clk
    enableBranch(0x39068u, false);                      // gcc_usb3_prim_phy_aux_clk
    enableBranch(0x3906cu, false);                      // gcc_usb3_prim_phy_com_aux_clk
    enableBranch(0x39070u, false);                      // gcc_usb3_prim_phy_pipe_clk
    IOLog("iceland-usb: gcc gdsc=(%u,%u) clks=(%u,%u,%u) gdsc39004=0x%08x mst39018=0x%08x\n",
          gdscUsb ? 1u : 0u, gdscPhy ? 1u : 0u, clkCfg ? 1u : 0u, clkAgg ? 1u : 0u, clkMst ? 1u : 0u,
          gGcc.va[0x39004u / 4u], gGcc.va[0x39018u / 4u]);
    if (!gdscUsb || !clkMst || !clkCfg) {
        stage(-2);
        IOLog("iceland-usb: USB30_PRIM GDSC/master clock inactive; aborting safely before DWC3 MMIO\n");
        return false;
    }

    // Read GSNPSID safely now that USB30_PRIM power + master clock are confirmed active
    const uint32_t id = gGlobals.va[0x120 / 4];
    const uint32_t hw0 = gGlobals.va[0x140 / 4];
    const uint32_t dsts = gGlobals.va[0x70c / 4];
    native_usb_stats[1] = id;
    native_usb_stats[2] = hw0;
    native_usb_stats[15] = dsts;
    IOLog("iceland-usb: takeover GSNPSID=0x%08x GHWPARAMS0=0x%08x DSTS=0x%08x orient_gpio60=%u\n",
          id, hw0, dsts, (unsigned)native_usb_stats[34]);
    const uint32_t hi = id & 0xffff0000u;
    if (hi != 0x55330000u && hi != 0x33310000u && hi != 0x33320000u) {
        stage(-9);
        IOLog("iceland-usb: unexpected GSNPSID 0x%08x\n", id);
        return false;
    }
    // Configure coherent SMMU stage-1 identity map for USB3 DWC3 (SID 0x40, dma-coherent) BEFORE XDCI/XHCI DMA!
    if (!smmuIdentity()) {
        stage(-5);
        iceland_power_log("iceland-usb: SMMU 0x40 identity setup failed\n");
        return false;
    }

    // Check if SuperSpeed link is already trained; otherwise keep UTMI HS clock cleanly enabled.
    gSuperSpeed = ((dsts & 7u) >= 4u);
    if (!gSuperSpeed) selectUtmiClock();
    stage(9);
    return true;
}

extern "C" void qcom_dwc3_host_load(int result) { native_usb_stats[46] = (uint32_t)result << 16; }

extern "C" void qcom_dwc3_publish(void) {
    do {
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000);
        OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero) { stage(-12); break; }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", (void *)"standardMuxOnly", 16);
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) { stage(-13); break; }
        nub->registerService();
        OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero);
        stage(10);
        QcomDwc3Xdci *controller = OSTypeAlloc(QcomDwc3Xdci);
        if (!controller || !controller->init()) { stage(-14); break; }
        if (!controller->attach(nub)) { stage(-15); break; }
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        iceland_power_log("iceland-usb: AppleUSBXDCI start=%u stage=%d pwr=%lu\n",
                          started ? 1u : 0u, (int)native_usb_stats[0], (unsigned long)controller->getPowerState());
        if (!started) { stage(-16); break; }
        stage(11);
        gController = controller;
        gDeviceNub = nub;
        gActiveNub = nub;
        gRoleLock = IOLockAlloc();
        thread_t thread = nullptr;
        if (!gRoleLock || kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) { stage(-17); break; }
        thread_deallocate(thread);
        unsigned forced = 0;
        if (PE_parse_boot_argn("usb-host", &forced, sizeof forced) && forced) {
            if (kernel_thread_start(forceHostThread, reinterpret_cast<void *>((uintptr_t)forced), &thread) == KERN_SUCCESS)
                thread_deallocate(thread);
        }
        if (gVbusOn < 0 && !gUcsi.status_valid) gVbusOn = 1;
        cableChanged();
        stage(12);
        iceland_power_log("iceland-usb: READY stage=12 GSNPSID=0x%08x irqs=%u ucsi=(st=%d conn=%d partner=%d)\n",
                          (unsigned)native_usb_stats[1], (unsigned)native_usb_stats[11],
                          gUcsi.state, gUcsi.connected, gUcsi.partner);
    } while (false);
}

extern "C" void qcom_dwc3_diag(bool) {
    for (unsigned round = 1; round <= 12; ++round) {
        IOSleep(10000);
        const uint32_t dsts = gGlobals.va ? gGlobals.va[0x70c / 4] : 0;
        const uint32_t dalepena = gGlobals.va ? gGlobals.va[0x720 / 4] : 0;
        const uint32_t gevnt = gGlobals.va ? gGlobals.va[0x40c / 4] : 0;
        volatile uint32_t *cb = gSmmu.va ? (gSmmu.va + (gSmmuPages + gSmmuBank) * 1024u) : nullptr;
        const uint32_t fsr = cb ? cb[0x58 / 4] : 0;
        if (gCoreRole == kRoleHost && gXhciRegs.va) {
            const uint32_t cap = gXhciRegs.va[0];
            const volatile uint32_t *op = gXhciRegs.va + (cap & 0xffu) / 4;
            uint32_t usbcmd = op[0], usbsts = op[1], p1 = op[0x400 / 4], p2 = op[0x410 / 4];
            OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
            OSIterator *devs = match ? IOService::getMatchingServices(match) : nullptr;
            uint32_t cnt = 0, lastVp = 0;
            while (OSObject *o = devs ? devs->getNextObject() : nullptr) {
                ++cnt;
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                OSNumber *v = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
                OSNumber *p = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
                if (v && p) lastVp = (v->unsigned32BitValue() << 16) | (p->unsigned32BitValue() & 0xffffu);
            }
            OSSafeReleaseNULL(devs); OSSafeReleaseNULL(match);
            const uint32_t hpwr = gHost ? (uint32_t)gHost->getPowerState() : 99u;
            iceland_power_log("iceland-usb: HOST t=%us irqs=%u pwr=%u cmd=0x%x sts=0x%x p1=0x%x p2=0x%x devs=%u(0x%08x) fsr=0x%x ucsi=(st=%d v=0x%x c=%d p=%d)\n",
                              round * 10u, (unsigned)native_usb_stats[11], hpwr, usbcmd, usbsts, p1, p2, cnt, lastVp, fsr,
                              gUcsi.state, gUcsi.version, gUcsi.connected, gUcsi.partner);
        } else {
            iceland_power_log("iceland-usb: diag t=%us stg=%d role=%d irqs=%u pwrOn=%u DSTS=0x%08x EP=0x%x GEVNT=0x%08x fsr=0x%x ucsi=(st=%d v=0x%x c=%d p=%d)\n",
                              round * 10u, (int)native_usb_stats[0], gCoreRole, (unsigned)native_usb_stats[11],
                              (unsigned)native_usb_stats[12], dsts, dalepena, gevnt, fsr,
                              gUcsi.state, gUcsi.version, gUcsi.connected, gUcsi.partner);
        }
    }
}
