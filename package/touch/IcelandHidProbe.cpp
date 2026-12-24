// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513) IOHIDDevice registration probe (macOS 27.3 26C5035r).
// Mirrors upstream UniXNU-sheng/package/HidInputProbe.cpp: attaches to IOHIDResource,
// loads IOHIDEventDriver, registers one combined keyboard+digitizer NativeHidInput by default,
// and runs digitizerPairGuard so WindowServer/AppleUserHIDEventDriver immediately see
// Built-In, DisplayIntegrated, PrimaryUsagePage=0x0d, PrimaryUsage=4, displayUUID, kUSBContainerID.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSKext.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void iceland_power_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

extern "C" void iceland_pogo_probe(void);

namespace {
// The combined device is kept alive by hidWorker for the lifetime of the system.
IOHIDDevice *keyboardDevice = nullptr;

struct PogoReport {
    const uint8_t *bytes;
    size_t size;
};

IOReturn submitPogo(OSObject *owner, void *data, void *, void *, void *) {
    auto *device = static_cast<IOHIDDevice *>(owner);
    if (device->isInactive()) return kIOReturnOffline;
    const auto &report = *static_cast<PogoReport *>(data);
    auto *buffer = IOBufferMemoryDescriptor::withBytes(report.bytes, report.size, kIODirectionNone);
    if (!buffer) return kIOReturnNoMemory;
    IOReturn result = device->handleReport(buffer, kIOHIDReportTypeInput, 0);
    buffer->release();
    return result;
}

int sendPogo(const uint8_t *bytes, size_t size) {
    IOHIDDevice *device = __atomic_load_n(&keyboardDevice, __ATOMIC_ACQUIRE);
    IOWorkLoop *loop = device ? device->getWorkLoop() : nullptr;
    if (!loop) return kIOReturnNotReady;
    PogoReport report{bytes, size};
    return loop->runAction(submitPogo, device, &report);
}

static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!parent || !depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver") || entry->metaCast("IOHIDEventService")) {
            found = entry;
            break;
        }
        if ((found = findEventDriver(entry, depth - 1))) break;
    }
    it->release();
    return found;
}

static bool hasDigitizerPair(IORegistryEntry *driver) {
    OSObject *pageVal = driver->copyProperty("PrimaryUsagePage");
    OSObject *usageVal = driver->copyProperty("PrimaryUsage");
    OSObject *uuidVal = driver->copyProperty("displayUUID");
    OSNumber *page = OSDynamicCast(OSNumber, pageVal);
    OSNumber *usage = OSDynamicCast(OSNumber, usageVal);
    bool ok = page && usage && uuidVal &&
              page->unsigned32BitValue() == 0x0du &&
              usage->unsigned32BitValue() == 4u;
    OSSafeReleaseNULL(uuidVal);
    OSSafeReleaseNULL(usageVal);
    OSSafeReleaseNULL(pageVal);
    return ok;
}

static void copyProp(IORegistryEntry *src, IORegistryEntry *dst, const char *key) {
    if (!src || !dst) return;
    if (OSObject *v = src->copyProperty(key)) {
        dst->setProperty(key, v);
        v->release();
    }
}

static void publishDigitizer(IORegistryEntry *device, IORegistryEntry *driver) {
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
    driver->setProperty("PrimaryUsagePage", (unsigned long long)0x0du, 32);
    driver->setProperty("PrimaryUsage", (unsigned long long)4u, 32);
    copyProp(device, driver, "displayUUID");
    copyProp(device, driver, "kUSBContainerID");
    if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
        iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        iface->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        iface->setProperty("PrimaryUsagePage", (unsigned long long)0x0du, 32);
        iface->setProperty("PrimaryUsage", (unsigned long long)4u, 32);
        copyProp(device, iface, "displayUUID");
        copyProp(device, iface, "kUSBContainerID");
    }
}

static void digitizerPairGuard(void *context, wait_result_t) {
    IORegistryEntry *device = static_cast<IORegistryEntry *>(context);
    unsigned publishCount = 0u;
    unsigned elapsedMs = 0u;
    for (;;) {
        if (IORegistryEntry *driver = findEventDriver(device, 4)) {
            if (device->getProperty("Built-In") && !hasDigitizerPair(driver)) {
                publishDigitizer(device, driver);
                if (++publishCount <= 8u) {
                    const char *cls = driver->getMetaClass() ? driver->getMetaClass()->getClassName() : "?";
                    iceland_power_log("iceland-hid: digitizer pair+UUID published #%u at +%ums (%s)\n",
                                      publishCount, elapsedMs, cls);
                }
            }
        }
        const unsigned step = (publishCount >= 2u && elapsedMs > 60000u) ? 500u : 10u;
        IOSleep(step);
        elapsedMs += step;
    }
}
}  // namespace

extern "C" {
int iceland_pogo_pointer(const uint8_t *report) {
    return sendPogo(report, 6);
}

int iceland_pogo_consumer(uint8_t bits) {
    const uint8_t report[] = {2, bits};
    return sendPogo(report, sizeof(report));
}

int iceland_pogo_report(const uint8_t *keys) {
    uint8_t report[9] = {1};
    memcpy(report + 1, keys, 8);
    return sendPogo(report, sizeof(report));
}

volatile uint32_t native_hid_stage = 0;
volatile int native_hid_load_status = -1;
volatile int native_hid_input_meta_status = -1;
volatile uint32_t native_hid_input_events[8] = {};
volatile int native_hid_input_results[8] = {-1,-1,-1,-1,-1,-1,-1,-1};

bool native_hid_input_requested(void) { return false; }

void native_hid_live_checkpoint(IOService *device) {
    if (!device) return;
    if (IORegistryEntry *driver = findEventDriver(device, 4)) {
        static IORegistryEntry *publishedFor = nullptr;
        if (device->getProperty("Built-In") && (publishedFor != driver || !hasDigitizerPair(driver))) {
            publishedFor = driver;
            publishDigitizer(device, driver);
        }
    }
}

void native_hid_input_observed(unsigned event, int result) {
    if (event < 8u) {
        native_hid_input_events[event] = native_hid_input_events[event] + 1;
        native_hid_input_results[event] = result;
    }
}
}

namespace {
void hidWorker(void *, wait_result_t) {
    IOSleep(1500);
    native_hid_stage = 1;
    native_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    int drvRc = -1;
    if (native_hid_load_status == KERN_SUCCESS) {
        drvRc = (int)OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",
                                                    true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    }
    iceland_power_log("iceland-hid: IOHIDFamily=0x%x IOHIDEventDriver=0x%x\n",
                      (unsigned)native_hid_load_status, (unsigned)drvRc);
    if (native_hid_load_status != KERN_SUCCESS) {
        thread_terminate(current_thread());
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        iceland_power_log("iceland-hid: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    native_hid_static_init();
    native_hid_input_meta_status = OSMetaClass::postModLoad(handle);
    if (native_hid_input_meta_status != 0) {
        iceland_power_log("iceland-hid: postModLoad failed status=0x%x\n", (unsigned)native_hid_input_meta_status);
        thread_terminate(current_thread());
        return;
    }

    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    IOService *parent = resource ? resource : IOService::getResourceService();
    if (!parent) {
        iceland_power_log("iceland-hid: no IOHIDResource/ResourceService\n");
        OSSafeReleaseNULL(resource);
        thread_terminate(current_thread());
        return;
    }

    // Default (matching upstream UniXNU-sheng): ONE combined NativeHidInput (kbd + 10-finger digitizer)
    // so DriverKit AppleUserHIDEventDriver attaches cleanly without two competing digitizer instances.
    // Separate touch-only device is opt-in via touch-split=1.
    IOService *device = native_hid_input_allocate();
    bool started = false;
    if (device) {
        started = device->init() && device->attach(parent) && device->start(parent);
        if (started) {
            device->registerService();
            __atomic_store_n(&keyboardDevice, static_cast<IOHIDDevice *>(device), __ATOMIC_RELEASE);
            iceland_pogo_probe();
            thread_t guard = nullptr;
            if (kernel_thread_start(digitizerPairGuard, device, &guard) == KERN_SUCCESS) {
                thread_deallocate(guard);
            }
        } else {
            device->detach(parent);
            OSSafeReleaseNULL(device);
        }
    }
    iceland_power_log("iceland-hid: NativeHidInput(combined) started=%u parent=%s\n",
                      started ? 1u : 0u, resource ? "IOHIDResource" : "IOResources");

    unsigned split = 0, touchHid = 0;
    PE_parse_boot_argn("touch-split", &split, sizeof split);
    PE_parse_boot_argn("touch-hid", &touchHid, sizeof touchHid);
    if (started && split == 1u && touchHid == 1u) {
        IOService *touch = native_hid_touch_allocate();
        bool tok = touch && touch->init() && touch->attach(parent) && touch->start(parent);
        if (tok) {
            touch->registerService();
            thread_t tguard = nullptr;
            if (kernel_thread_start(digitizerPairGuard, touch, &tguard) == KERN_SUCCESS) {
                thread_deallocate(tguard);
            }
        }
        iceland_power_log("iceland-hid: NativeHidTouch(split) started=%u\n", tok ? 1u : 0u);
    }

    OSSafeReleaseNULL(resource);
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
