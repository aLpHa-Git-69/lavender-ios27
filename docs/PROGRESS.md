# Bring-up Progress Log (`lavender-ios27`)

This document tracks every milestone from repository creation through GitHub Actions CI verification and on-device testing on Xiaomi Redmi Note 7 (`lavender`, SDM660).

## Phase 1: XNU 12377.121.6 Kernel & Bare-Metal Shim Port

### 1. Base Integration (`hakios-xnu-kernel` + `lavender-ios16`)
- Imported `hakios-xnu-kernel` (`xnu-12377.121.6` assembly, APFS/ramfs, IOKit/AMFI/Sandbox stand-ins, GICv3, PSCI SMP, `tb24=1`, Darwin 27 tools).
- Imported `lavender-ios16` bare-metal Android `recovery` shim (`shim/`), Qualcomm SDM660 `resources/lavender_dtb.bin`, and packaging helpers under `tools/lavender/`.

### 2. ARMv8.0-A (Cortex-A73 / A53) ISA Compatibility
- Added `build.config.lavender` with `XNU_ARMV80=1` and `XNU_CPU_FLAGS="-mcpu=cortex-a53 -DLAVENDER_ARMV80=1"`.
- Updated `kernel/host/xnu-clang` to strip `-Xclang -target-feature -Xclang +pan` when `XNU_ARMV80=1`.
- Guarded `__ARM_AMP__` and `__ARM_PAN_AVAILABLE__` in `arch/arm64/include/pexpert/BCM2837.h` under `#if !defined(LAVENDER_ARMV80)`:
  - Disabling `__ARM_AMP__` avoids `CONFIG_SCHED_EDGE` heterogeneous P/E assumptions and selects `CONFIG_SCHED_CLUTCH` matching homogeneous 4x Gold cores (`0x100` cluster).
  - Disabling `__ARM_PAN_AVAILABLE__` eliminates `MSR PAN` (ARMv8.1) faults on Kryo 260.

### 3. SDM660 Board Package, Interrupts, & Persistent Logging
- Created `arch/arm64/boot/dts/lavender/{soc.dtsi,board.dts}` describing SDM660 memory map (`0x80000000`), framebuffer (`0x9d400000`, `1080x2340`), GICv3 (`GICD 0x17a00000`, `GICR 0x17b00000`, `redistributor-stride 0x20000`), and `vtimer-intid = 19`.
- Updated `arch/arm64/kernel/gic_v3_irq.c` to read `/arm-io/gic/vtimer-intid` dynamically and route the virtual/physical timer PPI accordingly.
- Ported SDM660 SDCC v5 eMMC driver to `drivers/board/lavender_sdhci.c` and wired it via `drivers/board/Kconfig` (`CONFIG_LAVENDER_SDHCI`), `drivers/board/drivers.c`, `kernel/patches/0001-build.patch`, and `kernel/patches/0003-iokit.patch` (`IOFindBSDRoot` fast-path for `emmcroot0`).
- Connected early boot log buffering in `arch/arm64/kernel/loader_return.c` to `lavender_log_putc()` / `lavender_log_flush_sync()`, preserving `SANTONILOG1` captures in `SYSTEM` sectors `0..8192`.
- Added `FSIOC_KERNEL_ROOTAUTH` no-op success handling in `fs/apfs/apfs_vnops.c` so `xnu-12377` root APFS mount on `emmcroot0` does not fail authentication.

### 4. Shim & ADT Modernization (`xnu-12377`)
- Bumped `BOOT_LINE_LENGTH` from `608` to `1024` across `shim/loader.c`, `shim/loader_test.c`, `tools/lavender/mkpayload.py`, `tools/lavender/payload_cmdline.py`, and `tools/lavender/repack-shim-cmdline.py`.
- Added chained-fixup (`CHAINED_PTR_START_MULTI` / `0x8000`) rebase handling in `tools/lavender/mkpayload.py`.
- Updated `shim/loader.c` and `shim/loader_test.c` to set `ba->Video.v_display = 0` when `-v` is present (so XNU `-v` live console draws to the panel instead of locking `v_display = 1` graphic mode).
- Updated `tools/lavender/mkadt.py` to emit XNU 12377 requirements: `random-seed` (256B), NVRAM properties (`build_nvram_image()`), `manifest-properties`, `/chosen/{darwin-board,psci-method,display-size,display-rotation}`, `/cpus/cluster-type='P'`, and `/arm-io/gic` with `vtimer-intid` + `redistributor-stride`.

### 5. GitHub Actions Automation
- Created `.github/workflows/xnu-ios27.yml` (`checks`, `build-kernel`, `pack-shim`, `qemu-smoke`) and `.github/workflows/rootfs-ios27.yml` (manual Phase 2 IPSW-to-sparse APFS builder).
- Pending first CI execution and hardware test on `lavender`.

## Phase 2: iOS 27 Rootfs (`userdata`)
- Workflow `.github/workflows/rootfs-ios27.yml` staged (`workflow_dispatch`). Execution deferred until Phase 1 confirms Darwin 27 kernel reaches userland mount / panic on `lavender`.
- Metal / Adreno 512 GPU bring-up reference noted for Phase 2 userland/graphics work: https://github.com/aLpHa-Git-69/lavender-metal.git.
