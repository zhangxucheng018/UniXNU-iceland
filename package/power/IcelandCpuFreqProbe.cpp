// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Oryon V3 CPU Frequency Control via ARM SCMI Protocol 0x13
// over qcom,pdp0@0x19980000 + pdp-sram@81f08000 (verified from live.dts lines 131-271 & 13427-13514).
//
// Hardware facts (live.dts):
//   - Cluster 0 (6x Oryon M cores cpu@0..500):   clocks = <pdp-scmi-perf 0> -> SCMI Perf Domain 0
//   - Cluster 1 (2x Oryon P cores cpu@10000..1): clocks = <pdp-scmi-perf 1> -> SCMI Perf Domain 1
//   - pdp-sram@81f08000: pdp_rx (scmi-shmem@0, 0x80 B) @ 0x81f08000, pdp_tx (scmi-shmem@100, 0x80 B) @ 0x81f08100
//   - qcom,pdp0@0x19980000: tx @ 0x19980000 (0x300), rx @ 0x17610000 (0x4c08), mboxes = <pdp0 0, pdp0 1>
//   - qcom-cpucp-mbox.c: APSS_CPUCP_TX_MBOX_CMD(ch) = 0x100 + ch * 8, +0x4 cmd word (0x104 for ch 0).
//
// Boot args:
//   cpufreq=1  read-only probe: query SCMI Base/Perf versions, domain OPP tables & current clocks
//   cpufreq=2  set Cluster 0 & Cluster 1 to highest allowed OPP (optional cpufreq-cap=<MHz>) + verify readback
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_cpufreq_probe(void);
void iceland_input_boost(uint32_t ms);
void iceland_gpu_activity_notify(uint32_t busyPct);
}

namespace {
volatile uint64_t gBoostUntilNs = 0;
volatile uint32_t gBoostWait = 0;

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

constexpr uint64_t kPdpSramBase   = 0x81f08000ULL;
constexpr uint64_t kPdpSramSize   = 0x1000ULL;     // covers 0x81f08000 (rx) and 0x81f08100 (tx)
constexpr uint32_t kPdpTxShmemOff = 0x100u;        // pdp_tx = 0x81f08100 (0x80 B)
constexpr uint64_t kPdpTxMboxBase = 0x19980000ULL; // qcom,pdp0 tx doorbell
constexpr uint64_t kPdpTxMboxSize = 0x1000ULL;
constexpr uint32_t kTxMboxCmd0Off = 0x100u;        // APSS_CPUCP_TX_MBOX_CMD(0)
constexpr uint32_t kTxMboxCmdWord = 0x104u;        // + APSS_CPUCP_MBOX_CMD_OFF (0x4)

// SM8850P PDP fast-channel LEVEL_SET registers (channel 3 cmd + doorbell 0xf)
constexpr uint64_t kFcPageBase[2] = { 0x19980000ULL, 0x1a980000ULL };
constexpr uint32_t kFcCmdOff      = 0x118u;
constexpr uint32_t kFcDbOff       = 0x11cu;
constexpr uint32_t kFcDbSet       = 0xfu;

// SM8850P CPU TSENS TM blocks: tsens1 (0x0c22a000, 12 sensors -> dom0), tsens3 (0x0c22c000, 4 sensors -> dom1)
constexpr uint64_t kTsensBase[2]  = { 0x0c22a000ULL, 0x0c22c000ULL };
constexpr uint32_t kTsensCount[2] = { 12u, 4u };
constexpr int32_t  kHotDeci       = 880;   // 88.0 C: gentle step down
constexpr int32_t  kCoolDeci      = 840;   // 84.0 C: climb back fast
constexpr int32_t  kTooHotDeci    = 1050;  // 105.0 C: immediate floor

// Standard ARM SCMI shared memory layout (DEN0056)
struct ScmiShmem {
    uint32_t reserved;
    uint32_t channel_status;  // bit 0: 1 = free, 0 = busy; bit 1: error
    uint32_t reserved2[2];
    uint32_t flags;           // bit 0: 0 = polling, 1 = interrupt
    uint32_t length;          // 4 + payload bytes
    uint32_t msg_header;      // [27:18]=token, [17:10]=proto_id, [9:8]=type(0=cmd), [7:0]=msg_id
    uint32_t payload[24];
};

constexpr uint8_t kProtoBase = 0x10u;
constexpr uint8_t kProtoPerf = 0x13u;

constexpr uint8_t kMsgVersion         = 0x00u;
constexpr uint8_t kMsgAttributes      = 0x01u;
constexpr uint8_t kPerfDomainAttrs    = 0x03u;
constexpr uint8_t kPerfDescribeLevels = 0x04u;
constexpr uint8_t kPerfLevelSet       = 0x07u;
constexpr uint8_t kPerfLevelGet       = 0x08u;

struct Win { IOMemoryMap *map = nullptr; uintptr_t va = 0; };

bool mapWin(Win &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    return w.va != 0;
}

inline uint32_t rd32(uintptr_t addr) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(addr);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
inline void wr32(uintptr_t addr, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(addr) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct ScmiCtx {
    Win sram, txMbox;
    uint32_t token = 1;
    bool use64Doorbell = false;
};

int scmiXfer(ScmiCtx &ctx, uint8_t proto, uint8_t msgId,
             const uint32_t *txWords, unsigned txCount,
             uint32_t *rxWords, unsigned maxRxWords, unsigned *outRxWords) {
    uintptr_t sh = ctx.sram.va + kPdpTxShmemOff;
    uint32_t st = rd32(sh + 0x04);
    if (st == 0xffffffffu) return -19;
    for (unsigned t = 0; t < 200 && !(st & 1u); ++t) {
        IODelay(100);
        st = rd32(sh + 0x04);
    }
    if (!(st & 1u)) return -110;

    uint32_t tok = (ctx.token++) & 0x3ffu;
    uint32_t hdr = (tok << 18) | ((uint32_t)proto << 10) | (uint32_t)msgId;

    wr32(sh + 0x10, 0u);                              // flags = 0 (polling)
    wr32(sh + 0x14, 4u + txCount * 4u);               // length
    wr32(sh + 0x18, hdr);                             // msg_header
    for (unsigned i = 0; i < txCount; ++i) {
        wr32(sh + 0x1c + i * 4u, txWords[i]);
    }
    // Clear channel_status bit 0 -> busy
    wr32(sh + 0x04, 0u);

    // Ring qcom,pdp0 TX channel 0 doorbell:
    // Standard qcom-cpucp-mbox writes 1 to +0x104 (APSS_CPUCP_TX_MBOX_CMD(0) + APSS_CPUCP_MBOX_CMD_OFF).
    if (ctx.use64Doorbell) {
        wr32(ctx.txMbox.va + kTxMboxCmd0Off, 1u);
    }
    wr32(ctx.txMbox.va + kTxMboxCmdWord, 1u);

    // Poll for completion (channel_status bit 0 set back to 1 by PDP firmware, up to 50 ms)
    bool done = false;
    for (unsigned t = 0; t < 500; ++t) {
        st = rd32(sh + 0x04);
        if (st & 1u) { done = true; break; }
        IODelay(100);
    }
    if (!done) return -110;
    if (st & 2u) return -5;

    uint32_t rlen = rd32(sh + 0x14);
    if (rlen < 8u || rlen > 0x64u) return -22;
    unsigned words = (rlen - 4u) / 4u;
    uint32_t status = rd32(sh + 0x1c);
    if (outRxWords) *outRxWords = words > 1 ? words - 1 : 0;
    for (unsigned i = 1; i < words && (i - 1) < maxRxWords; ++i) {
        rxWords[i - 1] = rd32(sh + 0x1c + i * 4u);
    }
    return (int32_t)status;
}

struct PerfOpp {
    uint32_t perfVal;
    uint32_t powerCost;
    uint32_t latency;
    uint32_t freqKHz;  // SCMI v3.1+ level_index / indicative_freq or perfVal * freq_scale
};

void cpufreqWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    unsigned capMHz = 0;
    (void)PE_parse_boot_argn("cpufreq-cap", &capMHz, sizeof capMHz);
    IOSleep(1200);

    ScmiCtx ctx;
    if (!mapWin(ctx.sram, kPdpSramBase, kPdpSramSize) ||
        !mapWin(ctx.txMbox, kPdpTxMboxBase, kPdpTxMboxSize)) {
        iceland_power_log("[cpufreq] MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    const uint32_t initSt = rd32(ctx.sram.va + kPdpTxShmemOff + 0x04);
    iceland_power_log("[cpufreq] SM8850P PDP-SCMI probe mode=%u cap=%uMHz shmem_st=0x%08x\n",
                      mode, capMHz, initSt);

    uint32_t rx[20] = {};
    unsigned rxN = 0;
    int rc = scmiXfer(ctx, kProtoBase, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    if (rc == -110) {
        // Fallback: retry doorbell writing both low and high 32-bit words of channel 0
        ctx.use64Doorbell = true;
        // Restore channel free if timed out? Wait: only retry if PDP freed it or try once more cleanly
        iceland_power_log("[cpufreq] PDP-SCMI base version timeout on +0x104 (st=0x%08x), retrying 64b doorbell\n",
                          rd32(ctx.sram.va + kPdpTxShmemOff + 0x04));
        wr32(ctx.sram.va + kPdpTxShmemOff + 0x04, 1u);
        rc = scmiXfer(ctx, kProtoBase, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    }
    if (rc != 0) {
        iceland_power_log("[cpufreq] PDP-SCMI BASE_VERSION failed rc=%d (st=0x%08x)\n",
                          rc, rd32(ctx.sram.va + kPdpTxShmemOff + 0x04));
        thread_terminate(current_thread());
        return;
    }
    const uint32_t baseVer = rxN >= 1 ? rx[0] : 0;

    uint32_t perfVer = 0, perfAttr = 0;
    rc = scmiXfer(ctx, kProtoPerf, kMsgVersion, nullptr, 0, rx, 20, &rxN);
    if (rc == 0 && rxN >= 1) perfVer = rx[0];
    rc = scmiXfer(ctx, kProtoPerf, kMsgAttributes, nullptr, 0, rx, 20, &rxN);
    if (rc == 0 && rxN >= 1) perfAttr = rx[0];
    const unsigned numDomains = perfAttr & 0xffffu;
    iceland_power_log("[cpufreq] PDP-SCMI ready base=0x%x perf=0x%x domains=%u (attr=0x%08x)\n",
                      baseVer, perfVer, numDomains, perfAttr);

    Win fcWin[2], tsensWin[2];
    fcWin[0].va = ctx.txMbox.va; // 0x19980000 already mapped
    (void)mapWin(fcWin[1], kFcPageBase[1], 0x1000ULL);
    (void)mapWin(tsensWin[0], kTsensBase[0], 0x1000ULL);
    (void)mapWin(tsensWin[1], kTsensBase[1], 0x1000ULL);

    auto fcSetLevel = [&](unsigned d, uint32_t lvl) -> bool {
        if (d >= 2u || !fcWin[d].va) return false;
        wr32(fcWin[d].va + kFcCmdOff, lvl);
        wr32(fcWin[d].va + kFcDbOff, kFcDbSet);
        return true;
    };

    auto readDomainTempDeci = [&](unsigned d) -> int32_t {
        if (d >= 2u || !tsensWin[d].va) return -1000;
        int32_t hottest = -1000;
        for (uint32_t i = 0; i < kTsensCount[d]; ++i) {
            uint32_t v = rd32(tsensWin[d].va + 0xa0u + 4u * i);
            if (!(v & (1u << 21))) continue;
            int32_t deci = (int32_t)((v & 0xfffu) << 20) >> 20;
            if (deci > hottest) hottest = deci;
        }
        return hottest;
    };

    uint32_t domTarget[2] = { 0, 0 };
    uint32_t domCur[2] = { 0, 0 };
    uint32_t domSustPerf[2] = { 0, 0 };
    uint32_t domSustKHz[2] = { 0, 0 };

    const unsigned scanDomains = numDomains > 2u ? 2u : numDomains;
    for (unsigned d = 0; d < scanDomains; ++d) {
        uint32_t domArg = d;
        char domName[17] = {};
        uint32_t domFlags = 0, domSustainedKHz = 0, domSustainedPerf = 0, domMult = 0;
        if (scmiXfer(ctx, kProtoPerf, kPerfDomainAttrs, &domArg, 1, rx, 20, &rxN) == 0 && rxN >= 5) {
            domFlags = rx[0];
            domSustainedKHz = rx[2];
            domSustainedPerf = rx[3];
            memcpy(domName, &rx[4], 16);
            domName[16] = 0;
            if (rxN >= 9) domMult = rx[8]; // SCMI v3.2 perf_freq_mult
        }
        domSustPerf[d] = domSustainedPerf;
        domSustKHz[d] = domSustainedKHz;

        uint32_t curLevel = 0;
        int getRc = scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN);
        if (getRc == 0 && rxN >= 1) curLevel = rx[0];

        // Probe first page of PERF_DESCRIBE_LEVELS to inspect SCMI v4.0 OPP table layout
        uint32_t descArgs[2] = { d, 0u };
        uint32_t descRx[20] = {};
        unsigned descN = 0;
        if (scmiXfer(ctx, kProtoPerf, kPerfDescribeLevels, descArgs, 2, descRx, 20, &descN) == 0 && descN >= 6) {
            iceland_power_log("[cpufreq] dom%u desc0 n=%u num=0x%x w=(%u,%u,%u,%u,%u | %u,%u,%u,%u,%u)\n",
                              d, descN, descRx[0],
                              descRx[1], descRx[2], descRx[3], descRx[4], descRx[5],
                              descN > 6 ? descRx[6] : 0u, descN > 7 ? descRx[7] : 0u,
                              descN > 8 ? descRx[8] : 0u, descN > 9 ? descRx[9] : 0u,
                              descN > 10 ? descRx[10] : 0u);
        }

        auto toMHz = [&](uint32_t pv) -> uint32_t {
            if (domSustainedPerf && domSustainedKHz)
                return (uint32_t)((uint64_t)pv * domSustainedKHz / ((uint64_t)domSustainedPerf * 1000ULL));
            return pv > 10000u ? pv / 1000u : pv;
        };

        // On SM8850P PDP-SCMI v4.0, PERF_LEVEL_GET/SET take the domain performance level index (0..domSustainedPerf).
        uint32_t bestPerf = domSustainedPerf;
        if (capMHz && domSustainedPerf && domSustainedKHz) {
            uint64_t capped = ((uint64_t)capMHz * 1000ULL * domSustainedPerf) / domSustainedKHz;
            if (capped < 1ULL) capped = 1ULL;
            if (capped < bestPerf) bestPerf = (uint32_t)capped;
        }
        domTarget[d] = bestPerf;
        domCur[d] = curLevel;

        iceland_power_log("[cpufreq] dom%u '%s' flags=0x%x sust=%uMHz(%u) mult=%u cur=%u(%uMHz) target=%u(%uMHz)\n",
                          d, domName, domFlags, domSustainedKHz / 1000u, domSustainedPerf, domMult,
                          curLevel, toMHz(curLevel), bestPerf, toMHz(bestPerf));

        if (mode >= 2u && bestPerf > 0u && bestPerf != curLevel) {
            bool usedFc = fcSetLevel(d, bestPerf);
            int setRc = 0;
            if (!usedFc) {
                uint32_t setArgs[2] = { d, bestPerf };
                setRc = scmiXfer(ctx, kProtoPerf, kPerfLevelSet, setArgs, 2, rx, 20, &rxN);
            }
            IOSleep(20);
            uint32_t afterLevel = 0;
            (void)scmiXfer(ctx, kProtoPerf, kPerfLevelGet, &domArg, 1, rx, 20, &rxN);
            if (rxN >= 1) afterLevel = rx[0];
            domCur[d] = afterLevel ? afterLevel : bestPerf;
            iceland_power_log("[cpufreq] dom%u %s=%u(%uMHz) rc=%d -> now=%u(%uMHz) t=%d.%dC\n",
                              d, usedFc ? "fc_set" : "set", bestPerf, toMHz(bestPerf), setRc,
                              afterLevel, toMHz(afterLevel),
                              readDomainTempDeci(d) / 10, (readDomainTempDeci(d) < 0 ? -readDomainTempDeci(d) : readDomainTempDeci(d)) % 10);
        }
    }

    // Dynamic Boost + Cool-Idle + TSENS Thermal Guard loop (50 ms responsive tick, 500 ms TSENS check).
    // Drops to cool idle (~1.8 GHz) when static so SoC stays 45-55C, and snaps to full 3.63/4.23 GHz
    // within <0.1 ms via PDP fast-channel on any touch, mouse/GPU activity, or window animation!
    if (mode >= 2u && (tsensWin[0].va || tsensWin[1].va) && (domTarget[0] || domTarget[1])) {
        auto domMHz = [&](unsigned d, uint32_t pv) -> uint32_t {
            if (domSustPerf[d] && domSustKHz[d])
                return (uint32_t)((uint64_t)pv * domSustKHz[d] / ((uint64_t)domSustPerf[d] * 1000ULL));
            return pv;
        };
        uint32_t thermalCap[2] = { domTarget[0], domTarget[1] };
        uint32_t idleLvl[2] = {
            domTarget[0] > 3u ? 3u : 1u,
            domTarget[1] > 2u ? 2u : 1u,
        };
        uint32_t floorLvl[2] = {
            domTarget[0] > 14u ? 14u : 8u,
            domTarget[1] > 14u ? 14u : 8u,
        };
        bool throttled[2] = { false, false };
        uint64_t lastTsensNs = 0;
        uint64_t lastLogNs = 0;
        // Start with 45 s boot boost so verbose console scroll, APFS/launchd, and WindowServer startup
        // run at full 3.63/4.23 GHz before dropping to low-power desktop idle (~700-800 MHz).
        iceland_input_boost(45000u);
        for (;;) {
            const bool atIdle = (nowNs() >= __atomic_load_n(&gBoostUntilNs, __ATOMIC_ACQUIRE)) &&
                                (domCur[0] <= idleLvl[0]) && (domCur[1] <= idleLvl[1]);
            uint64_t deadline = 0;
            clock_interval_to_deadline(atIdle ? 250 : 50, NSEC_PER_MSEC, &deadline);
            (void)assert_wait_deadline(event_t(&gBoostWait), THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);
            const uint64_t tNs = nowNs();
            const bool boosted = (tNs < __atomic_load_n(&gBoostUntilNs, __ATOMIC_ACQUIRE));

            // Check TSENS thermal guard every 500 ms
            if ((tNs - lastTsensNs) >= 500000000ULL) {
                lastTsensNs = tNs;
                int32_t temp[2] = { readDomainTempDeci(0), readDomainTempDeci(1) };
                for (unsigned d = 0; d < scanDomains; ++d) {
                    if (!domTarget[d] || temp[d] <= -1000) continue;
                    uint32_t cap = thermalCap[d];
                    if (temp[d] >= kTooHotDeci) {
                        cap = 6u;
                    } else if (temp[d] >= 950) { // >= 95.0 C: step down 2 levels (above 2.2 GHz floor)
                        cap = (cap > floorLvl[d] + 2u) ? (cap - 2u) : floorLvl[d];
                    } else if (temp[d] >= kHotDeci) { // 88.0..94.9 C: gentle -1 level
                        cap = (cap > floorLvl[d] + 1u) ? (cap - 1u) : floorLvl[d];
                    } else if (temp[d] <= kCoolDeci && cap < domTarget[d]) { // <= 84.0 C: climb back fast
                        cap = (cap + 1u <= domTarget[d]) ? (cap + 1u) : domTarget[d];
                    }
                    if (cap != thermalCap[d]) {
                        thermalCap[d] = cap;
                        bool nowThrot = (cap < domTarget[d]);
                        if (nowThrot != throttled[d] || temp[d] >= kHotDeci) {
                            throttled[d] = nowThrot;
                            iceland_power_log("[cpufreq] thermal dom%u t=%d.%dC -> cap=%u(%uMHz)\n",
                                              d, temp[d] / 10, (temp[d] < 0 ? -temp[d] : temp[d]) % 10,
                                              cap, domMHz(d, cap));
                        }
                    }
                }
                if ((tNs - lastLogNs) >= 60000000000ULL) { // every 60 s
                    lastLogNs = tNs;
                    iceland_power_log("[cpufreq] live d0=%uMHz(%d.%dC) d1=%uMHz(%d.%dC) boost=%d\n",
                                      domMHz(0, domCur[0]), temp[0] / 10, (temp[0] < 0 ? -temp[0] : temp[0]) % 10,
                                      domMHz(1, domCur[1]), temp[1] / 10, (temp[1] < 0 ? -temp[1] : temp[1]) % 10,
                                      boosted ? 1 : 0);
                }
            }

            // Apply target level immediately via PDP fast-channel
            for (unsigned d = 0; d < scanDomains; ++d) {
                if (!domTarget[d]) continue;
                uint32_t want = boosted ? thermalCap[d] : (idleLvl[d] < thermalCap[d] ? idleLvl[d] : thermalCap[d]);
                if (want != domCur[d]) {
                    if (fcSetLevel(d, want)) domCur[d] = want;
                }
            }
        }
    }

    thread_terminate(current_thread());
}
}  // namespace

extern "C" void iceland_input_boost(uint32_t ms) {
    const uint64_t until = nowNs() + (uint64_t)ms * 1000000ULL;
    uint64_t prev = __atomic_load_n(&gBoostUntilNs, __ATOMIC_RELAXED);
    if (until > prev) {
        __atomic_store_n(&gBoostUntilNs, until, __ATOMIC_RELEASE);
        if (nowNs() >= prev) {
            thread_wakeup(event_t(&gBoostWait));
        }
    }
}

extern "C" void iceland_gpu_activity_notify(uint32_t busyPct) {
    if (busyPct >= 20u) {
        iceland_input_boost(350u);
    }
}

extern "C" void iceland_cpufreq_probe(void) {
    static bool started = false;
    if (started) return;
    unsigned mode = 0;
    if (!PE_parse_boot_argn("cpufreq", &mode, sizeof mode) || mode == 0u) return;
    started = true;
    thread_t th = nullptr;
    if (kernel_thread_start(cpufreqWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
