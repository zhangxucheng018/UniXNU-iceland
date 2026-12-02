/* SPDX-License-Identifier: MIT */
/* Adreno 840 (A8XX) RBBM/CP interrupt decoder (a6xx.xml variants="A8XX-" and Linux a8xx_gpu.c A8XX_INT_MASK). */
#include "NativeAdrenoIrq.h"
#include <IOKit/IOLib.h>

enum : uint32_t {
    IrqRbbmStatus = 0x006a,
    IrqRbbmClear = 0x0061,
    IrqRbbmMask = 0x0062,
    IrqCpStatus = 0x08b5,     /* CP_INTERRUPT_STATUS_GLOBAL */
    IrqCpProtect = 0x084f,    /* CP_PROTECT_STATUS_PIPE (pipe BR via CP_APERTURE_CNTL_HOST) */
    IrqAperture = 0x081c,     /* CP_APERTURE_CNTL_HOST */
    IrqApertureBr = 1u << 12,
    IrqBitIdle = 1u << 0,
    IrqBitAhb = 1u << 1,
    IrqBitAtbAsync = 1u << 6,
    IrqBitGpc = 1u << 7,
    IrqBitCpSw = 1u << 8,
    IrqBitCpHw = 1u << 9,
    IrqBitCpCcuDepth = 1u << 10,
    IrqBitCpCcuColor = 1u << 11,
    IrqBitCpCcuResolve = 1u << 12,
    IrqBitCpIb2 = 1u << 13,
    IrqBitCpIb1 = 1u << 14,
    IrqBitCpPm4 = 1u << 15,
    IrqBitCpPm4Lpac = 1u << 16,
    IrqBitCpRbDone = 1u << 17,
    IrqBitCpWtDone = 1u << 18,
    IrqBitCpFence = 1u << 20,
    IrqBitCpFenceLpac = 1u << 21,
    IrqBitAtbBus = 1u << 22,
    IrqBitHang = 1u << 23,
    IrqBitUcheOob = 1u << 24,
    IrqBitUcheTrap = 1u << 25,
    IrqBitTsbWrite = 1u << 28,
    IrqBitFuse = 1u << 29,
    IrqBitIsdbCpu = 1u << 30,
    IrqBitIsdbDebug = 1u << 31
};
static constexpr uint32_t kKnown = IrqBitIdle | IrqBitAhb | IrqBitAtbAsync | IrqBitGpc |
    IrqBitCpSw | IrqBitCpHw | IrqBitCpCcuDepth | IrqBitCpCcuColor | IrqBitCpCcuResolve |
    IrqBitCpIb1 | IrqBitCpIb2 | IrqBitCpPm4 | IrqBitCpPm4Lpac | IrqBitCpRbDone |
    IrqBitCpWtDone | IrqBitCpFence | IrqBitCpFenceLpac | IrqBitAtbBus | IrqBitHang |
    IrqBitUcheOob | IrqBitUcheTrap | IrqBitTsbWrite | IrqBitFuse | IrqBitIsdbCpu |
    IrqBitIsdbDebug;
static constexpr uint32_t kEnable = 0x33d283c2u; /* A8XX_INT_MASK */
static constexpr uint32_t kCpErrors = 0x007f007fu;
IOReturn NativeAdrenoIrq::poison()
{
    poisoned_=true;return kIOReturnIOError;
}
uint32_t NativeAdrenoIrq::mask()
{
    return kEnable;
}
uint32_t NativeAdrenoIrq::cpErrorMask()
{
    return kCpErrors;
}
IOReturn NativeAdrenoIrq::attach(const NativeAdrenoRingIo *io)
{
    if(attached_ || poisoned_)return kIOReturnBusy;
    if(!io || !io->read32 || !io->write32 || !io->barrier)return kIOReturnBadArgument;
    io_=*io;attached_=true;enabled_=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoIrq::detach()
{
    if(poisoned_ || !attached_)return kIOReturnNotReady;
    attached_=false;io_={};enabled_=0;return kIOReturnSuccess;
}
IOReturn NativeAdrenoIrq::programMask(uint32_t *programmed)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(programmed)*programmed=0;
    uint32_t readback=0;
    if(io_.write32(io_.cookie,IrqRbbmMask,kEnable))return poison();
    if(io_.read32(io_.cookie,IrqRbbmMask,&readback))return poison();
    if(readback!=kEnable)return poison();
    enabled_=readback;
    if(programmed)*programmed=readback;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoIrq::handle(NativeAdrenoIrqResult *result)
{
    if(!result)return kIOReturnBadArgument;
    *result={};
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    uint32_t status=0;
    if(io_.read32(io_.cookie,IrqRbbmStatus,&status))return poison();
    if(io_.write32(io_.cookie,IrqRbbmClear,status))return poison();
    if(io_.barrier(io_.cookie))return poison();
    uint32_t flags=0,cp_status=0,protect=0;
    if(status&IrqBitCpFence)flags|=NativeAdrenoIrqFence;
    if(status&IrqBitCpSw)flags|=NativeAdrenoIrqPreempt;
    if(status&(IrqBitIdle))flags|=NativeAdrenoIrqIdle;
    if(status&(IrqBitHang))flags|=NativeAdrenoIrqHang;
    if(status&(IrqBitUcheOob|IrqBitUcheTrap))flags|=NativeAdrenoIrqUche;
    if(status&(IrqBitAhb|IrqBitGpc|IrqBitAtbAsync|IrqBitAtbBus))flags|=NativeAdrenoIrqBusError;
    if(status&(IrqBitTsbWrite|IrqBitFuse))flags|=NativeAdrenoIrqSecurity;
    if(status&IrqBitCpHw) {
        if(io_.read32(io_.cookie,IrqCpStatus,&cp_status))return poison();
        if(cp_status&kCpErrors) {
            if(io_.write32(io_.cookie,IrqAperture,IrqApertureBr) ||
                io_.read32(io_.cookie,IrqCpProtect,&protect) ||
                io_.write32(io_.cookie,IrqAperture,0))return poison();
            flags|=NativeAdrenoIrqCpError;
        }
    }
    const uint32_t unknown=status&~kKnown;
    if(unknown)flags|=NativeAdrenoIrqUnknown;
    if(flags&(NativeAdrenoIrqHang|NativeAdrenoIrqCpError|NativeAdrenoIrqUche|
        NativeAdrenoIrqBusError|NativeAdrenoIrqSecurity|NativeAdrenoIrqUnknown))
        flags|=NativeAdrenoIrqFatal;
    result->flags=flags;result->status=status;result->unknown=unknown;
    result->cp_status=cp_status;result->protect_status=protect;
    return kIOReturnSuccess;
}
