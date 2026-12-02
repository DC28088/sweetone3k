#!/usr/bin/env python3
"""Extract the raw capture from a usbdiag log ("R <hex offset> <base64>" lines) into a WAV file.

Usage: rawlog.py LOG [OUT.wav]   (default: LOG with .wav; keep both under local/, which git ignores)
Checks the offsets for gaps (lost UDP datagrams) and the RAW END sample count and checksum, then prints a short
analysis: level per second, DC, and the strongest frequency per second (zero-padded FFT if numpy is present).
"""
import base64
import pathlib
import re
import struct
import sys
import wave

RATE = 48000


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    log = pathlib.Path(sys.argv[1])
    out = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else log.with_suffix(".wav")
    chunks, bad = {}, 0
    end = None
    for line in log.read_bytes().decode("latin-1").splitlines():
        if line.startswith("R "):
            parts = line.split(" ")
            try:
                chunks[int(parts[1], 16)] = base64.b64decode(parts[2], validate=True)
            except (IndexError, ValueError):
                bad += 1
        m = re.search(r"RAW END (\d+) SAMPLES, (\d+) LINES, SUM ([0-9a-f]+)", line)
        if m:
            end = (int(m.group(1)), int(m.group(2)), int(m.group(3), 16))
    if not chunks:
        sys.exit("no R lines in " + str(log))
    data = bytearray()
    gaps = 0
    for off in sorted(chunks):
        if off * 2 != len(data):
            gaps += 1
            data.extend(b"\0" * max(0, off * 2 - len(data)))	# lost lines: fill with silence, keep timing
        data.extend(chunks[off])
    n = len(data) // 2
    samples = struct.unpack("<%dh" % n, bytes(data[:n * 2]))
    total = sum(s & 0xffff for s in samples) & 0xffffffff
    print(f"{len(chunks)} lines, {n} samples ({n / RATE:.2f} s), {gaps} gaps, {bad} undecodable lines")
    if end:
        print(f"RAW END says {end[0]} samples / {end[1]} lines / sum {end[2]:x}; here sum {total:x}: "
              + ("MATCH" if end[0] == n and end[2] == total and not gaps else "MISMATCH"))
    else:
        print("no RAW END line (dump cut short?)")
    with wave.open(str(out), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(bytes(data[:n * 2]))
    print("wrote", out)
    try:
        import numpy as np
    except ImportError:
        np = None
    for sec in range(0, (n + RATE - 1) // RATE):
        x = samples[sec * RATE:(sec + 1) * RATE]
        if not x:
            break
        peak = max(abs(v) for v in x)
        rms = (sum(v * v for v in x) / len(x)) ** 0.5
        dc = sum(x) / len(x)
        f = ""
        if np is not None and len(x) >= 4096:
            a = np.asarray(x, dtype=float) - dc
            spec = np.abs(np.fft.rfft(a * np.hanning(len(a)), 1 << 17))
            freqs = np.fft.rfftfreq(1 << 17, 1 / RATE)
            band = (freqs > 40) & (freqs < 8000)
            k = np.argmax(spec * band)
            f = f"  strongest {freqs[k]:7.1f} Hz"
        print(f"{sec:3d} s: peak {peak:6d}  rms {rms:8.1f}  dc {dc:7.1f}{f}")


if __name__ == "__main__":
    main()
