#!/usr/bin/env python3
"""Pack a single file into a LAVUPD1 image for eMMC cache partition LBA 512 (256 KiB offset).

Usage:
    python3 tools/lavender/pack_lavupd.py /path/to/local_file /hakios/lib/LavenderMetal.bundle/LavenderMetal out/lavupd.img
"""
import struct
import sys
import zlib

MAX_BYTES = 16 << 20


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    src_path, dst_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    if not dst_path.startswith('/') or len(dst_path.encode('ascii')) > 255:
        sys.exit(f'pack_lavupd: invalid destination path {dst_path!r}')
    with open(src_path, 'rb') as f:
        data = f.read()
    if not data or len(data) > MAX_BYTES:
        sys.exit(f'pack_lavupd: size {len(data)} out of range (1..{MAX_BYTES})')
    crc = zlib.crc32(data) & 0xffffffff
    hdr = bytearray(512)
    struct.pack_into('<8sII256s', hdr, 0, b'LAVUPD1\x00', len(data), crc, dst_path.encode('ascii'))
    pad = (-len(data)) & 511
    with open(out_path, 'wb') as f:
        f.write(hdr)
        f.write(data)
        if pad:
            f.write(b'\x00' * pad)
    print(f'pack_lavupd: wrote {out_path} ({512 + len(data) + pad} B) -> {dst_path} ({len(data)} B, crc={crc:#010x})')


if __name__ == '__main__':
    main()
