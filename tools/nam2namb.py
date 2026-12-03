#!/usr/bin/env python3
"""Convert a TONE3000 A2 .nam capture (JSON) into the .namb files the A2 engines load.

A2 captures have one fixed WaveNet shape per size (A2-Lite: 3 channels, A2-Full: 8 channels; 23 layers, kernel
sizes 6/15, dilations 1..239, LeakyReLU 0.01, no gating, head kernel 16). Only the weights and the metadata differ
between captures, so the model block (the architecture description) is taken from upstream's example .namb of the
same size, after checking that the .nam really declares exactly that architecture. The weights are copied in file
order (the engines read head_scale as the last one), the metadata block is built as nam-binary-loader's nam2namb
builds it, and the CRC32 is recomputed.

A SlimmableContainer (one file, several sizes) gives one .namb per A2 submodel it holds.

  tools/nam2namb.py capture.nam OUTDIR [--name NAME]
      writes OUTDIR/NAME-full.namb and/or OUTDIR/NAME-lite.namb
"""
import argparse
import json
import os
import re
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
WEIGHTS = os.path.join(HERE, '..', 'third_party', 'tone3000-embedded', 'weights')

MAGIC = 0x4E414D42
KERNELS = [6] * 14 + [15, 15] + [6] * 7
DILATIONS = [1, 3, 7, 17, 41, 101, 239] * 2 + [1, 13] + [1, 3, 7, 17, 41, 101, 239]
SIZES = {3: ('lite', 1871), 8: ('full', 12146)}	# channels -> (suffix, weight count)
OFF_FILM = {'active': False, 'shift': True, 'groups': 1}
FILMS = ('conv_pre_film', 'conv_post_film', 'input_mixin_pre_film', 'input_mixin_post_film', 'activation_pre_film',
	 'activation_post_film', 'layer1x1_post_film', 'head1x1_post_film')


def a2_size(m):
	"""The A2 size ('lite' or 'full') of a WaveNet model dict, or raise ValueError saying what differs."""
	if m.get('architecture') != 'WaveNet':
		raise ValueError('architecture %r, not WaveNet' % m.get('architecture'))
	c = m['config']
	if c.get('head') is not None or len(c.get('layers', [])) != 1:
		raise ValueError('needs exactly one layer array and no post-head')
	L = c['layers'][0]
	ch = L.get('channels')
	if ch not in SIZES:
		raise ValueError('%r channels (A2 has 3 or 8)' % ch)
	act = L['activation']
	acts = act if isinstance(act, list) else [act] * 23
	gm = L.get('gating_mode', 'none')
	gms = gm if isinstance(gm, list) else [gm] * 23
	checks = [
		('input_size', L.get('input_size') == 1), ('condition_size', L.get('condition_size') == 1),
		('bottleneck', L.get('bottleneck', ch) == ch),
		('head', L.get('head') == {'out_channels': 1, 'kernel_size': 16, 'bias': True}),
		('kernel_sizes', L.get('kernel_sizes') == KERNELS), ('dilations', L.get('dilations') == DILATIONS),
		('activation', all(a == {'type': 'LeakyReLU', 'negative_slope': 0.01} for a in acts) and len(acts) == 23),
		('gating_mode', all(g == 'none' for g in gms) and len(gms) == 23),
		('head1x1', not L.get('head1x1', {}).get('active', False)),
		('layer1x1', L.get('layer1x1', {}).get('active') is True and L['layer1x1'].get('groups', 1) == 1),
		('groups', L.get('groups_input', 1) == 1 and L.get('groups_input_mixin', 1) == 1),
		('film', all(L.get(f, OFF_FILM).get('active') is False for f in FILMS)),
		('slimmable', L.get('slimmable') is None),
		('condition_dsp', c.get('condition_dsp') is None),
	]
	bad = [n for n, ok in checks if not ok]
	if bad:
		raise ValueError('not the A2 architecture: ' + ', '.join(bad))
	suffix, count = SIZES[ch]
	if len(m['weights']) != count:
		raise ValueError('%d weights, A2-%s has %d' % (len(m['weights']), suffix.capitalize(), count))
	return suffix


def metadata_block(top):
	"""48 bytes, as nam2namb's write_metadata_block writes them."""
	maj, mnr, pat = (int(x) for x in re.findall(r'\d+', top.get('version', '0.0.0'))[:3])
	meta = top.get('metadata') or {}
	flags, vals = 0, [0.0, 0.0, 0.0]
	for bit, (i, key) in zip((1, 2, 4), enumerate(('loudness', 'input_level_dbu', 'output_level_dbu'))):
		if meta.get(key) is not None:
			flags |= bit
			vals[i] = float(meta[key])
	b = struct.pack('<BBBBd3d', maj, mnr, pat, flags, float(top.get('sample_rate', -1.0)), *vals) + bytes(12)
	assert len(b) == 48
	return b


def build(model, top, suffix):
	tpl = open(os.path.join(WEIGHTS, 'a2%s.namb' % suffix), 'rb').read()
	magic, _ver, _fl, _size, woff, _wcnt, mblen = struct.unpack_from('<IHHIIII', tpl, 0)
	assert magic == MAGIC
	model_block = tpl[80:80 + mblen]
	pad = tpl[80 + mblen:woff]
	weights = struct.pack('<%df' % len(model['weights']), *model['weights'])
	body = metadata_block(top) + model_block + pad + weights
	size = 32 + len(body)
	hdr = struct.pack('<IHHIIIIII', MAGIC, 1, 0, size, woff, len(model['weights']), mblen, 0, 0)
	f = bytearray(hdr + body)
	crc = zlib.crc32(bytes(f[:24]) + bytes(f[28:])) & 0xffffffff
	struct.pack_into('<I', f, 24, crc)
	return bytes(f)


def main():
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	ap.add_argument('nam')
	ap.add_argument('outdir')
	ap.add_argument('--name', help='output base name (default: from the file name)')
	a = ap.parse_args()
	top = json.load(open(a.nam))
	if top.get('architecture') == 'SlimmableContainer':
		models = [s['model'] for s in top['config']['submodels']]
	else:
		models = [top]
	name = a.name or re.sub(r'[^a-z0-9]+', '-', os.path.splitext(os.path.basename(a.nam))[0].lower()).strip('-')
	os.makedirs(a.outdir, exist_ok=True)
	done = 0
	for i, m in enumerate(models):
		try:
			suffix = a2_size(m)
		except ValueError as e:
			print('submodel %d skipped: %s' % (i, e), file=sys.stderr)
			continue
		out = os.path.join(a.outdir, '%s-%s.namb' % (name, suffix))
		data = build(m, top, suffix)
		open(out, 'wb').write(data)
		print('%s: A2-%s, %d weights, %d bytes' % (out, suffix.capitalize(), len(m['weights']), len(data)))
		done += 1
	return 0 if done else 1


if __name__ == '__main__':
	sys.exit(main())
