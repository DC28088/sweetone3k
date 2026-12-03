# SweetOne3K handoff notes

Read this first, then the newest entries of `docs/02-hardware-log.md`. Plan and milestones:
`docs/01-architecture-proposal.md` (section 7.1 for the current tracks). Update the "Active handoff" section after each
milestone and before stopping: commits, image SHA-256, exact results, unfinished work. Mark what was OBSERVED
on the phone and what is a guess.

## What this is

A bare-metal AArch64 guitar pedal for the Redmi Note 10 Pro (`sweet`, SM7150), booted temporarily with
`fastboot boot` (nothing is flashed): guitar -> USB-C audio plug (AB13X, phone is USB host) -> TONE3000 NAM A2
engine on cpu6 -> WCD9375 headphone jack via the ADSP. Touch UI on cpu3.

## Status (2026-12-03)

| Part | State |
| --- | --- |
| Boot, all cores, MMU on the engine core | Works |
| ADSP + headphones (ASM/ADM low-latency, 2.5 ms periods) | Works, DSP path ~7.8 ms |
| USB host + AB13X capture at 48 kHz | Works |
| NAM A2-Full / A2-Lite engines, capture switching (~67 ms) | Works (models run 1: 12 switches, 6.1 min) |
| Touch UI: capture selector, AMP/BYPASS, GAIN/GATE/VOL, meters, STOP | Works. USER: "its perfect" |
| Noise gate (150 ms hold, exponential release) | Works |
| Tone manager on the PC (`tools/tonemgr.py`) | Tested on the PC (upload, reject, rename, apply, build); page not yet used by the user |
| Switch de-click (skip piled-up input, fade gaps) | Built into image `24ea25d1…`, NOT yet run on the phone |
| Bluetooth B1: WCN3990 controller + firmware (`make btdiag`) | Works (2026-12-03, first try): BT 5.1 firmware, 3 Mbaud, in-band sleep |
| Bluetooth B2: A2DP sink (pair, stream music; `make btdiag`) | Works (2026-12-03): 30 s of the user's music, 0 lost; recorded only, not played yet |
| Bluetooth B3: decode SBC + mix the backing track into the headphones (`make passthru`) | Works (2026-12-03, `48aefecf…`): USER "perfect"; 0 lost, 0 resyncs, 400 periods/s |
| Wi-Fi | Not planned for now: firmware runs in the modem; worked in ios-sweet (2026-10-25) only with iOS's WPA2/IP stack |

Known issue: constant noise from the USB-C side, present with the guitar unplugged (USER, 2026-12-03). The gate
hides it between notes. Not measured yet: whether it is a steady tone (a notch filter could help) or broadband hiss
(needs a better interface).

## Test routine on the phone

1. Phone in fastboot, PC plugged in. Start the log: `python3 -I tools/usblog.py --duration 3000 --reboot-when-done
   --out local/logs/<name>.txt` (in the background), then `fastboot boot build/passthru/boot.img`.
   (Or the tone manager's Build + Boot buttons, which do the same.)
2. Wait ~20-30 s. Phase B: headphones in the jack (not on the ears), unplug the PC.
3. Phase S: plug in the AB13X with the guitar. The amp screen appears; play. Tap STOP to end.
4. Unplug the AB13X, plug the PC back in: the log arrives in `local/logs/` and the phone returns to fastboot.

## Local, never in git (`local/` is gitignored)

`local/stock-dtb`, `local/adsp/` (ADSP firmware), `local/sensors/` (vendor sensor files), `local/bt/` (WCN3990
`crbtfw21.tlv` + `crnv21.bin`), `local/models/` (the .namb files of the next build), `local/tones/` (the tone
manager's library), `local/logs/` (device logs: raw, keep local), `local/ref/` (reference checkouts).

## Active handoff

- Commits 2026-12-03: `0c3e73c` nam2namb.py, `76897c6` UI/gate/selector, `10c80e8` tone manager + plan, then these
  notes. First push of the repository to GitHub (public) on 2026-12-03.
- B1 done (2026-12-03): `platform/bt.c` + `apps/btdiag`, image `e6525af8…`; see the hardware log.
- B2 done (2026-12-03, NOT committed yet: commit/push needs the USER's OK): `platform/bthost.c` (Classic host: SSP
  Just Works, L2CAP, SDP A2DP Sink record, AVDTP SBC sink) + btdiag session + `tools/sbclog.py`; image `a35a35bd…`.
  Plan changed by the USER: Bluetooth only (no Wi-Fi), and streaming backing tracks from other devices (A2DP sink)
  comes first; tones/controls later over the same Classic link (an L2CAP socket from Python's stdlib on the PC).
- B2 committed + pushed (`5ababaa`). USER approved Android's SBC decoder (2026-12-03): host check vs ffmpeg on the
  user's recording: 10311 frames, 0 errors, same length, max 5 LSB apart. Vendored unmodified in
  `third_party/android-sbc/` (Apache-2.0 LICENSE + README with upstream path/commit).
- B3 written, builds (passthru image `6c1883a8…`), UNTESTED: Bluetooth comes up in the passthru before the ADSP
  boot (bt_setup holds cpu0 ~3 s), then the host runs on cpu4 (MMU off, `bt_quiet`); media packets -> slots at
  ENG_NC_PA + A2DP_OFF (`apps/audiodiag/a2dp.h`); the engine core (cpu6) decodes one packet per loop pass into a
  stereo PCM ring; cpu0 resamples to 48 kHz (Catmull-Rom, servo +-1000 ppm holding 150 ms) and mixes under the
  guitar (output now true stereo); UI row TRACK (-30..+6 dB, OFF, default -6) + BT status line. BT firmware goes
  into the audiodiag/passthru payload when `local/bt` has it. Summary lines BLUETOOTH: / TRACK: at the end.
- NOISE FIXED (noise runs 1-2, 2026-12-03, hardware log): the bootloader leaves the SMB5 boost switching frequency
  DCDC_FSW_SEL 0x1150 at 0x08 -> ~24 dB of hiss into the AB13X; 0x0B (Linux's OTG value) is as quiet as the PC.
  `otg.c` now sets 0x0B for the VBUS time and restores. `usbhost` keeps the FSW sweep (-DSPMI_ALLOW_FSW) as a tool.
- passthru B3 run 1 (`8b62f695…`, hardware log): hiss gone (USER), Bluetooth plays (0 lost, 0 decode errors), but
  grainy + slow: the resampler on cpu0 (uncached) starved the DSP. Fixed in `48aefecf…`: resampler + servo on the
  engine core, cpu0 only mixes; GATE default -56.
- passthru B3 run 2 (`48aefecf…`): USER "perfect"; 13 min, track 0 underruns / 0 resyncs, servo +-610 ppm.
- B3 + noise fix committed/pushed: `2d0b3ed`.
- C1 (PC control over Bluetooth) WORKS (run 1, 2026-12-03, PC side; phone log `local/logs/passthru-c1-1.txt` pending): L2CAP PSM 0x1001 on encrypted
  links (`bthost.c`), commands in `passthru.c` `bt_ctl` on the BT core (HELLO / PUT_* / SELECT / SET; protocol in
  `docs/03-bt-control.md`), uploads into 16 RAM slots in the NC region, UI core performs remote switches/redraws.
  PC: `tools/btctl.py` (pair / status / put / select / set; stdlib AF_BLUETOOTH) and a "Phone over Bluetooth"
  panel + "Send now" buttons in tonemgr (restarted).
- Next action: C2 = "Browse TONE3000" in tonemgr via TONE3000's official API (OAuth 2.0 + PKCE "Select" flow,
  architecture=2 (A2), GET /api/v1/models?tone_id=..., model_url with the Bearer token). USER approved 2026-12-03.
  Needs the USER's publishable key from their TONE3000 settings; tokens in local/ only. Terms forbid scripted bulk
  downloading: one user-picked tone per request only. Read https://www.tone3000.com/api/terms first.
- Also open: the de-click change (first in `24ea25d1`) is first heard in this run too; T2 (tones over USB at boot); a licence
  for this repository (none yet); permission to adapt ios-sweet's unlicensed code (so far re-implemented).
