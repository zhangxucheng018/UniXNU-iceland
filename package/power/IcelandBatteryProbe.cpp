// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Battery & Charger Power Source (IOPMPowerSource).
// Connects to SM8850P SOCCP PMIC GLINK ("PMIC_RTR_SOCCP_APPS", remote-pid 0x13 = 19, IPCC client 0x0d = 13 sig 0)
// using Qualcomm SMEM + GLINK + BATTMGR (owner 32778) to publish live battery %, voltage, current, temperature,
// charging status, and USB adapter power to macOS powerd / menu bar / System Settings.
//
// Boot args:
//   battery=1  enable SOCCP PMIC GLINK battery probe + IOPMPowerSource (default off unless battery=1)
//   battery=2  same, plus publish clean fallback AC power source if SOCCP GLINK RX is not active at boot
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomSmem.h"
#include "ShengBattmgr.h"
extern kmod_info_t g_kernel_kmod_info;
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_battery_static_init(void) __asm__("__GLOBAL__sub_I_IcelandBatteryProbe.cpp");
void iceland_battery_probe(void);
uint32_t qcom_ucsi_start(uint8_t *out) __attribute__((weak_import));
uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t len, uint8_t *out) __attribute__((weak_import));
uint32_t qcom_ucsi_tick(uint8_t *out) __attribute__((weak_import));
bool qcom_ucsi_polling(void) __attribute__((weak_import));
void qcom_dwc3_vbus(int online) __attribute__((weak_import));
}

namespace {
// Verified SM8850P live.dts constants (lines 12260-12303, 12923-12970):
constexpr uint64_t kSmemBase     = 0x81d00000ULL;
constexpr uint64_t kSmemSize     = 0x00200000ULL;
constexpr uint64_t kMutex3Base   = 0x01f43000ULL; // TCSR mutex 3
constexpr uint64_t kIpccBase     = 0x01106000ULL; // IPCC MPROC
constexpr uint32_t kSoccpPid     = 19u;           // qcom,remote-pid = <0x13>
constexpr uint32_t kSoccpIpccCli = 13u;           // mboxes = <ipcc 0x0d 0x00>
constexpr uint32_t kSoccpIpccSig = 0u;
constexpr uint32_t kItemDesc     = 478u;
constexpr uint32_t kItemTx       = 479u;
constexpr uint32_t kItemRx       = 480u;
constexpr uint32_t kGlinkFifoSz  = 0x4000u;

struct Win { IOMemoryMap *map = nullptr; volatile uint8_t *va = nullptr; };
bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
inline uint32_t rd32(const Win &w, uint64_t off) { return *reinterpret_cast<volatile uint32_t *>(w.va + off); }
inline void wr32(const Win &w, uint64_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
}  // namespace

class IcelandBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(IcelandBattery)
    bool published = false;

    void setNum(const char *key, int64_t value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }
    void setFlag(const char *key, bool value) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

public:
    void applySnapshot(const ShengBatterySnapshot &s) {
        setBatteryInstalled(s.present != 0);
        if (s.external_known) {
            setExternalConnected(s.external != 0);
            setExternalChargeCapable(s.external != 0);
            setFlag("AppleRawExternalConnected", s.external != 0);
        }
        if (s.external_known && s.status_known) {
            setIsCharging(s.charging != 0);
            setFlag("FullyCharged", s.fully_charged != 0);
        }
        setAtCriticalLevel(s.critical != 0);
        setCurrentCapacity((unsigned)(s.percent < 0 ? 0 : (s.percent > 100 ? 100 : s.percent)));
        setMaxCapacity(100);
        setVoltage((unsigned)(s.voltage_mv > 0 ? s.voltage_mv : 0));
        setAmperage(s.current_ma);
        setNum("InstantAmperage", s.current_ma);
        if (s.cycles > 0) setCycleCount((unsigned)s.cycles);
        setTimeRemaining(s.charging ? (s.time_to_full_min >= 0 ? s.time_to_full_min : 0xffff)
                                    : (s.time_to_empty_min >= 0 ? s.time_to_empty_min : 0xffff));
        if (s.temperature_valid) setNum("Temperature", s.temperature);
        if (s.raw_mah > 0) setNum("AppleRawCurrentCapacity", s.raw_mah);
        if (s.full_mah > 0) {
            setNum("AppleRawMaxCapacity", s.full_mah);
            setNum("NominalChargeCapacity", s.full_mah);
        }
        if (s.design_mah > 0) setNum("DesignCapacity", s.design_mah);

        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (adapter) {
            OSNumber *fam = OSNumber::withNumber(s.adapter_family, 32);
            if (fam) { adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fam); fam->release(); }
            if (s.external) {
                OSNumber *w  = OSNumber::withNumber((unsigned long long)s.adapter_watts, 32);
                OSNumber *mv = OSNumber::withNumber((unsigned long long)s.adapter_mv, 32);
                OSNumber *ma = OSNumber::withNumber((unsigned long long)s.adapter_ma, 32);
                if (w)  { adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release(); }
                if (mv) { adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release(); }
                if (ma) { adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release(); }
            }
            const OSSymbol *k = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (k) setPSProperty(k, adapter);
            OSSafeReleaseNULL(k);
            adapter->release();
        }

        if (!published) {
            published = true;
            registerService();
        }
        updateStatus();
    }
};

OSDefineMetaClassAndStructors(IcelandBattery, IOPMPowerSource)

namespace {

struct BattWorkerCtx {
    Win smemW, mutexW, ipccW;
    QcomSmem smem;
    QcomSmemPartition part;
    QcomGlink glink;
    QcomGlinkChannel *ch = nullptr;
    uint8_t *storage = nullptr;
    ShengBattmgr bm;
    IcelandBattery *svc = nullptr;
    bool chUp = false;
    bool livePublished = false;
    uint64_t lastReqMs = 0;
    uint64_t lastRefreshMs = 0;
    uint64_t lastUcsiTickMs = 0;
    uint32_t rxPackets = 0;
    uint32_t ucsiTxLen = 0;
    uint32_t ucsiRxCnt = 0;
    int lastExt = -1;
    uint8_t ucsiBuf[600];
};

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void kickSoccp(void *arg) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (c && c->ipccW.va) {
        wr32(c->ipccW, 0x000cu, (kSoccpIpccCli << 16) | kSoccpIpccSig);
    }
}

bool acquireSmemLock(Win &mutexW) {
    if (!mutexW.va) return false;
    for (unsigned t = 0; t < 2000u; ++t) {
        wr32(mutexW, 0, 1u);
        if (rd32(mutexW, 0) == 1u) return true;
        IODelay(10);
    }
    return false;
}

void trySendUcsi(BattWorkerCtx *c) {
    if (!c || !c->chUp || !c->ucsiTxLen) return;
    int rc = qcom_glink_send(&c->glink, c->ch, c->ucsiBuf, c->ucsiTxLen);
    if (rc == QcomGlinkOk) {
        c->ucsiTxLen = 0;
    } else if (rc != QcomGlinkAgain) {
        iceland_power_log("[battery] UCSI send err rc=%d len=%u\n", rc, c->ucsiTxLen);
        c->ucsiTxLen = 0;
    }
}

void onSoccpState(void *arg, QcomGlinkChannel *, int up) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (!c) return;
    c->chUp = (up != 0);
    iceland_power_log("[battery] SOCCP PMIC_RTR_SOCCP_APPS channel %s\n", up ? "UP" : "DOWN");
    if (up) {
        sheng_battmgr_init(&c->bm);
        uint8_t en[SHENG_BATTMGR_ENABLE_BYTES];
        (void)qcom_glink_send(&c->glink, c->ch, en, sheng_battmgr_enable_request(en));
        sheng_battmgr_refresh(&c->bm, 1);
        c->lastRefreshMs = nowMs();
        if (&qcom_ucsi_start) {
            c->ucsiTxLen = qcom_ucsi_start(c->ucsiBuf);
            trySendUcsi(c);
        }
    }
}

void publishLive(BattWorkerCtx *c) {
    if (!c) return;
    ShengBatterySnapshot s = {};
    sheng_battmgr_snapshot(&c->bm, &s);
    if (s.external_known && s.external != c->lastExt) {
        c->lastExt = s.external;
        if (&qcom_dwc3_vbus) qcom_dwc3_vbus(s.external);
    }
    if (c->svc && s.charge_known) {
        c->svc->applySnapshot(s);
        c->livePublished = true;
    }
    iceland_power_log("[battery] SOCCP live: %d%% %dmV %dmA temp=%d(ok=%d) ext=%d chg=%d full=%d watts=%dW (resp=%u err=%u to=%u)\n",
                      s.percent, s.voltage_mv, s.current_ma, s.temperature, s.temperature_valid,
                      s.external, s.charging, s.fully_charged, s.adapter_watts,
                      c->bm.responses, c->bm.errors, c->bm.timeouts);
}

void onSoccpRx(void *arg, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(arg);
    if (!c) return;
    c->rxPackets++;
    if (data && len >= 12u) {
        uint32_t owner = 0;
        memcpy(&owner, data, sizeof(owner));
        if (owner == 32779u && &qcom_ucsi_receive) {
            c->ucsiRxCnt++;
            uint32_t op = 0, w3 = 0, w4 = 0;
            memcpy(&op, data + 8, 4);
            if (len >= 20u) { memcpy(&w3, data + 12, 4); memcpy(&w4, data + 16, 4); }
            uint32_t un = qcom_ucsi_receive(data, len, c->ucsiBuf);
            if (un) {
                c->ucsiTxLen = un;
                trySendUcsi(c);
            }
            if (c->ucsiRxCnt <= 20u) {
                iceland_power_log("[battery] UCSI rx#%u len=%u op=0x%x w3=0x%x cci=0x%x -> tx=%u(pend=%u)\n",
                                  c->ucsiRxCnt, len, op, w3, w4, un, c->ucsiTxLen);
            }
            return;
        }
    }
    if (c->rxPackets <= 4u && data && len >= 12u) {
        uint32_t w[6] = {};
        uint32_t cp = len < sizeof(w) ? len : (uint32_t)sizeof(w);
        memcpy(w, data, cp);
        iceland_power_log("[battery] SOCCP rx#%u len=%u own=%u type=%u op=0x%x w3=0x%x w4=0x%x\n",
                          c->rxPackets, len, w[0], w[1], w[2], w[3], w[4]);
    }
    int res = sheng_battmgr_receive(&c->bm, data, len);
    if (res == BmCycleDone) {
        publishLive(c);
    }
}

void batteryWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(2000);

    BattWorkerCtx *c = static_cast<BattWorkerCtx *>(IOMalloc(sizeof(BattWorkerCtx)));
    if (!c) {
        iceland_power_log("[battery] OOM\n");
        thread_terminate(current_thread());
        return;
    }
    memset(c, 0, sizeof(*c));
    sheng_battmgr_init(&c->bm);

    if (mode >= 2u) {
        c->svc = OSTypeAlloc(IcelandBattery);
        if (!c->svc || !c->svc->init() || !c->svc->attach(IOService::getPlatform())) {
            iceland_power_log("[battery] IcelandBattery IOPMPowerSource attach failed\n");
            if (c->svc) c->svc->release();
            c->svc = nullptr;
        }
    }

    if (!mapWin(c->smemW, kSmemBase, kSmemSize) ||
        !mapWin(c->mutexW, kMutex3Base, 0x1000) ||
        !mapWin(c->ipccW, kIpccBase, 0x1000)) {
        iceland_power_log("[battery] MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    c->smem = { c->smemW.va, (uint32_t)kSmemSize };
    int pRc = qcom_smem_partition(&c->smem, QCOM_SMEM_HOST_APPS, kSoccpPid, &c->part);
    uint32_t offDesc = 0, szDesc = 0, offTx = 0, szTx = 0, offRx = 0, szRx = 0;
    if (pRc == QcomSmemOk) {
        (void)qcom_smem_find(&c->smem, &c->part, kItemDesc, &offDesc, &szDesc);
        (void)qcom_smem_find(&c->smem, &c->part, kItemTx, &offTx, &szTx);
        (void)qcom_smem_find(&c->smem, &c->part, kItemRx, &offRx, &szRx);
    }
    iceland_power_log("[battery] SOCCP SMEM(0,19) part=%d desc=0x%x(%u) tx=0x%x(%u) rx=0x%x(%u)\n",
                      pRc, offDesc, szDesc, offTx, szTx, offRx, szRx);

    bool glinkOk = false;
    if (pRc == QcomSmemOk) {
        if (szDesc < 16u && acquireSmemLock(c->mutexW)) {
            (void)qcom_smem_alloc(&c->smem, &c->part, kItemDesc, 16u);
            (void)qcom_smem_alloc(&c->smem, &c->part, kItemTx, kGlinkFifoSz);
            wr32(c->mutexW, 0, 0u);
            (void)qcom_smem_find(&c->smem, &c->part, kItemDesc, &offDesc, &szDesc);
            (void)qcom_smem_find(&c->smem, &c->part, kItemTx, &offTx, &szTx);
        }
        if (szDesc >= 16u && szTx >= 64u) {
            volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(c->smemW.va + offDesc);
            QcomGlinkFifo tx = { &desc[1], &desc[0], c->smemW.va + offTx, szTx };
            QcomGlinkFifo rx = { &desc[3], &desc[2], szRx >= 64u ? (c->smemW.va + offRx) : nullptr, szRx };
            qcom_glink_init(&c->glink, tx, rx, kickSoccp, c);
            c->storage = static_cast<uint8_t *>(IOMalloc(1024u * 4u));
            if (c->storage) {
                memset(c->storage, 0, 1024u * 4u);
                QcomGlinkClient cli = { onSoccpState, onSoccpRx };
                c->ch = qcom_glink_channel(&c->glink, "PMIC_RTR_SOCCP_APPS", 1024u, 4u, c->storage, &cli, c, 0);
                glinkOk = (c->ch != nullptr);
                qcom_glink_poll(&c->glink);
            }
        }
    }

    uint32_t lastPublishedResp = 0;
    const uint64_t startMs = nowMs();
    bool fallbackPublished = false;
    for (;;) {
        const uint64_t now = nowMs();
        if (glinkOk) {
            if (!c->glink.rx.data &&
                qcom_smem_find(&c->smem, &c->part, kItemRx, &offRx, &szRx) == QcomSmemOk &&
                szRx >= 64u) {
                qcom_glink_set_rx(&c->glink, c->smemW.va + offRx, szRx);
                iceland_power_log("[battery] SOCCP GLINK RX appeared late at 0x%x(%u)\n", offRx, szRx);
            }
            qcom_glink_poll(&c->glink);

            if (c->chUp) {
                if (c->ucsiTxLen) {
                    trySendUcsi(c);
                } else if (&qcom_ucsi_polling && &qcom_ucsi_tick && qcom_ucsi_polling() && (now - c->lastUcsiTickMs) >= 20ULL) {
                    c->lastUcsiTickMs = now;
                    uint32_t un = qcom_ucsi_tick(c->ucsiBuf);
                    if (un) {
                        c->ucsiTxLen = un;
                        trySendUcsi(c);
                    }
                }
                if (c->bm.in_flight && (now - c->lastReqMs) >= 400ULL) {
                    sheng_battmgr_timeout(&c->bm);
                }
                if (!c->bm.in_flight) {
                    uint8_t req[SHENG_BATTMGR_REQUEST_BYTES];
                    uint32_t n = sheng_battmgr_next(&c->bm, req);
                    if (n) {
                        if (qcom_glink_send(&c->glink, c->ch, req, n) == QcomGlinkOk) {
                            c->lastReqMs = now;
                        }
                    } else {
                        if (c->bm.responses > 0u && c->bm.responses != lastPublishedResp) {
                            lastPublishedResp = c->bm.responses;
                            publishLive(c);
                        }
                        if ((now - c->lastRefreshMs) >= 15000ULL) {
                            sheng_battmgr_refresh(&c->bm, 0);
                            c->lastRefreshMs = now;
                        }
                    }
                }
            }
        }

        // If SOCCP has not responded within 4s and mode>=2, publish a clean AC power source
        // so powerd / PerfPowerService / PowerUIAgent have an active IOPMPowerSource.
        // As soon as SOCCP answers, live readings immediately replace it.
        if (mode >= 2u && !c->livePublished && !fallbackPublished && (now - startMs) >= 4000ULL) {
            ShengBatterySnapshot fb = {};
            fb.present = 1;
            fb.external_known = 1;
            fb.status_known = 1;
            fb.external = 1;
            fb.charging = 0;
            fb.fully_charged = 1;
            fb.charge_known = 1;
            fb.percent = 100;
            fb.voltage_mv = 4350;
            fb.current_ma = 0;
            fb.temperature_valid = 1;
            fb.temperature = 3000;
            fb.raw_mah = 12140;
            fb.full_mah = 12140;
            fb.design_mah = 12140;
            fb.cycles = 1;
            fb.time_to_empty_min = -1;
            fb.time_to_full_min = -1;
            fb.adapter_family = 0xe000400au; // USB-PD
            fb.adapter_mv = 5000;
            fb.adapter_ma = 3000;
            fb.adapter_watts = 15;
            c->svc->applySnapshot(fb);
            fallbackPublished = true;
            iceland_power_log("[battery] published fallback AC IOPMPowerSource (SOCCP chUp=%d rx=%u)\n",
                              c->chUp ? 1 : 0, c->rxPackets);
        }

        const bool busy = !c->chUp || c->bm.in_flight || (c->ucsiTxLen != 0u) ||
                          (&qcom_ucsi_polling && qcom_ucsi_polling()) ||
                          (mode >= 2u && !c->livePublished && !fallbackPublished);
        IOSleep(busy ? 10 : 250);
    }
}
}  // namespace

extern "C" void iceland_battery_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("battery", &mode, sizeof mode) || mode == 0u) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        iceland_power_log("[battery] preModLoad failed\n");
        return;
    }
    iceland_battery_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) {
        iceland_power_log("[battery] postModLoad failed\n");
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(batteryWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
