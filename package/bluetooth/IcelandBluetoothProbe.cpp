// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Full Bluetooth Driver (WCN786x Brahma 2.0 over GENI HS-UART 0x01994000).
// Pure PIO/FIFO GENI HS-UART mode: ZERO apps-smmu@15000000 writes (100% Gunyah EL2 safe).
// Verified OPD2513 SM8850P hardware constants (live.dts + kaanapali-linux/gcc-kaanapali.c):
//   - QUP3 SE5 UART: 0x01994000 (0x4000), GCC vote 0x52018 bits {8,9,10,11,17}, halt 0xa8630, RCG 0xa8640
//   - TLMM (0x0f100000): GPIO 24 (CTS), 25 (RTS), 26 (TX), 27 (RX), all func=1 (qup3_se5)
//   - Shared WCN786x power: 6 RPMh VRM rails + rfclka1 + pmk8850@0 gpio3 sleep_clk + pmh0104@9 gpio5 bt_en
//   - Firmware: brhbtfw20.tlv (288,968 B) + brhbtnv20.bin (13,965 B) via QCA EDL 0xFC00 TLV download
//   - Front-end: /dev/cu.BLTH (qbt_tty.c) + /arm-io/bluetooth + IOService("bluetooth") for macOS 27.3 bluetoothd
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "qbt_transport.h"
int iceland_wcn_power_get(unsigned radio) __attribute__((weak_import));
int iceland_wcn_bt_reset(bool high) __attribute__((weak_import));
int sheng_fw_open(const char *path, void **handle, uint64_t *size) __attribute__((weak_import));
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length) __attribute__((weak_import));
void sheng_fw_close(void *handle) __attribute__((weak_import));
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void opd2513_ufs_heartbeat_flush(const char *tag) __attribute__((weak_import));
extern volatile int native_gpu_addon_stage;
extern volatile uint32_t native_wifi_stats[29] __attribute__((weak_import));
volatile uint32_t native_bt_stats[16] = {};
}

namespace {
constexpr uint64_t kGcc      = 0x00100000ULL;
constexpr uint64_t kTlmm     = 0x0f100000ULL;
constexpr uint64_t kUartSe   = 0x01994000ULL;

constexpr uint32_t kVoteOff  = 0x52018u;
constexpr uint32_t kVoteBits = (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 17);
constexpr uint32_t kHaltMAhb = 0x233f0u;
constexpr uint32_t kHaltSAhb = 0x233f4u;
constexpr uint32_t kHaltCore = 0x233f8u;
constexpr uint32_t kHaltS5   = 0xa8630u; // gcc-kaanapali.c:2503
constexpr uint32_t kRcgS5    = 0xa8640u; // gcc-kaanapali.c:968

constexpr uint32_t kGeniForceDef   = 0x0020u;
constexpr uint32_t kGeniOutput     = 0x0024u;
constexpr uint32_t kGeniCgc        = 0x0028u;
constexpr uint32_t kGeniStatus     = 0x0040u;
constexpr uint32_t kGeniMClk       = 0x0048u;
constexpr uint32_t kGeniSClk       = 0x004cu;
constexpr uint32_t kGeniFwRev      = 0x0068u;
constexpr uint32_t kGeniClkSel     = 0x007cu;
constexpr uint32_t kGeniDmaMode    = 0x0258u;
constexpr uint32_t kGeniTxCfg      = 0x025cu;
constexpr uint32_t kGeniTxPack0    = 0x0260u;
constexpr uint32_t kGeniTxPack1    = 0x0264u;
constexpr uint32_t kGeniTxWord     = 0x0268u;
constexpr uint32_t kGeniTxStop     = 0x026cu;
constexpr uint32_t kUartTxTransLen = 0x0270u;
constexpr uint32_t kGeniRxCfg      = 0x0280u;
constexpr uint32_t kGeniRxPack0    = 0x0284u;
constexpr uint32_t kGeniRxPack1    = 0x0288u;
constexpr uint32_t kGeniRxWord     = 0x028cu;
constexpr uint32_t kGeniRxStale    = 0x0294u;
constexpr uint32_t kGeniTxParity   = 0x02a4u;
constexpr uint32_t kGeniRxParity   = 0x02a8u;
constexpr uint32_t kGeniManualRfr  = 0x02acu;
constexpr uint32_t kGeniMCmd0      = 0x0600u;
constexpr uint32_t kGeniMIrqSt     = 0x0610u;
constexpr uint32_t kGeniMIrqClr    = 0x0618u;
constexpr uint32_t kGeniSCmd0      = 0x0630u;
constexpr uint32_t kGeniSCmdCtrl   = 0x0634u;
constexpr uint32_t kGeniSIrqSt     = 0x0640u;
constexpr uint32_t kGeniSIrqClr    = 0x0648u;
constexpr uint32_t kGeniTxFifo     = 0x0700u;
constexpr uint32_t kGeniRxFifo     = 0x0780u;
constexpr uint32_t kGeniTxFifoSt   = 0x0800u;
constexpr uint32_t kGeniRxFifoSt   = 0x0804u;
constexpr uint32_t kGeniRxWm       = 0x0810u;
constexpr uint32_t kGeniRxRfrWm    = 0x0814u;

constexpr uint8_t kQcaBaud115200  = 0x00u;

struct Region { OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0; };
bool mapRegion(uint64_t phys, uint64_t len, Region &r) {
    IODeviceMemory *m = IODeviceMemory::withRange(phys, len);
    if (!m) return false;
    r.keep = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    m->release();
    r.va = r.keep ? static_cast<uintptr_t>(r.keep->getVirtualAddress()) : 0;
    return r.va != 0;
}
inline uint32_t rd32(uintptr_t b, uint32_t o) { return *reinterpret_cast<volatile uint32_t *>(b + o); }
inline void wr32(uintptr_t b, uint32_t o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct BtCtx {
    Region gccVote, gccHalt, gccS5, tlmmPins, se;
    IOService *radio;
    uint8_t bdaddr[6];
    uint32_t activeBaud;
    bool uartReady;
    bool fwLoaded;
    volatile uint32_t wakeFlag;
    volatile int powerReq;
    // Software RX staging ring so TX never starves RX and qbt_transport_receive() backpressure never drops bytes
    static constexpr uint32_t kRxRingCap = 32768u;
    uint8_t rxRing[kRxRingCap];
    uint32_t rxHead, rxLen, rxMaxLen;
    uint64_t rxBackp, rxDropHw, lineErrs;
    bool rtsPaused;
};

BtCtx *gBt = nullptr;

void btOnWake(void *ctx) {
    BtCtx *b = static_cast<BtCtx *>(ctx);
    if (b) {
        __atomic_store_n(&b->wakeFlag, 1u, __ATOMIC_RELEASE);
        thread_wakeup(event_t(&b->wakeFlag));
    }
}

void btWaitMs(BtCtx *b, uint32_t ms) {
    if (__atomic_exchange_n(&b->wakeFlag, 0u, __ATOMIC_ACQ_REL)) return;
    assert_wait_timeout(event_t(&b->wakeFlag), THREAD_UNINT, ms, 1000u * NSEC_PER_USEC);
    if (__atomic_exchange_n(&b->wakeFlag, 0u, __ATOMIC_ACQ_REL)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

int btOnPower(void *ctx, bool enable) {
    BtCtx *b = static_cast<BtCtx *>(ctx);
    if (!b) return -1;
    iceland_power_log("iceland-bt: btOnPower(%d) called (fwLoaded=%d)\n", enable ? 1 : 0, b->fwLoaded ? 1 : 0);
    __atomic_store_n(&b->powerReq, enable ? 1 : -1, __ATOMIC_RELEASE);
    btOnWake(b);
    return 0;
}

uint32_t uartRxDrainToRing(BtCtx *b) {
    if (!b || !b->se.va) return 0u;
    const uintptr_t seVa = b->se.va;
    uint32_t sirq = rd32(seVa, kGeniSIrqSt);
    if (sirq & ((3u << 9) | (3u << 11) | (3u << 24))) b->lineErrs++;
    uint32_t st = rd32(seVa, kGeniRxFifoSt);
    uint32_t words = st & 0x01ffffffu;
    uint32_t got = 0;
    while (words-- > 0u) {
        if (b->rxLen >= BtCtx::kRxRingCap) {
            if (!b->rtsPaused) {
                wr32(seVa, kGeniManualRfr, 0x80000002u);
                b->rtsPaused = true;
            }
            b->rxBackp++;
            break;
        }
        uint8_t ch = (uint8_t)(rd32(seVa, kGeniRxFifo) & 0xffu);
        b->rxRing[(b->rxHead + b->rxLen) % BtCtx::kRxRingCap] = ch;
        b->rxLen++;
        got++;
    }
    if (b->rxLen > b->rxMaxLen) b->rxMaxLen = b->rxLen;
    if (b->rxLen >= BtCtx::kRxRingCap / 2u && !b->rtsPaused) {
        wr32(seVa, kGeniManualRfr, 0x80000002u);
        b->rtsPaused = true;
    }
    if (got || sirq) {
        wr32(seVa, kGeniSIrqClr, sirq ? sirq : 0xffffffffu);
        native_bt_stats[7] += got;
    }
    return got;
}

bool uartTxBytes(uintptr_t seVa, const uint8_t *buf, uint32_t len, BtCtx *rxDrainCtx = nullptr) {
    if (!len) return true;
    wr32(seVa, kGeniMIrqClr, 0xffffffffu);
    wr32(seVa, kUartTxTransLen, len);
    wr32(seVa, kGeniMCmd0, (1u << 27)); // UART_START_TX
    for (uint32_t i = 0; i < len; ++i) {
        for (unsigned t = 0; t < 50000u; ++t) {
            if (rxDrainCtx) (void)uartRxDrainToRing(rxDrainCtx);
            if ((rd32(seVa, kGeniTxFifoSt) & 0x0fffffffu) < 14u) break;
            IODelay(2);
        }
        wr32(seVa, kGeniTxFifo, buf[i]);
    }
    // Wait for M_CMD_DONE (bit 0) while continuously draining RX so full-duplex ACL traffic never overflows!
    for (unsigned t = 0; t < 100000u; ++t) {
        if (rxDrainCtx) (void)uartRxDrainToRing(rxDrainCtx);
        if (rd32(seVa, kGeniMIrqSt) & 1u) {
            wr32(seVa, kGeniMIrqClr, 1u);
            native_bt_stats[6] += len;
            return true;
        }
        IODelay(2);
    }
    native_bt_stats[6] += len;
    return false;
}

uint32_t uartRxDrain(uintptr_t seVa, uint8_t *out, uint32_t cap) {
    uint32_t st = rd32(seVa, kGeniRxFifoSt);
    uint32_t words = st & 0x01ffffffu;
    uint32_t n = 0;
    while (words-- > 0u && n < cap) {
        out[n++] = (uint8_t)(rd32(seVa, kGeniRxFifo) & 0xffu);
    }
    if (n) {
        wr32(seVa, kGeniSIrqClr, 0xffffffffu);
        native_bt_stats[7] += n;
    }
    return n;
}

// Wait for an HCI event packet (0x04 <evt> <plen> <params...>) within timeoutMs
uint32_t waitHciEvent(uintptr_t seVa, uint8_t *buf, uint32_t cap, uint32_t timeoutMs) {
    uint32_t got = 0;
    const uint64_t end = nowMs() + timeoutMs;
    while (nowMs() < end) {
        uint32_t n = uartRxDrain(seVa, buf + got, cap - got);
        got += n;
        // Scan for valid complete HCI Event (0x04, evt, plen)
        for (uint32_t i = 0; i + 3u <= got; ++i) {
            if (buf[i] == 0x04u) {
                uint32_t need = 3u + buf[i + 2u];
                if (i + need <= got) {
                    if (i > 0u) memmove(buf, buf + i, got - i);
                    return got - i;
                }
                break;
            }
        }
        if (got >= cap) break;
        IODelay(200);
    }
    return got;
}

// Compute frequency in Hz of a Qualcomm RCG2 DFS entry (cfg, m, n)
uint64_t rcgEntryHz(uint32_t cfg, uint32_t m, uint32_t nReg) {
    const uint32_t src = (cfg >> 8) & 7u;
    const uint32_t div2 = (cfg & 0x1fu) ? (cfg & 0x1fu) : 1u;
    const uint32_t mode = (cfg >> 12) & 3u;
    uint64_t parent = 0;
    if (src == 0u) parent = 19200000ULL;       // bi_tcxo
    else if (src == 1u) parent = 600000000ULL; // gpll0_out_main
    else if (src == 6u) parent = 300000000ULL; // gpll0_out_even
    else return 0;
    uint64_t hz = (parent * 2ULL) / (div2 + 1ULL);
    if (mode != 0u && m != 0u) {
        uint32_t notNminusM = nReg & 0xffffu;
        uint32_t nMinusM = (~notNminusM) & 0xffffu;
        uint32_t n = nMinusM + m;
        if (n > 0u) hz = (hz * m) / n;
    }
    return hz;
}

bool programRcg(uintptr_t gccS5Va, uint32_t srcSel, uint32_t m, uint32_t n) {
    const uint32_t rcgBase = kRcgS5 & 0xfffu;
    // Clear SE_DFS_CTRL (+0x14 bit 0 = DFS_EN) FIRST so RCG2 stops overriding CFG/M/N/D with PERF_DFSR[0]!
    // Matches UniXNU-sheng Sm8550GeniUart (bluetooth_platform.c:49-51: clear +0x14, CFG = (cur & ~0x7fff) | 0x2601).
    wr32(gccS5Va, rcgBase + 0x14u, 0u);
    const uint32_t curCfg = rd32(gccS5Va, rcgBase + 0x04u);
    const uint32_t mode = (m && n) ? (2u << 12) : 0u;
    const uint32_t nextCfg = (curCfg & ~0x00107fffu) | mode | ((srcSel & 7u) << 8) | 1u;
    wr32(gccS5Va, rcgBase + 0x04u, nextCfg);
    if (m && n) {
        wr32(gccS5Va, rcgBase + 0x08u, m & 0xffffu);
        wr32(gccS5Va, rcgBase + 0x0cu, (~(n - m)) & 0xffffu);
        wr32(gccS5Va, rcgBase + 0x10u, (~n) & 0xffffu);
    }
    wr32(gccS5Va, rcgBase + 0x00u, rd32(gccS5Va, rcgBase + 0x00u) | 1u);
    for (unsigned t = 0; t < 1000u; ++t) {
        if ((rd32(gccS5Va, rcgBase + 0x00u) & 1u) == 0u) break;
        IODelay(1);
    }
    const uint32_t dfsAfter = rd32(gccS5Va, rcgBase + 0x14u);
    const uint32_t cfgAfter = rd32(gccS5Va, rcgBase + 0x04u);
    return (dfsAfter & 1u) == 0u && ((cfgAfter & 0x7fffu) == (nextCfg & 0x7fffu));
}

bool sendTlvBlob(uintptr_t seVa, const uint8_t *data, uint32_t totalLen, bool waitEach, uint32_t &segsOut, uint8_t &lastStatus) {
    constexpr uint32_t kMaxSeg = 243u;
    uint8_t cmd[4u + 2u + kMaxSeg];
    uint8_t rx[64];
    segsOut = 0;
    lastStatus = 0xffu;
    uint32_t off = 0;
    while (off < totalLen) {
        uint32_t n = (totalLen - off > kMaxSeg) ? kMaxSeg : (totalLen - off);
        bool isLast = (off + n >= totalLen);
        cmd[0] = 0x01u;
        cmd[1] = 0x00u;
        cmd[2] = 0xfcu;
        cmd[3] = (uint8_t)(n + 2u);
        cmd[4] = 0x1eu; // EDL_PATCH_TLV_REQ_CMD
        cmd[5] = (uint8_t)n;
        memcpy(cmd + 6u, data + off, n);
        if (!uartTxBytes(seVa, cmd, 6u + n)) return false;
        segsOut++;
        if (waitEach || isLast) {
            uint32_t rN = waitHciEvent(seVa, rx, sizeof(rx), isLast ? 2000u : 500u);
            if (rN >= 6u && rx[0] == 0x04u && rx[1] == 0x0eu && rx[4] == 0x00u && rx[5] == 0xfcu) {
                lastStatus = (rN >= 7u) ? rx[6] : 0xffu;
                if (lastStatus != 0u) return false;
            } else if (rN >= 4u && rx[0] == 0x04u && rx[1] == 0xffu) {
                // VSE completion event (04 ff len 00 ...)
                lastStatus = rx[3];
            } else if (isLast) {
                return false;
            }
        } else {
            // Drain any stray unsolicited events while streaming
            uint8_t trash[32];
            (void)uartRxDrain(seVa, trash, sizeof(trash));
        }
        off += n;
    }
    return true;
}

void publishBluetoothService(BtCtx *b, const uint8_t mac[6], uint32_t baud) {
    memcpy(b->bdaddr, mac, 6);
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        chosen->setProperty("mac-address-bluetooth0", b->bdaddr, 6);
        chosen->release();
    }
    IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    if (node) {
        node->setProperty("local-mac-address", b->bdaddr, 6);
        node->setProperty("transport-speed", &baud, 4);
        node->release();
    }
    if (!b->radio) {
        IOService *radio = new IOService;
        if (radio && radio->init()) {
            uint32_t enc = 1u;
            radio->setName("bluetooth");
            radio->setProperty("device_type", "bluetooth");
            radio->setProperty("transport-encoding", &enc, 4);
            radio->setProperty("transport-speed", &baud, 4);
            radio->setProperty("local-mac-address", b->bdaddr, 6);
            IOService *plat = IOService::getPlatform();
            if (plat && radio->attach(plat)) {
                b->radio = radio;
                radio->registerService();
            } else {
                radio->release();
            }
        }
    } else {
        b->radio->setProperty("transport-speed", &baud, 4);
        b->radio->setProperty("local-mac-address", b->bdaddr, 6);
    }
}

void btWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(3200);
    IOLog("iceland-bt: starting SM8850P WCN786x BT Driver (/dev/cu.BLTH + EDL TLV, mode=%u)\n", mode);

    BtCtx *b = static_cast<BtCtx *>(IOMalloc(sizeof(BtCtx)));
    if (!b) { native_bt_stats[0] = 0xffffffffu; thread_terminate(current_thread()); return; }
    memset(b, 0, sizeof(*b));
    b->activeBaud = 115200u;
    gBt = b;

    // 1. Register /dev/cu.BLTH BSD TTY front-end AND publish early /arm-io/bluetooth before launchd starts
    struct qbt_transport_ops ops = { b, btOnWake, btOnPower };
    int ttyRc = qbt_transport_init(&ops);
    native_bt_stats[0] = 1u;
    native_bt_stats[1] = (uint32_t)ttyRc;
    IOLog("iceland-bt: /dev/cu.BLTH registered rc=%d\n", ttyRc);
    {
        static const uint8_t kEarlyMac[6] = { 0x78u, 0x55u, 0x00u, 0x01u, 0x5au, 0xadu };
        publishBluetoothService(b, kEarlyMac, 115200u);
    }

    if (!mapRegion(kGcc + (kVoteOff & ~0xfffu), 0x1000, b->gccVote) ||
        !mapRegion(kGcc + (kHaltMAhb & ~0xfffu), 0x1000, b->gccHalt) ||
        !mapRegion(kGcc + (kHaltS5 & ~0xfffu), 0x1000, b->gccS5) ||
        !mapRegion(kTlmm + 24ULL * 0x1000ULL, 4ULL * 0x1000ULL, b->tlmmPins) ||
        !mapRegion(kUartSe, 0x4000, b->se)) {
        IOLog("iceland-bt: MMIO map failed\n");
        qbt_transport_boot_result(0, "wcn786x-brhbtfw20", 115200u);
        thread_terminate(current_thread());
        return;
    }

    const uint32_t voteBefore = rd32(b->gccVote.va, kVoteOff & 0xfffu);
    native_bt_stats[2] = voteBefore;

    if (mode >= 2u) {
        // Wait for Peach Wi-Fi to reach RADIO UP! (stage>=20, up to 25s) before asserting BT_EN so BT finishes TLV before BlueTool starts!
        unsigned wifiArg = 0;
        if (PE_parse_boot_argn("wifi", &wifiArg, sizeof(wifiArg)) && wifiArg >= 2u && &native_wifi_stats[0] != nullptr) {
            for (unsigned w = 0; w < 500u; ++w) {
                int32_t ws = (int32_t)__atomic_load_n(&native_wifi_stats[0], __ATOMIC_ACQUIRE);
                if (ws < 0 || ws >= 20) break;
                IOSleep(50);
            }
            iceland_power_log("iceland-bt: Wi-Fi settle wait done (wifi_stage=%d)\n",
                              (int)__atomic_load_n(&native_wifi_stats[0], __ATOMIC_ACQUIRE));
        }

        // Power shared WCN786x rails + sleep_clk, hold bt_en LOW while UART pins stay GPIO
        int wcnRc = iceland_wcn_power_get ? iceland_wcn_power_get(0u) : -38;
        int rstLoRc = iceland_wcn_bt_reset ? iceland_wcn_bt_reset(false) : -38;
        for (unsigned g = 0; g < 4u; ++g) wr32(b->tlmmPins.va, g * 0x1000u, (g >= 2u) ? 3u : 1u);
        Region tlmmWcn = {};
        if (mapRegion(kTlmm + 16ULL * 0x1000ULL, 4ULL * 0x1000ULL, tlmmWcn)) {
            wr32(tlmmWcn.va, 2u * 0x1000u, 1u); // GPIO 18 sw_ctrl input pull-down
        }
        IOSleep(100);

        // Try programming 0xa8640 to exact 7.3728 MHz (gcc-kaanapali.c:937 F(7372800, GPLL0_OUT_EVEN[6], 1, 384, 15625))
        // If DFS_EN is locked, scan the 8-entry DFS table (0xa8640 + 0x1c + 0x14*i) to find 7.3728M/19.2M and 48M!
        const uint32_t rcgBase = kRcgS5 & 0xfffu;
        const uint32_t rcgCfg0 = rd32(b->gccS5.va, rcgBase + 0x04u);
        const uint32_t dfs0    = rd32(b->gccS5.va, rcgBase + 0x14u);
        bool rcgUnlocked = programRcg(b->gccS5.va, 6u, 384u, 15625u);
        const uint32_t rcgCfg1 = rd32(b->gccS5.va, rcgBase + 0x04u);
        const uint32_t dfs1    = rd32(b->gccS5.va, rcgBase + 0x14u);
        iceland_power_log("iceland-bt: RCG handoff dfs=(%x->%x) cfg=(%x->%x) unlk=%d\n",
                          dfs0, dfs1, rcgCfg0, rcgCfg1, rcgUnlocked ? 1 : 0);

        int dfs115Idx = -1, dfs3mIdx = -1;
        uint32_t dfs115Div = 4u, dfs3mDiv = 1u;
        uint64_t dfsHz[8] = {};
        if (!rcgUnlocked) {
            for (unsigned i = 0; i < 8u; ++i) {
                uint32_t pCfg = rd32(b->gccS5.va, rcgBase + 0x1cu + 0x14u * i);
                uint32_t pM   = rd32(b->gccS5.va, rcgBase + 0x20u + 0x14u * i);
                uint32_t pN   = rd32(b->gccS5.va, rcgBase + 0x24u + 0x14u * i);
                dfsHz[i] = rcgEntryHz(pCfg, pM, pN);
                if (dfsHz[i] >= 7300000ULL && dfsHz[i] <= 7450000ULL && dfs115Idx < 0) { dfs115Idx = (int)i; dfs115Div = 4u; }
                if (dfsHz[i] >= 47800000ULL && dfsHz[i] <= 48200000ULL && dfs3mIdx < 0) { dfs3mIdx = (int)i; dfs3mDiv = 1u; }
                if (dfsHz[i] >= 95800000ULL && dfsHz[i] <= 96200000ULL && dfs3mIdx < 0) { dfs3mIdx = (int)i; dfs3mDiv = 2u; }
            }
            if (dfs115Idx < 0) {
                for (unsigned i = 0; i < 8u; ++i) {
                    if (dfsHz[i] >= 19000000ULL && dfsHz[i] <= 19400000ULL) { dfs115Idx = (int)i; dfs115Div = 10u; break; }
                }
            }
        }

        // Vote QUP3 SE5 clocks
        wr32(b->gccVote.va, kVoteOff & 0xfffu, voteBefore | kVoteBits);
        bool clkOk = false;
        for (unsigned t = 0; t < 200u; ++t) {
            uint32_t h = rd32(b->gccHalt.va, kHaltMAhb & 0xfffu) |
                         rd32(b->gccHalt.va, kHaltSAhb & 0xfffu) |
                         rd32(b->gccHalt.va, kHaltCore & 0xfffu) |
                         rd32(b->gccS5.va,   kHaltS5 & 0xfffu);
            if ((h & (1u << 31)) == 0u) { clkOk = true; break; }
            IODelay(20);
        }

        if (clkOk) {
            const uint32_t fwRev = rd32(b->se.va, kGeniFwRev);
            const uint32_t proto = (fwRev >> 8) & 0xffu;
            native_bt_stats[4] = fwRev;
            if (proto == 2u && fwRev != 0u && fwRev != 0xffffffffu) {
                const uint32_t initClkSel = (!rcgUnlocked && dfs115Idx >= 0) ? (uint32_t)dfs115Idx : 0u;
                const uint32_t initDiv    = rcgUnlocked ? 4u : ((dfs115Idx >= 0) ? dfs115Div : 10u);

                wr32(b->se.va, kGeniCgc, rd32(b->se.va, kGeniCgc) | 0x7fu);
                wr32(b->se.va, kGeniOutput, 0x7fu);
                wr32(b->se.va, kGeniForceDef, 1u);
                wr32(b->se.va, kGeniDmaMode, 0u);
                wr32(b->se.va, kGeniTxPack0, 0x0000000fu);
                wr32(b->se.va, kGeniTxPack1, 0u);
                wr32(b->se.va, kGeniRxPack0, 0x0000000fu);
                wr32(b->se.va, kGeniRxPack1, 0u);
                wr32(b->se.va, kGeniTxWord, 8u);
                wr32(b->se.va, kGeniRxWord, 8u);
                wr32(b->se.va, kGeniTxStop, 0u);
                wr32(b->se.va, kGeniTxParity, 0u);
                wr32(b->se.va, kGeniRxParity, 0u);
                wr32(b->se.va, kGeniTxCfg, 2u); // ignore CTS during initial QCA_VER probe; re-enable CTS before TLV download
                wr32(b->se.va, kGeniRxCfg, 0u);
                wr32(b->se.va, kGeniRxStale, 160u);
                wr32(b->se.va, kGeniRxWm, 1u);
                wr32(b->se.va, kGeniRxRfrWm, 12u);
                wr32(b->se.va, kGeniClkSel, initClkSel);
                wr32(b->se.va, kGeniMClk, (initDiv << 4) | 1u);
                wr32(b->se.va, kGeniSClk, (initDiv << 4) | 1u);
                wr32(b->se.va, kGeniManualRfr, 0u);
                wr32(b->se.va, kGeniSIrqClr, 0xffffffffu);
                wr32(b->se.va, kGeniSCmd0, (1u << 27) | (1u << 7));

                // Release bt_en HIGH, wait 100 ms, switch GPIOs 24..27 to func 1 (qup3_se5)
                int rstHiRc = iceland_wcn_bt_reset ? iceland_wcn_bt_reset(true) : -38;
                IOSleep(100);
                for (unsigned g = 0; g < 4u; ++g) {
                    uint32_t pull = (g == 1u) ? 1u : (g == 2u) ? 3u : 0u;
                    wr32(b->tlmmPins.va, g * 0x1000u, (1u << 2) | pull);
                }
                IOSleep(20);
                uint8_t trash[32];
                (void)uartRxDrain(b->se.va, trash, sizeof(trash));
                b->uartReady = true;

                IOLog("iceland-bt: UART ready fw=0x%x rcg=(%x->%x unlk=%d) sel=%u div=%u dfs0_3=(%llu,%llu,%llu,%llu) dfs4_7=(%llu,%llu,%llu,%llu) wcn=%d rst=(%d,%d)\n",
                      fwRev, rcgCfg0, rcgCfg1, rcgUnlocked ? 1 : 0, initClkSel, initDiv,
                      (unsigned long long)dfsHz[0], (unsigned long long)dfsHz[1], (unsigned long long)dfsHz[2], (unsigned long long)dfsHz[3],
                      (unsigned long long)dfsHz[4], (unsigned long long)dfsHz[5], (unsigned long long)dfsHz[6], (unsigned long long)dfsHz[7],
                      wcnRc, rstLoRc, rstHiRc);

                // Step 1: QCA_READ_SOC_VERSION (01 00 fc 01 19)
                static const uint8_t kQcaVer[5] = { 0x01u, 0x00u, 0xfcu, 0x01u, 0x19u };
                uint8_t rx[64] = {};
                uartTxBytes(b->se.va, kQcaVer, sizeof(kQcaVer));
                uint32_t vN = waitHciEvent(b->se.va, rx, sizeof(rx), 400u);
                // If initial div didn't match (e.g. RCG stayed at 19.2 MHz vs 7.3728 MHz), fallback div=10 / div=4
                if (vN < 7u) {
                    uint32_t altDiv = (initDiv == 4u) ? 10u : 4u;
                    wr32(b->se.va, kGeniMClk, (altDiv << 4) | 1u);
                    wr32(b->se.va, kGeniSClk, (altDiv << 4) | 1u);
                    IOSleep(5);
                    uartTxBytes(b->se.va, kQcaVer, sizeof(kQcaVer));
                    vN = waitHciEvent(b->se.va, rx, sizeof(rx), 400u);
                }
                IOLog("iceland-bt: QCA_READ_SOC_VERSION rx=%u (%02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x)\n",
                      vN, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6],
                      rx[7], rx[8], rx[9], rx[10], rx[11], rx[12], rx[13], rx[14]);

                if (vN >= 7u && rx[0] == 0x04u && rx[1] == 0x0eu && rx[4] == 0x00u && rx[5] == 0xfcu && rx[6] == 0x00u) {
                    // CRITICAL: wait until root APFS + NGPUADD2 addon are mounted (native_gpu_addon_stage >= 1) BEFORE calling vnode_open!
                    while (__atomic_load_n(&native_gpu_addon_stage, __ATOMIC_ACQUIRE) < 1) {
                        IOSleep(100);
                    }
                    // Helper: cleanly quiesce GENI secondary RX sequencer before changing RCG/M/S clocks, then restart it
                    auto setUartRate = [&](uint32_t rcgSrc, uint32_t rcgM, uint32_t rcgN, uint32_t clkSel, uint32_t div) {
                        wr32(b->se.va, kGeniSCmdCtrl, (1u << 2)); // S_CANCEL
                        for (unsigned t = 0; t < 2000u && (rd32(b->se.va, kGeniStatus) & (1u << 12)); ++t) IODelay(5);
                        if (rd32(b->se.va, kGeniStatus) & (1u << 12)) {
                            wr32(b->se.va, kGeniSCmdCtrl, (1u << 1)); // S_ABORT
                            for (unsigned t = 0; t < 2000u && (rd32(b->se.va, kGeniStatus) & (1u << 12)); ++t) IODelay(5);
                        }
                        uint8_t drop[64];
                        (void)uartRxDrain(b->se.va, drop, sizeof(drop));
                        if (rcgUnlocked) (void)programRcg(b->gccS5.va, rcgSrc, rcgM, rcgN);
                        wr32(b->se.va, kGeniClkSel, clkSel);
                        wr32(b->se.va, kGeniMClk, (div << 4) | 1u);
                        wr32(b->se.va, kGeniSClk, (div << 4) | 1u);
                        wr32(b->se.va, kGeniSIrqClr, 0xffffffffu);
                        wr32(b->se.va, kGeniSCmd0, (1u << 27) | (1u << 7));
                    };

                    // Step 2: Keep initial verified 115200 UART (avoid PIO S_CANCEL which stalls GENI RX in v74-v76),
                    // paired with 32 KiB zero-drop RX ring + hardware CTS/RTS flow control + tag 27 deep-sleep disabled!
                    uint8_t opBaudCode = kQcaBaud115200;
                    wr32(b->se.va, kGeniTxCfg, 0u); // enable hardware CTS before TLV download
                    (void)setUartRate;
                    (void)dfs3mIdx;
                    (void)dfs3mDiv;
                    (void)initClkSel;
                    (void)initDiv;

                    // Step 3: Load brhbtfw20.tlv & brhbtnv20.bin from NGPUADD2 unpacked VFS (/private/var/ngpu/firmware/bt/)
                    auto loadVfsFile = [](const char *path, uint8_t **outBuf, uint32_t *outLen) -> int {
                        if (!sheng_fw_open || !sheng_fw_read || !sheng_fw_close) return -38;
                        void *h = nullptr;
                        uint64_t sz = 0;
                        int rc = -2;
                        for (unsigned tries = 0; tries < 60u; ++tries) {
                            rc = sheng_fw_open(path, &h, &sz);
                            if (rc == 0) break;
                            IOSleep(250);
                        }
                        if (rc != 0 || sz == 0 || sz > 2u * 1024u * 1024u) {
                            if (h) sheng_fw_close(h);
                            return rc ? rc : -22;
                        }
                        uint8_t *buf = static_cast<uint8_t *>(IOMalloc((size_t)sz));
                        if (!buf) { sheng_fw_close(h); return -12; }
                        rc = sheng_fw_read(h, 0, buf, (size_t)sz);
                        sheng_fw_close(h);
                        if (rc != 0) { IOFree(buf, (size_t)sz); return rc; }
                        *outBuf = buf;
                        *outLen = (uint32_t)sz;
                        return 0;
                    };

                    const uint64_t tDl0 = nowMs();
                    uint8_t *patchBuf = nullptr, *nvmBuf = nullptr;
                    uint32_t patchLen = 0, nvmLen = 0;
                    int pRc = loadVfsFile("/private/var/ngpu/firmware/bt/brhbtfw20.tlv", &patchBuf, &patchLen);
                    int nRc = (pRc == 0) ? loadVfsFile("/private/var/ngpu/firmware/bt/brhbtnv20.bin", &nvmBuf, &nvmLen) : -1;
                    iceland_power_log("iceland-bt: VFS fw load patch=(rc=%d,%u B) nvm=(rc=%d,%u B)\n", pRc, patchLen, nRc, nvmLen);

                    uint32_t patchSegs = 0, nvmSegs = 0;
                    uint8_t patchSt = 0xffu, nvmSt = 0xffu;
                    bool patchOk = false, nvmOk = false;
                    if (pRc == 0 && patchBuf && patchLen > 4u) {
                        patchOk = sendTlvBlob(b->se.va, patchBuf, patchLen, false, patchSegs, patchSt);
                        iceland_power_log("iceland-bt: TLV patch brhbtfw20.tlv ok=%d segs=%u st=0x%02x ms=%llu\n",
                                patchOk ? 1 : 0, patchSegs, patchSt, (unsigned long long)(nowMs() - tDl0));
                    }
                    if (patchOk && nRc == 0 && nvmBuf && nvmLen > 4u) {
                        // Patch NVM tag 17 (EDL_TAG_ID_HCI: keep IBS clear + set active baud)
                        // AND tag 27 (EDL_TAG_ID_DEEP_SLEEP: disable deep sleep so WCN786x stays awake on UART!)
                        uint32_t off = 4u;
                        bool patched17 = false, patched27 = false;
                        while (off + 12u <= nvmLen) {
                            uint16_t tid = 0, tlen = 0;
                            memcpy(&tid, nvmBuf + off, 2u);
                            memcpy(&tlen, nvmBuf + off + 2u, 2u);
                            if (off + 12u + tlen > nvmLen) break;
                            if (tid == 17u && tlen >= 2u) {
                                nvmBuf[off + 12u + 0u] &= (uint8_t)~0x80u; // keep IBS clear
                                nvmBuf[off + 12u + 1u] = opBaudCode;       // active baud (leave data[2]=0x22 untouched!)
                                patched17 = true;
                            } else if (tid == 27u && tlen >= 1u) {
                                nvmBuf[off + 12u + 0u] &= (uint8_t)~0x01u; // disable DEEP SLEEP (no IBS wake needed)
                                patched27 = true;
                            }
                            off += 12u + tlen;
                        }
                        nvmOk = sendTlvBlob(b->se.va, nvmBuf, nvmLen, false, nvmSegs, nvmSt);
                        iceland_power_log("iceland-bt: TLV nvm brhbtnv20.bin ok=%d segs=%u st=0x%02x p17=%d p27=%d totalMs=%llu\n",
                                nvmOk ? 1 : 0, nvmSegs, nvmSt, patched17 ? 1 : 0, patched27 ? 1 : 0, (unsigned long long)(nowMs() - tDl0));
                    }
                    if (patchBuf) IOFree(patchBuf, patchLen);
                    if (nvmBuf) IOFree(nvmBuf, nvmLen);

                    // Step 5: Drain trailing TLV/VSE boot events until quiet for 150ms (up to 1.5s), then HCI_Reset + LocalVer + BD_ADDR!
                    if (patchOk && nvmOk) {
                        IOSleep(300);
                        unsigned quietMs = 0u;
                        for (unsigned ms = 0; ms < 1500u && quietMs < 150u; ms += 20u) {
                            uint32_t got = 0u;
                            while (uartRxDrain(b->se.va, trash, sizeof(trash)) > 0u) got++;
                            if (got > 0u) quietMs = 0u;
                            else quietMs += 20u;
                            IOSleep(20);
                        }
                        static const uint8_t kHciReset[4]   = { 0x01u, 0x03u, 0x0cu, 0x00u };
                        static const uint8_t kReadLocalV[4] = { 0x01u, 0x01u, 0x10u, 0x00u };
                        static const uint8_t kReadBdAddr[4] = { 0x01u, 0x09u, 0x10u, 0x00u };
                        bool resetOk = false;
                        uint32_t rN = 0;
                        for (unsigned attempt = 0; attempt < 8u && !resetOk; ++attempt) {
                            while (uartRxDrain(b->se.va, trash, sizeof(trash)) > 0u) {}
                            uartTxBytes(b->se.va, kHciReset, sizeof(kHciReset));
                            for (unsigned ev = 0; ev < 20u; ++ev) {
                                memset(rx, 0, sizeof(rx));
                                rN = waitHciEvent(b->se.va, rx, sizeof(rx), 600u);
                                if (ev < 4u || (rN >= 7u && rx[1] == 0x0eu)) {
                                    iceland_power_log("iceland-bt: post-FW HCI_Reset try=%u ev=%u rx=%u (%02x %02x %02x %02x %02x %02x %02x)\n",
                                            attempt, ev, rN, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6]);
                                }
                                if (rN >= 7u && rx[0] == 0x04u && rx[1] == 0x0eu && rx[4] == 0x03u && rx[5] == 0x0cu && rx[6] == 0x00u) {
                                    resetOk = true;
                                    break;
                                }
                                if (rN == 0u) break;
                            }
                            if (!resetOk) IOSleep(150);
                        }
                        if (resetOk) {
                            b->fwLoaded = true;
                            native_bt_stats[0] = 3u;
                            IOSleep(80);
                            while (uartRxDrain(b->se.va, trash, sizeof(trash)) > 0u) {}
                            auto waitCmdComplete = [&](uint8_t opLo, uint8_t opHi, uint8_t *out, uint32_t cap, uint32_t ms) -> uint32_t {
                                for (unsigned ev = 0; ev < 20u; ++ev) {
                                    memset(out, 0, cap);
                                    uint32_t n = waitHciEvent(b->se.va, out, cap, ms);
                                    if (n >= 7u && out[0] == 0x04u && out[1] == 0x0eu && out[4] == opLo && out[5] == opHi) return n;
                                    if (n == 0u) break;
                                }
                                return 0u;
                            };
                            uartTxBytes(b->se.va, kReadLocalV, sizeof(kReadLocalV));
                            uint32_t lvN = waitCmdComplete(0x01u, 0x10u, rx, sizeof(rx), 800u);
                            iceland_power_log("iceland-bt: LIVE BT LocalVersion rx=%u hci=0x%02x lmp=0x%02x mfg=0x%02x%02x\n",
                                    lvN, rx[7], rx[10], rx[12], rx[11]);

                            uint8_t mac[6] = { 0x78u, 0x55u, 0x00u, 0x01u, 0x5au, 0xadu };
                            (void)uartRxDrain(b->se.va, trash, sizeof(trash));
                            uartTxBytes(b->se.va, kReadBdAddr, sizeof(kReadBdAddr));
                            uint32_t bdN = waitCmdComplete(0x09u, 0x10u, rx, sizeof(rx), 800u);
                            if (bdN >= 13u && rx[6] == 0x00u) {
                                for (unsigned i = 0; i < 6u; ++i) mac[i] = rx[12u - i];
                            }
                            iceland_power_log("iceland-bt: LIVE WCN786x BT READY! baud=%u bdaddr=%02x:%02x:%02x:%02x:%02x:%02x\n",
                                    b->activeBaud, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
                            publishBluetoothService(b, mac, b->activeBaud);
                        }
                    }
                }
            }
        }
    }

    qbt_transport_boot_result(0, "wcn786x-brhbtfw20", b->activeBaud);

    // Enable real hardware CTS/RTS flow control for the live H4 bridge so ACL/HID/SCO bursts never drop bytes!
    if (b->uartReady) {
        wr32(b->se.va, kGeniRxRfrWm, 8u);
        wr32(b->se.va, kGeniTxCfg, 0u);     // honor WCN786x CTS!
        wr32(b->se.va, kGeniManualRfr, 0u); // hardware RTS auto-flow
        b->rtsPaused = false;
    }

    // Live zero-drop, hardware-flow-controlled H4 HCI bridge between /dev/cu.BLTH (macOS bluetoothd) and WCN786x UART
    uint8_t txBuf[256];
    uint64_t txTotal = 0, rxTotal = 0, lastStatMs = nowMs();
    for (;;) {
        int pr = __atomic_exchange_n(&b->powerReq, 0, __ATOMIC_ACQ_REL);
        if (pr != 0) {
            iceland_power_log("iceland-bt: BlueTool powerReq=%d fwLoaded=%d baud=%u\n", pr, b->fwLoaded ? 1 : 0, b->activeBaud);
            qbt_transport_power_result(pr > 0, 0, "wcn786x-brhbtfw20", b->activeBaud);
        }
        bool activeWork = false;
        if (b->uartReady) {
            // 1. Drain hardware RX FIFO into our 8 KiB software staging ring
            if (uartRxDrainToRing(b) > 0u) activeWork = true;

            // 2. Deliver staged RX bytes to /dev/cu.BLTH without EVER discarding unaccepted bytes
            while (b->rxLen > 0u) {
                uint32_t contig = BtCtx::kRxRingCap - b->rxHead;
                if (contig > b->rxLen) contig = b->rxLen;
                uint32_t taken = qbt_transport_receive(b->rxRing + b->rxHead, contig);
                if (taken == 0u) {
                    b->rxBackp++;
                    break;
                }
                b->rxHead = (b->rxHead + taken) % BtCtx::kRxRingCap;
                b->rxLen -= taken;
                rxTotal += taken;
                activeWork = true;
            }
            if (b->rtsPaused && b->rxLen <= BtCtx::kRxRingCap / 4u) {
                wr32(b->se.va, kGeniManualRfr, 0u);
                b->rtsPaused = false;
            }

            // 3. Transmit pending HCI commands/ACL frames from bluetoothd (continuously draining RX while sending!)
            uint32_t txN = qbt_transport_tx_take(txBuf, sizeof(txBuf));
            if (txN > 0u) {
                (void)uartTxBytes(b->se.va, txBuf, txN, b);
                txTotal += txN;
                activeWork = true;
            }
        }
        if (nowMs() - lastStatMs >= 15000ULL) {
            lastStatMs = nowMs();
            iceland_power_log("iceland-bt: H4 bridge active=%d fw=%d baud=%u tx=%llu rx=%llu rxQ=%u(max=%u) bp=%llu err=%llu\n",
                    qbt_transport_active() ? 1 : 0, b->fwLoaded ? 1 : 0, b->activeBaud,
                    (unsigned long long)txTotal, (unsigned long long)rxTotal,
                    b->rxLen, b->rxMaxLen, (unsigned long long)b->rxBackp, (unsigned long long)b->lineErrs);
        }
        if (!activeWork) {
            btWaitMs(b, 1u);
        }
    }
}
}  // namespace

extern "C" void iceland_bluetooth_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("bt", &mode, sizeof mode) || mode == 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(btWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS)
        thread_deallocate(th);
}
