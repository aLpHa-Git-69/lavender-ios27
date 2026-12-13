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

### 5. GitHub Actions Automation & Verified Phase 1 Build
- Created `.github/workflows/xnu-ios27.yml` (`checks`, `build-kernel`, `pack-shim`, `qemu-smoke`) and `.github/workflows/rootfs-ios27.yml` (manual Phase 2 IPSW-to-sparse APFS builder).
- Verified CI run [`46897684767`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/46897684767) (`6f9280a`):
  - `checks`: `tools/boards.py check`, `tools/kconfig.py check`/`list bringup lavender`, `check_payload.py --dtb`, `mkadt.py`, `shim/{host_test,loader_test,gic_test}`, and `kernel/verify.sh` (`xnu-12377.121.6 + 206 overlay files + 7 patches`) all passed; added `osfmk/arm64/vm_bsd.c` (`MACH_KERNEL_PRIVATE`) to `kernel/syntax-check.skip`.
  - `build-kernel` (`8m45s`, `macos-15-intel`): compiled `mach.development.bcm2837` (`16.9 MiB` slimmed via `strip -S -x`), verified `_lavender_sdhci_init`/`_lavender_sdhci_rootdev`/`_lavender_log_putc`/`_lavender_log_flush_sync`/`_gic_vtimer_intid`, and passed `otool -tV` ARMv8.0 audit (`0` LSE atomics and `0` `MSR PAN` instructions); uploaded artifact `xnu-ios27-kernel` (`15615361801`).
  - `qemu-smoke` (`4m26s`): booted ARMv8.0 XNU 12377.121.6 across 4 CPUs (`GenericARMPE: all started: 4 processors running`, AMFI/Sandbox stand-ins, `MiniIOMobileFramebuffer`) to `IOFindBSDRoot` (`qemu-smoke-log`, `15615507638`).
  - `pack-shim` (`29s`): packed `lavender-ios27-boot-img` (`15615592537`, `19,719,185` bytes; all 3 images `6.9M` <= `7,340,032`-byte ABL limit, `emmcrw=0` verified on diag/1cpu):
    - `shim-boot-ios27-diag.img`: SHA-256 `7e4fe729729345e09151cb95667b44084e877c3382dc7fa11f04b2da828fe629`
    - `shim-boot-ios27-1cpu.img`: SHA-256 `3a2caaf161f601c535aa36aa606b1b5e0bab593167f65b8375069aa16cf691df`
    - `shim-boot-ios27.img`: SHA-256 `7b10c7987acf1f304d5ee99a072a6523fae618e8c660c75fd5b5dae343bc4c5e`
- Ready for Phase 1 hardware test on `lavender` (preserving iOS 16 `userdata`).

### 6. On-Device Hardware Bring-Up Log (`lavender`)
- **Test #1 (`shim-boot-ios27-diag.img`, `46900665846`)**:
  - **Passed**: Bare-metal shim jump, MMU + GICv3 init (`virtual timer on PPI 19`), PSCI SMP 4-CPU bring-up (`processors 0..3` online), `Scheduler: init of clutch`, `zone_init`, `minicrypto` registration, `iBoot Stage 2 version: lavender-shim`, `vnguard` + `AMFI` + `Sandbox` MAC policies, `IOServicePH` (`0x30`).
  - **Stopped at**: `IOPlatformExpert.cpp:1741` — `Assertion failed: gOptionsEntry != NULL`.
  - **Fix (`v2`)**: Updated `tools/lavender/mkadt.py` to emit `/options`, always include `/product`, add `/chosen` boot-manifest properties (`secure-boot`, `production-cert`, `development-cert`, `software-behavior`), and add root device properties (`platform-name`, `serial-number`, `mlb-serial-number`, `model-number`, `region-info`, `regulatory-model-number`).

- **Test #2 (`shim-boot-ios27-diag-v2.img`, `0255ae9`) — Phase 1 COMPLETE**:
  - **Passed**:
    - `GenericARMPE: platform "N104AP"`, `GenericARMCPU: cpu 0..3 (phys id 0x100..0x103)`, `GenericARMPE: all started: 4 processors running`.
    - `MiniIOMobileFramebuffer: display 1080x2340 on a panel of 1080x2340 (4320 bytes per row)`.
    - `LAVENDER SDHCI` / `WHYRED SDHCI`: `HOST_VERSION 0x6602`, Samsung eMMC `DD68MB`, 25 MHz 8-bit HS + ADMA2 (`16871 KiB/s`), `system` (`0x220000`, `3584 MiB`), `userdata` (`0xec0000`, `22267 MiB`, read-only), `BSD root: emmcroot0, major 1, minor 0`.
    - `LAVENDER LOG: console log flusher active on SYSTEM partition`.
  - **Stopped at**: `bsd_init.c:951` (`panic: rootvp not authenticated after mounting`) after `vfs_mountroot()` mounted `userdata` read-only — expected in Phase 1 because `userdata` still holds iOS 16 HFSX (whereas `fs/apfs/apfs_vnops.c` already returns `0` for `FSIOC_KERNEL_ROOTAUTH`).

## Phase 2: iOS 27 Rootfs (`userdata`) & Userland Bring-Up
- **ARMv8.0 Userland Emulation (`arch/arm64/kernel/a64emu.c`, `c566a1c`)**:
  - Extended `hakios_a64emu` with sleepable mutex `a64emu_lse_mtx` and emulation for ARMv8.1/v8.2 LSE (`CAS*`, `CASP*`, `LDADD`, `LDCLR`, `LDEOR`, `LDSET`, `LDSMAX`, `LDSMIN`, `LDUMAX`, `LDUMIN`, `SWP`), `LDAPR*` (`RCPC`), and `DC CVAP`/`CVADP`.
  - Passed `otool -tV` ARMv8.0 kernel audit (`0` LSE, `0` `MSR PAN`).
- **Standalone `emmcroot0` + Embedded `/hakios` (`c566a1c`)**:
  - Updated `init/stage0.c` to probe `/hakios/sbin/init` directly inside the root APFS volume before falling back to `/dev/md1`.
  - Updated `darwin/tools/mkimage26.py`, `darwin/userland/env.sh`, and `darwin/userland/root26-darwin.sh` (`COMPILE_ONLY=1` / `SKIP_COMPILE=1`) to embed the `/hakios` overlay + launchd jobs into `System`.
  - Added verbose Phase 2 boot image `shim-boot-ios27-rw-diag.img` (`cpus=4 sweetlog=1 emmcrw=1 rootrw=1 rd=emmcroot0 cs_enforcement_disable=1 unentitled_ios_sim_launch=1 launchd_unsecure_cache=1 tb24=1 debug=0x8 -v keepsyms=1 wdt=-1 lavender`).
- **Shim Boot Screen Reverted (`3b696f3`)**:
  - Removed `shim/apple_logo.h` and `con_draw_apple_logo()`, restoring `con_clear(RED)` (`0xffff0000U`) solid red shim boot screen.
- **Verified Phase 2 Rootfs Build (`rootfs-ios27.yml`, run [`47085573694`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/47085573694), `1e4984d`)**:
  - Built iOS 27.2 (`24B119`, `iPhone12,1`) pruned standalone APFS image with `pacstrip` + `fips26.py` + embedded `/hakios` (`62,621` files, `3,207` arm64e Mach-Os rewritten, `612` launchd jobs, `37` LaunchAngels).
  - Artifact `lavender-ios27-rootfs` (`15710341093`): `ios27-root.simg` (`4,506,169,948` bytes sparse from `4,524,724,224` bytes raw, SHA-256 `b38ad61090f0a1fd696e594d5f059f977a3d6302cebccb12d2415f2b9f5ecd2d`).
- **Verified Phase 2 Kernel & Shim Build (`xnu-ios27.yml`, run [`47088099053`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/47088099053), `3b696f3`)**:
  - `checks` (`28s`), `build-kernel` (`6m40s`), `pack-shim` (`35s`), `qemu-smoke` (`50s`) all passed; uploaded `lavender-ios27-boot-img` (`15710477491`, `26,305,200` bytes):
    - `shim-boot-ios27-1cpu.img`: SHA-256 `631f447d32cca9a95b34775be163bae731f6ffb4b352196bd17bd6c95563b71a`
    - `shim-boot-ios27-diag.img`: SHA-256 `ee3738d69790fb8d28f3ba8de317ea913feedf6d4fc9da06b87db637f501af1d`
    - `shim-boot-ios27-rw-diag.img`: SHA-256 `8605987d3a8d8adf9f3e8d48f5ed5ffef9fa8702f2ce9c0e3a7465b27fc09033`
    - `shim-boot-ios27.img`: SHA-256 `d14c53a647259332fcdbd9a97966401213c3df0be586f38fbb32e2376a91f3ab`
- **3 GB `lavender` Physical RAM Fix, `N104AP` ADT, & ARMv8.1–8.4 Userland Emulation (`893b818`)**:
  - Live `/proc/iomem` from 3 GB `lavender` showed physical DRAM ends at `0xfeac0000` (`a0400000-feabffff`); old `MEM_SIZE = 0x80000000` (`0xa0000000..0x120000000`) caused a silent bus hang once XNU allocated past `~1 GB`. Updated `tools/lavender/mkadt.py` `MEM_SIZE = 0x5e000000` (`1504 MiB`, `[0xa0000000..0xfe000000)`), eliminating the hang completely (verified 10+ min uptime).
  - Updated `tools/lavender/mkadt.py` (`--product-adt`) to preserve all 78 `/product` properties + `haptics`/`camera` from decoded iOS 27.2 `DeviceTree.n104ap.im4p` and advertise `828×1792@2x` (`iPhone12,1`) display geometry (`disp0` + `/chosen/display-size` + `display-scale`).
  - Boot #11 (`systrace=1`) captured `backboardd` `SIGILL` on `0x1eee1001` (`fmov h1, #1.0`, ARMv8.2 `FEAT_FP16`). Implemented complete pure-integer (`-mgeneral-regs-only`) userland emulation in `arch/arm64/kernel/a64emu.c` for `FEAT_FP16` (scalar + SIMD), `FEAT_RDM` (`SQRDMLAH`/`SQRDMLSH`), `FEAT_DotProd` (`SDOT`/`UDOT`), `FEAT_FCMA` (`FCMLA`/`FCADD` FP16), and `FEAT_FlagM` (`CFINV`/`RMIF`/`SETF8`/`SETF16`), verified `28,898 / 28,898` bit-exact against real ARMv8.2 hardware.
- **FIRST LIVE iOS 27.2 LOCK SCREEN BOOT ON `lavender` (Boot #12, CI run [`47178977655`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/47178977655))**:
  - Flashed `shim-boot-ios27-p4-diag-n104.img` to `boot` (`/dev/block/mmcblk0p60`).
  - `backboardd` rendered the native Apple boot logo and transitioned cleanly to the full **iOS 27.2 Lock Screen** (`SpringBoard` + `PosterBoard` + status bar + home bar).
- **Novatek NT36xxx Touchscreen Driver Port (`drivers/board/lavender_touch.c`)**:
  - Ported SDM660 TLMM bit-bang I2C (`0x03000000`, SDA=GPIO2, SCL=GPIO3, RST=GPIO66, IRQ=GPIO67) Novatek NT36672A touchscreen driver from `lavender-ios16` (`santoni_touch.c`, including `0x01`/`0x62` endpoint selection skipping `0x30`, `0x69` firmware boot, push-pull SCL, IRQ-gated polling, and partial frame reads).
  - Wired into `drivers/board/Kconfig` (`CONFIG_LAVENDER_TOUCH`), `arch/arm64/configs/kconfig/lavender.config`, `drivers/board/drivers.c`, and `kernel/patches/0001-build.patch`, normalizing `1080×2340` coordinates to `0..65535` `HAKIOS_TOUCH_DOWN` / `MOVE` / `UP` events for `/dev/hakios-touch`.
  - **Verified live on hardware (Boot #13)**: `SANTONILOG1` confirmed `backboardd` received live `DOWN`/`MOVE`/`UP` samples (`sample type 1/2/3 finger 0 at 33344 65535 -> 34984 55644`) before the display entered sleep (`touch detection mode 0`). Switched `lavender_touch.c` logging to `hakios_say()` so probe/timing stats also record in `SANTONILOG1`.
- **PM660/PM660L Hardware Buttons Driver Port (`drivers/board/lavender_keys.c`, `46b68a2`)**:
  - Ported SDM660 read-only SPMI PMIC arbiter v3 (`0x0800f000`) button driver from `lavender-ios16` (`sweet_keys.c`, patches `0060` + `0201`): Power (`PM660 PON KPDPWR` → `HAKIOS_BUTTON_LOCK`), Volume Down (`RESIN` → `HAKIOS_BUTTON_VOLUME_DOWN`), and Volume Up (`PM660L GPIO7` → `HAKIOS_BUTTON_VOLUME_UP`).
  - **Verified live on hardware**: booted with working touch + hardware buttons.

## Phase 3: Max Performance (2.21 GHz CPU, 192 MHz eMMC, 588 MHz Adreno 512 Metal, Blur & Wallpaper)
- **4× Cortex-A73 Gold Max Clock (`2.21 GHz`, `drivers/board/lavender_cpufreq.c`)**:
  - Ported SDM660 Gold `OSM` (`0x179c2000`) + `CPRh` (`0x179c4000`) open-loop frequency/voltage scaling (`0331`/`0332`/`0333`) defaulting to `2208 MHz` @ 1068 mV (auto-capping to `1747 MHz` if TZ rejects `SCM_IO_WRITE`, with fallback to `1113.6 MHz` Gold PLL).
  - Note on 8 cores: SDM660's 4× Cortex-A53 Silver cores lack ARMv8 16 KiB translation granule support in silicon (`ID_AA64MMFR0_EL1.TGran16 == 0`), so XNU 12377 (16 KiB pages) can only run on the 4× Cortex-A73 Gold cluster.
- **eMMC HS200 (`192 MHz`) & PM660L WLED4 Backlight**:
  - Enabled HS200 `192 MHz` default (`sweetemmc_mode=3`) with 16-phase CMD21 tuning and 3-round FNV-1a verification in `drivers/board/lavender_sdhci.c`.
  - Ported PM660L WLED4 hardware backlight (`0336`) into `drivers/board/lavender_keys.c` and wired `BL_WLED` backend in `drivers/board/backlight.c`.
- **Adreno 512 GPU (`588 MHz`) + `LavenderMetal.bundle` (`arm64e`)**:
  - Ported `drivers/board/lavender_gpu.c` (`lavgpu=30`, `lavgpuclk=588`, `lavvbif=1`) with `LAVFW1` raw eMMC `cache` partition firmware fallback (plus `tools/lavender/pack_gpufw.py`) so the phone's own `/vendor/firmware` blobs load cleanly without committing proprietary firmware or needing writable Linux APFS.
  - Ported `drivers/iokit/LavenderGPU.cpp` (`64 MB` contiguous pool, `IOAcceleratorES` binding to `LavenderMetal`/`LavenderMetalDevice`) and updated `drivers/iokit/MiniIOMobileFramebuffer.cpp` to allocate contiguous `<4 GB` scanout surfaces on `lavender` with dcache sync.
  - Imported `components/lavender-metal/` (`Adreno 512` A5xx PM4 + Mesa 25.0.7 AIR→NIR→`ir3` compiler) with iOS 27 `Metal.framework` SPI methods (`targetDeviceInfo`, `targetDeviceArchitecture`, `supportsVertexAmplificationCount:`, `supportsExtendedXR`, `newCommandQueueWithDescriptor:`, `commitWithDeadline:`, `setThreadgroupPackingDisabled:`), built as `arm64e` via `darwin/userland/lavender-metal.sh`, and wired `METAL=1` + `LavenderMetal.bundle` into `root26-darwin.sh`, `mkimage26.py`, and `rootfs-ios27.yml`.
- **Wallpaper & Liquid Glass → Normal Blur**:
  - Disabled iOS 27 Liquid Glass ("Solarium") via FeatureFlags (`UIKit`, `SwiftUI`, `SpringBoard`, `CoreUI`, `ControlCenter`: `Solarium = False`) and enabled `EnhancedBackgroundContrastEnabled` + `ReduceTransparencyEnabled` in `com.apple.Accessibility.plist`, while keeping `CollectionsPoster` + `libhakios-wallpaper.dylib` pre-rasterized Stripe wallpaper.
