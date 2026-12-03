#!/usr/bin/env python3
"""Talk to SWEETONE3K over Bluetooth from the PC (control channel, docs/03-bt-control.md).

  btctl.py pair                  (re)pair with SWEETONE3K: once per phone boot (it keeps pairings in RAM only)
  btctl.py status                captures, current one, controls
  btctl.py put FILE.namb [--name NAME] [--select]
  btctl.py select N              switch to capture N (1-based, as on the screen)
  btctl.py set [--gain DB] [--gate DB|off] [--vol DB] [--track DB|off]

Uses BlueZ through Python's own AF_BLUETOOTH sockets (no extra packages) and bluetoothctl for pairing. The phone's
Bluetooth address is a device identifier: it is looked up by name each time and never printed or stored.
"""
import argparse
import re
import socket
import struct
import subprocess
import sys
import time
import zlib

NAME = 'SWEETONE3K'
PSM = 0x1001
HELLO, PUT_BEGIN, PUT_DATA, PUT_END, SELECT, SET = 1, 2, 3, 4, 5, 6
STATUS_TEXT = ['ok', 'bad request', 'the amp is not playing yet (plug the AB13X in first)', 'too big',
	       'upload out of step', 'checksum mismatch', 'not a .namb file', 'no free capture slot (16)',
	       'no upload in progress']
BT_STATE = ['off', 'waiting', 'connected', 'streaming']
KIND = {0: '-', 1: 'A2-Full', 2: 'A2-Lite'}
NAME_MAX = 23			# the phone shows 23 characters
CHUNK = 960
OFF_DB = -99


class BtError(Exception):
	pass


def btctl(*args, timeout=30):
	r = subprocess.run(['bluetoothctl', *args], capture_output=True, text=True, timeout=timeout)
	return r.stdout + r.stderr


def find_address(scan_s=0):
	"""The address of the device named SWEETONE3K that BlueZ knows (after an optional scan)."""
	if scan_s:
		try:
			btctl('--timeout', str(scan_s), 'scan', 'on', timeout=scan_s + 10)
		except subprocess.TimeoutExpired:
			pass
	for line in btctl('devices').splitlines():
		m = re.match(r'Device ([0-9A-F:]{17}) (.*)$', line.strip())
		if m and m.group(2).strip() == NAME:
			return m.group(1)
	return None


def pair(log=print):
	"""Forget any old pairing (the phone has lost its key after a reboot), scan, pair (Just Works)."""
	btctl('power', 'on')
	old = find_address()
	if old:
		btctl('remove', old)
		log('removed the old pairing')
	log('scanning for %s (make sure the amp has booted) ...' % NAME)
	addr = None
	for _ in range(3):
		addr = find_address(scan_s=8)
		if addr:
			break
	if not addr:
		raise BtError('%s not found: is the phone booted and showing DISCOVERABLE?' % NAME)
	out = btctl('pair', addr, timeout=40)
	if 'Pairing successful' not in out and 'AlreadyExists' not in out:
		raise BtError('pairing failed: ' + (out.strip().splitlines() or ['no answer'])[-1].replace(addr, 'XX:XX:XX:XX:XX:XX'))
	log('paired with %s' % NAME)


class Phone:
	def __init__(self, timeout=6.0):
		addr = find_address()
		if not addr:
			raise BtError('%s is not paired with this PC: run "btctl.py pair" first' % NAME)
		self.s = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP)
		sol = getattr(socket, 'SOL_BLUETOOTH', 274)
		self.s.setsockopt(sol, getattr(socket, 'BT_SECURITY', 4), struct.pack('BB', 2, 0))	# medium: encrypted
		self.s.settimeout(timeout)
		try:
			self.s.connect((addr, PSM))
		except OSError as e:
			self.s.close()
			raise BtError('cannot open the control channel (%s); after a phone reboot run "btctl.py pair" again'
				      % (e.strerror or e)) from None
		self.seq = 0

	def close(self):
		self.s.close()

	def __enter__(self):
		return self

	def __exit__(self, *a):
		self.close()

	def request(self, cmd, payload=b''):
		self.seq = (self.seq + 1) & 0xff
		self.s.send(bytes([cmd, self.seq]) + payload)
		while True:
			r = self.s.recv(4096)
			if len(r) >= 3 and r[0] == cmd | 0x80 and r[1] == self.seq:
				if r[2]:
					raise BtError(STATUS_TEXT[r[2]] if r[2] < len(STATUS_TEXT) else 'error %d' % r[2])
				return r[3:]

	@staticmethod
	def parse_status(b):
		if len(b) < 10:
			return None
		st = {'version': b[0], 'playing': bool(b[1] & 1), 'loading': bool(b[1] & 2), 'load_failed': bool(b[1] & 4),
		      'count': b[2], 'current': b[3], 'kind': KIND.get(b[4], '?'),
		      'gain': struct.unpack('b', b[5:6])[0], 'gate': struct.unpack('b', b[6:7])[0],
		      'vol': struct.unpack('b', b[7:8])[0], 'track': struct.unpack('b', b[8:9])[0],
		      'bt': BT_STATE[b[9]] if b[9] < 4 else '?', 'captures': []}
		o = 10
		while o < len(b):
			n = b[o]
			name = b[o + 1:o + 1 + n].decode('ascii', 'replace')
			flags = b[o + 1 + n]
			size = struct.unpack_from('<I', b, o + 2 + n)[0]
			st['captures'].append({'name': name, 'uploaded': bool(flags & 1), 'size': size})
			o += 6 + n
		return st

	def status(self):
		return self.parse_status(self.request(HELLO))

	def put(self, data, name, progress=None):
		name = re.sub(r'[^A-Za-z0-9 _.+-]', '_', name)[:NAME_MAX] or 'TONE'
		self.request(PUT_BEGIN, struct.pack('<I', len(data)) + name.encode('ascii'))
		off = 0
		while off < len(data):
			c = data[off:off + CHUNK]
			got = struct.unpack('<I', self.request(PUT_DATA, struct.pack('<I', off) + c)[:4])[0]
			off += len(c)
			if got != off:
				raise BtError('upload out of step at %d' % off)
			if progress:
				progress(off, len(data))
		return self.request(PUT_END, struct.pack('<I', zlib.crc32(data) & 0xffffffff))[0]

	def select(self, index):
		return self.parse_status(self.request(SELECT, bytes([index])))

	def wait_loaded(self, timeout=5.0):
		t = time.time()
		while time.time() - t < timeout:
			st = self.status()
			if not st['loading']:
				return st
			time.sleep(0.2)
		return st

	def set(self, gain=None, gate=None, vol=None, track=None):
		v = [127 if x is None else max(-128, min(126, int(x))) for x in (gain, gate, vol, track)]
		return self.parse_status(self.request(SET, struct.pack('4b', *v)))


def show(st):
	db = lambda v: 'off' if v == OFF_DB else '%+d dB' % v if v else '0 dB'
	print('%s, Bluetooth audio %s; GAIN %s, GATE %s, VOL %s, TRACK %s' % (
		'playing' if st['playing'] else 'not playing yet', st['bt'], db(st['gain']), db(st['gate']), db(st['vol']),
		db(st['track'])))
	for i, c in enumerate(st['captures']):
		print('%s %2d  %-20s %7d bytes%s' % ('>' if i == st['current'] else ' ', i + 1, c['name'], c['size'],
						   '  (uploaded)' if c['uploaded'] else ''))
	if st['loading']:
		print('(switching ...)')
	elif st['load_failed']:
		print('(the last switch failed: the previous capture keeps playing)')


def db_arg(s):
	return OFF_DB if s.lower() == 'off' else int(s)


def main():
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	sub = ap.add_subparsers(dest='cmd', required=True)
	sub.add_parser('pair')
	sub.add_parser('status')
	p = sub.add_parser('put')
	p.add_argument('file')
	p.add_argument('--name')
	p.add_argument('--select', action='store_true')
	p = sub.add_parser('select')
	p.add_argument('n', type=int)
	p = sub.add_parser('set')
	for k in ('gain', 'gate', 'vol', 'track'):
		p.add_argument('--' + k, type=db_arg)
	a = ap.parse_args()
	try:
		if a.cmd == 'pair':
			pair()
			return
		with Phone() as ph:
			if a.cmd == 'status':
				show(ph.status())
			elif a.cmd == 'put':
				data = open(a.file, 'rb').read()
				name = a.name or re.sub(r'\.namb$', '', a.file.rsplit('/', 1)[-1])
				t = time.time()
				idx = ph.put(data, name, lambda o, n: print('\r%3d%%' % (o * 100 // n), end='', flush=True))
				print('\rsent %d bytes in %.1f s as capture %d' % (len(data), time.time() - t, idx + 1))
				if a.select:
					ph.select(idx)
					show(ph.wait_loaded())
			elif a.cmd == 'select':
				ph.select(a.n - 1)
				show(ph.wait_loaded())
			elif a.cmd == 'set':
				show(ph.set(a.gain, a.gate, a.vol, a.track))
	except (BtError, OSError, subprocess.TimeoutExpired) as e:
		sys.exit('btctl: %s' % e)


if __name__ == '__main__':
	main()
