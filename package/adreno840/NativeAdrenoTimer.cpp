/* SPDX-License-Identifier: MIT */
/* Adreno 840 (A8XX) always-on counter: CP_ALWAYS_ON_COUNTER at 0x08e7 (a6xx.xml variants="A8XX-"). */
#include "NativeAdrenoTimer.h"
#include <IOKit/IOLib.h>

enum : uint32_t {
    TimerGmuLow = (0x1f840u * 4u) - 0x37000u,
    TimerGmuHigh = (0x1f841u * 4u) - 0x37000u,
    TimerCpLow = 0x08e7,
    TimerCpHigh = 0x08e8,
    TimerRetries = 8
};
uint32_t NativeAdrenoTimer::gmuLowOffset(){return TimerGmuLow;}
uint32_t NativeAdrenoTimer::gmuHighOffset(){return TimerGmuHigh;}
uint32_t NativeAdrenoTimer::cpLowRegister(){return TimerCpLow;}
uint32_t NativeAdrenoTimer::cpHighRegister(){return TimerCpHigh;}
IOReturn NativeAdrenoTimer::attach(const NativeAdrenoTimeIo *io,uint32_t source)
{
    if(attached_)return kIOReturnBusy;
    if(!io || !io->read32)return kIOReturnBadArgument;
    if(source!=NativeAdrenoTimeGmu && source!=NativeAdrenoTimeCp)return kIOReturnBadArgument;
    io_=*io;source_=source;attached_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoTimer::detach()
{
    if(!attached_)return kIOReturnNotReady;
    attached_=false;io_={};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoTimer::read(uint64_t *ticks) const
{
    if(!ticks)return kIOReturnBadArgument;*ticks=0;
    if(!attached_)return kIOReturnNotReady;
    const uint32_t low=source_==NativeAdrenoTimeGmu?TimerGmuLow:TimerCpLow;
    const uint32_t high=source_==NativeAdrenoTimeGmu?TimerGmuHigh:TimerCpHigh;
    for(unsigned attempt=0;attempt<TimerRetries;++attempt) {
        uint32_t first=0,low_word=0,second=0;
        if(io_.read32(io_.cookie,high,&first) ||
            io_.read32(io_.cookie,low,&low_word) ||
            io_.read32(io_.cookie,high,&second))return kIOReturnIOError;
        if(first==second) {
            *ticks=(uint64_t(first)<<32)|low_word;
            return kIOReturnSuccess;
        }
    }
    return kIOReturnTimeout;
}
