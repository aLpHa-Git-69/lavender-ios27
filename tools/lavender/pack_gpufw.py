#!/usr/bin/env python3
"""Pack lavender's own Adreno 512 firmware blobs from Android /vendor/firmware
into a LAVFW1 bundle image suitable for flashing to the unused 'cache' partition.

Usage:
    python3 tools/lavender/pack_gpufw.py /path/to/vendor_firmware_dir out/lavfw.img
"""
import os
import struct
import sys

REQUIRED = ('a512_zap.mdt', 'a512_zap.b02', 'a530_pm4.fw', 'a530_pfp.fw')
MAX_TOTAL = 262144


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src_dir, out_path = sys.argv[1], sys.argv[2]
    blobs = []
    for name in REQUIRED:
        p = os.path.join(src_dir, name)
        if not os.path.isfile(p):
            sys.exit(f'pack_gpufw: missing {p}')
        with open(p, 'rb') as f:
            data = f.read()
        if not data:
            sys.exit(f'pack_gpufw: empty file {p}')
        blobs.append((name, data))

    off = 512
    entries = []
    payload = bytearray()
    for name, data in blobs:
        entries.append((name.encode('ascii'), off, len(data)))
        payload.extend(data)
        off += len(data)
        pad = (-off) & 511
        if pad:
            payload.extend(b'\x00' * pad)
            off += pad

    if off > MAX_TOTAL:
        sys.exit(f'pack_gpufw: total size {off} exceeds {MAX_TOTAL} bytes')

    hdr = bytearray(512)
    struct.pack_into('<8sII', hdr, 0, b'LAVFW1\x00\x00', len(entries), off)
    for i, (name_b, e_off, e_len) in enumerate(entries):
        struct.pack_into('<32sII', hdr, 16 + i * 40, name_b, e_off, e_len)

    with open(out_path, 'wb') as f:
        f.write(hdr)
        f.write(payload)
    print(f'pack_gpufw: wrote {out_path} ({off} bytes, {len(entries)} blobs)')


if __name__ == '__main__':
    main()
