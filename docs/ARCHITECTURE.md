# Technical Architecture (`lavender-ios27`)

This port adapts **XNU 12377.121.6** (Darwin 27 / iOS 27.2) to run bare-metal on the **Qualcomm SDM660** (`lavender`, Xiaomi Redmi Note 7) via an Android `boot` bare-metal shim.

## 1. Boot & Memory Flow

1. **Qualcomm ABL** decompresses the appended `Image.gz-dtb` (`shim/out/Image.gz` + `resources/lavender_dtb.bin`) and jumps to `shim/start.S` with the Linux FDT pointer in `x0`.
2. **Bare-Metal Shim (`shim/`)**:
   - Clears the `1080×2340` linear framebuffer (`0x9d400000`, 32 bpp BGRX) to solid red and configures PSCI secondary entry points for the 4× Cortex-A73 Gold cluster (`0x100..0x103`; Cortex-A53 Silver cores lack 16 KiB `TGran16` in silicon).
   - Unrolls Mach-O segments (`mach.development.bcm2837`) with 1024-byte `boot_args` (`BOOT_LINE_LENGTH=1024`, header size `1152`, segment-table offset `0x448`) and applies `DYLD_CHAINED_PTR_ARM64E_*` / `CHAINED_PTR_START_MULTI` rebasing.
   - Hands off `boot_args` physical address in `x0` and embedded `N104AP` Apple Device Tree (`MEM_SIZE = 0x5e000000`, `1504 MiB` at `[0xa0000000..0xfe000000)` matching 3 GB `lavender` `/proc/iomem`) to XNU entry.

## 2. XNU 12377 vs XNU 8796 Delta

| Component | iOS 16 (`xnu-8796`) | iOS 27.2 (`xnu-12377.121.6` / `lavender-ios27`) |
| --- | --- | --- |
| `boot_args` command line | `BOOT_LINE_LENGTH = 608` | `BOOT_LINE_LENGTH = 1024` |
| Mach-O rebase metadata | Legacy dyld rebase opcodes | `DYLD_CHAINED_PTR_ARM64E_*` & `CHAINED_PTR_START_MULTI` (`0x8000`) |
| Kernel ARMv8.0 build | Custom non-LSE/non-PAN patchset | `XNU_ARMV80=1` + `LAVENDER_ARMV80=1` (`-mcpu=cortex-a53`, strips `+pan`, disables `__ARM_PAN_AVAILABLE__` & `__ARM_AMP__`, uses `CONFIG_SCHED_CLUTCH`) |
| Userland ARMv8.1–8.4 ISA | Limited LSE emulation | Full pure-integer `a64emu.c` trap emulation for `LSE`, `RCPC`, `DC CVAP`, `FEAT_FP16`, `FEAT_RDM`, `FEAT_DotProd`, `FEAT_FCMA`, `FEAT_FlagM` |
| Interrupt controller | Hardcoded PPI | GICv3 + ADT `/arm-io/gic/vtimer-intid` (`19` for SDM660 EL1 timer) |
| Required ADT properties | Minimal D22AP nodes | `N104AP` (`iPhone12,1`), 256B `random-seed`, NVRAM binary, `/options`, `/product`, `manifest-properties`, `psci-method="smc"`, `cluster-type='P'`, `828×1792@2x` |
| APFS root authentication | Bypassed directly | Explicitly handles `FSIOC_KERNEL_ROOTAUTH` in `fs/apfs/apfs_vnops.c` |

## 3. SDM660 Hardware Drivers (`drivers/board/` & `drivers/iokit/`)

- **Storage & Persistent Log (`lavender_sdhci.c`)**: SDCC v5 eMMC driver (`HS200 192 MHz`, 16-phase CMD21 tuning, `148 MB/s` ADMA2) publishing `emmcroot0` (`userdata`) with `IOFindBSDRoot` fast-path (`0003-iokit.patch`) and synchronous `SANTONILOG1` ring flusher to raw `SYSTEM` sectors `0..8192`.
- **Adreno 512 GPU & Metal (`lavender_gpu.c`, `LavenderGPU.cpp`, `components/lavender-metal/`)**: Powers GPU GX/CX/VBIF at `588 MHz`, loads Qualcomm A512 ZAP/PFP/PM4 firmware from `LAVFW1` (`cache` LBA 0), mounts zero-wear `LAVUPD1` (`cache` LBA 512) `ramfs` overlays over `/hakios/lib/LavenderMetal.bundle`, provides a `224 MB` (`8×32 MB`) contiguous `<4 GB` GPU memory pool with a dynamic `2048`-entry handle table, and runs Mesa 25.0.7 AIR→NIR→`ir3` shaders (including `RenderBox` `air.render_target` and `air.function_constant` fixes).
- **Display (`MiniIOMobileFramebuffer.cpp`)**: Brackets `ml_io_map_wcomb()` with `hakios_normal_nc_lo/hi` so `0x9d400000` maps as `Normal-NC` Write-Combine, allocates `<4 GB` contiguous `828×1792` scanout surfaces, performs 4-core parallel `flush_dcache64` + L1-cached nearest-row scaling with duplicate-row reuse.
- **CPU Frequency (`lavender_cpufreq.c`)**: SDM660 Gold PLL + OSM/CPRh driver (runs at `1.75 GHz @ 868 mV` when TrustZone blocks `SCM_IO_WRITE` to OSM/CPRh).
- **Input, Power, & Time (`lavender_touch.c`, `lavender_keys.c`)**: TLMM bit-bang I2C Novatek NT36672A touch (`GPIO2/3/66/67`), SPMI arbiter v3 (`0x0800f000`) buttons, PM660L WLED4 hardware backlight (`BL_WLED`), PM660 FG Gen3/SMB2 battery (`hakios_battery_report()`), and PM660 RTC (`hakios_rtc_set()`).
- **USB Live Log (`lavender_usb.c`)**: SDM660 DWC3 (`0x0a800000`) + QUSB2 PHY (`0x0c012000`) CDC-NCM Ethernet gadget (`ue0`, `192.168.7.2`) streaming `SANTONILOG1` console bytes over UDP to `192.168.7.1:5140`.
