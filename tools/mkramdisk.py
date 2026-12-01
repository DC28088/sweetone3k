#!/usr/bin/env python3
"""Write a reproducible gzip'd empty newc cpio (ABL rejects a zero-size ramdisk on some builds)."""
import gzip
import sys


def newc_trailer() -> bytes:
    name = b"TRAILER!!!\0"
    fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0]
    hdr = b"070701" + b"".join(b"%08X" % f for f in fields) + name
    hdr += b"\0" * (-len(hdr) % 4)
    return hdr + b"\0" * (-len(hdr) % 512)


def main() -> None:
    out = sys.argv[1]
    with open(out, "wb") as f:
        f.write(gzip.compress(newc_trailer(), compresslevel=9, mtime=0))


if __name__ == "__main__":
    main()
