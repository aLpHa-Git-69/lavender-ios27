# On-Device Testing & Verification Guide (`lavender`)

## Phase 1: Safe Darwin 27 Kernel Bring-Up (Preserves iOS 16 `userdata`)

During Phase 1, **never** flash `userdata`. Only `recovery` is touched, and all diagnostic images enforce `emmcrw=0` (validated in CI).

### 1. Download CI Boot Images
Download the `lavender-ios27-boot-img` artifact from the latest green **xnu-ios27** GitHub Actions workflow run. Verify checksums against `SHA256SUMS`:
- `shim-boot-ios27-diag.img` — 4x Gold cores (`cpus=4`), read-only eMMC (`emmcrw=0`), live `-v` console, `SANTONILOG1` enabled (`sweetlog=1`), `tb24=1`, `debug=0x8`, `keepsyms=1`.
- `shim-boot-ios27-1cpu.img` — Same diagnostics locked to core 0 (`cpus=1`) for isolating SMP bring-up issues.
- `shim-boot-ios27.img` — Phase 2 normal boot image (`emmcrw=1 rootrw=1`, graphical console). **Do not use in Phase 1.**

### 2. Flash to `recovery` and Boot
Put `lavender` into bootloader (`fastboot`) mode and flash `recovery` only:

```bash
fastboot flash recovery shim-boot-ios27-diag.img
fastboot reboot recovery
```

Or to test single-core isolation first if SMP stalls:

```bash
fastboot flash recovery shim-boot-ios27-1cpu.img
fastboot reboot recovery
```

### 3. Expected Phase 1 Behavior
1. Bare-metal shim initializes the `1080x2340` framebuffer and displays verbose XNU (`27.x` / `xnu-12377.121.6`) early bring-up logs live on screen (`v_display = 0`).
2. `gic_v3_irq` configures PPI `19` (`vtimer-intid`) and PSCI SMP brings up secondary cores (when `cpus=4`).
3. `lavender_sdhci` locates GPT `userdata`, exposes `emmcroot0` read-only (`emmcrw=0`), and logs hardware/mount state to `SANTONILOG1`.
4. **Known Phase 1 outcome**: Because `userdata` still holds iOS 16 userland while the kernel is Darwin 27 (`xnu-12377`), reaching either APFS mount or `launchd`/dyld ABI mismatch proves the Darwin 27 kernel, MMU, timer, SMP, eMMC driver, and display console are operational!

### 4. Extracting `SANTONILOG1` Logs via TWRP
If XNU panics, reboots, or stalls after displaying console text, boot into TWRP (or temporary `fastboot boot twrp.img`) and extract raw `SYSTEM` sectors:

```bash
adb pull /dev/block/by-name/system system.img
# Or pull only the first 4 MiB (sectors 0..8192):
adb shell "dd if=/dev/block/by-name/system bs=512 count=8192" > system_log.bin
python3 tools/lavender/sweet-log.py read system_log.bin
```

---

## Phase 2: Building & Flashing iOS 27 Rootfs (After Kernel Verification)

Once Phase 1 confirms XNU 12377 boots cleanly to root mount on `lavender`:

1. Trigger **Actions -> `rootfs-ios27` -> Run workflow** with a direct URL to an `iPhone12,1` iOS 27 IPSW (and matching corecrypto FIPS hashes if not `27.2/24B119`).
2. Download `lavender-ios27-rootfs` (`ios27-root.simg`) and verify `SHA256SUMS`.
3. Flash `userdata` (erasing iOS 16 userland) and switch `recovery` to `shim-boot-ios27.img`:

```bash
fastboot flash userdata ios27-root.simg
fastboot flash recovery shim-boot-ios27.img
fastboot reboot recovery
```
