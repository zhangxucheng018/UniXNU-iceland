// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Dual KTZ8869 I2C Backlight Driver (AppleARMBacklight).
// Verified directly from live.dts (lines 3480-3715, 25533-25625, 34501-34511):
//   - Master KTZ8869 @ I2C 0x11 on QUP3 SE1 (i2c@1984000, GPIOs 8/9)
//   - Slave  KTZ8869 @ I2C 0x11 on QUP3 SE2 (i2c@1988000, GPIOs 12/13)
//   - QUP3 GCC votes in 0x52018: m_ahb(8), s_ahb(9), core(10), core_2x(11), s1(13), s2(14)
// Uses GeniI2c.c in safe workloop polling mode (zero IRQ storm risk) and conforms to AppleARMBacklight
// so macOS Control Center / System Settings brightness slider directly controls the OPD2513 panel.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "GeniI2c.h"
extern kmod_info_t g_kernel_kmod_info;
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_backlight_static_init(void) __asm__("__GLOBAL__sub_I_IcelandBacklight.cpp");
void iceland_backlight_probe(void);
}

namespace {
constexpr uint64_t kGccBase   = 0x00100000ULL;
constexpr uint32_t kGccVote   = 0x52018u;
constexpr uint32_t kVoteQup3  = (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 13) | (1u << 14);
constexpr uint64_t kSeAddr[2] = { 0x01984000ULL, 0x01988000ULL };
constexpr uint8_t  kI2cAddr   = 0x11u;
constexpr uint8_t  kRegBrtLsb = 0x04u;
constexpr uint8_t  kRegBrtMsb = 0x05u;

constexpr uint32_t kMaxLevel  = 2047u; // 11-bit KTZ886x (LSB[2:0] + MSB[7:0])
constexpr uint32_t kMinNits   = 2u;
constexpr uint32_t kMidNits   = 180u;
constexpr uint32_t kMaxNits   = 600u;
constexpr uint32_t kStepMs    = 16u;
constexpr uint32_t kPollMs    = 1u;
constexpr uint32_t kDeadlineMs = 25u;

struct Win { IOMemoryMap *map = nullptr; volatile uint32_t *va = nullptr; };
Win gGcc, gSe[2];
volatile uint64_t gRequest = 0;

bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
inline uint32_t rd32(volatile uint32_t *b, uint32_t r) { return b[r / 4u]; }
inline void wr32(volatile uint32_t *b, uint32_t r, uint32_t v) { b[r / 4u] = v; __asm__ volatile("dsb sy" ::: "memory"); }
uint32_t ioRead(void *ctx, uint32_t r) { return rd32(static_cast<volatile uint32_t *>(ctx), r); }
void ioWrite(void *ctx, uint32_t r, uint32_t v) { wr32(static_cast<volatile uint32_t *>(ctx), r, v); }
}  // namespace

class IcelandBacklight : public IOService {
    OSDeclareDefaultStructors(IcelandBacklight)
    enum Step : uint8_t { StepNone, StepReadLsb, StepReadMsb, StepWriteLsb, StepWriteMsb };
    struct Eng {
        GeniI2c bus;
        Step step;
        bool started, usable;
        uint8_t lsb;
        int32_t initLevel;
        int32_t written;
        uint32_t sending;
        uint64_t deadline;
    };
    Eng eng[2] = {};
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *fade = nullptr, *tick = nullptr, *reqTimer = nullptr;
    uint32_t level = 1024, from = 1024, to = 1024, target = 1024;
    uint64_t startAbs = 0, periodAbs = 0;
    bool published = false;
    uint32_t setCount = 0;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;

    static uint64_t nowAbs() { return mach_absolute_time(); }
    static uint64_t afterMs(uint32_t ms) {
        uint64_t d = 0;
        nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &d);
        return nowAbs() + d;
    }

    void kick(unsigned i) {
        Eng &e = eng[i];
        if (!e.usable || geni_i2c_busy(&e.bus)) return;
        int rc = 0;
        if (!e.started) {
            e.step = StepReadLsb;
            rc = geni_i2c_start_read(&e.bus, kRegBrtLsb);
        } else if (e.written != (int32_t)target) {
            e.sending = target;
            e.step = StepWriteLsb;
            rc = geni_i2c_start_write(&e.bus, kRegBrtLsb, (uint8_t)(target & 7u));
        } else {
            e.step = StepNone;
            return;
        }
        if (rc) { e.step = StepNone; return; }
        e.deadline = afterMs(kDeadlineMs);
    }

    void finished(unsigned i, int result) {
        Eng &e = eng[i];
        bool ok = (result == GeniDone);
        switch (e.step) {
        case StepReadLsb:
            if (ok) {
                e.lsb = e.bus.data;
                e.step = StepReadMsb;
                (void)geni_i2c_start_read(&e.bus, kRegBrtMsb);
            } else {
                e.started = true; e.initLevel = -1; e.written = -1;
            }
            break;
        case StepReadMsb:
            e.started = true;
            e.initLevel = ok ? (int32_t)(((uint32_t)e.bus.data << 3) | (e.lsb & 7u)) : -1;
            e.written = e.initLevel;
            break;
        case StepWriteLsb:
            if (ok) {
                e.step = StepWriteMsb;
                (void)geni_i2c_start_write(&e.bus, kRegBrtMsb, (uint8_t)((e.sending >> 3) & 0xffu));
            } else {
                e.written = (int32_t)e.sending;
            }
            break;
        case StepWriteMsb:
            e.written = (int32_t)e.sending;
            break;
        default:
            break;
        }
        if (geni_i2c_busy(&e.bus)) { e.deadline = afterMs(kDeadlineMs); return; }
        e.step = StepNone;
        if (!published && eng[0].started && eng[1].started) publishFirst();
        kick(i);
    }

    void armTick() {
        bool busy = geni_i2c_busy(&eng[0].bus) || geni_i2c_busy(&eng[1].bus);
        if (busy) tick->setTimeoutMS(kPollMs);
        else tick->cancelTimeout();
    }

    void service() {
        for (unsigned i = 0; i < 2u; ++i) {
            if (!eng[i].usable) continue;
            uint32_t st = rd32(gSe[i].va, GENI_M_IRQ_STATUS);
            if (st) wr32(gSe[i].va, GENI_M_IRQ_CLEAR, st);
            if (st && geni_i2c_busy(&eng[i].bus)) {
                int r = geni_i2c_event(&eng[i].bus, st);
                if (r != GeniPending) finished(i, r);
            }
            if (geni_i2c_busy(&eng[i].bus) && nowAbs() >= eng[i].deadline) {
                int r = geni_i2c_timeout(&eng[i].bus);
                if (r != GeniPending) finished(i, r);
                else eng[i].deadline = afterMs(kDeadlineMs);
            }
        }
        armTick();
    }

    static void tickFired(OSObject *owner, IOTimerEventSource *) {
        if (IcelandBacklight *self = static_cast<IcelandBacklight *>(owner)) self->service();
    }
    static void reqFired(OSObject *owner, IOTimerEventSource *) {
        IcelandBacklight *self = static_cast<IcelandBacklight *>(owner);
        if (!self) return;
        uint64_t r = __atomic_exchange_n(&gRequest, 0ULL, __ATOMIC_ACQ_REL);
        if (r >> 63) self->beginFade((uint32_t)((r >> 16) & 0xffffu), (uint32_t)(r & 0xffffu));
    }
    static void fadeStep(OSObject *owner, IOTimerEventSource *sender) {
        IcelandBacklight *self = static_cast<IcelandBacklight *>(owner);
        if (!self) return;
        uint64_t elapsed = nowAbs() - self->startAbs;
        uint32_t next = self->to;
        if (elapsed < self->periodAbs) {
            next = (uint32_t)((int64_t)self->from +
                              ((int64_t)self->to - (int64_t)self->from) * (int64_t)elapsed / (int64_t)self->periodAbs);
        }
        if (next != self->level) {
            self->level = next;
            self->target = next;
            self->kick(0);
            self->kick(1);
            self->armTick();
        }
        if (next != self->to) sender->setTimeoutMS(kStepMs);
    }

    void beginFade(uint32_t goal, uint32_t ms) {
        fade->cancelTimeout();
        from = level;
        to = goal;
        startAbs = nowAbs();
        nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &periodAbs);
        fadeStep(this, fade);
    }

    void publishParams(uint32_t val) {
        OSDictionary *brt = OSDictionary::withCapacity(3);
        OSDictionary *mn = OSDictionary::withCapacity(3);
        OSDictionary *params = OSDictionary::withCapacity(2);
        OSNumber *nMin = OSNumber::withNumber(0ULL, 32);
        OSNumber *nMax = OSNumber::withNumber(kMaxLevel, 32);
        OSNumber *nCur = OSNumber::withNumber(val, 32);
        OSNumber *mMin = OSNumber::withNumber(kMinNits * 1000ULL, 32);
        OSNumber *mMax = OSNumber::withNumber(kMaxNits * 1000ULL, 32);
        OSNumber *mCur = OSNumber::withNumber((uint64_t)val * kMaxNits * 1000ULL / kMaxLevel, 32);
        if (brt && mn && params && nMin && nMax && nCur && mMin && mMax && mCur) {
            brt->setObject("min", nMin); brt->setObject("max", nMax); brt->setObject("value", nCur);
            mn->setObject("min", mMin); mn->setObject("max", mMax); mn->setObject("value", mCur);
            params->setObject("brightness", brt);
            params->setObject("BrightnessMilliNits", mn);
            setProperty("IODisplayParameters", params);
        }
        OSSafeReleaseNULL(nMin); OSSafeReleaseNULL(nMax); OSSafeReleaseNULL(nCur);
        OSSafeReleaseNULL(mMin); OSSafeReleaseNULL(mMax); OSSafeReleaseNULL(mCur);
        OSSafeReleaseNULL(brt); OSSafeReleaseNULL(mn); OSSafeReleaseNULL(params);
    }

    void publishCalibration() {
        const int32_t table[3] = { (int32_t)(kMinNits << 16), (int32_t)(kMidNits << 16), (int32_t)(kMaxNits << 16) };
        if (OSData *d = OSData::withBytes(table, sizeof(table))) { setProperty("backlight-marketing-table", d); d->release(); }
        if (OSData *d = OSData::withBytes(&table[2], sizeof(table[2]))) { setProperty("LmaxProduct", d); d->release(); }
        if (OSNumber *n = OSNumber::withNumber(kMinNits, 32)) { setProperty("LminProduct", n); n->release(); }
        if (OSNumber *n = OSNumber::withNumber(kMidNits, 32)) { setProperty("LmidProduct", n); n->release(); }
        OSDictionary *cal = OSDictionary::withCapacity(6);
        if (cal) {
            const struct { const char *k; uint32_t v; } f[] = {
                {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
                {"lMinPanel",   kMinNits}, {"lMidPanel",   kMidNits}, {"lMaxPanel",   kMaxNits},
            };
            for (const auto &it : f) {
                if (OSNumber *n = OSNumber::withNumber((uint64_t)it.v << 16, 32)) {
                    cal->setObject(it.k, n);
                    n->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
    }

    bool impersonateAppleBacklight() {
        const OSSymbol *sym = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
        OSSafeReleaseNULL(sym);
        if (!gAppleClass) return false;
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
    }

    void publishFirst() {
        published = true;
        int32_t rd = eng[0].initLevel > 0 ? eng[0].initLevel : eng[1].initLevel;
        level = to = target = (rd > 0 && rd <= (int32_t)kMaxLevel) ? (uint32_t)rd : (kMaxLevel / 2u);
        uint32_t control = 0;
        (void)PE_parse_boot_argn("backlight-control", &control, sizeof control);
        bool imp = (control == 1u) && impersonateAppleBacklight();
        if (imp) {
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
            setProperty("backlight-control", true);
            const uint8_t force = 1;
            if (OSData *d = OSData::withBytes(&force, 1)) { setProperty("force-brightness-control", d); d->release(); }
        }
        publishCalibration();
        publishParams(level);
        registerService();
        iceland_power_log("[backlight] KTZ8869 published as %s (ctrl=%u): master=%d slave=%d init=%u\n",
                          imp ? "AppleARMBacklight" : "IcelandBacklight",
                          control, eng[0].initLevel, eng[1].initLevel, level);
    }

    static IOReturn beginAction(OSObject *owner, void *, void *, void *, void *) {
        IcelandBacklight *self = static_cast<IcelandBacklight *>(owner);
        if (!self) return kIOReturnBadArgument;
        self->kick(0);
        self->kick(1);
        if (!self->published && self->eng[0].started && self->eng[1].started) self->publishFirst();
        self->armTick();
        return kIOReturnSuccess;
    }

public:
    bool startBacklight() {
        loop = IOWorkLoop::workLoop();
        fade = IOTimerEventSource::timerEventSource(this, &IcelandBacklight::fadeStep);
        tick = IOTimerEventSource::timerEventSource(this, &IcelandBacklight::tickFired);
        reqTimer = IOTimerEventSource::timerEventSource(this, &IcelandBacklight::reqFired);
        if (!loop || !fade || !tick || !reqTimer ||
            loop->addEventSource(fade) != kIOReturnSuccess ||
            loop->addEventSource(tick) != kIOReturnSuccess ||
            loop->addEventSource(reqTimer) != kIOReturnSuccess) {
            return false;
        }
        uint32_t cfgs[2] = {};
        for (unsigned i = 0; i < 2u; ++i) {
            GeniIo io = { ioRead, ioWrite, (void *)gSe[i].va };
            eng[i].usable = (geni_i2c_prepare(&eng[i].bus, &io, kI2cAddr, &cfgs[i]) == 0);
            eng[i].started = !eng[i].usable;
            eng[i].initLevel = -1;
            eng[i].written = -1;
        }
        iceland_power_log("[backlight] KTZ8869 GENI I2C prepare usable=(%u,%u) cfg=(0x%x,0x%x)\n",
                          eng[0].usable ? 1u : 0u, eng[1].usable ? 1u : 0u, cfgs[0], cfgs[1]);
        if (!eng[0].usable && !eng[1].usable) return false;
        loop->runAction(&IcelandBacklight::beginAction, this);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        uint32_t goal = level;
        uint32_t ms = 0;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            int32_t fixed = (int32_t)nits->unsigned32BitValue();
            if (fixed <= 0) goal = 0;
            else {
                uint64_t scale = (uint64_t)kMaxNits << 16;
                uint64_t sc = ((uint64_t)fixed * kMaxLevel + scale / 2ULL) / scale;
                goal = sc < 1 ? 1u : (sc > kMaxLevel ? kMaxLevel : (uint32_t)sc);
            }
        } else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            int32_t v = (int32_t)brt->unsigned32BitValue();
            goal = v < 0 ? 0u : ((uint32_t)v > kMaxLevel ? kMaxLevel : (uint32_t)v);
            if (OSNumber *fp = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"))) {
                ms = (uint32_t)(((uint64_t)fp->unsigned32BitValue() * 1000ULL) >> 16);
                if (ms > 5000u) ms = 5000u;
            }
        } else {
            return kIOReturnSuccess;
        }
        setCount++;
        if (setCount <= 8u) iceland_power_log("[backlight] set #%u goal=%u ms=%u\n", setCount, goal, ms);
        __atomic_store_n(&gRequest, (1ULL << 63) | ((uint64_t)goal << 16) | ms, __ATOMIC_RELEASE);
        reqTimer->setTimeoutUS(1);
        publishParams(goal);
        return kIOReturnSuccess;
    }
};

IcelandBacklight::MetaClass IcelandBacklight::gMetaClass;
const OSMetaClass *const IcelandBacklight::metaClass = &IcelandBacklight::gMetaClass;
const OSMetaClass *const IcelandBacklight::superClass = &IOService::gMetaClass;
IcelandBacklight::IcelandBacklight(const OSMetaClass *meta) : IOService(meta) {}
IcelandBacklight::~IcelandBacklight() {}
const OSMetaClass *IcelandBacklight::getMetaClass() const {
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(IcelandBacklight, IOService, )
OSDefineDefaultStructors(IcelandBacklight, IOService)

extern "C" void iceland_backlight_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("backlight", &enabled, sizeof enabled) || enabled == 0u) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { iceland_power_log("[backlight] preModLoad failed\n"); return; }
    iceland_backlight_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) { iceland_power_log("[backlight] postModLoad failed\n"); return; }

    if (!mapWin(gGcc, kGccBase + 0x52000ULL, 0x1000) ||
        !mapWin(gSe[0], kSeAddr[0], 0x4000) ||
        !mapWin(gSe[1], kSeAddr[1], 0x4000)) {
        iceland_power_log("[backlight] MMIO map failed\n");
        return;
    }
    wr32(gGcc.va, kGccVote & 0xfffu, rd32(gGcc.va, kGccVote & 0xfffu) | kVoteQup3);
    IOSleep(2);

    IcelandBacklight *bl = OSTypeAlloc(IcelandBacklight);
    if (!bl || !bl->init() || !bl->attach(IOService::getPlatform()) || !bl->startBacklight()) {
        iceland_power_log("[backlight] startBacklight failed\n");
        if (bl) bl->release();
        return;
    }
    bl->release();
}
