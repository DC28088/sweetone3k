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
| Bluetooth B3: decode SBC + mix the backing track into the headphones | Not started: waiting for the USER's decision on the SBC decoder (see handoff) |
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
- Next action: **B3**: SBC decoding on the phone, 44.1 -> 48 kHz resampling with a drift servo, mixed under the guitar
  on cpu0, BT VOL row on the UI; the Bluetooth host on a free core inside the passthrough. Decoder candidate:
  Android's OI SBC decoder (Apache-2.0, integer only), downloaded to `local/ref/android-sbc-20261203/`. Compiling and
  running it on the PC (to compare with ffmpeg) was blocked by the permission classifier on 2026-12-03: the USER has
  to approve that (or ask for our own decoder) before it is vendored into `third_party/`.
- Noise: compare a 10 s capture with nothing in the AB13X jack on the PC (arecord) and on the phone (usbhost image).
  PC 2026-12-01 idle floor -69..-77 dBFS vs about -52 dBFS on the phone (muted strings): if the phone is much worse,
  look at the PM6150 OTG boost (VBUS) settings.
- Also open: run image `24ea25d1` (de-click) on the phone; T2 (tones over USB at boot); noise measurement; a licence
  for this repository (none yet); permission to adapt ios-sweet's unlicensed code (so far re-implemented).
