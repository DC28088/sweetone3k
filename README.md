# SweetOne3K

A standalone, low-latency guitar-effects runtime for the Redmi Note 10 Pro (`sweet`, Qualcomm SM7150), meant to run
TONE3000's NAM A2 engine (the one inside the open-source TONE3000 × Daisy DIY pedal), with the **A2-Full** model, on the phone's own audio
hardware: guitar in → A2-Full → headphones out.

No Linux, Android, XNU or iOS: one bare-metal AArch64 image, booted temporarily with `fastboot boot`.
Nothing is flashed.

**Status: M3 (standalone boot, all 8 cores) and M4 (TONE3000 A2-Full engine golden test PASSES on the phone) done; M5b stages 1+2+3a: the audio DSP (ADSP) boots from bare metal, its audio service (APR) answers, and the headphone codec (WCD9375) is clocked and found on SoundWire; stage 3b: a 1 kHz test tone plays through the headphone jack (ADSP ASM/ADM playback via the apps SMMU, heard by the user). M5a: the phone supplies VBUS and is the USB host (own polled xHCI driver); the guitar is captured from the AB13X at a true 48 kHz. M5c: **guitar -> AB13X -> TONE3000 A2-Full NAM engine (on the A76, its own MMU) -> headphones**, low-latency ADSP mode with 2.5 ms periods (DSP path measured at 8 ms); the ADSP's sensors PD is served over reverse FastRPC so the DSP stays up. Live log over USB. See the hardware log.**

Decided hardware: guitar via a USB-C audio plug (AB13X chip, UAC1) with the phone as USB host; output on the phone's 3.5 mm headphone jack; TONE3000 **A2-Full** model.

- [`docs/00-phase0-audit.md`](docs/00-phase0-audit.md): what exists, what is proven on this phone, licences, risks
- [`docs/01-architecture-proposal.md`](docs/01-architecture-proposal.md): proposed design, milestones, open questions
- [`docs/02-hardware-log.md`](docs/02-hardware-log.md): dated results on real hardware

Build: `git submodule update --init`, then `make bootdiag` or `make enginetest` (needs `aarch64-linux-gnu-gcc`, `mkbootimg`, `python3` and the stock DTB at `local/stock-dtb`), then
`fastboot boot build/<target>/boot.img`. `make test-host` renders the console font to `build/host/fb.png`.

Tones: `python3 -I tools/tonemgr.py`, then open http://127.0.0.1:8730/ . Drop TONE3000 A2 `.nam` files there, name and
order them, then Build and Boot. It uses `tools/nam2namb.py`, which also works on its own: `tools/nam2namb.py capture.nam local/models`.

Live log: run `tools/usblog.py` on the PC (no sudo; it uses the NetworkManager profile `sweet-usb-log`), then
`fastboot boot` an image that calls `usbnet_start()` (currently `audiodiag`). Logs are written to `local/logs/`.
With `--reboot-when-done` the tool sends the phone back to fastboot after the test (hands-free test loop).

Hardware knowledge comes from the separate ios-sweet project, used as a read-only reference.

Do not commit device dumps, serial numbers, partition backups, the stock DTB, ADSP firmware or other proprietary
files. They belong in `local/`, which git ignores.
