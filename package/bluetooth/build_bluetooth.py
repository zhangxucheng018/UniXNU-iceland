# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513) SM8850P Bluetooth (QUP3 SE5 UART + /dev/cu.BLTH)."""
import json
from pathlib import Path


def build_bluetooth_objects(*, tree: Path, pkg: Path, out: Path, compile_cpp, require, run):
    bt_dir = pkg / 'bluetooth'
    bt_out = out / 'bluetooth'
    bt_out.mkdir(parents=True, exist_ok=True)
    ws_root = pkg.parents[2]
    qbt_dir = ws_root / 'checkouts/UniXNU-sheng/drivers/QcaBluetooth'
    tty_src = qbt_dir / 'src/qbt_tty.c'
    require(tty_src.is_file(), f'Missing {tty_src}')

    # qbt_tty.c is a BSD devfs/tty kernel source -> compile using XNU's bsd/kern_exec.o.json recipe!
    bsd_recipe = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json'
    bsd_rec = json.loads(bsd_recipe.read_text().strip().rstrip(','))
    inc_flags = ('-I', str(bt_dir), '-I', str(qbt_dir / 'include'), '-I', str(qbt_dir / 'src'))

    tty_o = bt_out / 'qbt_tty.o'
    cmd, argv, i = [], bsd_rec['arguments'], 0
    while i < len(argv):
        val = argv[i]
        if val == bsd_rec['file']:
            cmd.append(str(tty_src))
        elif val == '-o':
            cmd += ['-o', str(tty_o)]
            i += 1
        elif val in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif val in ('-MD', '-MMD', '-MP'):
            pass
        elif val == '-Xclang' and argv[i + 1].startswith('-W'):
            i += 1
        elif not val.startswith('-W'):
            cmd.append(val)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
            '-Wno-missing-designated-field-initializers', *inc_flags]
    run(cmd, cwd=bsd_rec['directory'])

    probe_o = bt_out / 'IcelandBluetoothProbe.o'
    compile_cpp(bt_dir / 'IcelandBluetoothProbe.cpp', probe_o, inc_flags)
    print('SUCCESS IcelandBluetooth QUP3-SE5+/dev/cu.BLTH (26C5035r): 2 objects')
    return [tty_o, probe_o]
