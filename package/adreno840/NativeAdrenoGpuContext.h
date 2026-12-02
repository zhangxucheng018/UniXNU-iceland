/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_GPU_CONTEXT_H
#define NATIVE_ADRENO_GPU_CONTEXT_H
#include "NativeAdrenoGmuContext.h"

/* Adreno 840 (SM8850P) GPU SMMU context: native-4K TTBR0 table for 0..2^ias GPU VA space.
 * Enlarges SQE to 128 KiB (gen80200_sqe.fw = 121,172 B) and includes AQE (gen80200_aqe.fw = 25,880 B)
 * in buffers_[] so every per-process VM created by createVm() maps BOTH SQE and AQE automatically. */
enum : uint64_t {
    GpuSqeIova=0x100000, GpuAqeIova=0x140000, GpuRingIova=0x200000, GpuMemptrsIova=0x300000,
    GpuPwrupIova=0x301000, GpuScratchIova=0x302000,
    GpuPreemptRecordIova=0x10000000, GpuPreemptRecord1Iova=0x10000000+0x418000,
    GpuPreemptSmmuIova=0x20000000, GpuPreemptSmmu1Iova=0x20001000,
    GpuRing1Iova=0x30000000, GpuMemptrs1Iova=0x30008000,
    GpuClientVaStart=0x100000000
};
enum : size_t {
    GpuSqeBytes=0x20000, GpuAqeBytes=0x8000, GpuRingBytes=0x8000, GpuPageBytes=0x1000,
    GpuPreemptRecordBytes=4192*1024,
    GpuBufferCount=12
};
struct NativeAdrenoGpuBuffer {uint64_t physical,bytes,iova;};
class NativeAdrenoProcessVm final {
    friend class NativeAdrenoGpuContext;
    NativeAdrenoTablePages tables_;
    ArmSmmu4KLiveArena arena_{};
    ArmSmmu4KLiveState state_{};
    ArmSmmu4KLiveVisibility visibility_{};
    ArmSmmu4KContextConfig config_{};
    NativeAdrenoVm vm_;
    uint64_t handles_[GpuBufferCount]{};
    unsigned asid_=0;
    bool attached_=false;
public:
    NativeAdrenoProcessVm()=default;
    NativeAdrenoProcessVm(const NativeAdrenoProcessVm &)=delete;
    NativeAdrenoProcessVm &operator=(const NativeAdrenoProcessVm &)=delete;
    NativeAdrenoVm *vm() {return attached_?&vm_:nullptr;}
};
class NativeAdrenoGpuContext final {
    NativeAdrenoTablePages tables_;
    NativeAdrenoMemory buffers_[GpuBufferCount];
    uint64_t handles_[GpuBufferCount]{};
    NativeAdrenoSmmuContext smmu_;
    NativeAdrenoVm vm_;
    unsigned input_bits_=0;
    bool ready_=false,used_=false;
public:
    enum Step : uint32_t {Allocate=1,Prepare,Program,Attach,VmAttach,Map,Ready};
    NativeAdrenoGpuContext()=default;
    NativeAdrenoGpuContext(const NativeAdrenoGpuContext &)=delete;
    NativeAdrenoGpuContext &operator=(const NativeAdrenoGpuContext &)=delete;
    IOReturn bringUp(const ArmSmmu4KIo *io,unsigned bank,unsigned asid,const unsigned slots[2],
        const uint16_t sids[2],void (*progress)(uint32_t step),NativeAdrenoGmuContextReport *report);
    bool ready() const {return ready_;}
    unsigned inputBits() const {return input_bits_;}
    const NativeAdrenoMemory &buffer(unsigned index) const {return buffers_[index];}
    NativeAdrenoVm *vm() {return ready_?&vm_:nullptr;}
    IOReturn enableSwitching();
    IOReturn writeTtbr0(uint64_t ttbr0);
    IOReturn createVm(NativeAdrenoProcessVm **out);
    IOReturn destroyVm(NativeAdrenoProcessVm *);
    uint32_t liveVms() const {return live_vms_;}
    IOReturn observeContext(uint32_t *kit_status,uint32_t out[8]) const;
    IOReturn clearFault(uint32_t fsr,uint32_t far[3]);
    IOReturn endFault(uint32_t out[4]);
    IOReturn readTtbr0(uint64_t *out) const;
    IOReturn probeBuffer(NativeAdrenoProcessVm *p,uint64_t *handle,uint64_t *iova,size_t *bytes);
private:
    uint64_t asids_[1024]{};
    uint32_t live_vms_=0;
    unsigned kernel_asid_=0;
};
extern "C" IOReturn NativeAdrenoGpuContextBringup(volatile uint8_t *smmu,size_t bytes,unsigned bank,unsigned asid,
    unsigned slot0,unsigned sid0,unsigned slot1,unsigned sid1,void (*progress)(uint32_t),
    NativeAdrenoGmuContextReport *report);
extern "C" IOReturn NativeAdrenoGpuContextBuffers(NativeAdrenoGpuBuffer out[GpuBufferCount]);
extern "C" unsigned NativeAdrenoGpuContextInputBits();
extern "C" NativeAdrenoVm *NativeAdrenoGpuContextVm();
extern "C" NativeAdrenoGpuContext *NativeAdrenoGpuContextObject();
#endif
