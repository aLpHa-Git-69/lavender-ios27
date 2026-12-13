# lavender-ios27 — iOS 27.2 on Xiaomi Redmi Note 7 (`lavender`, SDM660)

> [!NOTE]
> **Project Status: Concluded / Archived (Physical Hardware Limit Reached)**
>
> **iOS 27.2 (`24B119`, Darwin 27 / `xnu-12377.121.6`)** boots bare-metal to the live Lock Screen & Home Screen on a real **Xiaomi Redmi Note 7 (`lavender`, Qualcomm SDM660, 3 GB RAM)** with **Adreno 512 hardware Metal acceleration (`588 MHz`)**, working touch, hardware buttons, WLED4 backlight, PM660 battery & RTC, 32 GB storage reporting, HS200 `192 MHz` eMMC, and DWC3 USB CDC-NCM live logging.
>
> Development is concluded here because `lavender`'s 2017 mid-range SDM660 silicon hits hard physical limits under iOS 27 (details below), leaving no further path to daily-driver smoothness on this chip. Everything built so far is preserved here cleanly and reproducibly for reference and research.

---

## Hardware Status Matrix (`lavender` / SDM660)

| Subsystem | Status | Implementation & Verified Result |
| --- | --- | --- |
| **XNU 12377.121.6 Kernel (`ARMv8.0-A`)** | Working | 4× Cortex-A73 Gold (`0x100..0x103`), `CONFIG_SCHED_CLUTCH`, GICv3 PPI `19`, PSCI SMP, `0` LSE / `0` `MSR PAN` kernel instructions (`otool -tV` audited) |
| **CPU Frequency (`lavender_cpufreq.c`)** | Working (TZ-capped) | `1.75 GHz` (`L=0x5b @ 868 mV`) on 4× Gold cores via SPMI-verified Gold PLL (`2.21 GHz` OSM/CPRh blocked by Qualcomm TrustZone `SCM_IO_WRITE`) |
| **ARMv8.1–8.4 Userland Emulation (`a64emu.c`)** | Working | Pure-integer trap emulator for `LSE` (`CAS*`/`CASP*`/`LDADD`/`SWP`/etc.), `RCPC` (`LDAPR*`), `DC CVAP`, `FEAT_FP16`, `FEAT_RDM`, `FEAT_DotProd`, `FEAT_FCMA`, `FEAT_FlagM` (`28,898/28,898` bit-exact) |
| **Adreno 512 GPU & Metal (`LavenderGPU` + `LavenderMetal.bundle`)** | Working | `588 MHz` Adreno 512 A5xx PM4 + Mesa 25.0.7 AIR→NIR→`ir3` (`arm64e`); `224 MB` multi-chunk contiguous GPU pool (`8×32 MB`), dynamic `2048`-handle table, async streams (`kLavInfo v2`), `RenderBox` `air_to_nir.c` icon/widget shader fixes, `LAVFW1` raw `cache` firmware loader |
| **Display (`MiniIOMobileFramebuffer`)** | Working | `1080×2340` panel (`0x9d400000`, `Normal-NC` Write-Combine mapping via `hakios_normal_nc_lo/hi`), `828×1792@2x` (`N104AP`) scanout surfaces, 4-core parallel dcache flush + nearest-row cached scaling (`19.5 ms/frame` in Boot #22; further optimized with duplicate-row reuse in `0e10de4`) |
| **Touchscreen (`lavender_touch.c`)** | Working | Novatek NT36672A via SDM660 TLMM bit-bang I2C (`GPIO2/3/66/67`) → `/dev/hakios-touch` |
| **Hardware Buttons (`lavender_keys.c`)** | Working | PM660 PON (`KPDPWR` lock, `RESIN` vol-down) + PM660L `GPIO7` (vol-up) over SPMI arbiter v3 (`0x0800f000`) |
| **Backlight (`lavender_keys.c` + `backlight.c`)** | Working | PM660L WLED4 hardware backlight (`BL_WLED`) |
| **Storage & Rootfs (`lavender_sdhci.c` + `ramfs.c`)** | Working | Samsung eMMC HS200 `192 MHz` (`148 MB/s` ADMA2, 16-phase CMD21 tuning), standalone APFS on `emmcroot0` (`userdata`), `32 GB` reported capacity, zero-wear `LAVUPD1` `ramfs` overlay on `/hakios/lib/LavenderMetal.bundle` (`cache` partition) |
| **Battery (`lavender_keys.c` + `battery.c`)** | Working | Real PM660 FG Gen3 (`SOC`, `VBAT`, `IBAT`, `TEMP`) + SMB2 charging/unplug state wired into `hakios_battery_report()` (`IOPMPowerSource` / `HakiosBattery`) |
| **Date & Time (`lavender_keys.c` + `rtc.c`)** | Working | PM660 RTC (`PPID 0x060`) + boot-arg `epoch=` / `rtc_off=` wired into `hakios_rtc_set()` |
| **Logging (`SANTONILOG1` & `lavender_usb.c`)** | Working / Ported | Persistent `SANTONILOG1` raw eMMC ring buffer (`SYSTEM` sectors `0..8192`) + ported DWC3 USB CDC-NCM Ethernet (`ue0` `192.168.7.2`) with live UDP console log (`192.168.7.1:5140`) |
| **Wallpaper & UI Blur** | Working | Pre-rasterized `CollectionsPoster` Stripe wallpaper; iOS 27 Liquid Glass ("Solarium") disabled via FeatureFlags in favor of standard blur |
| **4× Cortex-A53 Silver Cores** | Impossible (Silicon) | Cortex-A53 lacks 16 KiB translation granule (`ID_AA64MMFR0_EL1.TGran16 == 0`); XNU 12377 requires 16 KiB pages |
| **Wi-Fi / Bluetooth / Audio / Camera / Cellular** | Not implemented | Out of scope (no working SDM660 drivers in upstream `lavender-ios16` either) |

---

## Why `lavender` Hits Its Physical Limit on iOS 27

1. **Only 4 of 8 CPU cores can ever run XNU 12377**: SDM660's 4× Cortex-A53 Silver cores do not implement the ARMv8 16 KiB page granule in silicon (`TGran16 == 0`). Because iOS 27 / XNU 12377 strictly uses 16 KiB pages, only the 4× Cortex-A73 Gold cores can boot.
2. **Gold cluster clock locked by Qualcomm TrustZone**: While `lavender_cpufreq.c` implements full OSM/CPRh scaling up to `2.21 GHz`, Qualcomm's signed TZ firmware rejects `SCM_IO_WRITE` to OSM/CPRh registers on retail `lavender`, capping the Gold PLL to **`1.75 GHz`** (`868 mV`).
3. **ARMv8.0-A trap emulation overhead**: iOS 27 binaries target `arm64e` (ARMv8.3+ / Apple A12+). Every `LSE` atomic, `RCPC` load, `FP16`, `DotProd`, `RDM`, `FCMA`, and `FlagM` instruction traps into `EL1` (`arch/arm64/kernel/a64emu.c`) for software emulation.
4. **3 GB RAM / 1.5 GB contiguous XNU window**: On the 3 GB `lavender` variant, usable contiguous DRAM above `0xa0000000` ends at `0xfeac0000` (`1504 MiB` total for XNU, `224 MiB` GPU pool, `backboardd`, `SpringBoard`, `PosterBoard`, and daemons).
5. **Software-scaled framebuffer copy**: `MiniIOMobileFramebuffer` must cache-invalidate, CPU-scale (`828×1792` → `1080×2340`), and Write-Combine copy `~10 MiB` per frame to the bootloader splash framebuffer (`0x9d400000`) without direct MDP5 scanout plane flipping.

---

## Complete Bring-Up Progress Log

### Phase 1: XNU 12377.121.6 Kernel & Bare-Metal Shim Port
1. **Base Integration (`hakios-xnu-kernel` + `lavender-ios16`)**:
   - Combined `xnu-12377.121.6` kernel overlays/patches, APFS/ramfs, AMFI/Sandbox stand-ins, GICv3, PSCI SMP, and Darwin 27 userland tools with `lavender-ios16`'s bare-metal Android boot shim (`shim/`), `resources/lavender_dtb.bin`, and SDM660 `SDCC v5` eMMC driver.
2. **ARMv8.0-A Kernel Compatibility**:
   - Added [`build.config.lavender`](build.config.lavender) (`XNU_ARMV80=1`, `-mcpu=cortex-a53 -DLAVENDER_ARMV80=1`) and updated [`kernel/host/xnu-clang`](kernel/host/xnu-clang) to strip `+pan`.
   - Guarded `__ARM_AMP__` and `__ARM_PAN_AVAILABLE__` in [`arch/arm64/include/pexpert/BCM2837.h`](arch/arm64/include/pexpert/BCM2837.h), selecting `CONFIG_SCHED_CLUTCH` for the homogeneous 4× Gold cluster.
3. **SDM660 Board Package, Interrupts, & `SANTONILOG1`**:
   - Added [`arch/arm64/boot/dts/lavender/`](arch/arm64/boot/dts/lavender/) (`GICD 0x17a00000`, `GICR 0x17b00000`, `vtimer-intid = 19`, framebuffer `0x9d400000` `1080×2340`).
   - Updated [`arch/arm64/kernel/gic_v3_irq.c`](arch/arm64/kernel/gic_v3_irq.c) to read `/arm-io/gic/vtimer-intid` dynamically.
   - Ported [`drivers/board/lavender_sdhci.c`](drivers/board/lavender_sdhci.c) (`emmcroot0` + synchronous `SANTONILOG1` ring flusher to `SYSTEM` sectors `0..8192`) and handled `FSIOC_KERNEL_ROOTAUTH` in [`fs/apfs/apfs_vnops.c`](fs/apfs/apfs_vnops.c).
4. **Shim & ADT Modernization for XNU 12377**:
   - Bumped `BOOT_LINE_LENGTH` from `608` to `1024`, added `CHAINED_PTR_START_MULTI` (`0x8000`) rebasing in [`tools/lavender/mkpayload.py`](tools/lavender/mkpayload.py), restored solid red shim boot screen (`3b696f3`), and updated [`tools/lavender/mkadt.py`](tools/lavender/mkadt.py) for `N104AP` (`iPhone12,1`) ADT layout.
5. **Phase 1 Hardware Verification (Boots #1–#2, [`46897684767`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/46897684767), `0255ae9`)**:
   - **Boot #1**: Reached `IOPlatformExpert.cpp:1741` (`gOptionsEntry != NULL`); fixed by emitting `/options`, `/product`, and boot-manifest properties in `mkadt.py`.
   - **Boot #2**: Booted all 4 Gold cores (`0x100..0x103`), GICv3 PPI `19`, `1080×2340` framebuffer, Samsung eMMC `DD68MB`, and `SANTONILOG1` cleanly to `vfs_mountroot()` on `emmcroot0`.

---

### Phase 2: iOS 27.2 Rootfs, ARMv8.1–8.4 Emulation, & First Live Lock Screen
- **ARMv8.0 Userland Emulation (`c566a1c`, `cd20572`, `893b818`)**:
  - Extended [`arch/arm64/kernel/a64emu.c`](arch/arm64/kernel/a64emu.c) with sleepable-mutex LSE atomics (`CAS*`, `CASP*`, `LDADD`, `LDCLR`, `LDEOR`, `LDSET`, `LDSMAX`, `LDSMIN`, `LDUMAX`, `LDUMIN`, `SWP`), `RCPC` (`LDAPR*`), `DC CVAP`, and full pure-integer (`-mgeneral-regs-only`) `FEAT_FP16`, `FEAT_RDM`, `FEAT_DotProd`, `FEAT_FCMA`, and `FEAT_FlagM` emulation (`28,898/28,898` verified bit-exact against ARMv8.2 hardware).
- **Standalone iOS 27.2 (`24B119`) APFS Rootfs (`1e4984d`, [`47085573694`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/47085573694))**:
  - Built pruned `iPhone12,1` (`24B119`) standalone APFS sparse image (`4.5 GiB`, `62,621` files, `3,207` arm64e Mach-Os rewritten with `pacstrip` + `fips26.py`, embedded `/hakios` probed directly by `init/stage0.c`).
- **3 GB `lavender` DRAM Ceiling & `N104AP` ADT (`893b818`)**:
  - Live `/proc/iomem` showed physical DRAM ends at `0xfeac0000`; clamping `MEM_SIZE = 0x5e000000` (`1504 MiB`, `[0xa0000000..0xfe000000)`) eliminated the silent bus hang after `~1 GB`.
  - Added `--product-adt` support in `mkadt.py` preserving all 78 `/product` properties from decoded `DeviceTree.n104ap.im4p` and `828×1792@2x` geometry.
- **Boot #12 — First Live iOS 27.2 Lock Screen ([`47178977655`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/47178977655))**:
  - `backboardd` rendered the native Apple boot logo and booted live to the **iOS 27.2 Lock Screen** (`SpringBoard` + `PosterBoard` + status bar + home bar).
- **Touchscreen & Hardware Buttons (Boots #13–#14, `cbfbc0a`, `46b68a2`)**:
  - Ported Novatek NT36672A touchscreen ([`drivers/board/lavender_touch.c`](drivers/board/lavender_touch.c)) and PM660/PM660L hardware buttons ([`drivers/board/lavender_keys.c`](drivers/board/lavender_keys.c)); verified live `DOWN`/`MOVE`/`UP` touch samples and Power/Vol+/Vol- on hardware.

---

### Phase 3: Adreno 512 Metal, Max Safe Clocks, Battery/RTC/Storage, & Optimizations
- **Clocks, eMMC HS200, WLED4, & Adreno 512 Metal (`e1ebd6a`, `81efae8`, `5c17420`, `08aa067`)**:
  - Ported [`drivers/board/lavender_cpufreq.c`](drivers/board/lavender_cpufreq.c) (`1.75 GHz` SPMI-verified Gold PLL, TZ-safe fallback), enabled eMMC HS200 `192 MHz` (`148 MB/s`), and wired PM660L WLED4 hardware backlight.
  - Ported [`drivers/board/lavender_gpu.c`](drivers/board/lavender_gpu.c) (`588 MHz` Adreno 512 + `LAVFW1` raw `cache` firmware loader), [`drivers/iokit/LavenderGPU.cpp`](drivers/iokit/LavenderGPU.cpp), and [`components/lavender-metal/`](components/lavender-metal/) (A5xx PM4 + Mesa 25.0.7 AIR→NIR→`ir3` + iOS 27 Metal SPI stubs + MPS compute stubs).
  - Disabled iOS 27 Liquid Glass ("Solarium") via FeatureFlags and preserved Stripe 7370 wallpaper.
  - Added **`LAVUPD1` zero-wear `ramfs` overlay** (`cache` partition offset `256 KiB`) mounted over `/hakios/lib/LavenderMetal.bundle` so Metal/Mesa updates flash in `0.37 s` without ever rewriting the 4.5 GB `userdata` partition.
  - Fixed `wimg_to_pte()` (`hakios_normal_nc_lo/hi`) so `0x9d400000` (below XNU DRAM) maps as true `Normal Non-Cacheable` Write-Combine memory instead of Device memory.
- **Boot #21 — First Hardware-Accelerated Metal Desktop**:
  - `LAVUPD1` mounted cleanly; Adreno 512 @ `588 MHz` executed **2,039 live hardware Metal streams at `5–7 ms/frame`** on the live Lock Screen & Home Screen.
- **Boot #22 — 2.4× Faster Display, Real Battery, Real Clock, & 32 GB Storage (`2628540`, `9b96b5d`, `320b249`, `ccf1e8e`)**:
  - Cut `MiniIOMobileFramebuffer` driver time from `46.7 ms/frame` → **`19.5 ms/frame`** (`fb_filter=0`, L1 burst writes, 4-core parallel `flush_dcache64`).
  - Ported 7 upstream `lavender-metal` optimizations (dropped redundant Write-Combine `memset()`s saving ~100 s at `backboardd` startup, 16 KB-rounded texture buffer cache, rotating `setBytes` ring, `backboardd` shader cache).
  - Wired PM660 FG Gen3/SMB2 battery (`LAVENDER BAT: soc=95% vbat=4129mV ibat=435mA temp=41C`) into `hakios_battery_report()` (`IOPMPowerSource`), PM660 RTC + `epoch=` into `hakios_rtc_set()`, and 32 GB reporting in `fs/ramfs/ramfs.c`.
- **Boot #23 & Final Polish (`ff0b07f`, `98fdeb0`, `0e10de4`)**:
  - **`ff0b07f`**: Fixed Boot #22 GPU OOM & scanout tearing with a **224 MB multi-chunk contiguous GPU pool** (`8×32 MB`), **dynamic `2048`-entry handle table**, `kLavInfo v2` (eliminating async commit vs scanout race), and PM660 battery unplug detection (`usb = chg || st==5 || ma<-20`).
  - **`98fdeb0`** (userland/Mesa build [`49142215724`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/49142215724)): Patched [`components/metal/plugin/tools/mesa/air/air_to_nir.c`](components/metal/plugin/tools/mesa/air/air_to_nir.c) so `RenderBox` `air.render_target` and `air.function_constant` fragment inputs compile cleanly (fixing all 7 refused app-icon & widget shaders in `SpringBoard` and `iconservicesagent`), plus added `setPurgeableState:` and `setStencilReferenceValue:`.
  - **`0e10de4`** (`xnu-ios27` build [`49143647152`](https://github.com/aLpHa-Git-69/lavender-ios27/actions/runs/49143647152)): Ported SDM660 DWC3 USB CDC-NCM gadget ([`drivers/board/lavender_usb.c`](drivers/board/lavender_usb.c): `ue0` `192.168.7.2`, live UDP log to `192.168.7.1:5140`, low-CPU idle polling when unplugged) and added full-row L1-cached duplicate-scanline reuse (`~23%` rows skipped) in [`drivers/iokit/MiniIOMobileFramebuffer.cpp`](drivers/iokit/MiniIOMobileFramebuffer.cpp).

---

## Repository Layout & Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Bare-metal boot flow, XNU 12377 vs XNU 8796 deltas, and SDM660 driver architecture.
- [docs/TESTING.md](docs/TESTING.md) — Flashing instructions (`boot`, `userdata`, combined `cache` `LAVFW1`+`LAVUPD1`), `SANTONILOG1` extraction, and USB CDC-NCM live log capture.
- [docs/PROGRESS.md](docs/PROGRESS.md) — Mirror of this bring-up log.
- `.github/workflows/xnu-ios27.yml` — Automated host checks, macOS XNU ARMv8.0 build + `otool -tV` audit, QEMU smoke test, and Android `boot` shim packaging.
- `.github/workflows/rootfs-ios27.yml` — Manual workflow (`workflow_dispatch`) building userland (`LavenderMetal.bundle` + Mesa 25.0.7) and the `iPhone12,1` iOS 27.2 sparse APFS rootfs.

> [!CAUTION]
> **Proprietary binaries are never committed to this repository.** You must supply your own `iPhone12,1` iOS 27.2 IPSW (for `rootfs-ios27` and optional decoded `DeviceTree.n104ap.im4p`) and your own Redmi Note 7 `/vendor/firmware/{a512_zap.*,a530_*.fw}` blobs (packed locally with `tools/lavender/pack_gpufw.py`).

## Credits & References

- [hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) — XNU 12377.121.6 kernel patches, APFS/IOKit/AMFI stand-ins, and Darwin 27 userland
- [lavender-ios16](https://github.com/pcorezzola/lavender-ios16) — SDM660 bare-metal shim, SDCC v5 eMMC, NT36xxx touch, PM660/PM660L keys/WLED/RTC, OSM/CPRh cpufreq, and DWC3 USB CDC-NCM gadget
- [lavender-metal](https://github.com/PnkHamster/lavender-metal) — Adreno 512 A5xx PM4 + Mesa 25.0.7 AIR→NIR→`ir3` Metal backend
- [UniXNU](https://github.com/UniXNU/UniXNU) — Reference XNU ARM64 bring-up work
