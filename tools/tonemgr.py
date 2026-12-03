#!/usr/bin/env python3
"""SweetOne3K tone manager: a local web page for the PC that keeps a library of TONE3000 A2 captures,
converts them for the phone and puts the chosen ones on the next boot.

  python3 -I tools/tonemgr.py [--port 8730]      then open http://127.0.0.1:8730/

- Drop .nam files on the page: each is checked and converted (tools/nam2namb.py) into local/tones/<id>/
  (the source .nam, the .namb of every A2 size it holds, meta.json). Nothing leaves this PC.
- Name each tone (what the phone shows), tick the sizes to take along, set the order.
- "Apply" writes the chosen .namb files to local/models/ as NN-NAME.namb (the order); the phone lists them in that
  order and drops the NN- prefix. "Build" runs make passthru. "Boot" starts the USB log (tools/usblog.py) and
  fastboot-boots the image (temporary: nothing is flashed).
- "Phone over Bluetooth" (tools/btctl.py): pair with the running amp, send a tone to it without a rebuild (kept
  until the phone powers off), switch tones and set GAIN / GATE / VOL / TRACK.

Listens on 127.0.0.1 only; every POST needs the X-Tonemgr header, so other web pages cannot drive it.
"""
import argparse
import datetime
import http.server
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..'))
sys.path.insert(0, HERE)
import nam2namb  # noqa: E402
import btctl  # noqa: E402

TONES = os.path.join(ROOT, 'local', 'tones')
MODELS = os.path.join(ROOT, 'local', 'models')
LOGS = os.path.join(ROOT, 'local', 'logs')
IMAGE = os.path.join(ROOT, 'build', 'passthru', 'boot.img')
MAX_NAM = 8 << 20
MAX_TONES = 14			# UI_MODELS (16) minus upstream's two examples
PORT = 8730
NAME_MAX = 18			# + " LITE" fits the phone's 23 characters

lock = threading.Lock()
job = {'kind': None, 'proc': None, 'out': '', 'rc': None, 'started': 0.0, 'log': None, 'logproc': None}


def clean_name(s):
	s = re.sub(r'[^A-Z0-9 .+-]', ' ', s.upper())
	return re.sub(r'\s+', ' ', s).strip()[:NAME_MAX].strip() or 'TONE'


def default_name(meta, fname):
	n = clean_name(meta.get('name') or os.path.splitext(fname)[0])
	if len(n) == NAME_MAX and ' ' in n:		# cut at a word boundary
		n = n.rsplit(' ', 1)[0]
	return n


def load_lib():
	tones = []
	if os.path.isdir(TONES):
		for d in os.listdir(TONES):
			p = os.path.join(TONES, d, 'meta.json')
			if os.path.isfile(p):
				try:
					tones.append(json.load(open(p)))
				except ValueError:
					pass
	tones.sort(key=lambda t: (t.get('order', 1e9), t['id']))
	return tones


def save_meta(t):
	json.dump(t, open(os.path.join(TONES, t['id'], 'meta.json'), 'w'), indent=1)


def add_nam(fname, data):
	"""Convert an uploaded .nam into the library. Returns the tone dict or raises ValueError."""
	if len(data) > MAX_NAM:
		raise ValueError('file too large')
	try:
		top = json.loads(data)
	except ValueError:
		raise ValueError('not a .nam file (no JSON)')
	if not isinstance(top, dict) or 'architecture' not in top:
		raise ValueError('not a .nam file')
	subs = [s.get('model', {}) for s in top['config']['submodels']] \
		if top['architecture'] == 'SlimmableContainer' else [top]
	sizes, why = {}, []
	for m in subs:
		try:
			sizes[nam2namb.a2_size(m)] = m
		except (ValueError, KeyError, TypeError) as e:
			why.append(str(e))
	if not sizes:
		raise ValueError('no A2 model in it: ' + '; '.join(why))
	h = (top.get('metadata') or {}).get('weights_hash', '') or str(hash(data))
	base = re.sub(r'[^a-z0-9]+', '-', os.path.splitext(fname)[0].lower()).strip('-')[:40] or 'tone'
	tid = base + '-' + re.sub(r'[^0-9a-f]', '', h.split(':')[-1])[:8]
	d = os.path.join(TONES, tid)
	os.makedirs(d, exist_ok=True)
	open(os.path.join(d, 'source.nam'), 'wb').write(data)
	for s, m in sizes.items():
		open(os.path.join(d, s + '.namb'), 'wb').write(nam2namb.build(m, top, s))
	meta = top.get('metadata') or {}
	old = os.path.join(d, 'meta.json')
	t = json.load(open(old)) if os.path.isfile(old) else {}
	t.update({
		'id': tid, 'file': fname, 'sizes': sorted(sizes),
		'gear': meta.get('gear_make') or meta.get('gear_model') or '', 'by': meta.get('modeled_by') or '',
		'type': meta.get('gear_type') or '', 'tone': meta.get('tone_type') or '',
		'loudness': meta.get('loudness'), 't3k_id': meta.get('t3k_id'),
		'added': t.get('added') or datetime.datetime.now().isoformat(timespec='seconds'),
	})
	t.setdefault('name', default_name(meta, fname))
	t.setdefault('use', ['full'] if 'full' in sizes else sorted(sizes))
	t.setdefault('order', max([x.get('order', 0) for x in load_lib()] + [0]) + 1)
	save_meta(t)
	return t


def apply_selection():
	"""local/models := the chosen .namb files, NN-NAME.namb in library order."""
	os.makedirs(MODELS, exist_ok=True)
	for f in os.listdir(MODELS):
		if f.endswith('.namb'):
			os.remove(os.path.join(MODELS, f))
	out, n = [], 0
	for t in load_lib():
		for s in ('full', 'lite'):
			if s in t.get('use', []) and s in t.get('sizes', []):
				if n >= MAX_TONES:
					out.append('skipped (phone holds %d): %s %s' % (MAX_TONES, t['name'], s))
					continue
				n += 1
				nm = t['name'] + (' LITE' if s == 'lite' and 'full' in t.get('use', []) else '')
				dst = '%02d-%s.namb' % (n, nm.lower().replace(' ', '_'))
				shutil.copyfile(os.path.join(TONES, t['id'], s + '.namb'), os.path.join(MODELS, dst))
				out.append(dst)
	os.utime(MODELS)
	return out


def run_job(kind, argv, log=None):
	with lock:
		if job['proc'] and job['proc'].poll() is None:
			raise ValueError('%s is still running' % job['kind'])
		job.update(kind=kind, out='', rc=None, started=time.time())
		job['proc'] = subprocess.Popen(argv, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

	def pump(p):
		for line in p.stdout:
			with lock:
				job['out'] = (job['out'] + line)[-20000:]
		rc = p.wait()
		with lock:
			job['rc'] = rc
	threading.Thread(target=pump, args=(job['proc'],), daemon=True).start()


def boot():
	r = subprocess.run(['fastboot', 'devices'], capture_output=True, text=True, timeout=10)
	if 'fastboot' not in r.stdout:
		raise ValueError('no phone in fastboot mode')
	if not os.path.isfile(IMAGE):
		raise ValueError('no image yet: Build first')
	os.makedirs(LOGS, exist_ok=True)
	if job['logproc'] and job['logproc'].poll() is None:
		job['logproc'].terminate()
	log = os.path.join(LOGS, 'tonemgr-%s.txt' % datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))
	job['log'] = log
	job['logproc'] = subprocess.Popen([sys.executable, '-I', os.path.join(HERE, 'usblog.py'), '--duration', '3000',
					   '--reboot-when-done', '--out', log], cwd=ROOT,
					  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	run_job('boot', ['fastboot', 'boot', IMAGE])


def status():
	with lock:
		s = {'kind': job['kind'], 'running': bool(job['proc'] and job['proc'].poll() is None), 'rc': job['rc'],
		     'out': job['out'][-6000:]}
	lp = job['logproc']
	s['log'] = os.path.relpath(job['log'], ROOT) if job['log'] else None
	s['log_running'] = bool(lp and lp.poll() is None)
	if job['log'] and os.path.isfile(job['log']):
		with open(job['log'], errors='replace') as f:
			s['log_tail'] = ''.join(l for l in f.readlines()[-400:]
						if re.search(r'RESULT|ENGINE CPU|PASSTHROUGH:|CONTROLS|CAPTURES|UI:', l))[-3000:]
	s['models'] = sorted(f for f in os.listdir(MODELS) if f.endswith('.namb')) if os.path.isdir(MODELS) else []
	try:
		s['image'] = time.strftime('%Y-%m-%d %H:%M', time.localtime(os.path.getmtime(IMAGE)))
	except OSError:
		s['image'] = None
	return s


bt_lock = threading.Lock()


def phone_call(fn):
	"""Run fn(phone) on a fresh control channel; errors become {'error': ...} for the page."""
	if not bt_lock.acquire(timeout=60):
		return {'error': 'the phone is busy'}
	try:
		with btctl.Phone() as ph:
			return {'status': fn(ph)}
	except (btctl.BtError, OSError) as e:
		return {'error': str(e)}
	finally:
		bt_lock.release()


def phone_send(ph, tid, size):
	t = json.load(open(os.path.join(TONES, os.path.basename(tid), 'meta.json')))
	if size not in t.get('sizes', []):
		raise btctl.BtError('this tone has no A2-%s capture' % size)
	data = open(os.path.join(TONES, t['id'], size + '.namb'), 'rb').read()
	name = t['name'] + (' LITE' if size == 'lite' else '')
	idx = ph.put(data, name)
	ph.select(idx)
	return ph.wait_loaded()


class H(http.server.BaseHTTPRequestHandler):
	def log_message(self, fmt, *a):
		pass

	def send(self, code, body, ctype='application/json'):
		b = body if isinstance(body, bytes) else json.dumps(body).encode()
		self.send_response(code)
		self.send_header('Content-Type', ctype)
		self.send_header('Content-Length', str(len(b)))
		self.send_header('Cache-Control', 'no-store')
		self.end_headers()
		self.wfile.write(b)

	def local_host(self):		# refuse DNS-rebinding requests: only our own address
		return self.headers.get('Host', '') in ('127.0.0.1:%d' % PORT, 'localhost:%d' % PORT)

	def do_GET(self):
		if not self.local_host():
			return self.send(403, {'error': 'forbidden'})
		u = urllib.parse.urlparse(self.path)
		if u.path == '/':
			return self.send(200, PAGE.encode(), 'text/html; charset=utf-8')
		if u.path == '/api/tones':
			return self.send(200, {'tones': load_lib(), 'max': MAX_TONES, 'name_max': NAME_MAX})
		if u.path == '/api/status':
			return self.send(200, status())
		self.send(404, {'error': 'not found'})

	def do_POST(self):
		if self.headers.get('X-Tonemgr') != '1' or not self.local_host():
			return self.send(403, {'error': 'forbidden'})
		u = urllib.parse.urlparse(self.path)
		n = int(self.headers.get('Content-Length') or 0)
		if n > MAX_NAM:
			return self.send(413, {'error': 'too large'})
		body = self.rfile.read(n)
		try:
			if u.path == '/api/upload':
				fname = os.path.basename(urllib.parse.parse_qs(u.query).get('name', ['tone.nam'])[0])
				return self.send(200, {'tone': add_nam(fname, body)})
			a = json.loads(body or b'{}')
			if u.path == '/api/update':
				d = os.path.join(TONES, os.path.basename(a['id']), 'meta.json')
				t = json.load(open(d))
				if 'name' in a:
					t['name'] = clean_name(a['name'])
				if 'use' in a:
					t['use'] = [s for s in ('full', 'lite') if s in a['use'] and s in t['sizes']]
				save_meta(t)
				return self.send(200, {'tone': t})
			if u.path == '/api/order':
				for i, tid in enumerate(a['ids']):
					d = os.path.join(TONES, os.path.basename(tid), 'meta.json')
					if os.path.isfile(d):
						t = json.load(open(d))
						t['order'] = i + 1
						save_meta(t)
				return self.send(200, {'ok': True})
			if u.path == '/api/delete':
				shutil.rmtree(os.path.join(TONES, os.path.basename(a['id'])))
				return self.send(200, {'ok': True})
			if u.path == '/api/apply':
				return self.send(200, {'models': apply_selection()})
			if u.path == '/api/build':
				apply_selection()
				run_job('build', ['make', 'passthru'])
				return self.send(200, {'ok': True})
			if u.path == '/api/boot':
				boot()
				return self.send(200, {'ok': True})
			if u.path == '/api/phone/pair':
				if not bt_lock.acquire(timeout=60):
					return self.send(409, {'error': 'the phone is busy'})
				try:
					msgs = []
					btctl.pair(log=msgs.append)
				except (btctl.BtError, OSError, subprocess.TimeoutExpired) as e:
					return self.send(200, {'error': str(e)})
				finally:
					bt_lock.release()
				return self.send(200, {'ok': True, 'log': msgs})
			if u.path == '/api/phone/status':
				return self.send(200, phone_call(lambda ph: ph.status()))
			if u.path == '/api/phone/send':
				return self.send(200, phone_call(lambda ph: phone_send(ph, a['id'], a.get('size', 'full'))))
			if u.path == '/api/phone/select':
				return self.send(200, phone_call(lambda ph: (ph.select(int(a['index'])), ph.wait_loaded())[1]))
			if u.path == '/api/phone/set':
				return self.send(200, phone_call(lambda ph: ph.set(*(a.get(k) for k in ('gain', 'gate', 'vol', 'track')))))
		except (ValueError, KeyError, OSError) as e:
			return self.send(400, {'error': str(e)})
		self.send(404, {'error': 'not found'})


PAGE = r'''<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>SweetOne3K tones</title>
<style>
:root{--bg:#101318;--panel:#1b1f27;--line:#2a303b;--txt:#e6e8ec;--dim:#8a919e;--acc:#2f8f4e;--warn:#d9a03a;--bad:#d9534f}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--txt);font:15px/1.45 system-ui,sans-serif}
main{max-width:920px;margin:0 auto;padding:24px}
h1{font-size:20px;margin:0 0 4px}p.sub{color:var(--dim);margin:0 0 20px}
#drop{border:2px dashed var(--line);border-radius:10px;padding:26px;text-align:center;color:var(--dim);cursor:pointer}
#drop.on{border-color:var(--acc);color:var(--txt)}
.msg{margin:10px 0;min-height:1.4em}.err{color:var(--bad)}.ok{color:#7fd39a}
table{width:100%;border-collapse:collapse;margin-top:18px}th{color:var(--dim);font-weight:500;text-align:left;font-size:13px}
td,th{padding:8px 6px;border-bottom:1px solid var(--line);vertical-align:middle}
input[type=text]{background:var(--panel);color:var(--txt);border:1px solid var(--line);border-radius:6px;padding:6px 8px;
 width:12.5em;font:600 14px ui-monospace,monospace;text-transform:uppercase}
.meta{color:var(--dim);font-size:12.5px}
button{background:var(--panel);color:var(--txt);border:1px solid var(--line);border-radius:6px;padding:6px 10px;cursor:pointer;font:inherit}
button:hover{border-color:var(--dim)}button.main{background:var(--acc);border-color:var(--acc);font-weight:600}
button:disabled{opacity:.45;cursor:default}
.bar{display:flex;gap:10px;align-items:center;margin-top:20px;flex-wrap:wrap}.count{color:var(--dim);margin-left:auto}
pre{background:#0b0d11;border:1px solid var(--line);border-radius:8px;padding:10px;max-height:260px;overflow:auto;font-size:12px;white-space:pre-wrap}
.steps{color:var(--dim);font-size:13.5px;margin-top:14px}
h2{font-size:17px;margin:34px 0 4px}label{color:var(--dim);font-size:13px}
input[type=number]{background:var(--panel);color:var(--txt);border:1px solid var(--line);border-radius:6px;padding:5px}
tr.cur td{color:#7fd39a;font-weight:600}
</style></head><body><main>
<h1>SweetOne3K tones</h1>
<p class="sub">TONE3000 A2 captures for the phone. Files stay on this PC.</p>
<div id="drop">Drop <b>.nam</b> files here, or click to choose them</div>
<input id="pick" type="file" accept=".nam" multiple hidden>
<div class="msg" id="msg"></div>
<table><thead><tr><th>Order</th><th>Name on the phone</th><th>Capture</th><th>Full</th><th>Lite</th><th>Send now</th><th></th></tr></thead>
<tbody id="list"></tbody></table>
<div class="bar"><button id="build" class="main">Build image</button><button id="boot">Boot on phone</button>
<span class="count" id="count"></span></div>
<div class="steps" id="state"></div>
<pre id="out" hidden></pre>
<h2>Phone over Bluetooth</h2>
<p class="sub">While the amp plays: send a tone without rebuilding (it stays until the phone powers off), switch tones,
set the controls. After each phone boot press <b>Pair</b> once (the phone forgets pairings when it powers off).</p>
<div class="bar" style="margin-top:6px"><button id="pair">Pair</button><button id="refresh">Refresh</button>
<span class="meta" id="pstate">Not checked yet.</span></div>
<table id="ptab" hidden><tbody id="plist"></tbody></table>
<div class="bar" id="pctl" hidden>
 <label>GAIN <input type="number" id="c_gain" step="3" style="width:4.5em"></label>
 <label>GATE <input type="number" id="c_gate" step="2" style="width:4.5em"></label>
 <label>VOL <input type="number" id="c_vol" step="3" style="width:4.5em"></label>
 <label>TRACK <input type="number" id="c_track" step="3" style="width:4.5em"></label>
 <button id="cset">Set</button><span class="meta">dB; GATE / TRACK below their range = off</span></div>
</main><script>
const H={'X-Tonemgr':'1'};let tones=[],max=14;
const $=id=>document.getElementById(id);
function say(t,cls){$('msg').textContent=t;$('msg').className='msg '+(cls||'')}
async function api(p,body,raw){const r=await fetch(p,{method:'POST',headers:raw?H:{...H,'Content-Type':'application/json'},
 body:raw?body:JSON.stringify(body||{})});const j=await r.json();if(!r.ok)throw new Error(j.error||r.status);return j}
async function load(){const j=await (await fetch('/api/tones')).json();tones=j.tones;max=j.max;draw()}
function esc(s){return String(s??'').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
function draw(){const b=$('list');b.innerHTML='';let n=0;
 tones.forEach((t,i)=>{const tr=document.createElement('tr');
  const box=s=>t.sizes.includes(s)?`<input type="checkbox" data-s="${s}" ${t.use.includes(s)?'checked':''}>`:'<span class="meta">—</span>';
  n+=t.use.length;
  tr.innerHTML=`<td><button data-up ${i?'':'disabled'}>▲</button> <button data-dn ${i<tones.length-1?'':'disabled'}>▼</button></td>
  <td><input type="text" maxlength="18" value="${esc(t.name)}"></td>
  <td><div>${esc(t.gear||t.file)}</div><div class="meta">${esc(t.by)}${t.loudness!=null?' · '+t.loudness.toFixed(1)+' dB loudness':''}</div></td>
  <td>${box('full')}</td><td>${box('lite')}</td>
  <td>${t.sizes.map(s=>`<button data-send="${s}" title="Send A2-${s} to the playing amp over Bluetooth and switch to it">${s}</button>`).join(' ')}</td>
  <td><button data-del title="Remove from the library">✕</button></td>`;
  tr.querySelectorAll('[data-send]').forEach(x=>x.onclick=()=>phone('/api/phone/send',{id:t.id,size:x.dataset.send},'Sending '+t.name+' ('+x.dataset.send+')…'));
  tr.querySelector('input[type=text]').onchange=async e=>{const r=await api('/api/update',{id:t.id,name:e.target.value});t.name=r.tone.name;e.target.value=t.name};
  tr.querySelectorAll('input[type=checkbox]').forEach(c=>c.onchange=async()=>{
   const use=[...tr.querySelectorAll('input[type=checkbox]:checked')].map(x=>x.dataset.s);const r=await api('/api/update',{id:t.id,use});t.use=r.tone.use;draw()});
  tr.querySelector('[data-up]').onclick=()=>move(i,-1);tr.querySelector('[data-dn]').onclick=()=>move(i,1);
  tr.querySelector('[data-del]').onclick=async()=>{if(confirm('Remove '+t.name+' from the library?')){await api('/api/delete',{id:t.id});load()}};
  b.appendChild(tr)});
 if(!tones.length)b.innerHTML='<tr><td colspan="6" class="meta">No tones yet.</td></tr>';
 $('count').textContent=`${n} of ${max} on the phone`+(n>max?' (the rest are left out)':'')}
async function move(i,d){[tones[i],tones[i+d]]=[tones[i+d],tones[i]];await api('/api/order',{ids:tones.map(t=>t.id)});draw()}
async function upload(files){for(const f of files){say('Converting '+f.name+'…');
 try{const r=await api('/api/upload?name='+encodeURIComponent(f.name),await f.arrayBuffer(),true);
  say(`Added ${r.tone.name}: A2-${r.tone.sizes.map(s=>s[0].toUpperCase()+s.slice(1)).join(' + A2-')}`,'ok')}
 catch(e){say(f.name+': '+e.message,'err')}}load()}
$('drop').onclick=()=>$('pick').click();$('pick').onchange=e=>upload(e.target.files);
$('drop').ondragover=e=>{e.preventDefault();$('drop').classList.add('on')};$('drop').ondragleave=()=>$('drop').classList.remove('on');
$('drop').ondrop=e=>{e.preventDefault();$('drop').classList.remove('on');upload(e.dataTransfer.files)};
$('build').onclick=async()=>{try{await api('/api/build');say('Building…')}catch(e){say(e.message,'err')}poll()};
$('boot').onclick=async()=>{try{await api('/api/boot');say('Booting. Then: Phase B unplug the PC, Phase S plug in the AB13X.','ok')}catch(e){say(e.message,'err')}poll()};
let timer;async function poll(){clearTimeout(timer);const s=await (await fetch('/api/status')).json();
 $('build').disabled=$('boot').disabled=s.running;
 $('state').textContent=(s.image?'Image built '+s.image+'. ':'No image yet. ')+(s.models.length?'In it: '+s.models.map(m=>m.replace(/^\d+-|\.namb$/g,'').replace(/_/g,' ').toUpperCase()).join(', ')+'. ':'')+(s.log_running?'USB log running: '+s.log:s.log?'Last log: '+s.log:'');
 const o=(s.kind?`[${s.kind}${s.running?' running':' done, rc '+s.rc}]\n`+s.out.split('\n').slice(-25).join('\n'):'')+(s.log_tail?'\n[phone]\n'+s.log_tail:'');
 $('out').hidden=!o;$('out').textContent=o;$('out').scrollTop=1e9;
 if(s.running||s.log_running)timer=setTimeout(poll,1500)}
let ph=null,busy=false;
async function phone(p,body,what){if(busy)return;busy=true;document.querySelectorAll('[data-send],#pair,#refresh,#cset').forEach(b=>b.disabled=true);
 $('pstate').textContent=what||'…';$('pstate').className='meta';
 try{const j=await api(p,body);if(j.error){$('pstate').textContent=j.error;$('pstate').className='meta err'}
  else if(j.status)showPhone(j.status);else{$('pstate').textContent=(j.log||[]).join('. ')||'Done.';$('pstate').className='meta ok';busy=false;return phone('/api/phone/status',{},'Reading the phone…')}}
 catch(e){$('pstate').textContent=e.message;$('pstate').className='meta err'}
 busy=false;document.querySelectorAll('[data-send],#pair,#refresh,#cset').forEach(b=>b.disabled=false)}
function showPhone(s){ph=s;const db=v=>v==-99?'off':(v>0?'+':'')+v+' dB';
 $('pstate').textContent=(s.playing?'Playing':'Connected, amp not playing yet (plug in the AB13X)')+' · Bluetooth audio '+s.bt+(s.loading?' · switching…':'')+(s.load_failed?' · the last switch failed':'');
 $('pstate').className='meta ok';$('ptab').hidden=false;$('pctl').hidden=!s.playing;
 $('plist').innerHTML=s.captures.map((c,i)=>`<tr class="${i==s.current?'cur':''}"><td>${i+1}</td><td>${esc(c.name)}</td><td class="meta">${(c.size/1024).toFixed(0)} KB${c.uploaded?' · sent over Bluetooth':''}</td><td>${i==s.current?'playing':`<button data-sel="${i}">Play</button>`}</td></tr>`).join('');
 document.querySelectorAll('[data-sel]').forEach(b=>b.onclick=()=>phone('/api/phone/select',{index:+b.dataset.sel},'Switching…'));
 for(const k of ['gain','gate','vol','track'])$('c_'+k).value=s[k]}
$('pair').onclick=()=>phone('/api/phone/pair',{},'Pairing (up to ~40 s)…');
$('refresh').onclick=()=>phone('/api/phone/status',{},'Reading the phone…');
$('cset').onclick=()=>phone('/api/phone/set',Object.fromEntries(['gain','gate','vol','track'].map(k=>[k,+$('c_'+k).value])),'Setting…');
load();poll();
</script></body></html>
'''


def main():
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	ap.add_argument('--port', type=int, default=8730)
	a = ap.parse_args()
	global PORT
	PORT = a.port
	os.makedirs(TONES, exist_ok=True)
	srv = http.server.ThreadingHTTPServer(('127.0.0.1', a.port), H)
	print('SweetOne3K tones: http://127.0.0.1:%d/  (Ctrl-C to stop)' % a.port)
	try:
		srv.serve_forever()
	except KeyboardInterrupt:
		pass


if __name__ == '__main__':
	main()
