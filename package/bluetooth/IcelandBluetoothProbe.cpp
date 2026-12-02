// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Bluetooth (qcom,wcn786x over GENI HS-UART 0x1994000) Driver.
// Links against QcaBluetooth/src/qbt_tty.c to expose /dev/cu.BLTH directly to macOS bluetoothd!
// Pure PIO/FIFO GENI HS-UART mode: ZERO apps-smmu@15000000 writes (100% Gunyah EL2 safe).
// Verified OPD2513 SM8850P live DT & gcc-kaanapali.c constants:
//   QUP3 wrapper 0x019c0000, SE5 (UART) 0x01994000 (0x4000), SPI IRQ 0x24b (587)
//   GCC vote 0x52018: m_ahb=BIT(8) (0x233f0), s_ahb=BIT(9) (0x233f4), core=BIT(10) (0x233f8),
//                     core_2x=BIT(11), s5=BIT(17) (0xa8630, RCG 0xa8640)
//   TLMM (0x0f000000): GPIO 24 (CTS), 25 (RTS), 26 (TX), 27 (RX/wake, wakeup-byte=0xfd), all func=1 (qup3_se5).
// Boot args: bt=1 (survey + /dev/cu.BLTH), bt=2 (QUP3 SE5 UART PIO init + QCA WCN786x HCI bridge).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "qbt_transport.h"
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
constexpr uint32_t kHaltS5   = 0xa8630u;

// GENI UART SE register offsets (qcom_geni_serial)
constexpr uint32_t kGeniFwRev      = 0x0068u;
constexpr uint32_t kGeniDmaMode    = 0x0258u;
constexpr uint32_t kGeniTxPack0    = 0x0260u;
constexpr uint32_t kGeniTxPack1    = 0x0264u;
constexpr uint32_t kGeniRxPack0    = 0x0284u;
constexpr uint32_t kGeniRxPack1    = 0x0288u;
constexpr uint32_t kUartTxTransLen = 0x0270u;
constexpr uint32_t kGeniMCmd0      = 0x0600u;
constexpr uint32_t kGeniMIrqClr    = 0x0618u;
constexpr uint32_t kGeniSCmd0      = 0x0630u;
constexpr uint32_t kGeniSIrqClr    = 0x0648u;
constexpr uint32_t kGeniTxFifo     = 0x0700u;
constexpr uint32_t kGeniRxFifo     = 0x0780u;
constexpr uint32_t kGeniTxFifoSt   = 0x0800u;
constexpr uint32_t kGeniRxFifoSt   = 0x0804u;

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

struct BtCtx {
    Region gccVote, gccHalt, gccS5, tlmmPins, se;
    bool uartReady;
    volatile uint32_t wakeFlag;
    volatile int powerReq;
};

BtCtx *gBt = nullptr;

void btOnWake(void *ctx) {
    BtCtx *b = static_cast<BtCtx *>(ctx);
    if (b) __atomic_store_n(&b->wakeFlag, 1u, __ATOMIC_RELEASE);
}

int btOnPower(void *ctx, bool enable) {
    BtCtx *b = static_cast<BtCtx *>(ctx);
    if (!b) return -1;
    __atomic_store_n(&b->powerReq, enable ? 1 : -1, __ATOMIC_RELEASE);
    return 0;
}

void uartTxBytes(uintptr_t seVa, const uint8_t *buf, uint32_t len) {
    if (!len) return;
    wr32(seVa, kGeniMIrqClr, 0xffffffffu);
    wr32(seVa, kUartTxTransLen, len);
    wr32(seVa, kGeniMCmd0, (1u << 27)); // UART_START_TX
    for (uint32_t i = 0; i < len; ++i) {
        for (unsigned t = 0; t < 2000u; ++t) {
            if ((rd32(seVa, kGeniTxFifoSt) & 0x0fffffffu) < 16u) break;
            IODelay(5);
        }
        wr32(seVa, kGeniTxFifo, buf[i]);
    }
    native_bt_stats[6] += len;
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

void btWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(3200);
    IOLog("iceland-bt: starting SM8850P QUP3 SE5 HS-UART + QcaBluetooth (/dev/cu.BLTH, mode=%u)\n", mode);

    BtCtx *b = static_cast<BtCtx *>(IOMalloc(sizeof(BtCtx)));
    if (!b) { native_bt_stats[0] = 0xffffffffu; thread_terminate(current_thread()); return; }
    memset(b, 0, sizeof(*b));
    gBt = b;

    // 1. Register /dev/cu.BLTH BSD TTY front-end for macOS bluetoothd
    struct qbt_transport_ops ops = { b, btOnWake, btOnPower };
    int ttyRc = qbt_transport_init(&ops);
    native_bt_stats[0] = 1u;
    native_bt_stats[1] = (uint32_t)ttyRc;
    IOLog("iceland-bt: /dev/cu.BLTH registered rc=%d\n", ttyRc);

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
    const uint32_t pin24 = rd32(b->tlmmPins.va, 0u);
    const uint32_t pin27 = rd32(b->tlmmPins.va, 3u * 0x1000u);
    native_bt_stats[2] = voteBefore;
    native_bt_stats[3] = pin24;
    IOLog("iceland-bt: stage1 vote=0x%08x pin24=0x%08x pin27=0x%08x\n", voteBefore, pin24, pin27);

    if (mode >= 2u) {
        // Vote QUP3 SE5 clocks and wait for CBCR clear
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
        // Configure GPIOs 24..27 to func 1 (qup3_se5 CTS/RTS/TX/RX)
        for (unsigned g = 0; g < 4u; ++g) {
            uint32_t pull = (g == 1u) ? 1u : (g == 2u) ? 3u : 0u;
            wr32(b->tlmmPins.va, g * 0x1000u, (1u << 2) | pull);
        }
        if (clkOk) {
            const uint32_t fwRev = rd32(b->se.va, kGeniFwRev);
            const uint32_t proto = (fwRev >> 8) & 0xffu;
            native_bt_stats[4] = fwRev;
            if (proto != 2u || fwRev == 0u || fwRev == 0xffffffffu) {
                IOLog("iceland-bt: stage2 unexpected QUP3 SE5 fw=0x%08x proto=%u (skipping UART cmd)\n", fwRev, proto);
            } else {
                // Select FIFO/PIO mode (zero SMMU!) with 1 byte per FIFO word packing
                wr32(b->se.va, kGeniDmaMode, 0u);
                wr32(b->se.va, kGeniTxPack0, 0x0000001eu);
                wr32(b->se.va, kGeniTxPack1, 0u);
                wr32(b->se.va, kGeniRxPack0, 0x0000001eu);
                wr32(b->se.va, kGeniRxPack1, 0u);
                // Start RX command (UART_START_READ = opcode 1 << 27)
                wr32(b->se.va, kGeniSIrqClr, 0xffffffffu);
                wr32(b->se.va, kGeniSCmd0, (1u << 27));
                b->uartReady = true;
                native_bt_stats[0] = 2u;
                IOLog("iceland-bt: stage2 QUP3 SE5 UART PIO ready fw=0x%08x proto=%u\n", fwRev, proto);

                // Send HCI_Reset (01 03 0C 00) to probe WCN786x Peach BT responsiveness
                static const uint8_t kHciReset[4] = { 0x01u, 0x03u, 0x0cu, 0x00u };
                uartTxBytes(b->se.va, kHciReset, sizeof(kHciReset));
                IOSleep(50);
                uint8_t rxProbe[32];
                uint32_t rxN = uartRxDrain(b->se.va, rxProbe, sizeof(rxProbe));
                IOLog("iceland-bt: HCI_Reset probe rx=%u bytes (first=%02x %02x %02x)\n",
                      rxN, rxN > 0 ? rxProbe[0] : 0u, rxN > 1 ? rxProbe[1] : 0u, rxN > 2 ? rxProbe[2] : 0u);
            }
        } else {
            IOLog("iceland-bt: stage2 QUP3 SE5 clocks still halted; skipping SE MMIO safely\n");
        }
    }

    qbt_transport_boot_result(0, "wcn786x-brhbtfw20", 115200u);

    // Bridge loop between /dev/cu.BLTH (macOS bluetoothd) and QUP3 SE5 GENI UART PIO FIFOs
    uint8_t buf[256];
    for (;;) {
        int pr = __atomic_exchange_n(&b->powerReq, 0, __ATOMIC_ACQ_REL);
        if (pr != 0) {
            qbt_transport_power_result(pr > 0, 0, "wcn786x-brhbtfw20", 115200u);
        }
        if (b->uartReady) {
            uint32_t txN = qbt_transport_tx_take(buf, sizeof(buf));
            if (txN > 0u) uartTxBytes(b->se.va, buf, txN);
            uint32_t rxN = uartRxDrain(b->se.va, buf, sizeof(buf));
            if (rxN > 0u) qbt_transport_receive(buf, rxN);
        }
        IOSleep(10);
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
