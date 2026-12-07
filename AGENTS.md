# AGENTS.md — UniXNU-iceland

## 简体中文
- **目标硬件**：一加平板 3 Pro（`OPD2513` / `OP6547L1`，高通 `SM8850P`，16 GB RAM）。
- **目标系统**：上游 `macos-27.3-26C5035r`（`arm64e`）。
- **硬件真值来源**：以本机实采 `../../evidence/phase0/HARDWARE_BASELINE.md` 与 `live.dts` 为唯一基准，禁止直接套用其他机型未经验证的寄存器地址或内存大小。
- **严禁提交二进制**：所有闭源固件、IPSW、DMG、AEA、kernelcache、编译产物与备份均必须保留在 Git 之外。
- **双槽位保护**：原厂 Android 活跃槽位为 `_b`（`slot-a` 为 `unbootable: yes`），未经明确许可与备份校验，禁止切换至 `a` 槽或覆盖原厂分区。

## English
- Target hardware: OnePlus Pad 3 Pro (`OPD2513` / `OP6547L1`, SM8850P, 16 GB RAM).
- OS profile: upstream `macos-27.3-26C5035r` (`arm64e`).
- Hardware ground truth lives in `../../evidence/phase0/HARDWARE_BASELINE.md` and `live.dts`. Never import unverified addresses or sizes from other boards.
- Keep all proprietary blobs, IPSWs, kernelcaches, and backups outside Git.
- Active stock Android slot is `_b` (`slot-a` is marked `unbootable: yes`); never switch to slot `a` or overwrite stock partitions without explicit approval and verified backups.
