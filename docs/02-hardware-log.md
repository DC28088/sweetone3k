# SweetOne3K: hardware log

Dated results of tests on real hardware. Labels as in the audit: **OBSERVED** (seen on the hardware or measured),
**INFERENCE**, **UNKNOWN**. Raw recordings and photos stay outside git.

## 2026-12-01: M3 `bootdiag`, first standalone boot

- Image: `build/bootdiag/boot.img` (420 KB, sha256 `7940e3ec…`), built from the uncommitted tree. Booted with
  `fastboot boot` (temporary; nothing flashed). Phone: `sweetin`, bootloader unlocked.
- OBSERVED (user report): the image ran and drew its console on ABL's framebuffer: "many green lines along with CPU
  lines". The detailed values (EL, MIDR per core, PSCI version, measured MHz, FDT summary) are **not yet
  transcribed**: a photo is pending.
- OBSERVED: the automatic reboot to fastboot (IMEM `restart_reason` = `0x77665500` + PSCI SYSTEM_RESET) **reset the
  phone into Android** about 70 s in (user's estimate; the countdown was 120 s). The user then entered fastboot by hand.
  - ios-sweet's working `sweetreboot fastboot` (`xnu/patches-12377/2001…`, `sweet_reboot.c`) additionally writes the
    **PM6150 PON spare register (0x88f, GEN2 shift) over SPMI** before PSCI SYSTEM_RESET, and uses IMEM base
    `0x146aa000`. INFERENCE: ABL on sweet reads the PMIC reason, so the IMEM value alone is not enough.
  - Fix in the tree: bootdiag now stays on screen and asks for POWER + VOL-DOWN (no automatic reset) until a minimal
    SPMI writer exists. The new image is not yet booted.
  - UNKNOWN: why the reset came at ~70 s rather than 120 s. Possibilities: a timing estimate, an exception (it would
    have shown red text), or a watchdog. To check with the next boot.

## 2026-12-01: guitar plug (AB13X) on the development PC

Setup: the user's guitar → passive guitar adapter → the AB13X USB-C plug → PC USB-C port. Recorded with
`arecord -D hw:CARD=Audio` (ALSA card 1 = "AB13X USB Audio", USB `001f:0b21`; the desktop sound server is bypassed),
48 kHz mono S16. Three 12 s takes at the chip's mic volume control 0, 3072 and 8191 (0 / +12 / +32 dB according to
the descriptor), then restored to 8191. Analysis scripts in the scratchpad (pure Python).

| Finding | Value | Label |
| --- | --- | --- |
| Capture works; no clipping | Peaks −13 / −22 / −14 dBFS with hard strumming and the guitar volume full up | OBSERVED |
| **Mic volume control has no visible effect** | Peaks and loudest-window RMS (−27 / −34 / −28 dBFS) do not rise with +12/+32 dB; idle floor at +32 dB (−68 dBFS) ≈ at 0 dB (−69.5 dBFS) | OBSERVED. INFERENCE: the chip ignores the UAC volume request for the mic, or applies it elsewhere |
| No strong AGC | Notes decay smoothly (e.g. −26 → −60 dBFS over ~5 s at gain 0); the idle floor does not climb in silence | INFERENCE (an AGC would flatten decays and lift the floor) |
| Possible noise gate / expander | At gains 3072 and 8191, 8 drops each of > 12 dB within 30 ms starting between −60 and −40 dBFS (e.g. −50 → −75); none at gain 0 | UNKNOWN: could be hand-muting of the strings. Needs a controlled test signal |
| **Bandwidth ends near 8 kHz** | Loudest window, energy relative to 100-1000 Hz: 4-6 kHz −35…−45 dB, 6-8 kHz −53…−69 dB, **8-10 kHz −79…−86 dB (at the noise floor)** in all three takes. In silence, noise above 8 kHz is ~35-40 dB below the 4-6 kHz noise | INFERENCE (strong): a digital low-pass at ~7-8 kHz, i.e. the mic path probably runs at **16 kHz inside the chip** and is resampled to the advertised 48 kHz |
| Treble loss before 8 kHz | 2-4 kHz −20…−29 dB relative | INFERENCE: partly the guitar itself and partly pickup loading by a low-impedance mic input. Unmeasured |
| Idle noise floor | ≈ −69 to −77 dBFS RMS with the guitar connected, not played | OBSERVED |
| Start-up transient | First ~200 ms of each capture louder (−43 / −31 dBFS) | OBSERVED. The runtime should discard the first 200 ms |

Consequences for the design (to discuss):

- The plug works as a capture device and is a fine **development** input (simple UAC1, one isochronous endpoint).
- For tone, the ~8 kHz bandwidth limit and the low input impedance are real compromises. The A2 model will still
  create its own upper harmonics, and amp/cab captures usually roll off above 5-6 kHz. Pick attack and "air" in the
  DI are lost, though. Options: a high-impedance buffer between the guitar and the adapter (fixes loading, not
  bandwidth); a different USB audio device with a true 48 kHz input; or the phone's own headset-mic input (WCD9375
  ADC, rate unknown; the hard TX/SoundWire path).
- Calibration (`input_level_dbu`) cannot use the gain control. The fixed ADC gain must be measured with a known
  voltage.

Controlled test not possible for now: the user has no cable from a line/headphone output into the adapter's guitar
input (2026-12-01). With one: sine sweeps for
the frequency response and the exact cut-off, a level step for gate/AGC behaviour, and a level ramp for the clip point.
