#!/usr/bin/env python3
"""Convert a raw a8r8g8b8 little-endian dump (1080 px wide) from tests/host_fb.c into a PNG."""
import struct
import sys
import zlib


def main() -> None:
    src, dst, w = sys.argv[1], sys.argv[2], 1080
    raw = open(src, "rb").read()
    h = len(raw) // (w * 4)
    rows = bytearray()
    for y in range(h):
        line = raw[y * w * 4:(y + 1) * w * 4]
        out = bytearray(w * 3)
        out[0::3], out[1::3], out[2::3] = line[2::4], line[1::4], line[0::4]
        rows += b"\0" + out

    def chunk(t: bytes, d: bytes) -> bytes:
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))

    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b""))
    open(dst, "wb").write(png)


if __name__ == "__main__":
    main()
