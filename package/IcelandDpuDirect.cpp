// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850P (OPD2513 / iceland) DPU 13.0 zero-copy direct scanout via Display SMMU context bank.
// Ported cleanly from mzakamin-hub/UniXNU-iceland (bsd/dev/hakios_iceland_dpu.c) for IOKit linking.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool iceland_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride);
uint32_t iceland_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
bool iceland_dpu_flip(uint32_t iova);
bool iceland_dpu_flushed(void);
bool iceland_dpu_faulted(void);
uint32_t iceland_dpu_panel_iova(void);
bool iceland_dpu_refresh_probe(void);
bool iceland_dpu_refresh(uint32_t *frame, uint64_t *since_ns, uint32_t *since_q16);
}

namespace {
constexpr uint64_t kMdssPa     = 0x09800000ULL;
constexpr uint64_t kMdssSize   = 0x001c9000ULL;
constexpr uint32_t kCtl0Flush  = 0x20018u;
constexpr uint32_t kFlushBits  = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 18) | (1u << 17); // VIG0..3, CTL
constexpr uint32_t kRecAddr    = 0x4cu;
constexpr uint32_t kRecStride  = 0x5cu;
constexpr uint32_t kRecSize    = 0x14u;
constexpr uint32_t kRecXy      = 0x18u;
constexpr uint32_t kRec0[4]    = { 0x2d000u, 0x36000u, 0x3f000u, 0x48000u };

constexpr uint64_t kSmmuPa     = 0x15000000ULL;
constexpr uint32_t kDisplaySid = 0x800u;
constexpr uint32_t kFsrFault   = 0x1feu | (1u << 30) | (1u << 31);
constexpr uint32_t kSctlrOn    = (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | (1u << 0);
constexpr uint32_t kTcr32Bit   = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u;
constexpr uint32_t kTcrLpae    = (1u << 31) | (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8);
constexpr uint32_t kTcr2_40Bit = 2u | (7u << 15);
constexpr uint32_t kMair0      = 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24);
constexpr uint32_t kAsid       = 0x2du;
constexpr uint32_t kSlotBase   = 0x80000000u;
constexpr uint32_t kSlotBytes  = 32u << 20;
constexpr uint32_t kSlots      = 4u;

inline uint64_t leafEntry(uint64_t pa) {
    return (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) | (3ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

struct MapWin { IOMemoryMap *map = nullptr; uintptr_t va = 0; };

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz) {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    return w.va != 0;
}

inline uint32_t rd(uintptr_t b, uint32_t o) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}
inline void wr(uintptr_t b, uint32_t o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void cleanRange(uintptr_t va, size_t size) {
    for (uintptr_t l = va & ~63ULL; l < va + size; l += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(l) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct DpuState {
    MapWin mdss, gr0, gr1, cb, cb0;
    IOBufferMemoryDescriptor *ptBuf = nullptr;
    uintptr_t ptVa = 0;
    uint64_t ptPa = 0;
    uint32_t bank = 0, panel = 0, stride = 0, height = 0, flushMask = kFlushBits;
    uint32_t panelL3 = 0, faults = 0;
    bool live = false, va64 = false, tried = false;
    uint32_t found[8] = {};
    uint32_t ufs[4] = {};
} gDpu;

inline uint64_t *ptTable(uint32_t n) {
    return reinterpret_cast<uint64_t *>(gDpu.ptVa + (uintptr_t)n * 0x1000u);
}
inline uint64_t ptTablePa(uint32_t n) {
    return gDpu.ptPa + (uint64_t)n * 0x1000ULL;
}

void tlbAll() {
    wr(gDpu.cb.va, 0x618u, 0u);
    wr(gDpu.cb.va, 0x7f0u, 0u);
    for (int i = 0; i < 1000 && (rd(gDpu.cb.va, 0x7f4u) & 1u); ++i) IODelay(10);
}

bool pipesToPanel(bool wait) {
    for (unsigned p = 0; p < 4u; ++p) wr(gDpu.mdss.va, kRec0[p] + kRecAddr, gDpu.panel);
    wr(gDpu.mdss.va, kCtl0Flush, gDpu.flushMask);
    for (int i = 0; wait && i < 100; ++i) {
        if ((rd(gDpu.mdss.va, kCtl0Flush) & gDpu.flushMask) == 0u) return true;
        IODelay(500);
    }
    return (rd(gDpu.mdss.va, kCtl0Flush) & gDpu.flushMask) == 0u;
}

void bankBack() {
    wr(gDpu.cb.va, 0x0u, gDpu.found[6]);
    tlbAll();
    wr(gDpu.cb.va, 0x58u, rd(gDpu.cb.va, 0x58u));
    wr(gDpu.cb.va, 0x20u, gDpu.found[1]);
    wr(gDpu.cb.va, 0x24u, gDpu.found[2]);
    wr(gDpu.cb.va, 0x30u, gDpu.found[3]);
    wr(gDpu.cb.va, 0x38u, gDpu.found[4]);
    wr(gDpu.cb.va, 0x3cu, gDpu.found[5]);
    if (gDpu.va64) wr(gDpu.cb.va, 0x10u, gDpu.found[0]);
}
}  // namespace

extern "C" bool iceland_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride) {
    uint32_t on = 0;
    if (!PE_parse_boot_argn("dpu-direct", &on, sizeof on) || on != 1u || gDpu.live || gDpu.tried) return false;
    gDpu.tried = true;
    if (panel_pa != 0xfc800000ULL || width != 3392u || height != 2400u || stride != 13568u) {
        iceland_power_log("icedpu: panel mismatch (%#llx %ux%u stride=%u): off\n",
                          (unsigned long long)panel_pa, width, height, stride);
        return false;
    }
    if (!mapMmio(gDpu.mdss, kMdssPa, kMdssSize) || !mapMmio(gDpu.gr0, kSmmuPa, 0x1000ULL)) {
        iceland_power_log("icedpu: REFUSED: MDSS/SMMU map failed\n");
        return false;
    }
    gDpu.panel = (uint32_t)panel_pa;
    gDpu.stride = stride;
    gDpu.height = height;
    gDpu.flushMask = kFlushBits;

    for (unsigned p = 0; p < 4u; ++p) {
        const uint32_t r = kRec0[p];
        if (rd(gDpu.mdss.va, r + kRecAddr) != gDpu.panel ||
            (rd(gDpu.mdss.va, r + kRecStride) & 0xffffu) != stride ||
            rd(gDpu.mdss.va, r + kRecSize) != ((height << 16) | (width / 4u)) ||
            rd(gDpu.mdss.va, r + kRecXy) != p * (width / 4u)) {
            iceland_power_log("icedpu: REFUSED: VIG%u mismatch (addr=%08x stride=%08x)\n",
                              p, rd(gDpu.mdss.va, r + kRecAddr), rd(gDpu.mdss.va, r + kRecStride));
            return false;
        }
    }

    const uint32_t id0 = rd(gDpu.gr0.va, 0x20u);
    const uint32_t id1 = rd(gDpu.gr0.va, 0x24u);
    const uint32_t nsmr = id0 & 0xffu;
    const uint32_t ncb = id1 & 0xffu;
    const uint32_t page = (id1 & (1u << 31)) ? 0x10000u : 0x1000u;
    const uint32_t numpage = 1u << (((id1 >> 28) & 7u) + 1u);

    uint32_t smrN = ~0u, s2cr = 0;
    for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
        const uint32_t smr = rd(gDpu.gr0.va, 0x800u + 4u * i);
        if ((smr >> 31) && (((kDisplaySid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            if (smrN != ~0u) {
                iceland_power_log("icedpu: REFUSED: multiple SMRs (%u, %u)\n", smrN, i);
                return false;
            }
            smrN = i;
            s2cr = rd(gDpu.gr0.va, 0xc00u + 4u * i);
        }
    }
    if (smrN == ~0u || ((s2cr >> 16) & 3u) != 0u || (s2cr & 0xffu) >= ncb) {
        iceland_power_log("icedpu: REFUSED: no display route (SMR=%d S2CR=%08x)\n", (int)smrN, s2cr);
        return false;
    }
    gDpu.bank = s2cr & 0xffu;
    if (!mapMmio(gDpu.gr1, kSmmuPa + page, 0x1000ULL) ||
        !mapMmio(gDpu.cb, kSmmuPa + (uint64_t)(numpage + gDpu.bank) * page, 0x1000ULL)) {
        iceland_power_log("icedpu: REFUSED: bank %u map failed\n", gDpu.bank);
        return false;
    }
    const uint32_t s2cr0 = rd(gDpu.gr0.va, 0xc00u);
    if (((s2cr0 >> 16) & 3u) == 0u && (s2cr0 & 0xffu) < ncb && (s2cr0 & 0xffu) != gDpu.bank) {
        (void)mapMmio(gDpu.cb0, kSmmuPa + (uint64_t)(numpage + (s2cr0 & 0xffu)) * page, 0x1000ULL);
    }

    const uint32_t cbar = rd(gDpu.gr1.va, 4u * gDpu.bank);
    gDpu.va64 = (rd(gDpu.gr1.va, 0x800u + 4u * gDpu.bank) & 1u) != 0u;
    gDpu.found[0] = rd(gDpu.cb.va, 0x10u);
    gDpu.found[1] = rd(gDpu.cb.va, 0x20u);
    gDpu.found[2] = rd(gDpu.cb.va, 0x24u);
    gDpu.found[3] = rd(gDpu.cb.va, 0x30u);
    gDpu.found[4] = rd(gDpu.cb.va, 0x38u);
    gDpu.found[5] = rd(gDpu.cb.va, 0x3cu);
    gDpu.found[6] = rd(gDpu.cb.va, 0x00u);
    gDpu.found[7] = rd(gDpu.cb.va, 0x04u);

    if (((cbar >> 16) & 3u) != 1u || (gDpu.found[6] & 1u)) {
        iceland_power_log("icedpu: REFUSED: bank %u not stage1-off (CBAR=%08x SCTLR=%08x)\n",
                          gDpu.bank, cbar, gDpu.found[6]);
        return false;
    }

    const uint64_t panelBytes = (uint64_t)stride * height;
    gDpu.panelL3 = (uint32_t)((((gDpu.panel & 0x1fffffu) + panelBytes) + 0x1fffffu) >> 21);
    const uint32_t slotL3 = kSlots * (kSlotBytes >> 21);
    const uint32_t nPages = 3u + slotL3 + gDpu.panelL3;
    const size_t totalBytes = (size_t)nPages * 0x1000u;

    gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
        totalBytes, 0x000000fffffff000ULL);
    if (!gDpu.ptBuf || gDpu.ptBuf->prepare() != kIOReturnSuccess) {
        iceland_power_log("icedpu: REFUSED: page table alloc failed (%u pages)\n", nPages);
        return false;
    }
    IOByteCount segLen = 0;
    gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
    if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes) {
        iceland_power_log("icedpu: REFUSED: page table non-contiguous (seg=%llu < %zu)\n",
                          (unsigned long long)segLen, totalBytes);
        return false;
    }
    memset(reinterpret_cast<void *>(gDpu.ptVa), 0, totalBytes);

    ptTable(0)[kSlotBase >> 30] = ptTablePa(1) | 3ULL;
    ptTable(0)[gDpu.panel >> 30] = ptTablePa(2) | 3ULL;
    for (uint32_t k = 0; k < slotL3; ++k) {
        ptTable(1)[((kSlotBase >> 21) & 0x1ffu) + k] = ptTablePa(3u + k) | 3ULL;
    }
    for (uint32_t k = 0; k < gDpu.panelL3; ++k) {
        ptTable(2)[((gDpu.panel >> 21) & 0x1ffu) + k] = ptTablePa(3u + slotL3 + k) | 3ULL;
    }
    {
        uint64_t *l3 = ptTable(3u + slotL3);
        const uint32_t first = (gDpu.panel >> 12) & 0x1ffu;
        for (uint64_t off = 0; off < panelBytes; off += 0x1000ULL) {
            l3[first + (off >> 12)] = leafEntry(gDpu.panel + off);
        }
    }
    cleanRange(gDpu.ptVa, totalBytes);

    gDpu.ufs[0] = rd(gDpu.gr0.va, 0x800u);
    gDpu.ufs[1] = rd(gDpu.gr0.va, 0xc00u);
    gDpu.ufs[2] = gDpu.cb0.va ? rd(gDpu.cb0.va, 0x00u) : 0u;
    gDpu.ufs[3] = gDpu.cb0.va ? rd(gDpu.cb0.va, 0x20u) : 0u;
    if (gDpu.ufs[0] == 0xffffffffu || gDpu.ufs[1] == 0xffffffffu) {
        iceland_power_log("icedpu: REFUSED: UFS census all-ones\n");
        return false;
    }

    if (gDpu.va64) wr(gDpu.cb.va, 0x10u, kTcr2_40Bit);
    wr(gDpu.cb.va, 0x20u, (uint32_t)gDpu.ptPa);
    wr(gDpu.cb.va, 0x24u, (uint32_t)(gDpu.ptPa >> 32) | (kAsid << 16));
    wr(gDpu.cb.va, 0x30u, gDpu.va64 ? kTcr32Bit : kTcrLpae);
    wr(gDpu.cb.va, 0x38u, kMair0);
    wr(gDpu.cb.va, 0x3cu, 0u);
    tlbAll();
    wr(gDpu.cb.va, 0x58u, rd(gDpu.cb.va, 0x58u));

    const uint32_t frame0 = rd(gDpu.mdss.va, 0x18f0acu);
    wr(gDpu.cb.va, 0x00u, kSctlrOn);
    gDpu.live = true;

    for (int i = 0; i < 100; ++i) {
        IOSleep(1);
        if (rd(gDpu.cb.va, 0x58u) & kFsrFault) break;
    }
    const uint32_t fsr = rd(gDpu.cb.va, 0x58u);
    const uint32_t frame1 = rd(gDpu.mdss.va, 0x18f0acu);
    if ((fsr & kFsrFault) || frame1 == frame0) {
        iceland_power_log("icedpu: FAULT/STALL after enable FSR=%08x FAR=%08x%08x frames=%u->%u: reverting\n",
                          fsr, rd(gDpu.cb.va, 0x64u), rd(gDpu.cb.va, 0x60u), frame0, frame1);
        gDpu.live = false;
        bankBack();
        return false;
    }

    iceland_power_log("icedpu: ACTIVE zero-copy DPU 13.0 direct scanout bank=%u (SMR=%u, %u x 32MiB @ 0x%x, frames %u->%u/100ms)\n",
                      gDpu.bank, smrN, kSlots, kSlotBase, frame0, frame1);
    return true;
}

extern "C" uint32_t iceland_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) {
    if (!gDpu.live || slot >= kSlots || count == 0u || count > (kSlotBytes / 0x1000u)) return 0u;
    uint64_t *l3 = ptTable(3u + slot * (kSlotBytes >> 21));
    for (unsigned i = 0; i < kSlotBytes / 0x1000u; ++i) {
        l3[i] = (i < count) ? leafEntry(pages[i]) : 0ULL;
    }
    cleanRange(reinterpret_cast<uintptr_t>(l3), (kSlotBytes / 0x1000u) * 8u);
    tlbAll();
    return kSlotBase + slot * kSlotBytes;
}

extern "C" bool iceland_dpu_faulted(void) {
    if (!gDpu.live) return true;
    const uint32_t fsr = rd(gDpu.cb.va, 0x58u);
    if (!(fsr & kFsrFault)) return false;
    gDpu.faults++;
    iceland_power_log("icedpu: SMMU FAULT #%u FSR=%08x FAR=%08x%08x: reverting to GOP\n",
                      gDpu.faults, fsr, rd(gDpu.cb.va, 0x64u), rd(gDpu.cb.va, 0x60u));
    gDpu.live = false;
    (void)pipesToPanel(true);
    bankBack();
    return true;
}

extern "C" bool iceland_dpu_flip(uint32_t iova) {
    if (!gDpu.live || iceland_dpu_faulted()) return false;
    for (unsigned p = 0; p < 4u; ++p) wr(gDpu.mdss.va, kRec0[p] + kRecAddr, iova);
    wr(gDpu.mdss.va, kCtl0Flush, gDpu.flushMask);
    return true;
}

extern "C" bool iceland_dpu_flushed(void) {
    return !gDpu.live || (rd(gDpu.mdss.va, kCtl0Flush) & gDpu.flushMask) == 0u;
}

extern "C" uint32_t iceland_dpu_panel_iova(void) {
    return gDpu.panel;
}

namespace {
constexpr uint32_t kIntf1Off     = 0x18e000u;
constexpr uint32_t kIntfCount    = 2u;
constexpr uint32_t kIntfStep     = 0x1000u;
constexpr uint32_t kIntfEngine   = 0x000u;
constexpr uint32_t kIntfHsync    = 0x008u;
constexpr uint32_t kIntfVperiod  = 0x00cu;
constexpr uint32_t kIntfFrames   = 0x0acu;
constexpr uint32_t kIntfLines    = 0x0b0u;
constexpr uint32_t kTearEn       = 0x284u;
constexpr uint32_t kTearVsync    = 0x288u;
constexpr uint32_t kTearInit     = 0x294u;
constexpr uint32_t kTearRdptr    = 0x298u;
constexpr uint32_t kTearAutoref  = 0x2b4u;

struct DpuRefreshState {
    MapWin intf;
    uint32_t frames = ~0u;
    uint32_t tear = ~0u;
    uint32_t lineTicks = 0, init = 0;
    uint32_t video = ~0u, vtotal = 0;
    bool probed = false, ok = false;
} gRr;
}  // namespace

extern "C" bool iceland_dpu_refresh_probe(void) {
    if (gRr.probed) return gRr.ok;
    gRr.probed = true;
    uint32_t lock = 0;
    if (!PE_parse_boot_argn("vsync-lock", &lock, sizeof lock) || lock == 0u) return false;
    if (!mapMmio(gRr.intf, kMdssPa + kIntf1Off, kIntfCount * kIntfStep)) {
        iceland_power_log("icedpu: refresh lock: INTF MMIO map failed\n");
        return false;
    }
    uint32_t f0[kIntfCount], l0[kIntfCount], v0[kIntfCount];
    for (unsigned i = 0; i < kIntfCount; ++i) {
        f0[i] = rd(gRr.intf.va, i * kIntfStep + kIntfFrames);
        l0[i] = rd(gRr.intf.va, i * kIntfStep + kTearRdptr);
        v0[i] = rd(gRr.intf.va, i * kIntfStep + kIntfLines);
    }
    IOSleep(25);
    gRr.frames = ~0u;
    gRr.video = ~0u;
    gRr.tear = ~0u;
    for (unsigned i = 0; i < kIntfCount; ++i) {
        const uintptr_t b = gRr.intf.va + (uintptr_t)i * kIntfStep;
        const uint32_t en = rd(b, kTearEn), cfg = rd(b, kTearVsync), init = rd(b, kTearInit), ptr = rd(b, kTearRdptr);
        const uint32_t f1 = rd(b, kIntfFrames), engine = rd(b, kIntfEngine), hsync = rd(b, kIntfHsync), vper = rd(b, kIntfVperiod);
        const uint32_t line = rd(b, kIntfLines), htotal = hsync >> 16, vtotal = htotal ? vper / htotal : 0u;
        iceland_power_log("icedpu: refresh lock: intf%u frames %u->%u/25ms eng=%08x %ux%u line=%u->%u tear=(%08x,%08x,%08x->%08x,ar=%08x)\n",
                          i + 1u, f0[i], f1, engine, htotal, vtotal, v0[i], line, en, cfg, l0[i], ptr, rd(b, kTearAutoref));
        if (f1 == 0xffffffffu || en == 0xffffffffu || engine == 0xffffffffu) continue;
        if (gRr.frames == ~0u && f1 != f0[i]) gRr.frames = i * kIntfStep;
        if (gRr.video == ~0u && (engine & 1u) && vtotal >= 1000u && vtotal <= 16384u && line != v0[i]) {
            gRr.video = i * kIntfStep;
            gRr.vtotal = vtotal;
        }
        if (gRr.tear == ~0u && (en & 1u) && (cfg & (1u << 19)) && (cfg & 0xffffu) != 0u && ptr != l0[i]) {
            gRr.tear = i * kIntfStep;
            gRr.lineTicks = cfg & 0xffffu;
            gRr.init = init & 0xffffu;
        }
    }
    gRr.ok = (gRr.frames != ~0u);
    iceland_power_log("icedpu: refresh lock: %s, %s\n",
                      !gRr.ok ? "OFF (no frame counter)" : (gRr.frames ? "intf2" : "intf1"),
                      !gRr.ok ? "-" : (gRr.video != ~0u ? "video line phase" : (gRr.tear != ~0u ? "tear rdptr phase" : "period only")));
    return gRr.ok;
}

extern "C" bool iceland_dpu_refresh(uint32_t *frame, uint64_t *since_ns, uint32_t *since_q16) {
    *since_ns = ~0ULL;
    *since_q16 = ~0u;
    if (!gRr.ok) return false;
    if (gRr.video != ~0u) {
        const uint32_t line = rd(gRr.intf.va, gRr.video + kIntfLines);
        if (line < gRr.vtotal) *since_q16 = static_cast<uint32_t>((static_cast<uint64_t>(line) << 16) / gRr.vtotal);
    } else if (gRr.tear != ~0u) {
        const uint32_t ptr = rd(gRr.intf.va, gRr.tear + kTearRdptr) & 0xffffu;
        const uint64_t ns = static_cast<uint64_t>((ptr - gRr.init) & 0xffffu) * gRr.lineTicks * 625ULL / 12ULL;
        if (ns < 20000000ULL) *since_ns = ns;
    }
    *frame = rd(gRr.intf.va, gRr.frames + kIntfFrames);
    return true;
}
