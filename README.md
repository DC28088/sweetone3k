# SweetOne3K

A standalone, low-latency guitar-effects runtime for the Redmi Note 10 Pro (`sweet`, Qualcomm SM7150), meant to run
TONE3000's NAM A2 engine (the one inside the open-source TONE3000 × Daisy DIY pedal), with the **A2-Full** model, on the phone's own audio
hardware: guitar in → A2-Full → headphones out.

No Linux, Android, XNU or iOS: one bare-metal AArch64 image, booted temporarily with `fastboot boot`.
Nothing is flashed.

**Status: M3 (standalone boot, all 8 cores) and M4 (TONE3000 A2-Full engine golden test PASSES on the phone) done; M5b stage 1: the audio DSP (ADSP) boots from bare metal and stays ready. No sound yet. See the hardware log.**

Decided hardware: guitar via a USB-C audio plug (AB13X chip, UAC1) with the phone as USB host; output on the phone's 3.5 mm headphone jack; TONE3000 **A2-Full** model.

- [`docs/00-phase0-audit.md`](docs/00-phase0-audit.md): what exists, what is proven on this phone, licences, risks
- [`docs/01-architecture-proposal.md`](docs/01-architecture-proposal.md): proposed design, milestones, open questions
- [`docs/02-hardware-log.md`](docs/02-hardware-log.md): dated results on real hardware

Build: `git submodule update --init`, then `make bootdiag` or `make enginetest` (needs `aarch64-linux-gnu-gcc`, `mkbootimg`, `python3` and the stock DTB at `local/stock-dtb`), then
`fastboot boot build/<target>/boot.img`. `make test-host` renders the console font to `build/host/fb.png`.

Hardware knowledge comes from the separate ios-sweet project, used as a read-only reference.

Do not commit device dumps, serial numbers, partition backups, the stock DTB, ADSP firmware or other proprietary
files. They belong in `local/`, which git ignores.
