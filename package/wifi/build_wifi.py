# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513) SM8850P Wi-Fi (Phase 1-3: PCIe0 + WCN7860 + SMMU + Ath12kWifi + en0)."""
import os
from pathlib import Path


def build_wifi_objects(*, pkg: Path, out: Path, compile_c, compile_cpp):
    _ = compile_c
    wifi_dir = pkg / 'wifi'
    wifi_out = out / 'wifi'
    wifi_out.mkdir(parents=True, exist_ok=True)

    ws_root = pkg.parents[2]
    sheng_pkg = ws_root / 'checkouts/UniXNU-sheng/package'
    ath_inc = ws_root / 'checkouts/UniXNU-sheng/drivers/Ath12kWifi/include'
    ath_env = os.environ.get('ICELAND_ATH12K_OBJS_DIR')
    if ath_env:
        ath_objs_dir = Path(ath_env)
    else:
        cand = next((p / 'ath12k-wifi-macos27' for p in out.parents if (p / 'ath12k-wifi-macos27').is_dir()), None)
        default_out = Path(os.environ.get('UNIXNU_OUT', str(Path.home() / 'unixnu-out')))
        ath_objs_dir = cand if cand is not None else (default_out / 'iceland/ath12k-wifi-macos27')
    ath_objs = sorted(ath_objs_dir.glob('*.o'))
    assert ath_objs, f'Missing compiled Ath12kWifi objects in {ath_objs_dir}'

    inc_flags = ('-DXNU_TARGET_OS_OSX=1', '-I', str(wifi_dir), '-I', str(sheng_pkg), '-I', str(ath_inc))
    runtime_o = wifi_out / 'IcelandWifiRuntime.o'
    net_o = wifi_out / 'IcelandWifiNet.o'
    compile_cpp(wifi_dir / 'IcelandWifiRuntime.cpp', runtime_o, inc_flags)
    compile_cpp(wifi_dir / 'IcelandWifiNet.cpp', net_o, inc_flags)
    print(f'SUCCESS IcelandWifi Phase 1-3 PCIe0+WCN7860+SMMU+Ath12kWifi+IcelandWifiNet (26C5035r): {2 + len(ath_objs)} objects')
    return [runtime_o, net_o, *ath_objs]
