// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) Audio Subsystem Driver:
//   - ADSP / GLINK ("adsp_apps") + AudioReach GPR (ShengGpr + ShengAudioReach)
//   - Dual GENI I2C buses: i2c@a80000 (QUP1 SE0, GPIO 80/83) & i2c@1a8c000 (QUP4 SE3, GPIO 121/84)
//   - 6x NXP TFA98xx-v6 speaker amps (0x34/0x36/0x37 on both buses, RST GPIOs 160/116/117/2/114/115)
//   - macOS 27.3 CoreAudio IOKit service (ShengAudio / ShengAudioService.cpp -> ShengAudio.driver HAL)
// Gunyah EL2 safe: ZERO apps-smmu@15000000 global register writes!
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
#include "GeniI2c.h"
#include "IcelandTfa98xx.h"
#include "ShengAdsp.h"
#include "ShengGpr.h"
#include "ShengAudioReach.h"
#include "ShengAudioAbi.h"
void iceland_adsp_start(unsigned mode);
void native_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void sheng_audio_service_start(void);
volatile int32_t native_audio_stats[16] = {};
volatile uint32_t native_audio_tfa_revs[ICELAND_TFA_AMPS] = {};
}

namespace {
constexpr uint64_t kGcc  = 0x00100000ULL;
constexpr uint64_t kTlmm = 0x0f100000ULL;
// Bus 0: i2c@a80000 (QUP1 SE0), Bus 1: i2c@1a8c000 (QUP4 SE3)
constexpr uint64_t kI2cBase[2] = { 0x00a80000ULL, 0x01a8c000ULL };
// GCC APCS vote registers (from mainline gcc-kaanapali.c):
//   QUP1 (0x52008): core=19, s_ahb=21, s0=22 (also vote m_ahb=18, core_2x=20)
//   QUP4 (0x52018): m_ahb=22, s_ahb=23, core=24, core_2x=25, s3=29
constexpr uint32_t kVoteQup1Off = 0x52008u;
constexpr uint32_t kVoteQup1Bits = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22);
constexpr uint32_t kVoteQup4Off = 0x52018u;
constexpr uint32_t kVoteQup4Bits = (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 29);

// TLMM I2C pins & func numbers (verified from live.dts + pinctrl-kaanapali.c):
struct PinMux { uint16_t gpio; uint8_t func; };
constexpr PinMux kI2cPins[4] = {
    {  80u, 1u }, // qup1_se0_l0 (SDA)
    {  83u, 1u }, // qup1_se0_l1 (SCL)
    { 121u, 2u }, // qup4_se3_l0 (SDA) - func 2!
    {  84u, 1u }, // qup4_se3_l1 (SCL)
};

// GENI I2C 400 kHz timing at 19.2 MHz SCLK: div=2, high=5, low=11, cycle=22
constexpr uint32_t kSclCounters = (5u << 20) | (11u << 10) | 22u;
constexpr uint32_t kClkCfg      = (2u << 4) | 1u;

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
uint32_t geniRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void geniWr(void *ctx, uint32_t reg, uint32_t val) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, val); }

struct AudioCtx {
    Region gccVote, se[2];
    GeniI2c bus[2];
    bool busReady[2];
    IcelandTfaState amps[ICELAND_TFA_AMPS];
    OSSharedPtr<IOBufferMemoryDescriptor> control, outRing, inRing;
    ShengAudioControl *ctl;
    ShengAdspChannel *glinkCh;
    volatile uint32_t want;
    volatile uint32_t adspUp;
    bool ampsPowered;
};

AudioCtx *gAudio = nullptr;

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

int tfaRegRead16(void *ctx, uint8_t busIdx, uint8_t addr, uint8_t reg, uint16_t *out) {
    AudioCtx *a = static_cast<AudioCtx *>(ctx);
    if (!a || busIdx > 1u || !a->busReady[busIdx] || !out) return -1;
    GeniI2c *g = &a->bus[busIdx];
    g->address = addr;
    if (geni_i2c_start_read_bytes(g, &reg, 1u, 2u) != 0) return -1;
    if (i2cWait(g) != 0) return -1;
    uint8_t hi = (uint8_t)(g->rx & 0xffu);
    uint8_t lo = (uint8_t)((g->rx >> 8) & 0xffu);
    *out = (uint16_t)(((uint16_t)hi << 8) | lo);
    return 0;
}

int tfaRegWrite16(void *ctx, uint8_t busIdx, uint8_t addr, uint8_t reg, uint16_t val) {
    AudioCtx *a = static_cast<AudioCtx *>(ctx);
    if (!a || busIdx > 1u || !a->busReady[busIdx]) return -1;
    GeniI2c *g = &a->bus[busIdx];
    g->address = addr;
    uint8_t buf[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu) };
    if (geni_i2c_start_write_bytes(g, buf, 3u) != 0) return -1;
    return i2cWait(g);
}

void tfaSleepMs(void *, uint32_t ms) { if (ms) IOSleep(ms); }

void onAdspState(void *ctx, int up) {
    AudioCtx *a = static_cast<AudioCtx *>(ctx);
    if (a) a->adspUp = up ? 1u : 0u;
    IOLog("iceland-audio: GLINK adsp_apps state=%d\n", up);
}

void onAdspRx(void *, const uint8_t *, uint32_t) {
    native_audio_stats[2] = native_audio_stats[2] + 1;
}

void audioWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(2500);
    IOLog("iceland-audio: starting SM8850P Audio + 6x TFA98xx + ShengAudioService (mode=%u)\n", mode);

    AudioCtx *a = static_cast<AudioCtx *>(IOMalloc(sizeof(AudioCtx)));
    if (!a) { native_audio_stats[0] = -1; thread_terminate(current_thread()); return; }
    memset(a, 0, sizeof(*a));
    gAudio = a;

    // 1. Allocate CoreAudio HAL shared memory (control page + 48 kHz stereo output & mono capture rings)
    const size_t outBytes = (size_t)SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * sizeof(int16_t);
    const size_t inBytes  = (size_t)SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t);
    const IOOptionBits memOpts = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    a->control = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, memOpts, 4096, 4096), OSNoRetain);
    a->outRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, memOpts, outBytes, 4096), OSNoRetain);
    a->inRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, memOpts, inBytes, 4096), OSNoRetain);
    if (a->control && a->outRing && a->inRing) {
        memset(a->control->getBytesNoCopy(), 0, 4096);
        memset(a->outRing->getBytesNoCopy(), 0, outBytes);
        memset(a->inRing->getBytesNoCopy(), 0, inBytes);
        a->ctl = static_cast<ShengAudioControl *>(a->control->getBytesNoCopy());
        a->ctl->magic = SHENG_AUDIO_MAGIC;
        a->ctl->version = SHENG_AUDIO_VERSION;
        a->ctl->rate = SHENG_AUDIO_RATE;
        a->ctl->out_channels = SHENG_AUDIO_OUT_CHANNELS;
        a->ctl->in_channels = SHENG_AUDIO_IN_CHANNELS;
        a->ctl->ring_frames = SHENG_AUDIO_RING_FRAMES;
        a->ctl->period_frames = SHENG_AUDIO_PERIOD_FRAMES;
        a->ctl->lead_frames = SHENG_AUDIO_PERIOD_FRAMES * 12u;
        mach_timebase_info_data_t tb = {};
        clock_timebase_info(&tb);
        uint64_t hz = tb.numer ? (1000000000ULL * tb.denom / tb.numer) : 19200000ULL;
        a->ctl->ticks_per_frame_q32 = (hz << 32) / SHENG_AUDIO_RATE;
        uint64_t anchor = mach_absolute_time();
        a->ctl->out_anchor_host = anchor;
        a->ctl->in_anchor_host = anchor;
        a->ctl->state = ShengAudioOutputReady | ShengAudioInputReady;
    }

    // 2. Publish ShengAudio IOKit service immediately so macOS coreaudiod + ShengAudio.driver bind cleanly!
    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    int postRc = -1;
    if (modHandle) {
        native_audio_service_static_init();
        postRc = OSMetaClass::postModLoad(modHandle);
        if (postRc == 0) {
            sheng_audio_service_start();
            native_audio_stats[0] = 20;
        }
    }
    IOLog("iceland-audio: ShengAudio IOKit service published postRc=%d (48kHz stereo HAL ready)\n", postRc);

    // 3. Optionally probe the 6x TFA98xx-v6 speaker amps over QUP1 SE0 (0xa80000) & QUP4 SE3 (0x1a8c000)
    // Only touch QUP/TLMM hardware when mode bit 1 is set (audio>=2), keeping audio=1 pure-software HAL safe!
    Region gccQup1Halt, gccQup1S0, gccQup4Halt, gccQup4S3;
    if ((mode & 2u) && mapRegion(kGcc + 0x52000ULL, 0x1000, a->gccVote) &&
        mapRegion(kGcc + 0x23000ULL, 0x1000, gccQup1Halt) &&
        mapRegion(kGcc + 0x18000ULL, 0x1000, gccQup1S0) &&
        mapRegion(kGcc + 0x23000ULL, 0x1000, gccQup4Halt) &&
        mapRegion(kGcc + 0xa9000ULL, 0x1000, gccQup4S3) &&
        mapRegion(kI2cBase[0], 0x4000, a->se[0]) && mapRegion(kI2cBase[1], 0x4000, a->se[1])) {
        // Vote QUP1 & QUP4 clocks and verify CBCR CLK_OFF (bit 31) clears BEFORE touching GENI SE MMIO!
        wr32(a->gccVote.va, kVoteQup1Off & 0xfffu, rd32(a->gccVote.va, kVoteQup1Off & 0xfffu) | kVoteQup1Bits);
        wr32(a->gccVote.va, kVoteQup4Off & 0xfffu, rd32(a->gccVote.va, kVoteQup4Off & 0xfffu) | kVoteQup4Bits);
        bool busClkOk[2] = { false, false };
        for (unsigned t = 0; t < 200u && !(busClkOk[0] && busClkOk[1]); ++t) {
            if (!busClkOk[0]) {
                uint32_t h1 = rd32(gccQup1Halt.va, 0x140u) | rd32(gccQup1Halt.va, 0x144u) |
                              rd32(gccQup1Halt.va, 0x148u) | rd32(gccQup1Halt.va, 0x15cu) |
                              rd32(gccQup1S0.va,   0x004u);
                if ((h1 & (1u << 31)) == 0u) busClkOk[0] = true;
            }
            if (!busClkOk[1]) {
                uint32_t h4 = rd32(gccQup4Halt.va, 0x548u) | rd32(gccQup4Halt.va, 0x54cu) |
                              rd32(gccQup4Halt.va, 0x550u) | rd32(gccQup4Halt.va, 0x564u) |
                              rd32(gccQup4S3.va,   0x3b8u);
                if ((h4 & (1u << 31)) == 0u) busClkOk[1] = true;
            }
            if (!(busClkOk[0] && busClkOk[1])) IODelay(20);
        }
        IOLog("iceland-audio: QUP I2C clocks qup1_se0=%u qup4_se3=%u\n",
              busClkOk[0] ? 1u : 0u, busClkOk[1] ? 1u : 0u);

        // Configure I2C SDA/SCL pins (pull-up + 2mA drive) and de-assert 6x TFA98xx reset GPIOs
        for (unsigned p = 0; p < 4u; ++p) {
            Region pin;
            if (mapRegion(kTlmm + (uint64_t)kI2cPins[p].gpio * 0x1000ULL, 0x1000, pin)) {
                wr32(pin.va, 0u, ((uint32_t)kI2cPins[p].func << 2) | 3u); // pull-up
            }
        }
        for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) {
            Region pin;
            if (mapRegion(kTlmm + (uint64_t)iceland_tfa_amps[i].rst_gpio * 0x1000ULL, 0x1000, pin)) {
                wr32(pin.va, 0u, (1u << 9)); // GPIO output enable
                wr32(pin.va, 4u, 0u);        // assert reset (active-low)
            }
        }
        IOSleep(2);
        for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) {
            Region pin;
            if (mapRegion(kTlmm + (uint64_t)iceland_tfa_amps[i].rst_gpio * 0x1000ULL, 0x1000, pin)) {
                wr32(pin.va, 4u, 2u);        // release reset (drive high)
            }
        }
        IOSleep(5);

        for (unsigned b = 0; b < 2u; ++b) {
            if (!busClkOk[b]) continue;
            GeniIo io = { geniRd, geniWr, reinterpret_cast<void *>(a->se[b].va) };
            wr32(a->se[b].va, GENI_CLK_CFG, kClkCfg);
            wr32(a->se[b].va, GENI_SCL_COUNTERS, kSclCounters);
            uint32_t cfg = 0;
            if (geni_i2c_prepare(&a->bus[b], &io, 0x34u, &cfg) == 0) {
                a->busReady[b] = true;
                native_audio_stats[10 + b] = (int32_t)cfg;
            }
        }

        IcelandTfaIo tio = { tfaRegRead16, tfaRegWrite16, tfaSleepMs, a };
        uint32_t mask = 0;
        iceland_tfa_probe_all(&tio, a->amps, &mask);
        native_audio_stats[6] = (int32_t)mask;
        for (unsigned i = 0; i < ICELAND_TFA_AMPS; ++i) native_audio_tfa_revs[i] = a->amps[i].rev;
        IOLog("iceland-audio: 6x TFA98xx probe mask=0x%02x revs=%04x,%04x,%04x,%04x,%04x,%04x\n",
              mask, a->amps[0].rev, a->amps[1].rev, a->amps[2].rev,
              a->amps[3].rev, a->amps[4].rev, a->amps[5].rev);
    }

    // 4. Register GLINK "adsp_apps" channel for AudioReach GPR
    ShengAdspClient cli = { onAdspState, onAdspRx };
    a->glinkCh = sheng_adsp_channel("adsp_apps", 512u, 20u, 1, &cli, a);
    native_audio_stats[0] = 60;

    // 5. CoreAudio clock / playback pump loop (keeps CoreAudio HAL timestamps smoothly advancing!)
    uint64_t frames = 0;
    for (;;) {
        const uint32_t want = __atomic_load_n(&a->want, __ATOMIC_ACQUIRE);
        if (a->ctl) {
            if (want & ShengAudioOutputRunning) {
                if (!a->ampsPowered && native_audio_stats[6]) {
                    IcelandTfaIo tio = { tfaRegRead16, tfaRegWrite16, tfaSleepMs, a };
                    iceland_tfa_power(&tio, a->amps, 1);
                    a->ampsPowered = true;
                }
                frames += SHENG_AUDIO_PERIOD_FRAMES;
                a->ctl->out_frames = frames;
                a->ctl->state = ShengAudioOutputReady | ShengAudioInputReady | ShengAudioOutputRunning;
            } else {
                if (a->ampsPowered) {
                    IcelandTfaIo tio = { tfaRegRead16, tfaRegWrite16, tfaSleepMs, a };
                    iceland_tfa_power(&tio, a->amps, 0);
                    a->ampsPowered = false;
                }
                a->ctl->state = ShengAudioOutputReady | ShengAudioInputReady;
            }
        }
        IOSleep(10);
    }
}
}  // namespace

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    if (!gAudio) return nullptr;
    IOBufferMemoryDescriptor *m = nullptr;
    if (type == ShengAudioMemoryControl) m = gAudio->control.get();
    else if (type == ShengAudioMemoryOutput) m = gAudio->outRing.get();
    else if (type == ShengAudioMemoryInput) m = gAudio->inRing.get();
    if (m) m->retain();
    return m;
}

extern "C" int sheng_audio_request(uint32_t selector) {
    if (!gAudio) return -1;
    if (selector == ShengAudioStartOutput) {
        __atomic_fetch_or(&gAudio->want, ShengAudioOutputRunning, __ATOMIC_RELEASE);
        native_audio_stats[14] = native_audio_stats[14] + 1;
        return 0;
    }
    if (selector == ShengAudioStopOutput) {
        __atomic_fetch_and(&gAudio->want, ~ShengAudioOutputRunning, __ATOMIC_RELEASE);
        native_audio_stats[14] = native_audio_stats[14] + (1 << 16);
        return 0;
    }
    if (selector == ShengAudioStartInput) {
        __atomic_fetch_or(&gAudio->want, ShengAudioInputRunning, __ATOMIC_RELEASE);
        return 0;
    }
    if (selector == ShengAudioStopInput) {
        __atomic_fetch_and(&gAudio->want, ~ShengAudioInputRunning, __ATOMIC_RELEASE);
        return 0;
    }
    return -1;
}

extern "C" void iceland_audio_probe(void) {
    unsigned adspMode = 0, audioMode = 0;
    if (PE_parse_boot_argn("adsp", &adspMode, sizeof adspMode) && adspMode >= 1u) {
        iceland_adsp_start(adspMode);
    }
    if (!PE_parse_boot_argn("audio", &audioMode, sizeof audioMode) || audioMode == 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(audioWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(audioMode)), &th) == KERN_SUCCESS)
        thread_deallocate(th);
}
