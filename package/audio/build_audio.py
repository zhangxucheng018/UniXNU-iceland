# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for OnePlus Pad 3 Pro (OPD2513) SM8850P Audio + ADSP + 6x TFA98xx + ShengAudioService."""
from pathlib import Path


def build_audio_objects(
    *,
    pkg: Path,
    out: Path,
    objcopy: str,
    compile_c,
    compile_cpp,
    make_late,
    require,
):
    audio_dir = pkg / 'audio'
    audio_out = out / 'audio'
    audio_out.mkdir(parents=True, exist_ok=True)
    ws_root = pkg.parents[2]
    sheng_pkg = ws_root / 'checkouts/UniXNU-sheng/package'
    require((sheng_pkg / 'ShengAudioService.cpp').is_file(), f'Missing {sheng_pkg / "ShengAudioService.cpp"}')

    inc_flags = ('-I', str(audio_dir), '-I', str(sheng_pkg))
    c_sources = [
        (sheng_pkg / 'GeniI2c.c', 'GeniI2c.o'),
        (sheng_pkg / 'QcomSmem.c', 'QcomSmem.o'),
        (sheng_pkg / 'QcomGlink.c', 'QcomGlink.o'),
        (sheng_pkg / 'QcomSmp2p.c', 'QcomSmp2p.o'),
        (sheng_pkg / 'QcomQmp.c', 'QcomQmp.o'),
        (sheng_pkg / 'QcomRpmh.c', 'QcomRpmh.o'),
        (sheng_pkg / 'ShengGpr.c', 'ShengGpr.o'),
        (sheng_pkg / 'ShengAudioReach.c', 'ShengAudioReach.o'),
        (audio_dir / 'IcelandTfa98xx.c', 'IcelandTfa98xx.o'),
    ]
    objs = []
    for src, dst_name in c_sources:
        dst = audio_out / dst_name
        compile_c(src, dst, inc_flags)
        objs.append(dst)

    adsp_o = audio_out / 'IcelandAdspProbe.o'
    audio_o = audio_out / 'IcelandAudioProbe.o'
    svc_o = audio_out / 'ShengAudioService.o'
    svc_late = audio_out / 'ShengAudioService.late.o'
    compile_cpp(audio_dir / 'IcelandAdspProbe.cpp', adsp_o, inc_flags)
    compile_cpp(audio_dir / 'IcelandAudioProbe.cpp', audio_o, inc_flags)
    compile_cpp(sheng_pkg / 'ShengAudioService.cpp', svc_o, inc_flags)
    make_late(objcopy, svc_o, svc_late, 'ShengAudioService.cpp')
    objs += [adsp_o, audio_o, svc_late]

    print(f'SUCCESS IcelandAudio+ADSP+6xTFA98xx+HALService (26C5035r): {len(objs)} objects')
    return objs
