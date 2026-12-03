#!/usr/bin/env python3
"""Rebuild the A2DP stream recorded by btdiag from its USB log ("S <hex offset> <base64>" lines) and decode it.

Usage: sbclog.py LOG [OUT]   writes OUT.sbc (default: LOG without the extension) and, if ffmpeg is installed, OUT.wav
Checks the offsets for gaps and the SBC END byte count and checksum. Keep the outputs under local/ (not in git).
"""
import base64
import pathlib
import re
import shutil
import subprocess
import sys


def main():
	if len(sys.argv) < 2:
		sys.exit(__doc__)
	log = pathlib.Path(sys.argv[1])
	out = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else log.with_suffix('')
	chunks, end = {}, None
	for line in log.read_bytes().decode('latin-1').splitlines():
		if line.startswith('S ') and len(line.split(' ')) == 3:
			_, off, data = line.split(' ')
			try:
				chunks[int(off, 16)] = base64.b64decode(data, validate=True)
			except ValueError:
				print('bad line at', off)
		m = re.search(r'SBC END (\d+) BYTES, (\d+) LINES, SUM ([0-9a-f]+)', line)
		if m:
			end = (int(m.group(1)), int(m.group(3), 16))
	if not chunks:
		sys.exit('no SBC lines in ' + str(log))
	data, gaps = bytearray(), 0
	for off in sorted(chunks):
		if off != len(data):
			gaps += 1
			data.extend(b'\0' * max(0, off - len(data)))
		data[off:off + len(chunks[off])] = chunks[off]
	sbc = out.with_suffix('.sbc')
	sbc.write_bytes(bytes(data))
	ok = end and end[0] == len(data) and end[1] == (sum(data) & 0xffffffff)
	print('%s: %d bytes, %d gaps, end marker %s, checksum %s' % (sbc, len(data), gaps,
	      end[0] if end else 'MISSING', 'MATCH' if ok else 'MISMATCH'))
	if shutil.which('ffmpeg'):
		wav = out.with_suffix('.wav')
		r = subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'sbc', '-i', str(sbc), str(wav)],
				   capture_output=True, text=True)
		print('%s: %s' % (wav, 'decoded' if r.returncode == 0 else 'ffmpeg failed: ' + r.stderr.strip()[-300:]))


if __name__ == '__main__':
	main()
