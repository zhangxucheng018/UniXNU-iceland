// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Hardware Power & Volume Buttons via SPMI PMIC Arbiter.
// Verified live.dts facts (lines 10116-10290, 10769-10870, 39865-39875):
//   - arbiter@c400000 (qcom,canoe-spmi-pmic-arb):
//       core=0x0c400000(0x3000), chnls=0x0c900000(0x400000), obsrvr=0x0c4c0000(0x400000), chnl_map=0x0c403000(0x8000)
//   - spmi@c426000:
//       cnfg=0x0c426000(0x4000), intr=0x0c8c0000(0x10000), chnl_owner=0x0c42a000(0x8000)
//   - pmk8850@0 pon_hlos@1300 (SID 0, PPID 0x013):
//       pwrkey = bit 7 (0x80, KEY_POWER), resin = bit 6 (0x40, KEY_VOLUMEUP 0x73)
//   - pmh0101@1 pinctrl@8800 gpio6 (SID 1, PPID 0x18d):
//       vol_down = bit 0 active-low (KEY_VOLUMEDOWN 0x72)
// Uses read-only SPMI observer channels (zero SError risk) and feeds NativeHidInput Report 2.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context);
void iceland_buttons_probe(void);
}

namespace {
constexpr uint64_t kSpmiCore      = 0x0c400000ULL;
constexpr uint64_t kSpmiChnlMap   = 0x0c403000ULL;
constexpr uint64_t kSpmiCnfg      = 0x0c426000ULL;
constexpr uint64_t kSpmiChnlOwner = 0x0c42a000ULL;
constexpr uint64_t kSpmiObsrvr    = 0x0c4c0000ULL;

constexpr uint32_t kPonPpid       = 0x013u; // pmk8850@0 pon_hlos@1300
constexpr uint32_t kVolDownPpid   = 0x18du; // pmh0101@1 gpio6 (0x88 + 5 = 0x8d)

constexpr uint8_t kRegPerphType   = 0x04u;  // PON = 0x01, GPIO = 0x10
constexpr uint8_t kRegRtSts       = 0x10u;
constexpr uint8_t kPowerBit       = 1u << 7;
constexpr uint8_t kResinBit       = 1u << 6;
constexpr uint8_t kGpioBit        = 1u << 0;

// NativeHidInput Report 2 consumer button bits:
constexpr uint32_t kReportPower      = 1u << 1;
constexpr uint32_t kReportVolumeUp   = 1u << 2;
constexpr uint32_t kReportVolumeDown = 1u << 3;

constexpr uint32_t kCmdOff = 0x00u, kStatusOff = 0x08u, kRdata0Off = 0x18u;
constexpr uint32_t kOpExtReadl = 1u;

struct Win { IOMemoryMap *map = nullptr; volatile uint32_t *va = nullptr; };

bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void (*volatile gSink)(void *, uint32_t) = nullptr;
void *volatile gSinkCtx = nullptr;

int spmiObsRead8(volatile uint32_t *obsBase, uint32_t stride, uint32_t eeOff, int apid, uint8_t reg, uint8_t *out) {
    volatile uint32_t *ch = obsBase + (eeOff + stride * (uint32_t)apid) / 4u;
    ch[kCmdOff / 4u] = (kOpExtReadl << 27) | ((uint32_t)reg << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 50000u; ++i) {
        uint32_t st = ch[kStatusOff / 4u];
        if (st & 1u) {
            if (st & 0xeu) return -2;
            *out = (uint8_t)(ch[kRdata0Off / 4u] & 0xffu);
            return 0;
        }
    }
    return -1;
}

void buttonsWorker(void *, wait_result_t) {
    IOSleep(2200);
    Win core, chnlMap, cnfg, chnlOwner, obs;
    if (!mapWin(core, kSpmiCore, 0x3000) ||
        !mapWin(chnlMap, kSpmiChnlMap, 0x8000) ||
        !mapWin(cnfg, kSpmiCnfg, 0x4000) ||
        !mapWin(chnlOwner, kSpmiChnlOwner, 0x8000)) {
        iceland_power_log("[buttons] SPMI MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    const uint32_t ver = core.va[0];
    const uint32_t feat = core.va[1];
    uint32_t apids = feat & 0xfffu;
    if (apids == 0 || apids > 2048u) apids = 1024u;
    const bool isV8 = (ver >= 0x80000000u);

    int ponApid = -1, volDownApid = -1;
    int ponOwner = -1, volOwner = -1;
    uint32_t nzSamples[6] = {};
    uint32_t nzIdx[6] = {};
    unsigned nzCount = 0;
    for (uint32_t i = 0; i < apids; ++i) {
        uint32_t map = isV8 ? chnlMap.va[i] : core.va[(0x2000u / 4u) + i];
        if (!map) continue;
        if (nzCount < 6u) { nzIdx[nzCount] = i; nzSamples[nzCount] = map; nzCount++; }
        uint32_t ppid = (map >> 8) & 0xfffu;
        uint32_t ppidLo = map & 0xfffu;
        int owner = (int)((isV8 ? chnlOwner.va[i] : cnfg.va[i]) & 0x7u);
        if ((ppid == kPonPpid || ppidLo == kPonPpid) && (ponApid < 0 || owner == 0)) {
            ponApid = (int)i;
            ponOwner = owner;
        }
        if ((ppid == kVolDownPpid || ppidLo == kVolDownPpid) && (volDownApid < 0 || owner == 0)) {
            volDownApid = (int)i;
            volOwner = owner;
        }
    }

    iceland_power_log("[buttons] SPMI ver=0x%08x (%s) apids=%u pon_apid=%d(ee=%d) voldown_apid=%d(ee=%d) nz=%u\n",
                      ver, isV8 ? "v8" : "v7", apids, ponApid, ponOwner, volDownApid, volOwner, nzCount);
    if (ponApid < 0) {
        iceland_power_log("[buttons] chnlMap samples: [%u]=0x%x [%u]=0x%x [%u]=0x%x [%u]=0x%x core2k=0x%x,0x%x\n",
                          nzIdx[0], nzSamples[0], nzIdx[1], nzSamples[1], nzIdx[2], nzSamples[2], nzIdx[3], nzSamples[3],
                          core.va[0x2000u / 4u], core.va[0x2004u / 4u]);
        thread_terminate(current_thread());
        return;
    }

    if (!mapWin(obs, kSpmiObsrvr, 0x400000)) {
        iceland_power_log("[buttons] SPMI obsrvr map failed\n");
        thread_terminate(current_thread());
        return;
    }

    // Self-verify observer channel stride by reading PON PERPH_TYPE (0x04 -> expect 0x01)
    uint32_t obsStride = 0;
    uint8_t ptype = 0, ponRt = 0, gpioType = 0, gpioRt = 0xff;
    static const uint32_t kCandStrides[2] = { 0x1000u, 0x20u };
    for (unsigned s = 0; s < 2u; ++s) {
        uint32_t st = kCandStrides[s];
        if ((uint64_t)st * ((uint64_t)ponApid + 1ULL) > 0x400000ULL) continue;
        uint8_t tval = 0;
        if (spmiObsRead8(obs.va, st, 0u, ponApid, kRegPerphType, &tval) == 0 && tval == 0x01u) {
            obsStride = st;
            ptype = tval;
            break;
        }
    }
    if (!obsStride) {
        iceland_power_log("[buttons] PON PERPH_TYPE probe failed (stride unknown)\n");
        thread_terminate(current_thread());
        return;
    }

    (void)spmiObsRead8(obs.va, obsStride, 0u, ponApid, kRegRtSts, &ponRt);
    if (volDownApid >= 0 && (uint64_t)obsStride * ((uint64_t)volDownApid + 1ULL) <= 0x400000ULL) {
        (void)spmiObsRead8(obs.va, obsStride, 0u, volDownApid, kRegPerphType, &gpioType);
        (void)spmiObsRead8(obs.va, obsStride, 0u, volDownApid, kRegRtSts, &gpioRt);
    }
    iceland_power_log("[buttons] READY stride=0x%x pon_type=0x%02x pon_rt=0x%02x gpio_type=0x%02x gpio_rt=0x%02x\n",
                      obsStride, ptype, ponRt, gpioType, gpioRt);

    unsigned allowSleep = 0;
    (void)PE_parse_boot_argn("buttons-sleep", &allowSleep, sizeof allowSleep);

    uint64_t powerHoldDelta = 0, powerHoldUntil = 0;
    nanoseconds_to_absolutetime(420ULL * NSEC_PER_MSEC, &powerHoldDelta);

    uint32_t lastMask = 0;
    bool lastRawPower = false;
    for (;;) {
        uint32_t mask = 0;
        bool rawPower = false;
        uint8_t prt = 0;
        if (spmiObsRead8(obs.va, obsStride, 0u, ponApid, kRegRtSts, &prt) == 0) {
            rawPower = (prt & kPowerBit) != 0;
            if (rawPower && allowSleep) mask |= kReportPower;
            if (prt & kResinBit) mask |= kReportVolumeUp;
        }
        if (rawPower != lastRawPower) {
            lastRawPower = rawPower;
            if (rawPower && !allowSleep) {
                iceland_power_log("[buttons] power key pressed (S3 sleep gated off; pass buttons-sleep=1 to enable)\n");
            }
        }
        if (volDownApid >= 0 && gpioType == 0x10u) {
            uint8_t grt = 0xff;
            if (spmiObsRead8(obs.va, obsStride, 0u, volDownApid, kRegRtSts, &grt) == 0 && !(grt & kGpioBit)) {
                mask |= kReportVolumeDown;
            }
        }

        // macOS loginwindow ignores power presses <350 ms; extend brief tap to 420 ms when sleep is enabled
        if (allowSleep) {
            const uint64_t now = mach_absolute_time();
            if ((mask & kReportPower) && !(lastMask & kReportPower)) {
                powerHoldUntil = now + powerHoldDelta;
            } else if (!(mask & kReportPower) && (lastMask & kReportPower) && powerHoldUntil && now < powerHoldUntil) {
                mask |= kReportPower;
            } else if (!(mask & kReportPower) || now >= powerHoldUntil) {
                if (!(mask & kReportPower)) powerHoldUntil = 0;
            }
        }

        if (mask != lastMask) {
            lastMask = mask;
            void (*sink)(void *, uint32_t) = __atomic_load_n(&gSink, __ATOMIC_ACQUIRE);
            if (sink) sink(gSinkCtx, mask);
            iceland_power_log("[buttons] key mask=0x%x (pwr=%u vol+=%u vol-=%u)\n",
                              mask, (mask & kReportPower) ? 1u : 0u,
                              (mask & kReportVolumeUp) ? 1u : 0u,
                              (mask & kReportVolumeDown) ? 1u : 0u);
        }
        IOSleep(25);
    }
}
}  // namespace

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    gSinkCtx = context;
    __atomic_store_n(&gSink, sink, __ATOMIC_RELEASE);
}

extern "C" void iceland_buttons_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("buttons", &enabled, sizeof enabled) || enabled == 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(buttonsWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
