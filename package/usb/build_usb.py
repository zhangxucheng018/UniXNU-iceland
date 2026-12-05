# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513) SM8850P DWC3 USB-C Direct (AppleUSBXDCI + AppleUSBXHCI, 26C5035r)."""
import json
from pathlib import Path


def build_usb_objects(
    *,
    pkg: Path,
    out: Path,
    slide: int,
    abi_sha: str,
    pure_target: int,
    objcopy: str,
    compile_cpp,
    assemble,
    make_late,
    object_symbols,
    object_vtable,
    discriminator,
    require,
):
    usb_dir = pkg / 'usb'
    usb_out = out / 'usb'
    usb_out.mkdir(parents=True, exist_ok=True)

    # 1. Generate OriginalUsbXdciABI.h from usb-xdci-26C5035r.json
    usb_abi = json.loads((pkg / 'usb-xdci-26C5035r.json').read_text())
    require(usb_abi['kernelcache_sha256'] == abi_sha, 'usb-xdci-26C5035r.json kernelcache mismatch')
    usb_slots = [(int(t, 16), int(d, 16)) for t, d in usb_abi['slots']]
    usb_methods = {int(k): v for k, v in usb_abi['methods'].items()}
    usb_pure = {i for i, (t, _) in enumerate(usb_slots) if t == pure_target}
    usb_names = ({int(k): v for k, v in usb_abi['macros'].items()} if 'macros' in usb_abi else
                 {179: 'XDCI_KEEP_CONFIGURATIONS', 227: 'XDCI_DESIRED_POWER', 267: 'XDCI_TRANSPORT_ACTIVE',
                  268: 'XDCI_POWER_ON', 269: 'XDCI_POWER_OFF', 270: 'XDCI_PARAMETERS',
                  275: 'XDCI_CONTROLLER_RESET', 277: 'XDCI_PERIODIC_USAGE', 278: 'XDCI_PERIODIC_SET'})
    usb_header = '// Generated from usb-xdci-26C5035r.json; opaque private storage only.\n#pragma once\n#include <IOKit/IOService.h>\n'
    for slot, macro in usb_names.items():
        usb_header += f'#define {macro} {usb_methods[slot]["name"]}\n'
    usb_header += f'''class AppleUSBXDCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[{usb_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool terminate(IOOptionBits options=0) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
    for i in range(usb_abi.get('base_slots', 168), len(usb_slots)):
        m = usb_methods[i]
        suffix = '=0' if i in usb_pure else ''
        usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]}){suffix};\n'
    usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXDCI)=={usb_abi["instance_size"]},"Original controller instance size");\n'
    (usb_out / 'OriginalUsbXdciABI.h').write_text(usb_header)

    # 2. Generate OriginalUsbXhciABI.h from usb-xhci-26C5035r.json
    xhci_abi = json.loads((pkg / 'usb-xhci-26C5035r.json').read_text())
    require(xhci_abi['kernelcache_sha256'] == abi_sha, 'usb-xhci-26C5035r.json kernelcache mismatch')
    xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
    xhci_methods = {int(k): v for k, v in xhci_abi['methods'].items()}
    xhci_names = ({int(k): v for k, v in xhci_abi['macros'].items()} if 'macros' in xhci_abi else
                  {188: 'XHCI_DESIRED_POWER', 315: 'XHCI_READ64', 317: 'XHCI_WRITE64'})
    xhci_header = '// Generated from usb-xhci-26C5035r.json; opaque private storage only.\n#pragma once\n#include <IOKit/IOService.h>\n'
    for slot, macro in xhci_names.items():
        xhci_header += f'#define {macro} {xhci_methods[slot]["name"]}\n'
    xhci_header += f'''class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
    for i in range(xhci_abi.get('base_slots', 168), len(xhci_slots)):
        m = xhci_methods[i]
        xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
    xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original controller instance size");\n'
    (usb_out / 'OriginalUsbXhciABI.h').write_text(xhci_header)

    # 3. Compile IcelandDwc3.cpp + IcelandUsbProbe.cpp
    ws_root = pkg.parents[2]
    sheng_dwc3 = ws_root / 'checkouts/UniXNU-sheng/drivers/QcomDwc3'
    dwc3_o = usb_out / 'IcelandDwc3.o'
    probe_o = usb_out / 'IcelandUsbProbe.o'
    usb_inc = ('-I', str(usb_out), '-I', str(usb_dir), '-I', str(sheng_dwc3))
    compile_cpp(usb_dir / 'IcelandDwc3.cpp', dwc3_o, usb_inc)
    compile_cpp(usb_dir / 'IcelandUsbProbe.cpp', probe_o, usb_inc)

    # 4. Bind AppleUSBXDCI & AppleUSBXHCI vtables with strict PAC diversity verification
    usb_raw = dwc3_o.read_bytes()
    usb_found = object_symbols(usb_raw)
    usb_bindings = {n: int(v, 16) + slide for n, v in usb_abi['bindings'].items()}
    usb_vt = '__ZTV12QcomDwc3Xdci'
    usb_entries = object_vtable(usb_raw, usb_found, usb_vt, len(usb_slots))
    require(all(usb_entries), f'{usb_vt}: expected {len(usb_slots)} AppleUSBXDCI entries')
    for i, (name, word) in enumerate(usb_entries):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == usb_slots[i][1],
                f'{usb_vt} slot {i} ({name}) diversity mismatch')
        if '12AppleUSBXDCI' in name:
            require(i not in usb_pure, f'{usb_vt} slot {i} abstract')
            require(usb_bindings.setdefault(name, usb_slots[i][0] + slide) == usb_slots[i][0] + slide, f'{name} conflict')
        elif not name.startswith(('__ZN12QcomDwc3Xdci', '__ZNK12QcomDwc3Xdci')):
            require(i < usb_abi.get('base_slots', 168), f'{usb_vt} slot {i} ({name}) unexpected')
    usb_by_div = {d: i for i, (_, d) in enumerate(usb_slots)}
    for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXDCI' in n} - set(usb_bindings)):
        slot = usb_by_div.get(discriminator(name[1:]))
        require(slot is not None and slot not in usb_pure, f'{name}: concrete AppleUSBXDCI slot')
        usb_bindings[name] = usb_slots[slot][0] + slide

    xhci_bindings = {n: int(v, 16) + slide for n, v in xhci_abi['bindings'].items()}
    xhci_vt = '__ZTV12QcomDwc3Xhci'
    xhci_entries = object_vtable(usb_raw, usb_found, xhci_vt, len(xhci_slots))
    require(all(xhci_entries), f'{xhci_vt}: expected {len(xhci_slots)} AppleUSBXHCI entries')
    for i, (name, word) in enumerate(xhci_entries):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == xhci_slots[i][1],
                f'{xhci_vt} slot {i} ({name}) diversity mismatch')
        if '12AppleUSBXHCI' in name:
            require(xhci_bindings.setdefault(name, xhci_slots[i][0] + slide) == xhci_slots[i][0] + slide, f'{name} conflict')
        elif not name.startswith(('__ZN12QcomDwc3Xhci', '__ZNK12QcomDwc3Xhci')):
            require(i < xhci_abi.get('base_slots', 168), f'{xhci_vt} slot {i} ({name}) unexpected')
    xhci_by_div = {d: i for i, (_, d) in enumerate(xhci_slots)}
    for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXHCI' in n} - set(xhci_bindings)):
        slot = xhci_by_div.get(discriminator(name[1:]))
        require(slot is not None, f'{name}: concrete AppleUSBXHCI slot')
        xhci_bindings[name] = xhci_slots[slot][0] + slide
    usb_bindings.update(xhci_bindings)

    USB_DATA = {'__ZN12AppleUSBXDCI10gMetaClassE', '__ZTV12AppleUSBXDCI',
                '__ZN12AppleUSBXHCI10gMetaClassE', '__ZTV12AppleUSBXHCI'}
    usb_text, usb_addrs = '.text\n.p2align 2\n', ''
    for name, va in sorted(usb_bindings.items()):
        if name in USB_DATA:
            usb_addrs += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            usb_addrs += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            usb_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (usb_out / 'usb-bindings.S').write_text(usb_text)
    (usb_out / 'usb-addresses.S').write_text(usb_addrs)
    assemble(usb_out / 'usb-bindings.S', usb_out / 'usb-bindings.o')
    assemble(usb_out / 'usb-addresses.S', usb_out / 'usb-addresses.o')
    usb_late = usb_out / 'IcelandDwc3.late.o'
    make_late(objcopy, dwc3_o, usb_late, 'IcelandDwc3.cpp')

    print(f'SUCCESS IcelandUsb DWC3 XDCI+XHCI (26C5035r): {len(usb_bindings)} bindings')
    return [usb_late, usb_out / 'usb-bindings.o', usb_out / 'usb-addresses.o', probe_o]
