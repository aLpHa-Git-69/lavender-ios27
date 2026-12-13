# On-Device Flashing, Testing, & Logging Guide (`lavender`)

> [!WARNING]
> **Always flash the XNU shim image to `boot` (`/dev/block/mmcblk0p60`), NEVER `recovery`.** Keeping TWRP / OrangeFox intact on `recovery` lets you pull `SANTONILOG1` logs and recover cleanly at any time.

## 1. Initial Setup (One-Time Rootfs + GPU Firmware)

1. **Build or download artifacts from GitHub Actions**:
   - **`xnu-ios27`** (`lavender-ios27-boot-img`): `shim-boot-ios27.img` / `shim-boot-ios27-rw-diag.img`.
   - **`rootfs-ios27`** (`workflow_dispatch` with your own `iPhone12,1` iOS 27.2 IPSW URL): `ios27-root.simg` (~4.5 GiB sparse APFS) and `hakios-userland-obj` (`LavenderMetal`).
2. **Pack your device's Adreno 512 firmware (`LAVFW1`)** from `/vendor/firmware` (`a512_zap.mdt`, `a512_zap.b00..b02`, `a530_pfp.fw`, `a530_pm4.fw`):
   ```bash
   python3 tools/lavender/pack_gpufw.py /path/to/vendor_firmware lavfw.img
   ```
3. **Flash rootfs (`userdata`), GPU firmware (`cache`), and kernel (`boot`)**:
   ```bash
   fastboot flash userdata ios27-root.simg
   fastboot flash cache lavfw.img
   fastboot flash boot shim-boot-ios27.img
   fastboot reboot
   ```

## 2. Updating `LavenderMetal` Without Re-flashing `userdata` (`LAVUPD1`)

To avoid wearing out the eMMC with repeated 4.5 GiB `userdata` flashes, `drivers/board/lavender_gpu.c` checks raw `cache` partition offset `256 KiB` (LBA 512) for a `LAVUPD1` header and mounts an in-memory `ramfs` overlay on `/hakios/lib/LavenderMetal.bundle`:

```bash
# Pack LavenderMetal into a LAVUPD1 image
python3 tools/lavender/pack_lavupd.py LavenderMetal lavupd.img

# Combine LAVFW1 (padded to 256 KiB) + LAVUPD1 (at 256 KiB) into one ~8.1 MiB cache image
python3 -c '
fw = open("lavfw.img","rb").read().ljust(262144, b"\x00")
upd = open("lavupd.img","rb").read()
open("combined-cache.img","wb").write(fw + upd)
'

fastboot flash cache combined-cache.img
fastboot reboot
```

## 3. Injecting Decoded `N104AP` ADT & Current `epoch=` Into `boot.img`

If you have a decoded `DeviceTree.n104ap.im4p` (from your own `iPhone12,1` IPSW), you can build an enriched ADT with all 78 `/product` properties via:

```bash
python3 tools/lavender/mkadt.py --product-adt DeviceTree.n104ap.bin -o lavender-n104.adt
```

And you can update boot-args (such as `epoch=$(date +%s)`, `rtc_off=...`, `sweetusb=3`, `fb_filter=0`) without recompiling XNU using [`tools/lavender/repack-shim-cmdline.py`](../tools/lavender/repack-shim-cmdline.py).

## 4. Capturing Logs

### Option A: Live Console Over USB CDC-NCM (`lavender_usb.c`, default `sweetusb=3`)
When `lavender` is running iOS 27 and plugged into a Linux/Android host over USB, DWC3 exposes a CDC-NCM Ethernet interface (`ue0`, `192.168.7.2`) streaming new console bytes every 100 ms as UDP datagrams to `192.168.7.1:5140`:

```bash
# On the host (replace usb0 with the detected CDC-NCM interface):
sudo ip addr add 192.168.7.1/24 dev usb0
sudo ip link set usb0 up
nc -ukl 5140
```

### Option B: Persistent `SANTONILOG1` Ring Buffer (via TWRP / OrangeFox)
All early XNU & driver console output flushes synchronously to raw `SYSTEM` sectors `0..8192` (`4 MiB`), surviving hard resets and panics:

```bash
adb shell "dd if=/dev/block/by-name/system bs=512 count=8192" > system_log.bin
python3 tools/lavender/sweet-log.py read system_log.bin
```
