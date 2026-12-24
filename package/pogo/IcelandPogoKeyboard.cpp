// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) pogo-pin keyboard.
//
// Hardware (verified from LineageOS iceland-oplus-pogopin-kb.dtsi + pinctrl-canoe.c):
//   - Tinno keyboard MCU on GENI HS-UART QUP3 SE4 @ 0x01990000, 921600 8N1, half-duplex single wire.
//   - TLMM GPIO22 = qup3_se4_l2 (TX, mux 1), GPIO23 = qup3_se4_l3 (RX, mux 1), GPIO151 = attach/wake input.
//   - Keyboard power: pmh0110_f SID5 GPIO12 PPID 0x593, active high.
//   - Host TX gate:   pmh0110_d SID3 GPIO6  PPID 0x38d, active high.
//   - GCC QUP3 SE4: vote 0x52018 bits {8,9,10,11,16}; CBCR halt 0xa84f4; RCG 0xa8504.
//
// Opt in with offline-hid-input=1 pogo-kbd=4.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "PogoProtocol.h"
extern "C" void iceland_power_log(const char *, ...) __attribute__((format(printf, 1, 2)));

namespace {

constexpr uint64_t kGcc = 0x00100000ULL;
constexpr uint64_t kTlmm = 0x0f100000ULL;
constexpr uint64_t kUartSe = 0x01990000ULL;

constexpr uint32_t kVoteOff = 0x52018u;
constexpr uint32_t kSe4VoteBits = (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 16);
constexpr uint32_t kHaltMAhb = 0x233f0u;
constexpr uint32_t kHaltSAhb = 0x233f4u;
constexpr uint32_t kHaltCore = 0x233f8u;
constexpr uint32_t kHaltS4 = 0xa84f4u;
constexpr uint32_t kRcgS4 = 0xa8504u;

constexpr uint32_t kGeniForceDef = 0x0020u;
constexpr uint32_t kGeniOutput = 0x0024u;
constexpr uint32_t kGeniCgc = 0x0028u;
constexpr uint32_t kGeniStatus = 0x0040u;
constexpr uint32_t kGeniMClk = 0x0048u;
constexpr uint32_t kGeniSClk = 0x004cu;
constexpr uint32_t kGeniFwRev = 0x0068u;
constexpr uint32_t kGeniClkSel = 0x007cu;
constexpr uint32_t kGeniLoopback = 0x022cu;
constexpr uint32_t kGeniIoMacro = 0x0240u;
constexpr uint32_t kGeniByteGran = 0x0254u;
constexpr uint32_t kGeniDmaMode = 0x0258u;
constexpr uint32_t kGeniTxCfg = 0x025cu;
constexpr uint32_t kGeniTxPack0 = 0x0260u;
constexpr uint32_t kGeniTxPack1 = 0x0264u;
constexpr uint32_t kGeniTxWord = 0x0268u;
constexpr uint32_t kGeniTxStop = 0x026cu;
constexpr uint32_t kGeniTxLen = 0x0270u;
constexpr uint32_t kGeniTxParity = 0x02a4u;
constexpr uint32_t kGeniRxCfg = 0x0280u;
constexpr uint32_t kGeniRxPack0 = 0x0284u;
constexpr uint32_t kGeniRxPack1 = 0x0288u;
constexpr uint32_t kGeniRxWord = 0x028cu;
constexpr uint32_t kGeniRxStale = 0x0294u;
constexpr uint32_t kGeniRxParity = 0x02a8u;
constexpr uint32_t kGeniManualRfr = 0x02acu;
constexpr uint32_t kGeniMCmd0 = 0x0600u;
constexpr uint32_t kGeniMIrqSt = 0x0610u;
constexpr uint32_t kGeniMIrqClr = 0x0618u;
constexpr uint32_t kGeniSCmd0 = 0x0630u;
constexpr uint32_t kGeniSCmdCtrl = 0x0634u;
constexpr uint32_t kGeniSIrqSt = 0x0640u;
constexpr uint32_t kGeniSIrqClr = 0x0648u;
constexpr uint32_t kGeniTxFifo = 0x0700u;
constexpr uint32_t kGeniRxFifo = 0x0780u;
constexpr uint32_t kGeniTxFifoSt = 0x0800u;
constexpr uint32_t kGeniRxFifoSt = 0x0804u;
constexpr uint32_t kGeniRxWm = 0x0810u;
constexpr uint32_t kGeniRxRfrWm = 0x0814u;
constexpr uint32_t kStartRead = 1u << 27;
constexpr uint32_t kRfrOpen = 1u << 7;
constexpr uint32_t kSerialDiv = 1u;
constexpr uint32_t kSerialRate = 921600u * 16u * kSerialDiv;

constexpr uint32_t kSpmiCore = 0x0c400000ULL;
constexpr uint32_t kSpmiChnlMap = 0x0c403000ULL;
constexpr uint32_t kSpmiOwner0 = 0x0c42a000ULL;
constexpr uint32_t kSpmiChnls = 0x0c900000ULL;
constexpr uint32_t kSpmiObs = 0x0c4c0000ULL;

constexpr uint32_t gpioPpid(uint32_t sid, uint32_t gpio) { return (sid << 8) | (0x88u + gpio - 1u); }
constexpr uint32_t kPpidPower = gpioPpid(5, 12);
constexpr uint32_t kPpidTxEnable = gpioPpid(3, 6);
static_assert(kPpidPower == 0x593 && kPpidTxEnable == 0x38d);

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t len, Region &out) {
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, len);
    if (!memory) return false;
    out.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    out.va = out.keep ? static_cast<uintptr_t>(out.keep->getVirtualAddress()) : 0;
    return out.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t offset) {
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

inline void wr32(uintptr_t base, uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t rcgEntryHz(uint32_t cfg, uint32_t m, uint32_t nReg) {
    const uint32_t src = (cfg >> 8) & 7u;
    const uint32_t div2 = (cfg & 0x1fu) ? (cfg & 0x1fu) : 1u;
    const uint32_t mode = (cfg >> 12) & 3u;
    uint64_t parent = 0;
    if (src == 0u)
        parent = 19200000ULL;
    else if (src == 1u)
        parent = 600000000ULL;
    else if (src == 6u)
        parent = 300000000ULL;
    else
        return 0;
    uint64_t hz = (parent * 2ULL) / (div2 + 1ULL);
    if (mode != 0u && m != 0u) {
        const uint32_t notNminusM = nReg & 0xffffu;
        const uint32_t nMinusM = (~notNminusM) & 0xffffu;
        const uint32_t n = nMinusM + m;
        if (n > 0u) hz = (hz * m) / n;
    }
    return hz;
}

bool programRcg(uintptr_t page, uint32_t rcgOffset, uint32_t src, uint32_t m, uint32_t n) {
    // Match Linux clk_rcg2_shared_enable on wrap3_s4. Keep the DFS configuration.
    if (rd32(page, rcgOffset + 0x14u) & 1u) return false;
    const uint32_t cmd = rd32(page, rcgOffset);
    if (cmd & 3u) return false;
    wr32(page, rcgOffset, 2u);
    for (unsigned i = 0; i < 500 && (rd32(page, rcgOffset) & (1u << 31)); ++i) IODelay(1);
    if (rd32(page, rcgOffset) & (1u << 31)) {
        wr32(page, rcgOffset, 0u);
        return false;
    }
    const uint32_t current = rd32(page, rcgOffset + 0x04u);
    const uint32_t mode = (m && n) ? (2u << 12) : 0u;
    const uint32_t next = (current & ~0x00107fffu) | mode | ((src & 7u) << 8) | 1u;
    wr32(page, rcgOffset + 0x04u, next);
    if (m && n) {
        wr32(page, rcgOffset + 0x08u, m & 0xffffu);
        wr32(page, rcgOffset + 0x0cu, (~(n - m)) & 0xffffu);
        wr32(page, rcgOffset + 0x10u, (~n) & 0xffffu);
    }
    wr32(page, rcgOffset + 0x00u, rd32(page, rcgOffset + 0x00u) | 1u);
    for (unsigned attempt = 0; attempt < 1000u; ++attempt) {
        if ((rd32(page, rcgOffset + 0x00u) & 1u) == 0u) break;
        IODelay(1);
    }
    wr32(page, rcgOffset, 0u);
    const uint32_t dfsAfter = rd32(page, rcgOffset + 0x14u);
    const uint32_t cfgAfter = rd32(page, rcgOffset + 0x04u);
    return !(rd32(page, rcgOffset) & 1u) && !(dfsAfter & 1u) && ((cfgAfter & 0x7fffu) == (next & 0x7fffu));
}

struct SpmiGpio {
    uint32_t ppid;
    int apid = -1;
    int owner = -1;
    uint8_t type = 0;
    uint8_t subtype = 0;
    uint8_t postMode = 0;
    uint8_t postVin = 0;
    uint8_t postOut = 0;
    uint8_t postDrv = 0;
    uint8_t postEn = 0;
    int rc = -1;
};

int spmiWait(volatile uint32_t *channel) {
    for (unsigned attempt = 0; attempt < 50000u; ++attempt) {
        const uint32_t status = channel[0x08u / 4u];
        if (status & 1u) return (status & 0xeu) ? -2 : 0;
    }
    return -1;
}

int spmiWrite8(volatile uint32_t *channelBase, uint32_t stride, int apid, uint8_t reg, uint8_t value) {
    volatile uint32_t *channel = channelBase + (stride * (uint32_t)apid) / 4u;
    channel[0x10u / 4u] = value;
    channel[0x00u / 4u] = (0u << 27) | ((uint32_t)reg << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    return spmiWait(channel);
}

int spmiRead8(volatile uint32_t *channelBase, uint32_t stride, int apid, uint8_t reg, uint8_t *out) {
    volatile uint32_t *channel = channelBase + (stride * (uint32_t)apid) / 4u;
    channel[0x00u / 4u] = (1u << 27) | ((uint32_t)reg << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    const int rc = spmiWait(channel);
    if (!rc && out) *out = (uint8_t)(channel[0x18u / 4u] & 0xffu);
    return rc;
}

void findSpmiGpio(uint32_t ppid, SpmiGpio &out) {
    out.ppid = ppid;
    Region core, mapWin, owner;
    if (!mapRegion(kSpmiCore, 0x3000, core) || !mapRegion(kSpmiChnlMap, 0x8000, mapWin) ||
        !mapRegion(kSpmiOwner0, 0x8000, owner)) {
        out.rc = -12;
        return;
    }
    const uint32_t version = rd32(core.va, 0u);
    const uint32_t feat0 = rd32(core.va, 4u);
    const bool isV8 = (version >= 0x80000000u);
    const uint32_t bus0Count = isV8 ? (feat0 & 0x1fffu) : 512u;
    for (uint32_t index = 0; index < bus0Count && index < 8192u; ++index) {
        const uint32_t map = rd32(mapWin.va, index * 4u);
        if (!map || (map & 0xfffu) != ppid) continue;
        const int ow = (int)(rd32(owner.va, index * 4u) & 7u);
        if (out.apid < 0 || ow == 0) {
            out.apid = (int)index;
            out.owner = ow;
        }
    }
    out.rc = (out.apid < 0) ? -13 : (out.owner != 0 ? -14 : 0);
}

int setSpmiGpio(uint32_t ppid, bool high, uint8_t drive, SpmiGpio &found) {
    findSpmiGpio(ppid, found);
    if (found.rc != 0) return found.rc;

    Region core, chnls, obs;
    if (!mapRegion(kSpmiCore, 0x3000, core) || !mapRegion(kSpmiChnls, 0x400000, chnls) ||
        !mapRegion(kSpmiObs, 0x400000, obs)) {
        return -12;
    }
    const uint32_t version = rd32(core.va, 0u);
    const bool isV8 = (version >= 0x80000000u);
    const uint32_t rwStride = isV8 ? 0x200u : 0x1000u;
    const uint32_t obsStride = isV8 ? 0x20u : 0x1000u;

    volatile uint32_t *obsBase = reinterpret_cast<volatile uint32_t *>(obs.va);
    volatile uint32_t *chnBase = reinterpret_cast<volatile uint32_t *>(chnls.va);
    int obsRc = spmiRead8(obsBase, obsStride, found.apid, 0x04u, &found.type);
    if (!obsRc) obsRc = spmiRead8(obsBase, obsStride, found.apid, 0x05u, &found.subtype);
    uint8_t chnType = 0, chnSubtype = 0;
    int chnRc = spmiRead8(chnBase, rwStride, found.apid, 0x04u, &chnType);
    if (!chnRc) chnRc = spmiRead8(chnBase, rwStride, found.apid, 0x05u, &chnSubtype);
    if (obsRc != 0 || chnRc != 0 || found.type != 0x10u || chnType != 0x10u || found.subtype != chnSubtype ||
        found.subtype < 0x10u || found.subtype > 0x15u) {
        return -15;
    }

    int rc = spmiWrite8(chnBase, rwStride, found.apid, 0x42u, 5u);      // DIG_PULL_CTL: no pull
    if (!rc) rc = spmiWrite8(chnBase, rwStride, found.apid, 0x41u, 0u); // DIG_VIN_CTL: power-source 0
    if (!rc) rc = spmiWrite8(chnBase, rwStride, found.apid, 0x45u, drive);
    if (!rc) rc = spmiWrite8(chnBase, rwStride, found.apid, 0x40u, 1u); // MODE_CTL: digital output
    if (!rc) rc = spmiWrite8(chnBase, rwStride, found.apid, 0x44u, high ? 0x80u : 0x00u);
    if (!rc) rc = spmiWrite8(chnBase, rwStride, found.apid, 0x46u, 0x80u); // EN_CTL: enable
    if (!rc) rc = spmiRead8(obsBase, obsStride, found.apid, 0x40u, &found.postMode);
    if (!rc) rc = spmiRead8(obsBase, obsStride, found.apid, 0x41u, &found.postVin);
    if (!rc) rc = spmiRead8(obsBase, obsStride, found.apid, 0x44u, &found.postOut);
    if (!rc) rc = spmiRead8(obsBase, obsStride, found.apid, 0x45u, &found.postDrv);
    if (!rc) rc = spmiRead8(obsBase, obsStride, found.apid, 0x46u, &found.postEn);
    if (!rc && ((found.postMode & 3u) != 1u || (found.postVin & 7u) ||
                (found.postOut & 0x8fu) != (high ? 0x80u : 0u) || (found.postDrv & 0x33u) != drive ||
                !(found.postEn & 0x80u)))
        return -16;
    return rc;
}

struct RxSession {
    uint64_t rxTotal = 0;
    uint64_t lineErrors = 0;
    uint64_t syncBytes = 0;
    Parser parser;
};

struct PogoContext : RxSession {
    Region gccVote, gccHalt, gccS4, tlmmUart, tlmmWake, se, txChannel;
    SpmiGpio txGate;
    uint32_t fwRev = 0;
};

uint32_t drainRx(PogoContext &ctx) {
    if (!ctx.se.va) return 0;
    const uintptr_t base = ctx.se.va;
    const uint32_t sirq = rd32(base, kGeniSIrqSt);
    if (sirq & (0xfu << 9)) ctx.lineErrors++;
    const uint32_t fifo = rd32(base, kGeniRxFifoSt);
    uint32_t words = fifo & 0x01ffffffu;
    if (words > 256u) return 0;
    const uint32_t tail = (fifo & (1u << 31)) ? ((fifo >> 28) & 7u) : 0u;
    uint32_t got = 0;
    while (words-- > 0u) {
        const uint32_t word = rd32(base, kGeniRxFifo);
        const unsigned count = (!words && tail && tail < 4u) ? tail : 4u;
        for (unsigned index = 0; index < count; ++index) {
            const uint8_t value = static_cast<uint8_t>(word >> (8u * index));
            if (value == kSync) ctx.syncBytes++;
            parserByte(ctx.parser, value);
            got++;
        }
    }
    ctx.rxTotal += got;
    if (sirq) wr32(base, kGeniSIrqClr, sirq);
    return got;
}

bool transmit(uintptr_t base, const uint8_t *data, unsigned length) {
    wr32(base, kGeniMIrqClr, 0xffffffffu);
    wr32(base, kGeniTxLen, length);
    wr32(base, kGeniMCmd0, 1u << 27);
    unsigned sent = 0;
    for (unsigned poll = 0; poll < 5000u; ++poll) {
        if (sent < length && (rd32(base, kGeniTxFifoSt) & 0xfffffffu) < 14u) {
            uint32_t word = 0;
            for (unsigned index = 0; index < 4u && sent < length; ++index)
                word |= static_cast<uint32_t>(data[sent++]) << (8u * index);
            wr32(base, kGeniTxFifo, word);
        }
        const uint32_t irq = rd32(base, kGeniMIrqSt);
        if (irq & 0x3eu) return false;
        if (irq & 1u) return sent == length;
        IODelay(1);
    }
    return false;
}

bool sendGeneral(PogoContext &ctx, uint8_t sub, uint8_t value) {
    uint8_t message[] = {kSync,  kSync,    kSync,    kSync, kSync, kSync, kSync, kSync,
                         kStart, kAddrPad, kAddrKbd, 0x3a,  3,     sub,   1,     value,
                         0,      0,        kEnd,     kTail, kTail, kTail, kTail};
    const uint16_t checksum = crc16(message + 8, 8);
    message[16] = static_cast<uint8_t>(checksum >> 8);
    message[17] = static_cast<uint8_t>(checksum);
    const uintptr_t base = ctx.se.va;
    if ((rd32(base, kGeniStatus) & 1u) || (rd32(base, kGeniTxFifoSt) & 0xfffffffu)) return false;
    if (!(rd32(ctx.tlmmWake.va, 4u) & 1u)) return false;
    auto *channel = reinterpret_cast<volatile uint32_t *>(ctx.txChannel.va);
    wr32(ctx.tlmmUart.va, 0u, (3u << 6) | (1u << 2));
    const int enabled = spmiWrite8(channel, 0x200u, ctx.txGate.apid, 0x44u, 0x80u);
    bool complete = false;
    if (!enabled) {
        IODelay(450);
        complete = transmit(base, message, sizeof(message));
        IODelay(300);
    }
    int released = spmiWrite8(channel, 0x200u, ctx.txGate.apid, 0x44u, 0u);
    if (released) released = spmiWrite8(channel, 0x200u, ctx.txGate.apid, 0x44u, 0u);
    wr32(ctx.tlmmUart.va, 0u, 3u << 6);
    iceland_power_log("iceland-pogo: sub=%x enable=%d complete=%u release=%d\n", sub, enabled,
                      complete ? 1u : 0u, released);
    return !released && complete;
}

bool notifyAwake(PogoContext &ctx) { return sendGeneral(ctx, 2, 0); }

void initUart(PogoContext &ctx) {
    const uintptr_t base = ctx.se.va;
    const uint32_t priorRoute = rd32(base, kGeniIoMacro);
    wr32(base, kGeniCgc, rd32(base, kGeniCgc) | 0x7fu);
    wr32(base, kGeniOutput, 0x7fu);
    wr32(base, kGeniForceDef, 1u);
    wr32(base, kGeniDmaMode, 0u);
    wr32(base, kGeniTxPack0, 0x0eu | (0x10eu << 10));
    wr32(base, kGeniTxPack1, 0x20eu | (0x30fu << 10));
    wr32(base, kGeniByteGran, 0u);
    wr32(base, kGeniRxPack0, 0x0eu | (0x10eu << 10));
    wr32(base, kGeniRxPack1, 0x20eu | (0x30fu << 10));
    wr32(base, kGeniIoMacro, 0x31cu);
    wr32(base, kGeniLoopback, 0u);
    iceland_power_log("iceland-pogo: IO route 0x%x->0x%x\n", priorRoute, rd32(base, kGeniIoMacro));
    wr32(base, kGeniTxWord, 8u);
    wr32(base, kGeniRxWord, 8u);
    wr32(base, kGeniTxStop, 0u);
    wr32(base, kGeniTxParity, 0u);
    wr32(base, kGeniRxParity, 0u);
    wr32(base, kGeniTxCfg, 2u);
    wr32(base, kGeniRxCfg, 0u);
    wr32(base, kGeniRxStale, 160u);
    wr32(base, kGeniRxWm, 2u);
    wr32(base, kGeniRxRfrWm, 30u);
    wr32(base, kGeniClkSel, 1u);
    wr32(base, kGeniMClk, (kSerialDiv << 4) | 1u);
    wr32(base, kGeniSClk, (kSerialDiv << 4) | 1u);
    wr32(base, kGeniManualRfr, 0u);
}

bool startRx(PogoContext &ctx) {
    const uintptr_t base = ctx.se.va;
    if (rd32(base, kGeniStatus) & (1u << 12)) {
        for (unsigned poll = 0; poll < 256u && (rd32(base, kGeniRxFifoSt) & 0x01ffffffu); ++poll)
            (void)rd32(base, kGeniRxFifo);
        wr32(base, kGeniSIrqClr, 0xffffffffu);
        return !(rd32(base, kGeniRxFifoSt) & 0x01ffffffu);
    }
    wr32(base, kGeniSIrqClr, 0xffffffffu);
    wr32(base, kGeniSCmd0, kStartRead | kRfrOpen);
    iceland_power_log("iceland-pogo: RX cmd=%#x pack=%#x/%#x\n", rd32(base, kGeniSCmd0),
                      rd32(base, kGeniRxPack0), rd32(base, kGeniRxPack1));
    for (unsigned poll = 0; poll < 100u; ++poll) {
        if (rd32(base, kGeniStatus) & (1u << 12)) return true;
        IODelay(1);
    }
    return false;
}

bool isolatedUartTest(PogoContext &ctx) {
    const uintptr_t base = ctx.se.va;
    if (rd32(base, kGeniStatus) & ((1u << 12) | 1u)) return false;
    uint8_t probe[96];
    memset(probe, kSync, sizeof(probe));
    uint64_t longNs = 0, shortNs = 0;
    const uint64_t start = mach_absolute_time();
    if (!transmit(base, probe, sizeof(probe))) return false;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &longNs);
    wr32(base, kGeniLoopback, 1u);
    const bool listening = rd32(base, kGeniLoopback) == 1u && startRx(ctx);
    const uint64_t before = mach_absolute_time();
    const bool complete = listening && transmit(base, probe, 32u);
    absolutetime_to_nanoseconds(mach_absolute_time() - before, &shortNs);
    if (complete) {
        IODelay(100);
        (void)drainRx(ctx);
    }
    if (rd32(base, kGeniStatus) & (1u << 12)) {
        wr32(base, kGeniSCmdCtrl, 1u << 2);
        for (unsigned poll = 0; poll < 1000u && (rd32(base, kGeniStatus) & (1u << 12)); ++poll) IODelay(2);
    }
    wr32(base, kGeniLoopback, 0u);
    const bool stopped = !rd32(base, kGeniLoopback) && !(rd32(base, kGeniStatus) & ((1u << 12) | 1u));
    const uint64_t bitNs = complete && longNs > shortNs ? (longNs - shortNs) / 640u : 0;
    iceland_power_log("iceland-pogo: isolatedTxNs=%llu txDone=%u txBitNs=%llu loopRx=%llu loopSync=%llu "
                      "loopErrors=%llu stopped=%u\n",
                      (unsigned long long)shortNs, complete ? 1u : 0u, (unsigned long long)bitNs,
                      (unsigned long long)ctx.rxTotal, (unsigned long long)ctx.syncBytes,
                      (unsigned long long)ctx.lineErrors, stopped ? 1u : 0u);
    if (!stopped || !complete) return false;
    (void)drainRx(ctx);
    return !(rd32(base, kGeniRxFifoSt) & 0x01ffffffu);
}

// With keyboard power off, GPIO151 is low on attach. After a session
// ends, first require a stable detach so a silent cover cannot power-cycle.
void waitForAttach(PogoContext &ctx, bool rearm) {
    unsigned stable = 0;
    while (stable < 6u) {
        const bool high = rd32(ctx.tlmmWake.va, 4u) & 1u;
        stable = high == rearm ? stable + 1u : 0u;
        if (rearm && stable == 6u) {
            rearm = false;
            stable = 0;
        }
        IOSleep(stable ? 20 : 100);
    }
}

bool waitForRxIdle(PogoContext &ctx) {
    unsigned stable = 0;
    for (unsigned poll = 0; poll < 1000u; ++poll) {
        stable = (rd32(ctx.tlmmUart.va, 0x1004u) & 1u) ? stable + 1u : 0u;
        if (stable == 3u) return true;
        IOSleep(1);
    }
    return false;
}

bool receiveKeyboard(PogoContext &ctx);

void runKeyboard() {
    PogoContext ctx{};
    // Defer direct QUP3 access until early board initialization settles.
    IOSleep(8000);

    const uint64_t gccVotePage = kGcc + (kVoteOff & ~0xfffu);
    const uint64_t gccHaltPage = kGcc + (kHaltMAhb & ~0xfffu);
    const uint64_t gccS4Page = kGcc + (kHaltS4 & ~0xfffu);
    if (!mapRegion(gccVotePage, 0x1000, ctx.gccVote) || !mapRegion(gccHaltPage, 0x1000, ctx.gccHalt) ||
        !mapRegion(gccS4Page, 0x1000, ctx.gccS4) ||
        !mapRegion(kTlmm + 22ULL * 0x1000ULL, 2ULL * 0x1000ULL, ctx.tlmmUart) ||
        !mapRegion(kTlmm + 151ULL * 0x1000ULL, 0x1000, ctx.tlmmWake) || !mapRegion(kUartSe, 0x4000, ctx.se)) {
        iceland_power_log("iceland-pogo: MMIO map failed\n");
        return;
    }

    const uint32_t voteOffset = kVoteOff & 0xfffu;
    const uint32_t voteBefore = rd32(ctx.gccVote.va, voteOffset);
    const uint32_t rcgOffset = kRcgS4 & 0xfffu;
    const uint32_t rcgCfgBefore = rd32(ctx.gccS4.va, rcgOffset + 0x04u);
    const uint32_t dfsBefore = rd32(ctx.gccS4.va, rcgOffset + 0x14u);
    if (voteBefore & (1u << 16)) {
        iceland_power_log("iceland-pogo: SE4 already voted, leaving clock untouched\n");
        return;
    }
    const bool rcgOk = programRcg(ctx.gccS4.va, rcgOffset, 6u, 768u * kSerialDiv, 15625u);
    if (!rcgOk) {
        iceland_power_log("iceland-pogo: SE4 clock setup failed\n");
        return;
    }
    wr32(ctx.gccVote.va, voteOffset, rd32(ctx.gccVote.va, voteOffset) | kSe4VoteBits);

    bool clockReady = false;
    for (unsigned attempt = 0; attempt < 200u; ++attempt) {
        const uint32_t halted =
            rd32(ctx.gccHalt.va, kHaltMAhb & 0xfffu) | rd32(ctx.gccHalt.va, kHaltSAhb & 0xfffu) |
            rd32(ctx.gccHalt.va, kHaltCore & 0xfffu) | rd32(ctx.gccS4.va, kHaltS4 & 0xfffu);
        if ((halted & (1u << 31)) == 0u) {
            clockReady = true;
            break;
        }
        IODelay(20);
    }

    if (!clockReady) {
        iceland_power_log("iceland-pogo: clock timeout\n");
        return;
    }
    const uint32_t rcgCfgAfter = rd32(ctx.gccS4.va, rcgOffset + 0x04u);
    const uint32_t dfsAfter = rd32(ctx.gccS4.va, rcgOffset + 0x14u);
    const uint64_t rcgHz =
        rcgEntryHz(rcgCfgAfter, rd32(ctx.gccS4.va, rcgOffset + 0x08u), rd32(ctx.gccS4.va, rcgOffset + 0x0cu));

    ctx.fwRev = rd32(ctx.se.va, kGeniFwRev);
    iceland_power_log("iceland-pogo: clk vote=0x%08x->0x%08x ready=%d rcg cfg=(0x%08x->0x%08x dfs "
                      "0x%08x->0x%08x ok=%d hz=%llu) fw=0x%08x\n",
                      voteBefore, rd32(ctx.gccVote.va, voteOffset), clockReady ? 1 : 0, rcgCfgBefore,
                      rcgCfgAfter, dfsBefore, dfsAfter, rcgOk ? 1 : 0, (unsigned long long)rcgHz, ctx.fwRev);

    if (rcgHz != kSerialRate || ((ctx.fwRev >> 8) & 0xffu) != 2u) return;
    wr32(ctx.tlmmUart.va, 0u, 3u << 6);
    wr32(ctx.tlmmUart.va, 0x1000u, 1u << 2);
    wr32(ctx.tlmmWake.va, 0u, 0u);
    initUart(ctx);
    if (setSpmiGpio(kPpidTxEnable, false, 3u, ctx.txGate)) {
        iceland_power_log("iceland-pogo: failed to isolate TX\n");
        return;
    }
    Region core;
    if (!mapRegion(kSpmiCore, 0x1000, core) || rd32(core.va, 0u) < 0x80000000u ||
        !mapRegion(kSpmiChnls, 0x400000, ctx.txChannel))
        return;
    bool rearm = false;
    for (;;) {
        iceland_power_log("iceland-pogo: waiting for attach rearm=%u\n", rearm ? 1u : 0u);
        waitForAttach(ctx, rearm);
        if (!rearm && rd32(ctx.tlmmUart.va, 0u) == (3u << 6) && !(ctx.txGate.postOut & 0x80u) &&
            !(rd32(ctx.se.va, kGeniStatus) & 1u) && !(rd32(ctx.se.va, kGeniTxFifoSt) & 0xfffffffu)) {
            if (!isolatedUartTest(ctx)) return;
        }
        static_cast<RxSession &>(ctx) = RxSession{};
        ctx.parser.forward = true;
        SpmiGpio power;
        const int rc = setSpmiGpio(kPpidPower, true, 2u, power);
        if (rc) iceland_power_log("iceland-pogo: power on failed rc=%d\n", rc);
        const bool idle = !rc && waitForRxIdle(ctx);
        const bool ready = idle && startRx(ctx);
        iceland_power_log("iceland-pogo: idle=%u ready=%u\n", idle ? 1u : 0u, ready ? 1u : 0u);
        const bool retry = ready && receiveKeyboard(ctx);
        SpmiGpio shutdown;
        const int off = setSpmiGpio(kPpidPower, false, 2u, shutdown);
        iceland_power_log("iceland-pogo: power off rc=%d\n", off);
        if (off || rc || (idle && !retry)) return;
        IOSleep(500);
        rearm = true;
    }
}

bool receiveKeyboard(PogoContext &ctx) {
    bool retry = true;
    const uint64_t start = nowMs();
    uint64_t nextWake = 0, nextRelease = 0;
    uint32_t handledPlugs = 0;
    unsigned wakeAttempts = 0, lightAttempts = 0;
    unsigned lightChange = 0, lightBase = 0, lightPlug = 0;
    uint64_t nextLight = start + 300;
    for (;;) {
        (void)drainRx(ctx);
        const uint64_t now = nowMs();
        const uint64_t elapsed = now - start;
        if (ctx.parser.plugFrames > handledPlugs && !ctx.parser.wakeAcks && !ctx.parser.heartbeats &&
            wakeAttempts < 3u && now >= nextWake) {
            handledPlugs = ctx.parser.plugFrames;
            ++wakeAttempts;
            if (!notifyAwake(ctx)) {
                retry = false;
                break;
            }
            nextWake = now + 100u;
            continue;
        }
        Parser &p = ctx.parser;
        if (lightPlug != p.plugFrames || lightChange != p.lightChange) {
            lightPlug = p.plugFrames;
            lightChange = p.lightChange;
            lightBase = p.lightAcks;
            lightAttempts = 0;
            nextLight = now + 50;
        }
        if ((p.wakeAcks || p.heartbeats || p.keyFrames || p.touchFrames) && p.lightAcks == lightBase &&
            lightAttempts < 3 && now >= nextLight && !p.inFrame && now - p.lastRx >= 3) {
            ++lightAttempts;
            nextLight = now + 400;
            // A busy half-duplex line must never disable the input path.
            (void)sendGeneral(ctx, 0x1c, p.lightLevel);
        }
        if (p.consumer || p.shortcut || p.brightness || p.toggleHeld || p.lightHeld) {
            if (now - p.lastMedia > 1600 || now - p.lastRx > 500)
                releaseMedia(p);
            else if (p.brightness && now >= p.nextRepeat) {
                iceland_backlight_step(p.brightness);
                p.nextRepeat = now + 135;
            }
        }
        if (p.held && (p.releasePending || now - p.lastRx > 500u) && now >= nextRelease) {
            const uint8_t released[8] = {};
            sendKeys(ctx.parser, released);
            nextRelease = now + 100u;
        }
        if (!ctx.parser.lastRx && elapsed >= 20000u) break;
        if (ctx.parser.lastRx && now - ctx.parser.lastRx > 2000u) break;
        IOSleep(1);
    }
    ctx.parser.pointer.release();
    releaseMedia(ctx.parser);
    if (ctx.parser.held) {
        const uint8_t released[8] = {};
        sendKeys(ctx.parser, released);
    }
    wr32(ctx.tlmmUart.va, 0u, 3u << 6);
    iceland_power_log("iceland-pogo: frames=%u crc=%u trailer=%u hidErrors=%u pointerErrors=%u\n",
                      ctx.parser.frames, ctx.parser.badCrc, ctx.parser.badTrailer, ctx.parser.rejected,
                      ctx.parser.pointer.errors);
    return retry;
}

void pogoWorker(void *, wait_result_t) {
    runKeyboard();
    thread_terminate(current_thread());
}

} // namespace

extern "C" void iceland_pogo_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("pogo-kbd", &mode, sizeof(mode)) || mode != 4u) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(pogoWorker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
