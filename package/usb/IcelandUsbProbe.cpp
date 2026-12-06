// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) USB-C Direct probe (AppleUSBXDCI + AppleUSBXHCI).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" bool qcom_dwc3_bring_up(void);
extern "C" void qcom_dwc3_publish(void);
extern "C" void qcom_dwc3_diag(bool);
extern "C" void qcom_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_IcelandDwc3.cpp");
extern "C" volatile uint32_t native_usb_stats[54];
extern "C" void qcom_dwc3_host_load(int);

namespace {
void usbWorker(void *, wait_result_t) {
    IOSleep(2500);
    IOLog("iceland-usb: starting SM8850P DWC3 USB-C direct bring-up\n");
    if (qcom_dwc3_bring_up()) {
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
        native_usb_stats[21] = (uint32_t)loaded;
        IOLog("iceland-usb: AppleUSBXDCI kext load=0x%x\n", (unsigned)loaded);
        if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
            native_usb_stats[0] = (uint32_t)-9;
            thread_terminate(current_thread());
            return;
        }
        const OSReturn xhciLoaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
        qcom_dwc3_host_load((int)xhciLoaded);
        IOLog("iceland-usb: AppleUSBXHCI kext load=0x%x\n", (unsigned)xhciLoaded);
        const OSReturn hubLoaded  = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHub");
        const OSReturn compLoaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHostCompositeDevice");
        const OSReturn hidLoaded  = OSKextLoadKextWithIdentifier("com.apple.driver.usb.IOUSBHostHIDDevice");
        const OSReturn msdLoaded  = OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBMassStorageDriver");
        const OSReturn sbcLoaded  = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSCSIBlockCommandsDevice");
        IOLog("iceland-usb: host kexts hub=0x%x comp=0x%x hid=0x%x msd=0x%x sbc=0x%x\n",
              (unsigned)hubLoaded, (unsigned)compLoaded, (unsigned)hidLoaded, (unsigned)msdLoaded, (unsigned)sbcLoaded);
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            native_usb_stats[0] = (uint32_t)-10;
        } else {
            qcom_dwc3_static_init();
            if (OSMetaClass::postModLoad(handle)) {
                native_usb_stats[0] = (uint32_t)-11;
            } else {
                qcom_dwc3_publish();
                unsigned mode = 0;
                PE_parse_boot_argn("usb", &mode, sizeof mode);
                if (mode == 2 || mode == 3) qcom_dwc3_diag(mode == 3);
            }
        }
    }
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void iceland_usb_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usb", &enabled, sizeof enabled) || !enabled) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(usbWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
