#!/usr/bin/env python3
"""Pack files into the SweetOne3K payload, used as the boot image's (uncompressed) ramdisk.

Layout (little endian), read by platform/payload.c:
  0x00  magic "S3KPAYLD"
  0x08  u32 version (1), u32 count
  0x10  count x { char name[48] (NUL padded); u64 offset; u64 size }   offsets from the payload start
  data  each file 64-byte aligned
Usage: mkpayload.py OUT NAME=PATH [NAME=PATH ...]
"""
import struct
import sys


def main() -> None:
    out, specs = sys.argv[1], sys.argv[2:]
    files = []
    for spec in specs:
        name, path = spec.split("=", 1)
        if len(name.encode()) >= 48:
            sys.exit(f"name too long: {name}")
        files.append((name, open(path, "rb").read()))
    off = 16 + 64 * len(files)
    entries, blobs = [], []
    for name, data in files:
        off = (off + 63) & ~63
        entries.append(struct.pack("<48sQQ", name.encode(), off, len(data)))
        blobs.append((off, data))
        off += len(data)
    buf = bytearray(b"S3KPAYLD" + struct.pack("<II", 1, len(files)) + b"".join(entries))
    for o, data in blobs:
        buf += b"\0" * (o - len(buf))
        buf += data
    buf += b"\0" * (-len(buf) % 64)
    open(out, "wb").write(buf)
    for (name, data), e in zip(files, entries):
        print(f"  {name:28s} {len(data):9d} bytes at {struct.unpack('<48sQQ', e)[1]:#x}")


if __name__ == "__main__":
    main()
