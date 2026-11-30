# AGENTS.md — UniXNU-opd2513

- Target hardware: OnePlus Pad 3 Pro (`OPD2513` / `OP6547L1`, SM8850P, 16 GB RAM).
- OS profile: upstream `macos-27.3-26C5035r` (`arm64e`).
- Hardware ground truth lives in `../../evidence/phase0/HARDWARE_BASELINE.md` and `live.dts`. Never import unverified addresses or sizes from other boards.
- Keep all proprietary blobs, IPSWs, kernelcaches, and backups outside Git.
- Active stock Android slot is `_b` (`slot-a` is marked `unbootable: yes`); never switch to slot `a` or overwrite stock partitions without explicit approval and verified backups.
