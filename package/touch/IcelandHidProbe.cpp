// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513) IOHIDDevice registration probe (macOS 27.3 26C5035r).
// Adapted cleanly from UniXNU-sheng/package/HidInputProbe.cpp.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);

extern "C" {
volatile uint32_t native_hid_stage = 0;
volatile int native_hid_load_status = -1;
volatile int native_hid_input_meta_status = -1;
volatile uint32_t native_hid_input_events[8] = {};
volatile int native_hid_input_results[8] = {-1,-1,-1,-1,-1,-1,-1,-1};

bool native_hid_input_requested(void) { return false; }
void native_hid_live_checkpoint(IOService *) {}
void native_hid_input_observed(unsigned event, int result) {
    if (event < 8u) {
        native_hid_input_events[event] = native_hid_input_events[event] + 1;
        native_hid_input_results[event] = result;
    }
}
void native_buttons_set_sink(void (*)(void *, uint32_t), void *) {}
}

namespace {
void hidWorker(void *, wait_result_t) {
    IOSleep(1500);
    native_hid_stage = 1;
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    IOLog("iceland-hid: IOHIDFamily load status=0x%x\n", (unsigned)native_hid_load_status);
    if (native_hid_load_status != KERN_SUCCESS) {
        thread_terminate(current_thread());
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("iceland-hid: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    native_hid_static_init();
    native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
    if (native_hid_input_meta_status != 0) {
        IOLog("iceland-hid: postModLoad failed status=0x%x\n", (unsigned)native_hid_input_meta_status);
        thread_terminate(current_thread());
        return;
    }
    IOService *root = IOService::getResourceService();
    if (!root) {
        IOLog("iceland-hid: getResourceService null\n");
        thread_terminate(current_thread());
        return;
    }
    IOService *kbd = native_hid_input_allocate();
    if (kbd) {
        bool ok = kbd->init() && kbd->attach(root) && kbd->start(root);
        if (ok) kbd->registerService();
        IOLog("iceland-hid: NativeHidInput (kbd/consumer) started=%u\n", ok ? 1u : 0u);
    }
    unsigned touchHid = 0;
    if (PE_parse_boot_argn("touch-hid", &touchHid, sizeof touchHid) && touchHid == 1u) {
        IOService *touch = native_hid_touch_allocate();
        if (touch) {
            bool ok = touch->init() && touch->attach(root) && touch->start(root);
            if (ok) touch->registerService();
            IOLog("iceland-hid: NativeHidTouch (10-finger digitizer) started=%u\n", ok ? 1u : 0u);
        }
    }
    native_hid_stage = 2;
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void iceland_hid_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof enabled) || enabled != 1u) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(hidWorker, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
}
