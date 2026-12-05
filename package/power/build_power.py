# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513 / SM8850P) Power & Platform Subsystem:
   - IcelandPlatformPower.cpp (PSCI SYSTEM_OFF / SYSTEM_RESET via PE_halt_restart)
   - IcelandCpuFreqProbe.cpp  (SM8850P Oryon V3 ARM SCMI 0x13 CPU frequency scaling)
   - IcelandBatteryProbe.cpp  (SOCCP PMIC GLINK BATTMGR -> IOPMPowerSource)
   - IcelandButtonsProbe.cpp  (SPMI v8 pmk8850 PON + pmh0101 GPIO6 hardware keys)
   - IcelandWcnPower.cpp      (Shared WCN786x RPMh VRM 6-rail sequencer + pmh0104 bt_en)
   - IcelandBacklight.cpp     (Dual KTZ8869 QUP3 SE1/SE2 I2C -> AppleARMBacklight)
"""
from pathlib import Path


def build_power_objects(
    *,
    pkg: Path,
    out: Path,
    objcopy: str,
    compile_c,
    compile_cpp,
    make_late,
    require,
):
    power_dir = pkg / 'power'
    power_out = out / 'power'
    power_out.mkdir(parents=True, exist_ok=True)
    ws_root = pkg.parents[2]
    sheng_pkg = ws_root / 'checkouts/UniXNU-sheng/package'
    require((sheng_pkg / 'ShengBattmgr.c').is_file(), f'Missing {sheng_pkg / "ShengBattmgr.c"}')

    inc_flags = ('-I', str(power_dir), '-I', str(sheng_pkg))
    battmgr_o = power_out / 'ShengBattmgr.o'
    compile_c(sheng_pkg / 'ShengBattmgr.c', battmgr_o, inc_flags)

    plat_o = power_out / 'IcelandPlatformPower.o'
    cpufreq_o = power_out / 'IcelandCpuFreqProbe.o'
    batt_o = power_out / 'IcelandBatteryProbe.o'
    batt_late = power_out / 'IcelandBatteryProbe.late.o'
    btn_o = power_out / 'IcelandButtonsProbe.o'
    wcn_o = power_out / 'IcelandWcnPower.o'
    bl_o = power_out / 'IcelandBacklight.o'
    bl_late = power_out / 'IcelandBacklight.late.o'

    compile_cpp(power_dir / 'IcelandPlatformPower.cpp', plat_o, inc_flags)
    compile_cpp(power_dir / 'IcelandCpuFreqProbe.cpp', cpufreq_o, inc_flags)
    compile_cpp(power_dir / 'IcelandBatteryProbe.cpp', batt_o, inc_flags)
    make_late(objcopy, batt_o, batt_late, 'IcelandBatteryProbe.cpp')
    compile_cpp(power_dir / 'IcelandButtonsProbe.cpp', btn_o, inc_flags)
    compile_cpp(power_dir / 'IcelandWcnPower.cpp', wcn_o, inc_flags)
    compile_cpp(power_dir / 'IcelandBacklight.cpp', bl_o, inc_flags)
    make_late(objcopy, bl_o, bl_late, 'IcelandBacklight.cpp')

    objs = [battmgr_o, plat_o, cpufreq_o, batt_late, btn_o, wcn_o, bl_late]
    print(f'SUCCESS IcelandPower (PSCI+SCMI-CpuFreq+SOCCP-Battery+SPMI-Buttons+WCN-Pwr+KTZ8869-BL): {len(objs)} objects')
    return objs
