# Technical Architecture (`lavender-ios27`)

This port adapts **XNU 12377.121.6** (Darwin 27 / iOS 27) to run bare-metal on the **Qualcomm SDM660** (`lavender`, Redmi Note 7), preserving the Android `recovery` shim boot flow validated in `lavender-ios16`.

## 1. Boot & Memory Flow

1. **Qualcomm ABL** decompresses the appended `Image.gz-dtb` (`shim/out/Image.gz` + `resources/lavender_dtb.bin`) and jumps to `shim/start.S` with the Linux FDT pointer in `x0`.
2. **Bare-Metal Shim (`shim/`)**:
   - Initializes linear framebuffer console (`0x9d400000`, `1080x2340`, 32 bpp BGRX) and PSCI secondary core entry points (`0x100`..`0x103`, homogeneous Gold Cortex-A73 SMP).
   - Unrolls Mach-O segments (`mach.development.bcm2837`) with 1024-byte `boot_args` (`BOOT_LINE_LENGTH=1024`, `_Static_assert` header size `1152`, segment-table offset `0x448`).
   - Populates `Video.v_display`: sets `0` (text console active) if `-v` is present in `cmdline`, or `1` (graphics mode + Apple logo) otherwise.
   - Hands off `boot_args` physical address in `x0` and embedded Apple Device Tree (ADT) to XNU entry.

## 2. XNU 12377 vs XNU 8796 Delta

| Component | iOS 16 (`xnu-8796`) | iOS 27 (`xnu-12377.121.6` / `lavender-ios27`) |
| --- | --- | --- |
| `boot_args` command line | `BOOT_LINE_LENGTH = 608` | `BOOT_LINE_LENGTH = 1024` |
| Mach-O rebase metadata | Legacy dyld rebase opcodes | Supports `DYLD_CHAINED_PTR_ARM64E_*` & `CHAINED_PTR_START_MULTI` (`0x8000`) |
| CPU ISA assumptions | Custom non-LSE/non-PAN patchset | `XNU_ARMV80=1` + `LAVENDER_ARMV80=1` (`-mcpu=cortex-a53`, strips `+pan`, disables `__ARM_PAN_AVAILABLE__` & `__ARM_AMP__`, uses `CONFIG_SCHED_CLUTCH`) |
| Interrupt controller | Hardcoded PPI | GICv3 + ADT `/arm-io/gic/vtimer-intid` (`19` for SDM660 EL1 timer) |
| Required ADT properties | Minimal D22AP nodes | `N104AP` (`iPhone12,1`), 256B `random-seed`, NVRAM binary, `manifest-properties`, `psci-method="smc"`, `cluster-type='P'`, `timebase-frequency` (`u64`) |
| APFS root authentication | Bypassed directly in old mount path | Explicitly allows `FSIOC_KERNEL_ROOTAUTH` in `fs/apfs/apfs_vnops.c` |

## 3. SDM660 Storage & Persistent Logging (`SANTONILOG1`)

`drivers/board/lavender_sdhci.c` implements polled/DMA-safe SDCC v5 eMMC access for SDM660:
- Scans GPT at LBA 1..33 to locate `userdata` and publishes `emmcroot0` via `hakios_media_publish()`.
- `0003-iokit.patch` updates `IOFindBSDRoot` in `IOKitBSDInit.cpp` so `rd=emmcroot0` skips the 30-second `IOBSD` catalog wait and queries `lavender_sdhci_rootdev()` directly.
- **Safety lock**: `userdata` writes are blocked unless `emmcrw=1` is present on the kernel command line.
- **`SANTONILOG1` ring buffer**: Every character emitted through `loader_log_putc()` / `loader_log_line()` in `arch/arm64/kernel/loader_return.c` forwards into a ring buffer flushed synchronously to raw `SYSTEM` partition sectors `0..8192` (`sweetlog=1`). Because XNU boot messages flush to raw eMMC sectors without filesystem overhead, panic and early bring-up traces survive hard resets and can be pulled immediately from TWRP.
