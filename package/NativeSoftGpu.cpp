// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeSoftGpu: software Metal accelerator stub (IOAccelerator subclass) for OPD2513 macOS 27.3 bring-up.
// Advertises MetalPluginName=NativeSoftMetal / MetalPluginClassName=NativeSoftMetalDevice so SkyLight gets
// past its 30s Metal device wait and composites via CompositorSW + CA::OGL::SWContext onto NativeLegacyDisplay.
// Enabled by boot-arg soft-gpu=1 (disabled automatically if iceagx=1 or icegpu_metal=1).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/OSKextLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>

extern "C" void proc_selfname(char *buf, int size);
extern "C" void native_soft_gpu_probe(void);

static const char kSoftClassName[] = "NativeSoftAccelerator";
static const char kSoftBaseName[] = "IOAccelerator";
static const char kSoftBaseKext[] = "com.apple.iokit.IOGraphicsFamily";
static const char kSoftPluginName[] = "NativeSoftMetal";
static const char kSoftPluginClassName[] = "NativeSoftMetalDevice";

static void
soft_wait_for_launchd(const char *who)
{
	for (unsigned tick = 0; tick < 360; tick++) {
		proc_t init = proc_find(1);
		char name[20] = {};
		if (init != nullptr) {
			proc_name(1, name, sizeof(name));
			proc_rele(init);
		}
		if (!strcmp(name, "launchd")) {
			IOLog("%s: launchd runs (%u ms after IOBSD): starting\n", who, tick * 500);
			IOSleep(1000);
			return;
		}
		IOSleep(500);
	}
	IOLog("%s: no launchd after 180 s: starting anyway\n", who);
}

class NativeSoftAccelerator : public IOService
{
public:
	class MetaClass : public OSMetaClass
	{
public:
		MetaClass(const OSMetaClass *base);
		virtual OSObject *alloc() const APPLE_KEXT_OVERRIDE;
	};
	static MetaClass *gMeta;

	NativeSoftAccelerator(void);
	virtual const OSMetaClass *getMetaClass() const APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	using IOService::newUserClient;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	using IOService::copyProperty;
	virtual OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
	virtual OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;
	virtual OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;
protected:
	virtual ~NativeSoftAccelerator() APPLE_KEXT_OVERRIDE;
	_OS_ADD_OPERATOR_PROTO
};

NativeSoftAccelerator::MetaClass *NativeSoftAccelerator::gMeta;
static uint8_t soft_meta_storage[sizeof(NativeSoftAccelerator::MetaClass)]
__attribute__((aligned(alignof(NativeSoftAccelerator::MetaClass))));

NativeSoftAccelerator::MetaClass::MetaClass(const OSMetaClass *base)
    : OSMetaClass(kSoftClassName, base, sizeof(NativeSoftAccelerator))
{
}

OSObject *
NativeSoftAccelerator::MetaClass::alloc() const
{
	return new NativeSoftAccelerator;
}

NativeSoftAccelerator::NativeSoftAccelerator(void) : IOService(gMeta)
{
	gMeta->instanceConstructed();
}

NativeSoftAccelerator::~NativeSoftAccelerator()
{
}

const OSMetaClass *
NativeSoftAccelerator::getMetaClass() const
{
	return gMeta;
}

OSDefineOperatorMethods(NativeSoftAccelerator)

bool
NativeSoftAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	OSString *plugin = OSDynamicCast(OSString, getProperty("MetalPluginName"));
	registerService();
	IOLog("softgpu: Metal accelerator registered on %s (MetalPluginName %s, no GPU, no user client)\n",
	    provider->getName(), plugin ? plugin->getCStringNoCopy() : "missing");
	return true;
}

IOReturn
NativeSoftAccelerator::newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **handler)
{
	static volatile SInt32 logged;
	if (handler) {
		*handler = nullptr;
	}
	if (OSIncrementAtomic(&logged) < 16) {
		char name[20] = {};
		proc_selfname(name, sizeof(name));
		IOLog("softgpu: %s opens the accelerator, type %#x: refused (no GPU)\n", name, (unsigned)type);
	}
	return kIOReturnUnsupported;
}

static void
soft_note_read(const char *key)
{
	static volatile SInt32 logged;
	if (!key || strcmp(key, "MetalPluginName") || OSIncrementAtomic(&logged) >= 24) {
		return;
	}
	char name[20] = {};
	proc_selfname(name, sizeof(name));
	IOLog("softgpu: %s reads MetalPluginName\n", name);
}

OSObject *
NativeSoftAccelerator::copyProperty(const OSSymbol *key) const
{
	soft_note_read(key ? key->getCStringNoCopy() : nullptr);
	return IORegistryEntry::copyProperty(key);
}

OSObject *
NativeSoftAccelerator::copyProperty(const OSString *key) const
{
	soft_note_read(key ? key->getCStringNoCopy() : nullptr);
	return IORegistryEntry::copyProperty(key);
}

OSObject *
NativeSoftAccelerator::copyProperty(const char *key) const
{
	soft_note_read(key);
	return IORegistryEntry::copyProperty(key);
}

static bool
soft_set(OSDictionary *dictionary, const char *key, const char *value)
{
	const OSSymbol *v = OSSymbol::withCString(value);
	bool ok = v != nullptr && dictionary->setObject(key, v);
	OSSafeReleaseNULL(v);
	return ok;
}

static void
soft_worker(void *, wait_result_t)
{
	soft_wait_for_launchd("softgpu");
	const char *why = nullptr;
	const OSSymbol *name = OSSymbol::withCStringNoCopy(kSoftBaseName);
	const OSMetaClass *base = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
	if (name && !base) {
		OSReturn r = OSKextLoadKextWithIdentifier(kSoftBaseKext);
		base = OSMetaClass::getMetaClassWithName(name);
		IOLog("softgpu: %s loaded now (%#x): %s %s\n", kSoftBaseKext, r, kSoftBaseName, base ? "found" : "MISSING");
	}
	OSSafeReleaseNULL(name);
	OSDictionary *properties = nullptr;
	NativeSoftAccelerator *accelerator = nullptr;
	IOService *parent = IOService::getResourceService();
	do {
		if (!base) {
			why = "no IOAccelerator class";
			break;
		}
		if (base->getSuperClass() != IOService::metaClass || base->getClassSize() != sizeof(IOService) ||
		    sizeof(NativeSoftAccelerator) != sizeof(IOService)) {
			why = "IOAccelerator is not IOService's direct subclass of IOService's size";
			break;
		}
		void *handle = OSMetaClass::preModLoad(kOSKextKernelIdentifier);
		if (!handle) {
			why = "preModLoad";
			break;
		}
		NativeSoftAccelerator::MetaClass *meta = ::new (soft_meta_storage) NativeSoftAccelerator::MetaClass(base);
		if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
			why = "postModLoad";
			break;
		}
		NativeSoftAccelerator::gMeta = meta;
		properties = OSDictionary::withCapacity(4);
		if (!properties || !soft_set(properties, "MetalPluginName", kSoftPluginName) ||
		    !soft_set(properties, "MetalPluginClassName", kSoftPluginClassName) ||
		    !soft_set(properties, kIOMatchCategoryKey, kSoftClassName)) {
			why = "properties";
			break;
		}
		accelerator = new NativeSoftAccelerator;
		if (!accelerator || !parent || !accelerator->init(properties)) {
			why = "init";
			break;
		}
		if (!accelerator->attach(parent)) {
			why = "attach";
			break;
		}
		if (!accelerator->start(parent)) {
			accelerator->detach(parent);
			why = "start";
			break;
		}
	} while (false);
	OSSafeReleaseNULL(properties);
	if (why) {
		OSSafeReleaseNULL(accelerator);
		IOLog("softgpu: not published (%s)\n", why);
	} else {
		OSDictionary *matching = IOService::serviceMatching(kSoftBaseName);
		IOService *found = matching ? IOService::waitForMatchingService(matching, 5 * NSEC_PER_SEC) : nullptr;
		IOLog("softgpu: IOServiceMatching(\"%s\") finds %s\n", kSoftBaseName,
		    found ? found->getMetaClass()->getClassName() : "nothing in 5 s");
		OSSafeReleaseNULL(found);
		OSSafeReleaseNULL(matching);
		accelerator->release();
	}
	thread_terminate(current_thread());
}

void
native_soft_gpu_probe(void)
{
	uint32_t on = 0, agx = 0, metal = 0;
	if (!PE_parse_boot_argn("soft-gpu", &on, sizeof(on)) || on == 0) {
		return;
	}
	if ((PE_parse_boot_argn("iceagx", &agx, sizeof(agx)) && agx) ||
	    (PE_parse_boot_argn("icegpu_metal", &metal, sizeof(metal)) && metal)) {
		IOLog("softgpu: left out: hardware accelerator requested (iceagx/icegpu_metal)\n");
		return;
	}
	thread_t thread = nullptr;
	if (kernel_thread_start(soft_worker, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
