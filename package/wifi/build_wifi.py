# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513) SM8850P Wi-Fi (PCIe0 + WCN786x 17cb:110e)."""
from pathlib import Path


def build_wifi_objects(*, pkg: Path, out: Path, compile_cpp):
    wifi_dir = pkg / 'wifi'
    wifi_out = out / 'wifi'
    wifi_out.mkdir(parents=True, exist_ok=True)
    probe_o = wifi_out / 'IcelandWifiProbe.o'
    compile_cpp(wifi_dir / 'IcelandWifiProbe.cpp', probe_o, ('-I', str(wifi_dir)))
    print('SUCCESS IcelandWifi PCIe0+WCN786x (26C5035r): 1 object')
    return [probe_o]
