#!/bin/bash
# Build a lavender shim with the known-good boot arguments.
#
# Usage:
#   tools/lavender/build-shim.sh /path/to/mach.development.bcm2837
#
# Requires clang, ld.lld, llvm-objcopy/readelf/nm and python3. Uses this
# repository's shim/ and resources/lavender_dtb.bin; builds a synthetic
# N104AP (iPhone12,1) ADT with tools/lavender/mkadt.py.
set -euo pipefail

BASE="$(cd "$(dirname "$0")/../.." && pwd)"
KERNEL="${1:?path to mach.development.bcm2837}"
[ -f "$KERNEL" ] && KERNEL="$(cd "$(dirname "$KERNEL")" && pwd)/$(basename "$KERNEL")"
BOARD="${BOARD:-lavender}"
ROOTDEV="${ROOTDEV:-emmcroot0}"

# Default boot command line for iOS 27 (Darwin 27 / xnu-12377) on lavender.
EXTRA_CMDLINE="${EXTRA_CMDLINE:-sweetlog=1 emmcrw=0 cs_enforcement_disable=1 unentitled_ios_sim_launch=1 launchd_unsecure_cache=1 tb24=1 wdt=-1 cpus=4}"
KPRINTF_SPAM="${KPRINTF_SPAM-}"

EXTRA_CMDLINE="$EXTRA_CMDLINE sweetrtc=$(date +%s)"
if [ -n "${SWEETRTCOFF:-}" ]; then
	EXTRA_CMDLINE="$EXTRA_CMDLINE sweetrtcoff=$SWEETRTCOFF"
fi

[ -f "$KERNEL" ] || { echo "missing kernel: $KERNEL" >&2; exit 1; }
[ -f "$BASE/shim/build.sh" ] || { echo "missing $BASE/shim/build.sh" >&2; exit 1; }

cd "$BASE"
BOARD="$BOARD" \
ROOTDEV="$ROOTDEV" \
EXTRA_CMDLINE="$EXTRA_CMDLINE" \
KPRINTF_SPAM="$KPRINTF_SPAM" \
KPRINTF_MUTE="${KPRINTF_MUTE:-0}" \
PANEL_NOCONSOLE="${PANEL_NOCONSOLE:-0}" \
OVERRIDE_CMDLINE="${OVERRIDE_CMDLINE:-}" \
ENABLE_INIT_RAMDISK="${ENABLE_INIT_RAMDISK:-1}" \
bash shim/build.sh "$KERNEL"

ls -l shim/out/shim-boot.img
sha256sum shim/out/shim-boot.img
