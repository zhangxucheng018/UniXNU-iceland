# UniXNU-iceland

<p align="center">
  <a href="#简体中文"><b>简体中文</b></a> &nbsp;|&nbsp; <a href="#english"><b>English</b></a>
</p>

---

## 简体中文

**一加平板 3 Pro（OnePlus Pad 3 Pro，`OPD2513` / `OP6547L1`）** 的纯源码 UniXNU Format 2 设备仓库，硬件平台为高通 **SM8850P（第五代骁龙 8 至尊版 / Snapdragon 8 Elite Gen 5）**、16 GB 内存、13.2 英寸 3392×2400 120 Hz 双 DSI 屏幕、UFS 4.1 与 Adreno 840 GPU，目标系统为 **macOS 27.3（`26C5035r`，`arm64e`）**。

> **严格零二进制规范**：本仓库**仅包含源码、设备树、内核补丁、ABI 元数据 JSON、构建脚本与纯文本启动日志**。任何闭源固件（`.bin`/`.fw`/`.mbn`/`.tlv`/`.img`）、IPSW/DMG/AEA 镜像、kernelcache、Mach-O/ELF 二进制或编译产物均**不会**进入 Git 工作区或提交历史。

### 硬件基线（`OPD2513` / `OP6547L1`）

- **处理器与安全特性**：高通 `SM8850P`（Snapdragon 8 Elite Gen 5），8 核 Oryon V3（6×M `0x512f0021` + 2×P `0x513f0021`），支持 4 KiB 页粒度、EL0/EL1 `APA3=5`（QARMA3 + `FEAT_FPAC`）与 `GPA3=1`
- **内存**：16 GB RAM（低段 `0x81960000..0xff7fffff` + 高段 `0x880000000..0xbffffffff`）
- **存储**：UFS 4.1（`ufshc@1d84000` / `ufsphy_mem@1d80000`，SMMU SID `0x60`），4096 B 扇区，独立 300.000 GiB `sda16`（`unixnu`）双系统分区
- **显卡（GPU）**：Adreno 840（`chip_id 0x44050a31`，`gen8_2_1`，18 MiB GMEM，6 CCU，3 Slice，`kgsl-3d0@3d00000`，`kgsl-smmu@3da0000`）
- **显示与背光**：DPU 13.0（`9800000.qcom,mdss_mdp`），`XN251_P_D_A0024_vid` 3392×2400 @ 120 Hz（`cont_splash_region 0xfc800000`），双路 `KTZ8869` I2C 背光芯片（`QUP3 SE1/SE2`，`0x11`）
- **触控与 USB-C**：联咏 `NT36536` 级联 SPI 触控（`1a80000.spi`，IRQ 856）+ SM8850P DWC3 USB-C 控制器（`dwc3@a600000`）
- **音频**：SM8850P ADSP / GLINK / AudioReach（`PRIMARY_TDM_RX_0`，12.288 MHz 8×32b）+ 6 颗 NXP `TFA9866` I2C 扬声器功放（`QUP1 SE0` 与 `QUP4 SE3`，地址 `0x34`/`0x36`/`0x37`）
- **无线网络与蓝牙**：高通 `WCN7860` / Peach PCIe0 Wi-Fi 7（`17cb:110e`，`pcie@1c00000`）+ QUP3 SE5 HS-UART 蓝牙（`1994000`，`/dev/cu.BLTH`）
- **电源与快充**：PSCI 1.0、ARM SCMI PDP0/PDP1 调频、SOCCP PMIC GLINK BATTMGR/UCSI（`AppleSmartBattery` + USB-PD 9V/27W）、SPMI 物理按键（`pmk8850`/`pmh0101`）、双南芯 `SC8547D` + `WCD939x` SuperVOOC 探测链路

### 目前已实现与近期更新功能

- **核心启动与双系统存储**
  - 完成 300.000 GiB 独立 `sda16`（`unixnu`，LBA `45801216..124444415`）双系统分区配置，不破坏原厂 Android 16 `_b` 槽位。
  - 原生 SM8850P UFS 4.1 驱动（`IcelandUfs` + `IcelandSourceStorage`）：遵循 Gunyah EL2 安全约束（不直写 `apps-smmu@15000000` 全局寄存器），实现 HIBERN8/SSU 唤醒、`OS/SystemOS/App` 只读卷与持久化 APFS `Data` 卷挂载、UFS 心跳日志刷新串行锁（`iceland_ufs_io_lock`）及分区固件读取补丁（`iceland-ufs-part-read.patch`）。
  - 完整 9 补丁 `xnu-12377` 序列（4K 39-bit 虚拟地址空间、EL1 5 组 PAC 校验、`arm64e` PTMF WorkLoop、Block Descriptor PAC、Darwin 26 lockdown sysctl、早期 Panic 诊断、`rawdump` 持久日志回采与 PSCI 自动回退）。
  - 系统硬件信息品牌字符串更新为 `Qualcomm Snapdragon 8 Elite Gen 5`。
- **GPU（Adreno 840 + 纯 `NativeMetal`）**
  - Adreno 840 实机内核驱动（`chip_id 0x44050a31`，34/34 提交验证）与 `AGXAccelerator` 发布，配合纯 `UniXNU/NativeMetal`（零 Vulkan / 零 Turnip / 零 LLVM）驱动 macOS 27.3 `WindowServer` 与 `Installer Progress` 实时渲染。
  - 新增 `gpuIrq` 电平中断风暴防护、Adreno 840 DCVS 动态调频与 TSENS 温控联动、以及 `icelandCoherenceProbe` 缓存一致性探针。
  - 性能与功耗均衡：开机前 45 秒保持满血加速（DDR 带宽 `bw=11`），进入桌面空闲后自动降频至 `160 MHz` 并动态缩放 GPU DDR 带宽。
- **显示与屏幕背光**
  - 3392×2400 `NativeLegacyDisplay` 与 `dyld` 8-bit BGRA 文本修正（`text_fixups`）。
  - 新增 SM8850P DPU 13.0 零拷贝直接扫描输出（`IcelandDpuDirect.cpp`，`dpu-direct=1`）、Display SMMU 上下文映射与 `vsync-lock` 垂直同步锁定。
  - 新增双路 `KTZ8869` I2C 背光驱动（`IcelandBacklight.cpp`），接入 `AppleARMBacklight`，支持在 macOS 系统设置与控制中心直接调节亮度。
- **触控与 USB-C**
  - `NT36536` 级联 SPI 触控（PIO/FIFO 传输、`TLMM EGPIO_ENABLE BIT(12)`、100% 硬件 CRC 固件校验）并绑定 `NativeHidInput` / `NativeHidTouch` → `AppleUserHIDEventDriver`。
  - SM8850P `DWC3` USB-C 直连驱动（`AppleUSBXDCI` + `AppleUSBXHCI`，299 个 PAC 槽位绑定、`USB30_PRIM` GDSC/时钟防护与主从角色修复）。
- **六扬声器音频子系统**
  - SM8850P ADSP / SMEM / GLINK 与 BSD VFS ADSP 固件加载器（`IcelandAdspFirmware.c`）。
  - 6 扬声器 `PRIMARY_TDM_RX_0`（12.288 MHz 8×32b）AudioReach 音频路由与 `ShengAudioService` CoreAudio HAL。
  - 6 颗 NXP `TFA9866` 功放出厂参数初始化、4 步 DAPM 上下电控制，以及两级扬声器保护与 EQ 滤波（95 Hz 二阶 Butterworth 高通防破音 + 150 Hz `+5 dB` 低音增强）。
- **Wi-Fi 7 与蓝牙**
  - 重构并扩展 `WCN7860` / Peach PCIe0 模块化驱动（`IcelandWifiRuntime.cpp` + `IcelandWifiNet.cpp` + `Pcie/Power/Dma.inc`），覆盖阶段 1–4（QMP Gen3x2 PHY 表、Apps SMMU 动态映射、Normal-NC 4K DMA 与 MRRS 调优、`Ath12kWifi` 接入、关联事件补丁、WPA2/PBKDF2 握手与 `en0` 网络接口）。
  - 新增共享 WCN 6 路 RPMh VRM 电源时序器（`IcelandWcnPower.cpp`）与 `pmh0104` GPIO5 蓝牙使能控制；蓝牙 QUP3 SE5 PIO HS-UART 接入 `/dev/cu.BLTH` 与 `BlueTool`。
- **CPU 调频、电源管理、电池与 SuperVOOC 探测**
  - ARM SCMI `0x13` 调频（`IcelandCpuFreqProbe.cpp`）：支持小核群 PDP0 与大核群 PDP1 快速通道（fast-channel）调频、TSENS 温控保护、开机 45 秒 `4.23 GHz` 满血加速、以及桌面低空闲 OPP 与自适应唤醒省电。
  - 原生 SM8850P SOCCP PMIC GLINK BATTMGR（`IcelandBatteryProbe.cpp`）：零超时、修正属性表、完整发布 `AppleSmartBattery` + `BatteryData`（`100%` 电池健康度、`mAh` 单位对齐）并解锁 SOCCP `0x300` USB-PD/PPS `9V / 27W` 充电与 `5A` FCC 电流上限。
  - SPMI 只读观察通道物理按键驱动（`IcelandButtonsProbe.cpp`，电源键 / 音量+ / 音量-）与 PSCI 关机/重启（`IcelandPlatformPower.cpp`，避免触发 OnePlus XBL 900E）。
  - SuperVOOC 阶段 B1 / B1.5 / B1.6 探测（`IcelandSuperVooc.cpp`）：双南芯 `SC8547D` I2C 探测与实时 ADC 遥测（IBUS/VBUS/VAC/VBAT/VOUT）、`WCD939x` DPDM 开关探测（含 `GENI_IF_DISABLE` 清理）及安全 VOOC PHY 握手探测（**充电泵默认关闭以保障硬件安全**）。
- **仓库规范与可移植构建**
  - 消除全部本机绝对路径，通过 `scripts/` 便携封装脚本与环境变量覆盖适配任意机器；全面加固 `.gitignore` 防止误提交二进制，移植记录（`porting-record`）CI 校验通过。

### 子系统支持状态

详细硬件参数、踩坑记录与实机验证证据见结构化记录 [porting.toml](porting.toml)（由 CI 自动校验）。

| 子系统 | 状态 | 核心进展 |
| --- | --- | --- |
| 存储 | `device-verified`（实机已验证） | SM8850P UFS 4.1（`IcelandUfs` + `IcelandSourceStorage`），300 GiB `sda16 unixnu` 根卷与持久 APFS 数据卷，心跳刷新锁 |
| 显卡（GPU） | `device-verified`（实机已验证） | Adreno 840 内核驱动 + 纯 `UniXNU/NativeMetal`（`AGXAccelerator`）、`gpuIrq` 防护、DCVS、一致性探针、开机 45 秒加速 / 160 MHz 空闲省电 |
| 显示 | `device-verified`（实机已验证） | 3392×2400 `NativeLegacyDisplay` + DPU 13.0 零拷贝直扫（`IcelandDpuDirect.cpp`）+ 垂直同步锁定（`vsync-lock`）+ 双 `KTZ8869` 背光 |
| 输入与 USB | `device-verified`（实机已验证） | `NT36536` PIO/FIFO SPI 触控（100% 硬件 CRC 校验 + `AppleUserHIDEventDriver`）+ DWC3 `AppleUSBXDCI`/`AppleUSBXHCI` |
| 音频 | `device-verified`（实机已验证） | ADSP/GLINK + `IcelandAdspFirmware.c` + 6× `TFA9866` `PRIMARY_TDM_RX_0` 4 步 DAPM + 两级高通/低音 EQ + `ShengAudioService` |
| 网络与蓝牙 | `device-verified`（实机已验证） | PCIe0 + QMP Gen3x2 PHY + SMMU + `WCN7860` `Ath12kWifi` + Normal-NC DMA（`IcelandWifiRuntime`/`IcelandWifiNet`）+ QUP3 SE5 `/dev/cu.BLTH` |
| 电源与调频 | `implemented`（已实现） | PSCI 开关机、SCMI PDP0/PDP1 调频 + TSENS + 开机 45 秒 4.23 GHz / 低空闲 OPP、SOCCP BATTMGR（`AppleSmartBattery` 100% 健康度 / USB-PD 9V 27W / 5A FCC）、SPMI 按键、`SC8547D` SuperVOOC 安全探测（充电泵关） |
| 打包与诊断 | `implemented`（已实现） / `device-verified`（实机已验证） | 9 补丁 `xnu-12377` 序列、`rawdump` `OPD2513LOG01` 持久启动日志闭环与 PSCI 自动回安卓 |

### 仓库目录结构

| 路径 | 说明 |
| --- | --- |
| `board.toml` | Format 2 板级配置、组件清单、`userdata` 分区 LBA、ADT 覆写与启动负载配置 |
| `porting.toml` | 结构化 UniXNU 移植记录（由 `.github/workflows/porting-record.yml` 自动校验） |
| `feeds.toml` | SoC 源定义（`sm8850` 指向本地 `../UniXNU-sm8850-common`） |
| `configs/iceland_macos_defconfig` | 面向 `macos-27.3-26C5035r` 的内核默认配置（defconfig） |
| `dts/iceland.dts` | OPD2513 16 GB 内存分段、保留内存与外设设备树 |
| `patches/xnu-12377/` | 按 `series` 排序的 9 个板级 XNU 12377 补丁 |
| `scripts/` | 便携式 UniXNU 归档构建封装脚本（`build-iceland-*.py`） |
| `package/` | 板级内核驱动（`adreno840/`、`audio/`、`bluetooth/`、`common/`、`power/`、`touch/`、`usb/`、`wifi/`）、显示/存储驱动及 `26C5035r` PAC ABI 元数据 JSON |
| `proprietary-files.txt` | 需从本机原厂分区自行提取的闭源固件路径清单（永不入库） |
| `evidence/` | 纯文本实机验证日志 |
| `unixnu.lock` | 锁定的上游参考源码提交哈希 |

### 构建前提与本地输入

1. **同级关联仓库**（放在同一上级目录下，如 `checkouts/`）：
   - `UniXNU`（上游构建系统、系统配置与核心组件）
   - `UniXNU-sm8850-common`（SM8850P Format 2 SoC 定义与补丁）
   - `UniXNU-sheng`（共享高通 GENI / GLINK / AudioReach / DWC3 / Ath12kWifi / QcaBluetooth 源码）
   - `NativeMetal`（含 Adreno 840 A8XX 支持的用户态 `NativeAdrenoMetal.bundle`）
   - `uefi-iceland`（OPD2513 Mu-Silicium UEFI 固件）
2. **本地闭源固件**（请按 [proprietary-files.txt](proprietary-files.txt) 从你自己的设备提取，严禁放入 Git 仓库）：
   - `ICELAND_GPU_FW_DIR`（默认 `<workspace>/inputs/gpu-fw`）：`gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`
   - `<workspace>/inputs/touch-fw/FW_NT36536_HUAXING.img`
   - 可选环境变量覆盖：`ICELAND_MACOS_SDK`、`ICELAND_ATH12K_OBJS_DIR`、`UNIXNU_OUT`
3. **配置与校验**：
   ```sh
   cd ../UniXNU
   ./unixnu defconfig iceland_macos_defconfig -D ../UniXNU-iceland
   ./unixnu fetch
   ./unixnu status --json
   ./unixnu tree
   python3 scripts/porting-record.py check --device ../UniXNU-iceland
   ```
4. **编译内核**：
   ```sh
   ./unixnu build kernel --out <out-dir>
   ```

---

## English

Source-only UniXNU Format 2 device repository for **OnePlus Pad 3 Pro** (`OPD2513` / `OP6547L1`, Qualcomm **SM8850P / Snapdragon 8 Elite Gen 5**, 16 GB RAM, 3392×2400 120 Hz dual-DSI panel, UFS 4.1, Adreno 840), targeting **macOS 27.3 (`26C5035r`, `arm64e`)**.

> **Zero-Binaries Policy**: This repository contains **source code, device trees, kernel patches, ABI metadata JSON, build scripts, and plain-text logs only**. No proprietary firmware blobs (`.bin`/`.fw`/`.mbn`/`.tlv`/`.img`), IPSW/DMG/AEA files, kernelcaches, Mach-O/ELF binaries, or compiled archives are stored in Git or Git history.

### Hardware Baseline (`OPD2513` / `OP6547L1`)

- **SoC**: Qualcomm `SM8850P` (Snapdragon 8 Elite Gen 5), 8 Oryon V3 cores (`6×M 0x512f0021` + `2×P 0x513f0021`), 4 KiB granule, EL0/EL1 `APA3=5` (QARMA3 + `FEAT_FPAC`), `GPA3=1`
- **Memory**: 16 GB RAM (`0x81960000..0xff7fffff` + `0x880000000..0xbffffffff`)
- **Storage**: UFS 4.1 (`ufshc@1d84000`, `ufsphy_mem@1d80000`, SMMU SID `0x60`), 4096 B sectors, dedicated 300.000 GiB `sda16` (`unixnu`) dual-boot partition
- **GPU**: Adreno 840 (`chip_id 0x44050a31`, `gen8_2_1`, 18 MiB GMEM, 6 CCUs, 3 slices, `kgsl-3d0@3d00000`, `kgsl-smmu@3da0000`)
- **Display & Backlight**: DPU 13.0 (`9800000.qcom,mdss_mdp`), `XN251_P_D_A0024_vid` 3392×2400 @ 120 Hz (`cont_splash_region 0xfc800000`), dual `KTZ8869` I2C backlights (`QUP3 SE1/SE2`, `0x11`)
- **Touch & USB-C**: Novatek `NT36536` cascade SPI (`1a80000.spi`, IRQ 856) + SM8850P DWC3 USB-C (`dwc3@a600000`)
- **Audio**: SM8850P ADSP/GLINK/AudioReach (`PRIMARY_TDM_RX_0`, 12.288 MHz 8×32b) + 6× NXP `TFA9866` I2C speaker amps (`0x34`/`0x36`/`0x37` on `QUP1 SE0` & `QUP4 SE3`)
- **Wireless**: Qualcomm `WCN7860` / Peach PCIe0 (`17cb:110e`, `pcie@1c00000`) + Bluetooth QUP3 SE5 HS-UART (`1994000`, `/dev/cu.BLTH`)
- **Power**: PSCI 1.0, ARM SCMI PDP0/PDP1 cpufreq, SOCCP PMIC GLINK BATTMGR/UCSI (`AppleSmartBattery` + USB-PD 9V/27W), SPMI hardware buttons (`pmk8850`/`pmh0101`), dual `SC8547D` + `WCD939x` SuperVOOC probe path

### Implemented & Recent Feature Updates

- **Core Boot & Dual-Boot Storage**
  - Dedicated non-overlapping 300.000 GiB `sda16` (`unixnu`, LBA `45801216..124444415`) dual-boot layout preserving stock Android 16 slot `_b`.
  - Native SM8850P UFS 4.1 driver (`IcelandUfs` + `IcelandSourceStorage`): Gunyah EL2 safe (zero `apps-smmu@15000000` global writes), HIBERN8/SSU wake, APFS `OS/SystemOS/App` + persistent `Data` mount, serialized UFS heartbeat flush lock (`iceland_ufs_io_lock`), and partition-backed firmware read patch (`iceland-ufs-part-read.patch`).
  - Complete 9-patch `xnu-12377` series (4K 39-bit VA, EL1 5-key PAC, `arm64e` PTMF workloop, block descriptor PAC, Darwin 26 lockdown sysctl, early panic diagnostics, `rawdump` persistent log loop, and PSCI auto-return).
  - Updated platform brand string to `Qualcomm Snapdragon 8 Elite Gen 5`.
- **GPU (Adreno 840 + Pure `NativeMetal`)**
  - Adreno 840 real-silicon KMD (`chip_id 0x44050a31`, 34/34 submissions verified) publishing `AGXAccelerator`, paired with pure `UniXNU/NativeMetal` (zero Vulkan / zero Turnip / zero LLVM) for live macOS 27.3 `WindowServer` and `Installer Progress` rendering.
  - Added level `gpuIrq` storm guard, Adreno 840 DCVS with TSENS thermal awareness, and `icelandCoherenceProbe`.
  - Power/performance tuning: 45s full boot boost (DDR `bw=11`), followed by automatic `160 MHz` desktop idle frequency and dynamic GPU DDR bandwidth scaling.
- **Display & Backlight**
  - 3392×2400 `NativeLegacyDisplay` with `dyld` 8-bit BGRA `text_fixups`.
  - Added SM8850P DPU 13.0 zero-copy direct scanout (`IcelandDpuDirect.cpp`, `dpu-direct=1`), Display SMMU context bank mapping, and `vsync-lock`.
  - Added dual `KTZ8869` I2C backlight control (`IcelandBacklight.cpp`) conforming to `AppleARMBacklight` for native macOS brightness sliders.
- **Touch & USB-C**
  - `NT36536` cascade SPI touch (PIO/FIFO, `TLMM EGPIO_ENABLE BIT(12)`, 100% HW CRC firmware download) bound to `NativeHidInput` / `NativeHidTouch` → `AppleUserHIDEventDriver`.
  - SM8850P `DWC3` USB-C direct controller (`AppleUSBXDCI` + `AppleUSBXHCI`, 299 PAC bindings, `USB30_PRIM` GDSC/clock guards, and host/device role fixes).
- **6-Speaker Audio Subsystem**
  - SM8850P ADSP/SMEM/GLINK + BSD VFS ADSP firmware loader (`IcelandAdspFirmware.c`).
  - 6-speaker `PRIMARY_TDM_RX_0` (12.288 MHz 8×32b) AudioReach routing + `ShengAudioService` CoreAudio HAL.
  - 6× NXP `TFA9866` factory initialization, 4-step DAPM power sequence, and 2-stage speaker protection/EQ filter (95 Hz 2nd-order Butterworth HPF + 150 Hz `+5 dB` bass warmth EQ).
- **Wi-Fi 7 & Bluetooth**
  - Modular `WCN7860` / Peach PCIe0 driver (`IcelandWifiRuntime.cpp` + `IcelandWifiNet.cpp` + `Pcie/Power/Dma.inc`) covering Phases 1–4 (QMP Gen3x2 PHY table, Apps SMMU dynamic mapping, Normal-NC 4K DMA & MRRS, `Ath12kWifi`, association event patch, WPA2/PBKDF2 handshake, and `en0`).
  - Shared 6-rail WCN RPMh VRM sequencer (`IcelandWcnPower.cpp`) + `pmh0104` GPIO5 Bluetooth enable; QUP3 SE5 PIO HS-UART wired to `/dev/cu.BLTH` and `BlueTool`.
- **CPU Frequency, Power, Battery & SuperVOOC Probe**
  - ARM SCMI `0x13` cpufreq (`IcelandCpuFreqProbe.cpp`): Cluster 0 PDP0 & Cluster 1 Prime-core PDP1 fast-channel scaling, TSENS thermal guard, 45s `4.23 GHz` boot boost, low desktop idle OPP, and adaptive wakeups.
  - Native SM8850P SOCCP PMIC GLINK BATTMGR (`IcelandBatteryProbe.cpp`): zero timeouts, fixed property table, `AppleSmartBattery` + `BatteryData` (`100%` health, aligned `mAh` units), plus SOCCP `0x300` USB-PD/PPS `9V / 27W` and `5A` FCC unlock.
  - Read-only SPMI observer hardware buttons (`IcelandButtonsProbe.cpp`: Power / Vol+ / Vol-) and PSCI `SYSTEM_OFF` / `SYSTEM_RESET` (`IcelandPlatformPower.cpp`, avoiding OnePlus XBL 900E crashdumps).
  - SuperVOOC Phase B1 / B1.5 / B1.6 (`IcelandSuperVooc.cpp`): dual Southchip `SC8547D` I2C probe & live ADC telemetry (IBUS/VBUS/VAC/VBAT/VOUT), `WCD939x` DPDM switch probe (with `GENI_IF_DISABLE` clear), and safe VOOC PHY handshake probe (**charge-pump switching stays OFF for safety**).
- **Repository Hygiene & Portable Builds**
  - Eliminated machine-specific hardcoded paths via portable `scripts/` wrappers and environment overrides; hardened `.gitignore` for strict zero-binary compliance with green `porting-record` CI.

### Subsystem Status

See [porting.toml](porting.toml) for structured hardware inputs, findings, and CI-validated evidence.

| Area | Status | Highlights |
| --- | --- | --- |
| Storage | `device-verified` | SM8850P UFS 4.1 (`IcelandUfs` + `IcelandSourceStorage`), 300 GiB `sda16 unixnu` root + persistent APFS Data, serialized heartbeat flush |
| GPU | `device-verified` | Adreno 840 KMD + pure `UniXNU/NativeMetal` (`AGXAccelerator`), `gpuIrq` guard, DCVS, coherence probe, 45s boost & `160 MHz` idle power-save |
| Display | `device-verified` | 3392×2400 `NativeLegacyDisplay` + DPU 13.0 direct scanout (`IcelandDpuDirect.cpp`) + `vsync-lock` + dual `KTZ8869` backlight |
| Input & USB | `device-verified` | `NT36536` PIO/FIFO SPI touch (100% HW CRC + `AppleUserHIDEventDriver`) + DWC3 `AppleUSBXDCI`/`AppleUSBXHCI` |
| Audio | `device-verified` | ADSP/GLINK + `IcelandAdspFirmware.c` + 6× `TFA9866` `PRIMARY_TDM_RX_0` 4-step DAPM + 2-stage HPF/EQ + `ShengAudioService` |
| Network & BT | `device-verified` | PCIe0 + QMP Gen3x2 PHY + SMMU + `WCN7860` `Ath12kWifi` + Normal-NC DMA (`IcelandWifiRuntime`/`IcelandWifiNet`) + QUP3 SE5 `/dev/cu.BLTH` |
| Power & CPU | `implemented` | PSCI shutdown/reset, SCMI PDP0/PDP1 cpufreq + TSENS + 45s 4.23 GHz / low idle OPP, SOCCP BATTMGR (`AppleSmartBattery` 100% health / USB-PD 9V 27W / 5A FCC), SPMI buttons, safe `SC8547D` SuperVOOC probe (CP off) |
| Packaging & Diagnostics | `implemented` / `device-verified` | 9-patch `xnu-12377` series, `rawdump` `OPD2513LOG01` persistent boot log loop + PSCI auto-return |

### Repository Structure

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

### Build Prerequisites & Local Inputs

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
