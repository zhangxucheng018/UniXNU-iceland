// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Wi-Fi (PCIe0 RC @ 0x1c00000 + Peach WCN786x 17cb:110e) Driver.
// Verified SM8850P OPD2513 live DT & gcc-kaanapali.c constants:
//   PARF 0x01c00000 (0x3000), PHY 0x01c06000 (0x2000), DM_CORE 0x400000000, ELBI 0x400000f20, iATU 0x410000000,
//   MMIO window 0x40300000 (0x3d00000), SMMU SID 0x1400/0x1401.
//   TLMM (0x0f000000): PERST#=GPIO 102, CLKREQ#=GPIO 103 (func 1), WAKE#=GPIO 104,
//                      WLAN_EN=GPIO 16, SW_CTRL=GPIO 18 (func 1), WLAN_SW_CTRL=GPIO 19 (func 1).
//   GCC (0x00100000): vote 0x52008 bits 0..4 (slv_axi/mstr_axi/cfg_ahb/aux/pipe), 0x52000 bit 12 (aggre_noc),
//                     GDSC 0x6b004, BCR 0x6b000, PHY BCR 0x6c01c, PHY_COM BCR 0x6f000.
// Boot args: wifi=1 (read-only survey), wifi=2 (WLAN_EN + clocks/GDSC + PHY + PARF + LTSSM + WCN786x 17cb:110e enum).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
volatile uint32_t native_wifi_stats[24] = {};
}

namespace {
constexpr uint64_t kGcc      = 0x00100000ULL;
constexpr uint64_t kTlmm     = 0x0f100000ULL;
constexpr uint64_t kParf     = 0x01c00000ULL;
constexpr uint64_t kPhy      = 0x01c06000ULL;
constexpr uint64_t kDmCore   = 0x400000000ULL;
constexpr uint64_t kIatu     = 0x410000000ULL;
constexpr uint64_t kMmioBase = 0x40300000ULL;

constexpr uint32_t kGpioWlanEn  = 16u;
constexpr uint32_t kGpioSwCtrl  = 18u;
constexpr uint32_t kGpioWlanSw  = 19u;
constexpr uint32_t kGpioPerst   = 102u;
constexpr uint32_t kGpioClkReq  = 103u;

constexpr uint32_t kVotePcie0Off   = 0x52008u;
constexpr uint32_t kVotePcie0Bits  = 0x7fu;       // slv_axi(0), mstr_axi(1), cfg_ahb(2), aux(3), pipe(4), slv_q2a_axi(5), cnoc_sf(6)
constexpr uint32_t kVoteAggreOff   = 0x52000u;
constexpr uint32_t kVoteAggreBit   = (1u << 12) | (1u << 22); // aggre_noc_pcie_axi + pcie_0_phy_rchng
constexpr uint32_t kVotePhyAuxOff  = 0x52018u;
constexpr uint32_t kVotePhyAuxBit  = (1u << 31);  // gcc_pcie_0_phy_aux_clk
constexpr uint32_t kPcie0GdscOff   = 0x6b004u;
constexpr uint32_t kPcie0PhyGdscOff = 0x6c000u;
constexpr uint32_t kPcie0Q2aHalt   = 0x6b01cu;
constexpr uint32_t kPcie0SlvHalt   = 0x6b020u;
constexpr uint32_t kPcie0MstrHalt  = 0x6b030u;
constexpr uint32_t kPcie0CfgHalt   = 0x6b040u;
constexpr uint32_t kPcie0AuxHalt   = 0x6b044u;
constexpr uint32_t kPcie0PipeHalt  = 0x6b064u;
constexpr uint32_t kPcie0PipeMux   = 0x6b090u;

// PARF offsets (Qualcomm DWC PCIe)
constexpr uint32_t kParfLtssm      = 0x01b0u;
constexpr uint32_t kParfDeviceType = 0x1000u;

// DWC Port Logic / iATU
constexpr uint32_t kDbiVendorId    = 0x0000u;
constexpr uint32_t kDbiLinkStatus  = 0x0080u;
constexpr uint32_t kDbiDebug0      = 0x0728u;
constexpr uint32_t kDbiDebug1      = 0x072cu;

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

uint32_t readGpioPair(uint32_t gpio) {
    Region r;
    if (!mapRegion(kTlmm + (uint64_t)gpio * 0x1000ULL, 0x1000, r)) return 0xffffffffu;
    return (rd32(r.va, 4u) & 3u) | ((rd32(r.va, 0u) & 0x3ffu) << 8);
}

void writeGpioOut(uint32_t gpio, bool high) {
    Region r;
    if (!mapRegion(kTlmm + (uint64_t)gpio * 0x1000ULL, 0x1000, r)) return;
    wr32(r.va, 0u, (1u << 9));        // output enable, func=0 (GPIO)
    wr32(r.va, 4u, high ? 2u : 0u);
}

void setGpioFunc(uint32_t gpio, uint32_t func, uint32_t pullBits) {
    Region r;
    if (!mapRegion(kTlmm + (uint64_t)gpio * 0x1000ULL, 0x1000, r)) return;
    wr32(r.va, 0u, ((func & 0xfu) << 2) | (pullBits & 3u));
}

void wifiWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(3000);
    IOLog("iceland-wifi: starting SM8850P PCIe0 + Peach WCN786x (17cb:110e) probe (mode=%u)\n", mode);

    Region gccVote, gccPcie;
    if (!mapRegion(kGcc + 0x52000ULL, 0x1000, gccVote) ||
        !mapRegion(kGcc + 0x6b000ULL, 0x2000, gccPcie)) {
        native_wifi_stats[0] = 0xffffffffu;
        IOLog("iceland-wifi: GCC map failed\n");
        thread_terminate(current_thread());
        return;
    }

    const uint32_t v0 = rd32(gccVote.va, kVotePcie0Off & 0xfffu);
    const uint32_t va = rd32(gccVote.va, kVoteAggreOff & 0xfffu);
    const uint32_t gdsc = rd32(gccPcie.va, kPcie0GdscOff & 0xfffu);
    const uint32_t slvH = rd32(gccPcie.va, kPcie0SlvHalt & 0xfffu);
    const uint32_t cfgH = rd32(gccPcie.va, kPcie0CfgHalt & 0xfffu);
    const uint32_t auxH = rd32(gccPcie.va, kPcie0AuxHalt & 0xfffu);
    const uint32_t gWlan = readGpioPair(kGpioWlanEn);
    const uint32_t gPerst = readGpioPair(kGpioPerst);
    const uint32_t gClkReq = readGpioPair(kGpioClkReq);

    native_wifi_stats[0] = 1u;
    native_wifi_stats[1] = v0;
    native_wifi_stats[2] = va;
    native_wifi_stats[3] = gdsc;
    native_wifi_stats[5] = (gWlan & 0xffu) | ((gPerst & 0xffu) << 8) | ((gClkReq & 0xffu) << 16);

    IOLog("iceland-wifi: stage1 vote08=0x%08x vote00=0x%08x gdsc=0x%08x halts=(%08x,%08x,%08x) wlan16=0x%x perst102=0x%x clkreq103=0x%x\n",
          v0, va, gdsc, slvH, cfgH, auxH, gWlan, gPerst, gClkReq);
    if (mode < 2u) {
        thread_terminate(current_thread());
        return;
    }

    // Stage 2: Assert WLAN_EN (GPIO 16), configure CLKREQ# (GPIO 103 func 1), enable PCIe0 GDSC + clocks
    writeGpioOut(kGpioPerst, false);  // hold PERST# low during power-up
    setGpioFunc(kGpioClkReq, 1u, 3u); // pcie0_clk_req_n pull-up
    setGpioFunc(kGpioSwCtrl, 1u, 0u); // wcn_sw_ctrl
    setGpioFunc(kGpioWlanSw, 1u, 0u); // wcn_sw
    writeGpioOut(kGpioWlanEn, true);  // power Peach WCN786x
    IOSleep(20);
    native_wifi_stats[0] = 10u;

    // Enable PCIe0 GDSC (0x6b004) & PCIe0 PHY GDSC (0x6c000) if collapsed
    auto enableGdsc = [&](uint32_t off) -> uint32_t {
        uint32_t regOff = off - 0x6b000u;
        uint32_t gv = rd32(gccPcie.va, regOff);
        if (!(gv & (1u << 31))) {
            wr32(gccPcie.va, regOff, gv & ~1u);
            for (unsigned t = 0; t < 200u; ++t) {
                gv = rd32(gccPcie.va, regOff);
                if (gv & (1u << 31)) break;
                IODelay(50);
            }
        }
        return gv;
    };
    const uint32_t g = enableGdsc(kPcie0GdscOff);
    const uint32_t gPhy = enableGdsc(kPcie0PhyGdscOff);
    native_wifi_stats[3] = g;
    native_wifi_stats[4] = gPhy;
    native_wifi_stats[0] = 11u;

    // Vote all PCIe0 clocks (including slv_q2a_axi, cnoc_pcie_sf_axi, phy_aux, phy_rchng)
    const uint32_t v18 = rd32(gccVote.va, kVotePhyAuxOff & 0xfffu);
    wr32(gccVote.va, kVoteAggreOff & 0xfffu, va | kVoteAggreBit);
    wr32(gccVote.va, kVotePcie0Off & 0xfffu, v0 | kVotePcie0Bits);
    wr32(gccVote.va, kVotePhyAuxOff & 0xfffu, v18 | kVotePhyAuxBit);
    bool clksOn = false;
    for (unsigned t = 0; t < 200u; ++t) {
        if (((rd32(gccPcie.va, kPcie0CfgHalt & 0xfffu) |
              rd32(gccPcie.va, kPcie0AuxHalt & 0xfffu) |
              rd32(gccPcie.va, kPcie0SlvHalt & 0xfffu) |
              rd32(gccPcie.va, kPcie0MstrHalt & 0xfffu) |
              rd32(gccPcie.va, kPcie0Q2aHalt & 0xfffu)) & (1u << 31)) == 0u) {
            clksOn = true;
            break;
        }
        IODelay(50);
    }
    const uint32_t pipeHalt = rd32(gccPcie.va, kPcie0PipeHalt & 0xfffu);
    const bool pipeOn = (pipeHalt & (1u << 31)) == 0u;
    native_wifi_stats[0] = 12u;
    IOLog("iceland-wifi: stage2 gdsc=0x%08x phyGdsc=0x%08x clksOn=%u pipeOn=%u pipeHalt=0x%08x pipeMux=0x%08x\n",
          g, gPhy, clksOn ? 1u : 0u, pipeOn ? 1u : 0u, pipeHalt, rd32(gccPcie.va, kPcie0PipeMux & 0xfffu));
    if (!(g & (1u << 31)) || !clksOn) {
        IOLog("iceland-wifi: PCIe0 GDSC or clocks not active; stopping safely before PARF/DBI access\n");
        thread_terminate(current_thread());
        return;
    }

    // Map PARF + PHY safely now that GDSC + cfg_ahb + aux + slv_axi + mstr_axi are confirmed active
    Region parf, phy, dmCore, iatu;
    if (!mapRegion(kParf, 0x3000, parf) || !mapRegion(kPhy, 0x2000, phy) ||
        !mapRegion(kDmCore, 0x2000, dmCore) || !mapRegion(kIatu, 0x1000, iatu)) {
        native_wifi_stats[0] = 0xfffffffeU;
        thread_terminate(current_thread());
        return;
    }

    const uint32_t parfLtssm = rd32(parf.va, kParfLtssm);
    const uint32_t phySt = (gPhy & (1u << 31)) ? rd32(phy.va, 0x414u) : 0xffffffffu;
    native_wifi_stats[6] = parfLtssm;
    native_wifi_stats[0] = 13u;
    if (!pipeOn) {
        IOLog("iceland-wifi: PARF ltssm=0x%08x phySt=0x%08x; pipe_clk halted, stopping safely before DM_CORE (0x400000000)\n",
              parfLtssm, phySt);
        thread_terminate(current_thread());
        return;
    }
    const uint32_t rcId = rd32(dmCore.va, kDbiVendorId);
    native_wifi_stats[7] = rcId;

    // Release PERST# (GPIO 102 high) and enable LTSSM in PARF
    writeGpioOut(kGpioPerst, true);
    IOSleep(20);
    wr32(parf.va, kParfDeviceType, 4u); // Root Complex
    wr32(parf.va, kParfLtssm, parfLtssm | (1u << 8));
    native_wifi_stats[0] = 15u;

    bool linkUp = false;
    uint32_t dbg0 = 0, dbg1 = 0, lnkSts = 0;
    for (unsigned ms = 0; ms < 250u; ++ms) {
        dbg0 = rd32(dmCore.va, kDbiDebug0);
        dbg1 = rd32(dmCore.va, kDbiDebug1);
        lnkSts = rd32(dmCore.va, kDbiLinkStatus);
        if ((dbg1 & (1u << 4)) && !(dbg1 & (1u << 29))) {
            linkUp = true;
            native_wifi_stats[16] = ms;
            break;
        }
        IOSleep(1);
    }
    native_wifi_stats[8]  = lnkSts;
    native_wifi_stats[13] = dbg0;
    native_wifi_stats[14] = dbg1;

    uint32_t epId = 0xffffffffu;
    if (linkUp) {
        native_wifi_stats[0] = 16u;
        // Program iATU outbound region 0 for Type 0 Cfg read of Bus 1 Dev 0 Fn 0 (WCN786x 17cb:110e)
        const uint64_t cfgCpu = kMmioBase;
        wr32(iatu.va, 0x0000u, 4u);                          // CTRL1: Type 0 Cfg
        wr32(iatu.va, 0x0008u, (uint32_t)cfgCpu);            // LWR_BASE_ADDR
        wr32(iatu.va, 0x000cu, (uint32_t)(cfgCpu >> 32));    // UPPER_BASE_ADDR
        wr32(iatu.va, 0x0010u, (uint32_t)(cfgCpu + 0xfffu)); // LIMIT_ADDR
        wr32(iatu.va, 0x0014u, 0x01000000u);                 // LWR_TARGET_ADDR (Bus 1)
        wr32(iatu.va, 0x0018u, 0u);
        wr32(iatu.va, 0x0004u, (1u << 31));                  // CTRL2: REGION_EN
        IOSleep(1);
        Region epCfg;
        if (mapRegion(cfgCpu, 0x1000, epCfg)) {
            epId = rd32(epCfg.va, 0u);
            native_wifi_stats[15] = epId;
            if ((epId & 0xffffu) == 0x17cbu) native_wifi_stats[0] = 17u;
        }
    }

    IOLog("iceland-wifi: DONE stg=%u rc=0x%08x phy=0x%08x link=%u dbg0=0x%08x dbg1=0x%08x lnk=0x%08x ep=0x%08x\n",
          (unsigned)native_wifi_stats[0], rcId, phySt, linkUp ? 1u : 0u, dbg0, dbg1, lnkSts, epId);
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void iceland_wifi_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("wifi", &mode, sizeof mode) || mode == 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(wifiWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), &th) == KERN_SUCCESS)
        thread_deallocate(th);
}
