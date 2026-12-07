# UniXNU-iceland

Source-only UniXNU Format 2 device repository for **OnePlus Pad 3 Pro** (`OPD2513` / `OP6547L1`, Qualcomm `SM8850P` / Snapdragon 8 Elite Gen 5, 16 GB RAM, 3392×2400 120 Hz dual-DSI panel, UFS 4.1, Adreno 840), targeting **macOS 27.3 (`26C5035r`, `arm64e`)**.

> **Zero-Binaries Policy**: This repository contains **source code, device trees, kernel patches, ABI metadata JSON, build scripts, and plain-text logs only**. No proprietary firmware blobs, IPSW/DMG/AEA files, kernelcaches, Mach-O/ELF binaries, or compiled archives are stored in Git or Git history.

## Hardware Baseline (`OPD2513` / `OP6547L1`)

- **SoC**: Qualcomm `SM8850P` (Snapdragon 8 Elite Gen 5), 8 Oryon V3 cores (`6×M 0x512f0021` + `2×P 0x513f0021`), 4 KiB granule, EL0/EL1 `APA3=5` (QARMA3 + `FEAT_FPAC`), `GPA3=1`
- **Memory**: 16 GB RAM (`0x81960000..0xff7fffff` + `0x880000000..0xbffffffff`)
- **Storage**: UFS 4.1 (`ufshc@1d84000`, `ufsphy_mem@1d80000`, SMMU SID `0x60`), 4096 B sectors, dedicated 300.000 GiB `sda16` (`unixnu`) dual-boot partition
- **GPU**: Adreno 840 (`chip_id 0x44050a31`, `gen8_2_1`, 18 MiB GMEM, 6 CCUs, 3 slices, `kgsl-3d0@3d00000`, `kgsl-smmu@3da0000`)
- **Display & Backlight**: DPU 13.0 (`9800000.qcom,mdss_mdp`), `XN251_P_D_A0024_vid` 3392×2400 @ 120 Hz (`cont_splash_region 0xfc800000`), dual `KTZ8869` I2C backlights (`QUP3 SE1/SE2`, `0x11`)
- **Touch & USB-C**: Novatek `NT36536` cascade SPI (`1a80000.spi`, IRQ 856) + SM8850P DWC3 USB-C (`dwc3@a600000`)
- **Audio**: SM8850P ADSP/GLINK/AudioReach (`PRIMARY_TDM_RX_0`, 12.288 MHz 8×32b) + 6× NXP `TFA9866` I2C speaker amps (`0x34`/`0x36`/`0x37` on `QUP1 SE0` & `QUP4 SE3`)
- **Wireless**: Qualcomm `WCN7860` / Peach PCIe0 (`17cb:110e`, `pcie@1c00000`) + Bluetooth QUP3 SE5 HS-UART (`1994000`, `/dev/cu.BLTH`)
- **Power**: PSCI 1.0, ARM SCMI PDP0/PDP1 cpufreq, SOCCP PMIC GLINK BATTMGR/UCSI (`AppleSmartBattery` + USB-PD 9V/27W), SPMI hardware buttons (`pmk8850`/`pmh0101`), dual `SC8547D` + `WCD939x` SuperVOOC telemetry/probe

## Subsystem Status

See [porting.toml](porting.toml) for structured hardware inputs, findings, and evidence validated by CI.

| Area | Status | Highlights |
| --- | --- | --- |
| Storage | `device-verified` | SM8850P UFS 4.1 (`IcelandUfs` + `IcelandSourceStorage`), 300 GiB `sda16 unixnu` root + persistent APFS Data |
| GPU | `device-verified` | Adreno 840 KMD + pure `UniXNU/NativeMetal` (`AGXAccelerator`), DCVS, coherence probe, 160 MHz idle power-save |
| Display | `device-verified` | 3392×2400 `NativeLegacyDisplay` + DPU 13.0 direct scanout (`IcelandDpuDirect.cpp`) + `vsync-lock` + dual `KTZ8869` backlight |
| Input & USB | `device-verified` | `NT36536` PIO/FIFO SPI touch (100% HW CRC + `AppleUserHIDEventDriver`) + DWC3 `AppleUSBXDCI`/`AppleUSBXHCI` |
| Audio | `device-verified` | ADSP/GLINK + `IcelandAdspFirmware.c` + 6× `TFA9866` TDM playback + 2-stage HPF/EQ + `ShengAudioService` |
| Network & BT | `device-verified` | PCIe0 + QMP Gen3x2 PHY + SMMU + `WCN7860` `Ath12kWifi` + Normal-NC DMA (`IcelandWifiRuntime`/`IcelandWifiNet`) + QUP3 SE5 `/dev/cu.BLTH` |
| Power & CPU | `implemented` | PSCI reset/shutdown, SCMI PDP0/PDP1 cpufreq + TSENS guard, SOCCP BATTMGR (`AppleSmartBattery`, USB-PD 9V/27W), SPMI buttons, `SC8547D` SuperVOOC probe (CP off) |
| Packaging & Diagnostics | `implemented` / `device-verified` | 9-patch `xnu-12377` series, `rawdump` `OPD2513LOG01` persistent boot log loop + PSCI auto-return |

## Repository Structure

| Path | Contents |
| --- | --- |
| `board.toml` | Format 2 board definition, component list, userdata LBAs, ADT overrides, and payload settings |
| `porting.toml` | Structured UniXNU porting record (validated by `.github/workflows/porting-record.yml`) |
| `feeds.toml` | SoC feed pin (`sm8850` -> local `../UniXNU-sm8850-common`) |
| `configs/iceland_macos_defconfig` | Kernel defconfig targeting `macos-27.3-26C5035r` |
| `dts/iceland.dts` | OPD2513 16 GB RAM, reserved-memory, and peripheral device tree |
| `patches/xnu-12377/` | 9 board-level XNU 12377 patches (`series` ordered) |
| `scripts/` | Portable UniXNU archive wrapper scripts (`build-iceland-*.py`) |
| `package/` | Board kernel drivers (`adreno840/`, `audio/`, `bluetooth/`, `common/`, `power/`, `touch/`, `usb/`, `wifi/`), display/storage drivers, and `26C5035r` PAC ABI metadata JSON |
| `proprietary-files.txt` | Local-only stock OPD2513 firmware file checklist (never committed) |
| `evidence/` | Plain-text hardware verification logs |
| `unixnu.lock` | Pinned upstream reference commits |

## Build Prerequisites & Local Inputs

1. **Companion checkouts** (side-by-side under the same parent directory, e.g. `checkouts/`):
   - `UniXNU` (upstream build system, profiles, and core kits/drivers)
   - `UniXNU-sm8850-common` (SM8850P Format 2 SoC definitions and patches)
   - `UniXNU-sheng` (shared Qualcomm GENI/GLINK/AudioReach/DWC3/Ath12kWifi/QcaBluetooth sources)
   - `NativeMetal` (userland `NativeAdrenoMetal.bundle` with Adreno 840 A8XX support)
   - `uefi-iceland` (Mu-Silicium UEFI firmware for `OPD2513`)
2. **Local proprietary firmware** (extracted from your own device per [proprietary-files.txt](proprietary-files.txt), kept strictly outside Git):
   - `ICELAND_GPU_FW_DIR` (defaults to `<workspace>/inputs/gpu-fw`): `gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`
   - `<workspace>/inputs/touch-fw/FW_NT36536_HUAXING.img`
   - Optional environment overrides: `ICELAND_MACOS_SDK`, `ICELAND_ATH12K_OBJS_DIR`, `UNIXNU_OUT`
3. **Configure & validate**:
   ```sh
   cd ../UniXNU
   ./unixnu defconfig iceland_macos_defconfig -D ../UniXNU-iceland
   ./unixnu fetch
   ./unixnu status --json
   ./unixnu tree
   python3 scripts/porting-record.py check --device ../UniXNU-iceland
   ```
4. **Build kernel**:
   ```sh
   ./unixnu build kernel --out <out-dir>
   ```
