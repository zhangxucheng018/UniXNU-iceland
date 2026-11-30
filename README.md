# UniXNU-opd2513

UniXNU Format 2 device repository for **OnePlus Pad 3 Pro** (`OPD2513` / `OP6547L1`, Qualcomm `SM8850P` / `canoe`, 16 GB RAM, 3392×2400 120 Hz dual-DSI panel, UFS 4.1), targeting **macOS 27.3 (`26C5035r`, arm64e)**.

## Verified Phase 0 Hardware Baseline

- **Device**: `OPD2513` (`ro.product.device = OP6547L1`), ColorOS `OPD2513_16.0.10.500(CN01)` (Android 16, active slot `_b`, unlocked ABL, `max-download-size = 768 MiB`)
- **SoC & PAC**: SM8850P 8 Oryon cores (6×M `0x512f0021` + 2×P `0x513f0021`), all 8 cores verified EL0 `APA3=5` (QARMA3 + `FEAT_FPAC`), `GPA3=1`, 4 KiB pages
- **Storage**: UFS 4.1 (`ufshc@1d84000` / `ufsphy_mem@1d80000`, SMMU SID `0x60`), 4096 B sectors, `sda` 474.7 GiB
- **Display / Touch / GPU**: `XN251_P_D_A0024_vid` (`cont_splash_region = 0xfc800000`, 43 MiB, `KTZ8869` backlight), `novatek,nf_nt36536` (`1a80000.spi`), `Adreno840v2` (`0x44050a01`)
