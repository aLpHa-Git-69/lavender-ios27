# lavender-ios27

Experimental port of **Darwin 27 / XNU 12377.121.6 (iOS 27)** to the **Xiaomi Redmi Note 7 (`lavender`, Qualcomm SDM660, ARMv8.0-A)**, combining:

- **[hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel)** — `xnu-12377.121.6` kernel overlays/patches, APFS + ramfs + stand-in kexts, GICv3, PSCI SMP, `tb24=1`, and Darwin 27 userland tools.
- **[lavender-ios16](https://github.com/aLpHa-Git-69/lavender-ios16)** — bare-metal Android `recovery` boot shim (`shim/`), Qualcomm SDM660 `lavender_dtb.bin`, `SANTONILOG1` eMMC ring-buffer logger, and `SDCC v5` eMMC block driver (`emmcroot0`).

## Current Status & Phased Bring-up

> [!IMPORTANT]
> **Two-Phase Safety Policy (`userdata` protection)**
> Your `lavender` device currently has a working **iOS 16** root filesystem flashed on `userdata`.
> During **Phase 1**, **only** `recovery` is flashed with diagnostic boot images configured with `emmcrw=0`. `userdata` is strictly read-only.

| Phase | Goal | Target Partition | Rootfs Safety | Status |
| --- | --- | --- | --- | --- |
| **Phase 1** | Boot `mach.development.bcm2837` (`xnu-12377.121.6`) via `recovery` shim, bring up live framebuffer console & `SANTONILOG1` log capture | `recovery` only | `emmcrw=0` (read-only) | Passed on hardware (boots to `vfs_mountroot` on `emmcroot0`) |
| **Phase 2** | Extend `a64emu.c` for ARMv8.0 userland (`LSE`/`RCPC`), package iOS 27 (`iPhone12,1`) APFS sparse image, flash to `userdata`, and boot Darwin 27 userland | `recovery` + `userdata` | `emmcrw=1 rootrw=1` | Ready to start (`lavender-metal` noted for GPU) |

## Repository Highlights

- `build.config.lavender` & `arch/arm64/configs/kconfig/lavender.config` — ARMv8.0 (`-mcpu=cortex-a53 -DLAVENDER_ARMV80=1`) XNU build profile.
- `arch/arm64/include/pexpert/BCM2837.h` & `kernel/host/xnu-clang` — disables `__ARM_AMP__` (selecting `CONFIG_SCHED_CLUTCH` over `CONFIG_SCHED_EDGE`), disables `__ARM_PAN_AVAILABLE__`, and strips `-Xclang +pan` when `XNU_ARMV80=1`.
- `arch/arm64/kernel/gic_v3_irq.c` — reads optional `/arm-io/gic/vtimer-intid` (SDM660 uses non-secure EL1 physical PPI `19` rather than `27`).
- `drivers/board/lavender_sdhci.c` — SDM660 SDCC v5 eMMC driver publishing `emmcroot0` (`userdata` GPT slice) + `SANTONILOG1` persistent log ring to `SYSTEM` sectors `0..8192`.
- `fs/apfs/apfs_vnops.c` — handles `FSIOC_KERNEL_ROOTAUTH` in `apfs_vnop_ioctl()` so XNU 12377 APFS root mount authentication succeeds on `emmcroot0`.
- `shim/` & `tools/lavender/` — upgraded for XNU 12377 (`BOOT_LINE_LENGTH=1024`, `dyld_chained_fixups` `CHAINED_PTR_START_MULTI` rebasing, `v_display` verbose console control, N104AP / `iPhone12,1` synthetic ADT).
- `.github/workflows/xnu-ios27.yml` — runs host checks, builds XNU on macOS (`macos-15-intel`), audits `otool -tV` for zero ARMv8.1+ LSE/PAN instructions, and packs `shim-boot-ios27-{diag,1cpu,}.img`.
- `.github/workflows/rootfs-ios27.yml` — manual workflow (`workflow_dispatch`) to unpack/strip an iOS 27 IPSW into `ios27-root.simg`.

## Documentation

- [docs/PROGRESS.md](docs/PROGRESS.md) — Bring-up milestones, port changelog, and verified CI outputs.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Technical architecture mapping `xnu-8796` (iOS 16) forward to `xnu-12377.121.6` (iOS 27) on SDM660.
- [docs/TESTING.md](docs/TESTING.md) — Flashing instructions, boot verification, and `SANTONILOG1` extraction steps.
