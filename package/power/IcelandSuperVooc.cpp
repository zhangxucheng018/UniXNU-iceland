// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Dual Southchip SC8547D SuperVOOC 2.0 Driver.
//
// Hardware topology verified directly from OPD2513 live.dts, gcc-canoe.ko, pinctrl-canoe.ko,
// and unstripped oplus_chg_v2.ko:
//   - Master SC8547D + VOOC PHY v5 @ I2C 0x6A on i2c@980000 (i2chub0_se0, gpio66/67 func=1,
//     GCC 0x52008 vote 0x580, IRQ gpio0)
//   - Slave  SC8547D               @ I2C 0x6A on i2c@890000 (qup2_se4, gpio208/209 func=1,
//     GCC 0x52010 vote 0x10f, IRQ gpio3)
//   - Device ID (reg 0x36): 0x4A (SC8547D), 0x49 (SC8547A/B)
//   - ADC block (regs 0x13..0x1C, 10 bytes, freeze via reg 0x11 bit 5):
//       IBUS = ((raw12) * 1875) / 1000 mA
//       VBUS = ((raw12) * 375)  / 100  mV
//       VAC  = (raw12) * 5             mV
//       VBAT = ((raw12) * 125)  / 100  mV
//       VOUT = ((raw12) * 125)  / 100  mV
//
// Phase B1 (active): Safe read-only I2C probe + live ADC telemetry + quiesce safety hook.
// Charge-pump switching (reg 0x07 bit 7) is NOT enabled in Phase B1.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "GeniI2c.h"
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void iceland_supervooc_probe(void);
void iceland_supervooc_quiesce(void);

struct IcelandSuperVoocTelemetry {
    uint8_t  probed;
    uint8_t  master_ok;
    uint8_t  slave_ok;
    uint8_t  master_id;
    uint8_t  slave_id;
    uint8_t  master_r07;
    uint8_t  slave_r07;
    uint8_t  vooc_ctrl;
    uint8_t  vooc_int;
    uint8_t  active_mode; // 0=probe-only, 1=vooc-hs-ok, 2=single-cp, 3=dual-cp
    uint8_t  wcd_ok;
    uint8_t  wcd_en;
    uint8_t  wcd_sel0;
    uint8_t  hs_rx;
    uint8_t  hs_flag;
    int32_t  vbus_mv;
    int32_t  vbat_mv;
    int32_t  vac_mv;
    int32_t  vout_mv;
    int32_t  ibus_ma;
    int32_t  slave_ibus_ma;
};

int iceland_supervooc_get_telemetry(IcelandSuperVoocTelemetry *out);
}

namespace {
constexpr uint64_t kGccBase        = 0x00100000ULL;
constexpr uint64_t kTlmmBase       = 0x0f100000ULL; // Tile base (+0x100000 already included)
constexpr uint64_t kMasterSeBase   = 0x00980000ULL; // i2chub0_se0
constexpr uint64_t kSlaveSeBase    = 0x00890000ULL; // qup2_se4
constexpr uint64_t kWcdSeBase      = 0x00a8c000ULL; // qup1_se3 (WCD939x USBSS @ 0x0E)
constexpr uint8_t  kSc8547Addr     = 0x6au;
constexpr uint8_t  kWcd939xAddr    = 0x0eu;

// Verified GCC vote registers & masks from OPD2513 gcc-canoe.ko:
constexpr uint32_t kVoteHubOff     = 0x52008u;
constexpr uint32_t kVoteHubBits    = (1u << 7) | (1u << 8) | (1u << 10); // s_ahb | core | s0 = 0x580
constexpr uint32_t kVoteQup1Wcd    = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 25); // QUP1 + s3
constexpr uint32_t kVoteQup2Off    = 0x52010u;
constexpr uint32_t kVoteQup2Bits   = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 8); // 0x10f

// Verified GENI 400 kHz I2C timing (matching IcelandAudioProbe.cpp on SM8850P)
constexpr uint32_t kSclCounters    = (5u << 20) | (11u << 10) | 22u;
constexpr uint32_t kClkCfg         = (2u << 4) | 1u;

// Verified SC8547/SC8547D registers from OPD2513 oplus_chg_v2.ko:
constexpr uint8_t  kRegChgCtrl     = 0x07u; // 0x49: 0x80=en/0x00=dis; 0x4A: 0x83=en/0x03=dis
[[maybe_unused]] constexpr uint8_t kRegWdCtrl = 0x09u; // bits 2:0 watchdog
constexpr uint8_t  kRegAdcCtrl     = 0x11u; // bit 7 = ADC_EN (0x80), bit 5 = ADC_FREEZE (0x20)
constexpr uint8_t  kRegAdcStart    = 0x13u; // 10 bytes: IBUS, VBUS, VAC, VBAT, VOUT
constexpr uint8_t  kRegVooc21      = 0x21u; // VOOC PHY reset/mode: 0x31 -> 30ms -> 0x21 (reset: 0xc0)
constexpr uint8_t  kRegVooc22      = 0x22u; // VOOC PHY cfg: 0x00
constexpr uint8_t  kRegVoocCtrl    = 0x2bu; // 0x81 = send handshake, 0x00 = disable
constexpr uint8_t  kRegVoocTxHi    = 0x2cu;
constexpr uint8_t  kRegVoocTxLo    = 0x2du;
constexpr uint8_t  kRegVoocRxData  = 0x2eu; // Adapter RX byte
constexpr uint8_t  kRegVoocRxFlag  = 0x2fu; // bit 3 = RX_DONE, bit 1 = RX_ERR/TIMEOUT
constexpr uint8_t  kRegVoocIntMask = 0x30u; // 0x7f = mask all, 0x05 = active
constexpr uint8_t  kRegVoocPreHi   = 0x31u; // Predata high / int flag
constexpr uint8_t  kRegVoocPreLo   = 0x32u; // Predata low
constexpr uint8_t  kRegVoocTiming  = 0x33u; // 0xd1
constexpr uint8_t  kRegVoocCtrl2   = 0x34u; // 0x60
constexpr uint8_t  kRegDeviceId    = 0x36u; // 0x4A = SC8547D, 0x49 = SC8547A/B

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t len, Region &r) {
    IODeviceMemory *m = IODeviceMemory::withRange(phys, len);
    if (!m) return false;
    r.keep = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    m->release();
    r.va = r.keep ? static_cast<uintptr_t>(r.keep->getVirtualAddress()) : 0;
    return r.va != 0;
}

inline uint32_t rd32(uintptr_t b, uint32_t o) {
    return *reinterpret_cast<volatile uint32_t *>(b + o);
}

inline void wr32(uintptr_t b, uint32_t o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t geniRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void geniWr(void *ctx, uint32_t reg, uint32_t val) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, val); }

struct SuperVoocCtx {
    Region gccVote;
    Region se[3]; // 0 = Master (i2c@980000), 1 = Slave (i2c@890000), 2 = WCD939x (i2c@a8c000)
    GeniI2c bus[3];
    bool busReady[3] = { false, false, false };
    volatile uint32_t stopFlag = 0;
    IcelandSuperVoocTelemetry telem = {};
};

SuperVoocCtx *gSvooc = nullptr;
volatile uint32_t gSvoocStarted = 0;

void ensureClocks(SuperVoocCtx *s) {
    if (!s || !s->gccVote.va) return;
    const uint32_t want52008 = kVoteHubBits | kVoteQup1Wcd;
    const uint32_t vHub = rd32(s->gccVote.va, kVoteHubOff & 0xfffu);
    if ((vHub & want52008) != want52008) {
        wr32(s->gccVote.va, kVoteHubOff & 0xfffu, vHub | want52008);
    }
    const uint32_t vQup2 = rd32(s->gccVote.va, kVoteQup2Off & 0xfffu);
    if ((vQup2 & kVoteQup2Bits) != kVoteQup2Bits) {
        wr32(s->gccVote.va, kVoteQup2Off & 0xfffu, vQup2 | kVoteQup2Bits);
    }
}

void reinitBus(SuperVoocCtx *s, unsigned idx) {
    if (!s || idx > 2u || !s->se[idx].va) return;
    ensureClocks(s);
    GeniIo io = { geniRd, geniWr, reinterpret_cast<void *>(s->se[idx].va) };
    wr32(s->se[idx].va, GENI_IF_DISABLE, 0u);
    wr32(s->se[idx].va, GENI_CLK_CFG, kClkCfg);
    wr32(s->se[idx].va, GENI_SCL_COUNTERS, kSclCounters);
    uint32_t cfg = 0;
    const uint8_t addr = (idx == 2u) ? kWcd939xAddr : kSc8547Addr;
    (void)geni_i2c_prepare(&s->bus[idx], &io, addr, &cfg);
}

int i2cWait(GeniI2c *g) {
    for (unsigned t = 0; t < 2000u; ++t) {
        int r = geni_i2c_poll(g);
        if (r == GeniDone) return 0;
        if (r == GeniFailed) return -1;
        IODelay(20);
    }
    geni_i2c_timeout(g);
    return -1;
}

int scReadByte(SuperVoocCtx *s, unsigned idx, uint8_t reg, uint8_t *out) {
    if (!s || idx > 2u || !s->busReady[idx] || !out) return -1;
    ensureClocks(s);
    GeniI2c *g = &s->bus[idx];
    const uint8_t addr = (idx == 2u) ? kWcd939xAddr : kSc8547Addr;
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        g->address = addr;
        if (geni_i2c_start_read(g, reg) == 0 && i2cWait(g) == 0) {
            *out = g->data;
            return 0;
        }
        reinitBus(s, idx);
    }
    return -1;
}

int scWriteByte(SuperVoocCtx *s, unsigned idx, uint8_t reg, uint8_t val) {
    if (!s || idx > 2u || !s->busReady[idx]) return -1;
    ensureClocks(s);
    GeniI2c *g = &s->bus[idx];
    const uint8_t addr = (idx == 2u) ? kWcd939xAddr : kSc8547Addr;
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        g->address = addr;
        if (geni_i2c_start_write(g, reg, val) == 0 && i2cWait(g) == 0) {
            return 0;
        }
        reinitBus(s, idx);
    }
    return -1;
}

int scUpdateBits(SuperVoocCtx *s, unsigned idx, uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t cur = 0;
    if (scReadByte(s, idx, reg, &cur) != 0) return -1;
    uint8_t next = static_cast<uint8_t>((cur & ~mask) | (val & mask));
    if (next == cur) return 0;
    return scWriteByte(s, idx, reg, next);
}

int scReadBlock(SuperVoocCtx *s, unsigned idx, uint8_t reg, uint8_t *buf, uint32_t len) {
    if (!s || idx > 1u || !s->busReady[idx] || !buf || len == 0u) return -1;
    ensureClocks(s);
    GeniI2c *g = &s->bus[idx];
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        g->address = kSc8547Addr;
        if (geni_i2c_start_read_buffer(g, &reg, 1u, buf, len) == 0 && i2cWait(g) == 0) {
            return 0;
        }
        reinitBus(s, idx);
    }
    return -1;
}

bool readAdcSnapshot(SuperVoocCtx *s, unsigned idx, int32_t *ibusMa, int32_t *vbusMv,
                     int32_t *vacMv, int32_t *vbatMv, int32_t *voutMv) {
    uint8_t raw[10] = {};
    // Freeze ADC latch (reg 0x11 bit 5 = 0x20), read 10 bytes from 0x13, then unfreeze.
    (void)scUpdateBits(s, idx, kRegAdcCtrl, 0x20u, 0x20u);
    int rc = scReadBlock(s, idx, kRegAdcStart, raw, sizeof(raw));
    (void)scUpdateBits(s, idx, kRegAdcCtrl, 0x20u, 0x00u);
    if (rc != 0) return false;

    const uint32_t rIbus = (static_cast<uint32_t>(raw[0] & 0x0fu) << 8) | raw[1];
    const uint32_t rVbus = (static_cast<uint32_t>(raw[2] & 0x0fu) << 8) | raw[3];
    const uint32_t rVac  = (static_cast<uint32_t>(raw[4] & 0x0fu) << 8) | raw[5];
    const uint32_t rVbat = (static_cast<uint32_t>(raw[6] & 0x0fu) << 8) | raw[7];
    const uint32_t rVout = (static_cast<uint32_t>(raw[8] & 0x0fu) << 8) | raw[9];

    if (ibusMa) *ibusMa = static_cast<int32_t>((rIbus * 1875u) / 1000u);
    if (vbusMv) *vbusMv = static_cast<int32_t>((rVbus * 375u)  / 100u);
    if (vacMv)  *vacMv  = static_cast<int32_t>(rVac * 5u);
    if (vbatMv) *vbatMv = static_cast<int32_t>((rVbat * 125u)  / 100u);
    if (voutMv) *voutMv = static_cast<int32_t>((rVout * 125u)  / 100u);
    return true;
}

bool initHardware(SuperVoocCtx *s) {
    Region gccHubHalt, gccHubS0, gccQup2S4, gccQup1S3;
    if (!mapRegion(kGccBase + 0x52000ULL, 0x1000, s->gccVote) ||
        !mapRegion(kGccBase + 0x23000ULL, 0x1000, gccHubHalt) ||
        !mapRegion(kGccBase + 0x17000ULL, 0x1000, gccHubS0) ||
        !mapRegion(kGccBase + 0x1e000ULL, 0x1000, gccQup2S4) ||
        !mapRegion(kGccBase + 0x18000ULL, 0x1000, gccQup1S3) ||
        !mapRegion(kMasterSeBase, 0x4000, s->se[0]) ||
        !mapRegion(kSlaveSeBase,  0x4000, s->se[1]) ||
        !mapRegion(kWcdSeBase,    0x4000, s->se[2])) {
        iceland_power_log("[svooc] MMIO map failed\n");
        return false;
    }

    ensureClocks(s);

    bool clkOk[3] = { false, false, false };
    for (unsigned t = 0; t < 200u && !(clkOk[0] && clkOk[1] && clkOk[2]); ++t) {
        if (!clkOk[0]) {
            uint32_t h0 = rd32(gccHubHalt.va, 0x000u) | rd32(gccHubHalt.va, 0x004u) |
                          rd32(gccHubS0.va,   0x004u);
            if ((h0 & (1u << 31)) == 0u) clkOk[0] = true;
        }
        if (!clkOk[1]) {
            uint32_t h1 = rd32(gccHubHalt.va, 0x298u) | rd32(gccHubHalt.va, 0x29cu) |
                          rd32(gccHubHalt.va, 0x2a0u) | rd32(gccHubHalt.va, 0x2b4u) |
                          rd32(gccQup2S4.va,  0x4f4u);
            if ((h1 & (1u << 31)) == 0u) clkOk[1] = true;
        }
        if (!clkOk[2]) {
            uint32_t h2 = rd32(gccHubHalt.va, 0x140u) | rd32(gccHubHalt.va, 0x144u) |
                          rd32(gccHubHalt.va, 0x148u) | rd32(gccHubHalt.va, 0x15cu) |
                          rd32(gccQup1S3.va,  0x290u);
            if ((h2 & (1u << 31)) == 0u) clkOk[2] = true;
        }
        if (!(clkOk[0] && clkOk[1] && clkOk[2])) IODelay(20);
    }

    // Configure TLMM I2C pins: gpio66/67 (hub0_se0), gpio208/209 (qup2_se4), gpio44/45 (qup1_se3) — all func 1
    constexpr uint16_t kPins[6] = { 66u, 67u, 208u, 209u, 44u, 45u };
    for (unsigned i = 0; i < 6u; ++i) {
        Region pin;
        if (mapRegion(kTlmmBase + static_cast<uint64_t>(kPins[i]) * 0x1000ULL, 0x1000, pin)) {
            wr32(pin.va, 0u, (1u << 2) | 3u);
        }
    }

    uint32_t cfg[3] = { 0, 0, 0 };
    for (unsigned b = 0; b < 3u; ++b) {
        if (!clkOk[b]) continue;
        GeniIo io = { geniRd, geniWr, reinterpret_cast<void *>(s->se[b].va) };
        // Clear GENI_IF_DISABLE (0x64) in case bootloader left the SE interface disabled (e.g. i2c@a8c000 WCD939x).
        wr32(s->se[b].va, GENI_IF_DISABLE, 0u);
        wr32(s->se[b].va, GENI_CLK_CFG, kClkCfg);
        wr32(s->se[b].va, GENI_SCL_COUNTERS, kSclCounters);
        const uint8_t addr = (b == 2u) ? kWcd939xAddr : kSc8547Addr;
        if (geni_i2c_prepare(&s->bus[b], &io, addr, &cfg[b]) == 0) {
            s->busReady[b] = true;
        }
    }

    iceland_power_log("[svooc] buses clk=(%u,%u,%u) ready=(%u,%u,%u) cfg=(0x%x,0x%x,0x%x)\n",
                      clkOk[0] ? 1u : 0u, clkOk[1] ? 1u : 0u, clkOk[2] ? 1u : 0u,
                      s->busReady[0] ? 1u : 0u, s->busReady[1] ? 1u : 0u, s->busReady[2] ? 1u : 0u,
                      cfg[0], cfg[1], cfg[2]);
    return s->busReady[0] || s->busReady[1];
}

void runVoocHandshakeProbe(SuperVoocCtx *s, bool flipWcd, uint8_t *outRx, uint8_t *outFlag) {
    uint8_t origEn = 0, origSel0 = 0;
    bool wcdFlipped = false;
    if (flipWcd && s->telem.wcd_ok) {
        if (scWriteByte(s, 2u, 0x00u, 0x04u) == 0 &&
            scReadByte(s, 2u, 0x03u, &origEn) == 0 &&
            scReadByte(s, 2u, 0x04u, &origSel0) == 0) {
            // Switch WCD939x DNL/DPR from USB (1/1) to alternate path (0/0 = L/R -> VOOC PHY)
            (void)scWriteByte(s, 2u, 0x04u, static_cast<uint8_t>(origSel0 & ~0x0cu));
            (void)scWriteByte(s, 2u, 0x03u, static_cast<uint8_t>(origEn | 0x98u));
            wcdFlipped = true;
            IOSleep(15);
        }
    }

    (void)scWriteByte(s, 0u, kRegVoocPreHi, 0x00u);
    (void)scWriteByte(s, 0u, kRegVoocPreLo, 0x00u);
    (void)scUpdateBits(s, 0u, kRegVoocCtrl2, 0x60u, 0x60u);
    (void)scWriteByte(s, 0u, kRegVooc21, 0x31u);
    IOSleep(30);
    (void)scWriteByte(s, 0u, kRegVooc21, 0x21u);
    (void)scWriteByte(s, 0u, kRegVooc22, 0x00u);
    (void)scWriteByte(s, 0u, kRegVoocTiming, 0xd1u);
    (void)scWriteByte(s, 0u, kRegVoocTxHi, 0x00u);
    (void)scWriteByte(s, 0u, kRegVoocTxLo, 0x00u);
    (void)scWriteByte(s, 0u, kRegVoocIntMask, 0x05u);
    (void)scWriteByte(s, 0u, kRegVoocCtrl, 0x81u); // Send VOOC handshake!

    uint8_t firstRx = 0, firstFlag = 0;
    uint32_t rxHits = 0;
    for (unsigned p = 0; p < 125u; ++p) {
        IOSleep(2);
        uint8_t rx = 0, fl = 0;
        if (scReadByte(s, 0u, kRegVoocRxData, &rx) == 0 &&
            scReadByte(s, 0u, kRegVoocRxFlag, &fl) == 0) {
            if (rx != 0u || (fl & 0x0au) != 0u) {
                if (rxHits == 0u) { firstRx = rx; firstFlag = fl; }
                rxHits++;
                iceland_power_log("[svooc] hs-probe(wcd=%u) t=%ums rx=0x%02x flag=0x%02x\n",
                                  wcdFlipped ? 1u : 0u, (p + 1u) * 2u, rx, fl);
                if (rxHits >= 4u) break;
            }
        }
    }
    (void)scWriteByte(s, 0u, kRegVoocCtrl, 0x00u);
    (void)scWriteByte(s, 0u, kRegVoocIntMask, 0x7fu);
    (void)scWriteByte(s, 0u, kRegVooc21, 0xc0u);
    if (wcdFlipped) {
        (void)scWriteByte(s, 2u, 0x00u, 0x04u);
        (void)scWriteByte(s, 2u, 0x04u, origSel0);
        (void)scWriteByte(s, 2u, 0x03u, origEn);
    }
    if (outRx) *outRx = firstRx;
    if (outFlag) *outFlag = firstFlag;
    iceland_power_log("[svooc] hs-probe(wcd=%u) done hits=%u first_rx=0x%02x first_flag=0x%02x\n",
                      wcdFlipped ? 1u : 0u, rxHits, firstRx, firstFlag);
}

void superVoocWorker(void *, wait_result_t) {
    // Wait 3s after boot so verbose boot / display / Wi-Fi stay 100% uncontended.
    IOSleep(3000);

    SuperVoocCtx *s = new SuperVoocCtx();
    if (!s) return;
    gSvooc = s;

    if (!initHardware(s)) {
        s->telem.probed = 1u;
        return;
    }

    uint8_t mId = 0, sId = 0;
    bool mOk = (s->busReady[0] && scReadByte(s, 0u, kRegDeviceId, &mId) == 0 && (mId == 0x4au || mId == 0x49u));
    bool sOk = (s->busReady[1] && scReadByte(s, 1u, kRegDeviceId, &sId) == 0 && (sId == 0x4au || sId == 0x49u));

    // Probe WCD939x USBSS (i2c@a8c000, addr 0x0E) page 4 regs 0x03 (ENABLE) & 0x04 (SELECT0)
    uint8_t wEn = 0, wSel0 = 0;
    bool wOk = (s->busReady[2] && scWriteByte(s, 2u, 0x00u, 0x04u) == 0 &&
                scReadByte(s, 2u, 0x03u, &wEn) == 0 && scReadByte(s, 2u, 0x04u, &wSel0) == 0);

    s->telem.probed    = 1u;
    s->telem.master_ok = mOk ? 1u : 0u;
    s->telem.slave_ok  = sOk ? 1u : 0u;
    s->telem.master_id = mId;
    s->telem.slave_id  = sId;
    s->telem.wcd_ok    = wOk ? 1u : 0u;
    s->telem.wcd_en    = wEn;
    s->telem.wcd_sel0  = wSel0;
    s->telem.active_mode = 0u;

    iceland_power_log("[svooc] wcd939x ok=%u en=0x%02x sel0=0x%02x\n",
                      wOk ? 1u : 0u, wEn, wSel0);

    if (mOk) {
        // Enable ADC only (reg 0x11 bit 7 = 0x80) — zero charge-pump switching!
        (void)scUpdateBits(s, 0u, kRegAdcCtrl, 0x80u, 0x80u);
    }
    if (sOk) {
        (void)scUpdateBits(s, 1u, kRegAdcCtrl, 0x80u, 0x80u);
    }
    if (mOk || sOk) IOSleep(40); // Let ADC complete first conversion

    uint32_t sampleCount = 0;
    uint32_t lastProbeSample = 0;
    bool prevOnline = false;
    while (!__atomic_load_n(&s->stopFlag, __ATOMIC_ACQUIRE)) {
        if (mOk) {
            uint8_t r07 = 0, r2b = 0, r2f = 0;
            (void)scReadByte(s, 0u, kRegChgCtrl, &r07);
            (void)scReadByte(s, 0u, kRegVoocCtrl, &r2b);
            (void)scReadByte(s, 0u, kRegVoocRxFlag, &r2f);
            s->telem.master_r07 = r07;
            s->telem.vooc_ctrl  = r2b;
            s->telem.vooc_int   = r2f;
            int32_t ibus = 0, vbus = 0, vac = 0, vbat = 0, vout = 0;
            if (readAdcSnapshot(s, 0u, &ibus, &vbus, &vac, &vbat, &vout)) {
                s->telem.ibus_ma = ibus;
                s->telem.vbus_mv = vbus;
                s->telem.vac_mv  = vac;
                s->telem.vbat_mv = vbat;
                s->telem.vout_mv = vout;
            }

            const bool online = (s->telem.vbus_mv > 4200);
            if (!online) {
                prevOnline = false;
            } else {
                // Re-probe on new plug-in OR every 10 samples (~20s) until we capture a valid VOOC RX byte.
                const bool plugEvent = !prevOnline;
                prevOnline = true;
                if (s->telem.hs_rx == 0u &&
                    (plugEvent || (sampleCount >= 2u && (sampleCount - lastProbeSample) >= 10u))) {
                    lastProbeSample = sampleCount;
                    uint8_t rx = 0, fl = 0;
                    runVoocHandshakeProbe(s, false, &rx, &fl);
                    if (rx == 0u && s->telem.wcd_ok) {
                        runVoocHandshakeProbe(s, true, &rx, &fl);
                    }
                    s->telem.hs_rx = rx;
                    s->telem.hs_flag = fl;
                    s->telem.active_mode = (rx != 0u) ? 1u : 0u;
                }
            }
        }
        if (sOk) {
            uint8_t sr07 = 0;
            (void)scReadByte(s, 1u, kRegChgCtrl, &sr07);
            s->telem.slave_r07 = sr07;
            int32_t sIbus = 0;
            if (readAdcSnapshot(s, 1u, &sIbus, nullptr, nullptr, nullptr, nullptr)) {
                s->telem.slave_ibus_ma = sIbus;
            }
        }

        if (sampleCount == 0u || (sampleCount % 15u) == 0u) {
            iceland_power_log("[svooc] master=0x%02x(%u) slave=0x%02x(%u) vbus=%dmV vac=%dmV vbat=%dmV vout=%dmV ibus=%dmA+%dmA r07=(0x%02x,0x%02x) r2b=0x%02x r31=0x%02x\n",
                              s->telem.master_id, s->telem.master_ok,
                              s->telem.slave_id, s->telem.slave_ok,
                              s->telem.vbus_mv, s->telem.vac_mv,
                              s->telem.vbat_mv, s->telem.vout_mv,
                              s->telem.ibus_ma, s->telem.slave_ibus_ma,
                              s->telem.master_r07, s->telem.slave_r07,
                              s->telem.vooc_ctrl, s->telem.vooc_int);
        }
        sampleCount++;

        // Low-overhead polling: 2s when plugged in, 5s on battery
        IOSleep((s->telem.vbus_mv > 3500) ? 2000u : 5000u);
    }
}
}  // namespace

extern "C" int iceland_supervooc_get_telemetry(IcelandSuperVoocTelemetry *out) {
    if (!out || !gSvooc || !gSvooc->telem.probed) return -1;
    *out = gSvooc->telem;
    return 0;
}

extern "C" void iceland_supervooc_quiesce(void) {
    SuperVoocCtx *s = gSvooc;
    if (!s) return;
    __atomic_store_n(&s->stopFlag, 1u, __ATOMIC_RELEASE);
    // Safety guarantee: ensure both SC8547D charge pumps & VOOC PHY are disabled before reboot/poweroff.
    if (s->telem.master_ok) {
        (void)scWriteByte(s, 0u, kRegChgCtrl, (s->telem.master_id == 0x4au) ? 0x03u : 0x00u);
        (void)scWriteByte(s, 0u, kRegVoocCtrl, 0x00u);
        (void)scWriteByte(s, 0u, kRegVoocIntMask, 0x7fu);
    }
    if (s->telem.slave_ok) {
        (void)scWriteByte(s, 1u, kRegChgCtrl, (s->telem.slave_id == 0x4au) ? 0x04u : 0x00u);
    }
}

extern "C" void iceland_supervooc_probe(void) {
    uint32_t svoocArg = 1u;
    (void)PE_parse_boot_argn("svooc", &svoocArg, sizeof(svoocArg));
    if (svoocArg == 0u) return;
    if (__atomic_exchange_n(&gSvoocStarted, 1u, __ATOMIC_ACQ_REL)) return;

    thread_t th = nullptr;
    if (kernel_thread_start(superVoocWorker, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    }
}
