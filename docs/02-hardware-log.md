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

## 2026-12-01: M3 `bootdiag` second boot (commit `41082b9`), values from the screen photo

Image `c5f5436c…` (build id `41082b9`), `fastboot boot`; it ran to the end and stayed on screen (no exception, no
reset). All values OBSERVED (photo of the panel; the white vertical line on it is the panel line ios-sweet's notes
call "the crack line", not our output).

| Item | Value |
| --- | --- |
| Entry | **EL1**, `SCTLR_EL1 0x00c00808` (MMU, D-cache and I-cache off); image loaded at **`0x80080000`**, FDT at `0x853fd000` |
| cpu0 | `MIDR 0x51df805e` = Qualcomm Kryo Silver (Cortex-A55 based), `MPIDR 0x81000000` (MT bit set, core number in Aff1), `REVIDR 0xf` |
| Features | `ID_AA64PFR0 0x11112222` (AArch64 + AArch32 at EL0-3, FP and AdvSIMD with FP16, GICv3 system registers, RAS); `ID_AA64ISAR0 0x100010211120` (AES+PMULL, SHA1, SHA2, CRC32, LSE atomics, RDM, **dot product**); `ID_AA64MMFR0 0x101122` |
| Timer | `CNTFRQ 19200000`; uptime counter 413 s at the time (counts from power-on, not from our entry) |
| PSCI / SMCCC | PSCI **1.1** (`arm,psci-1.0` compatible, method `smc`); SMCCC **1.1** (0x10001); `PSCI_FEATURES(CPU_ON)` = 0 (supported); `SYSTEM_RESET2` = −1 (**not supported**) |
| FDT | 551,716 bytes, version 17, model "sweet", 8 CPU nodes `arm,armv8` (reg 0x0…0x700), PSCI node, walk complete |
| Memory | `0x80000000 + 0x80000000` and `0x1_0000_0000 + 0xfcc00000` |
| Reserved | `pil_adsp_region@95700000` = `0x95700000 + 0x2600000`; `cont_splash_region@9c000000` = `0x9c000000 + 0x1700000` |
| Chosen | initrd `0x855fe000`-`0x855fe032` (our 50-byte empty ramdisk); bootargs 834 bytes (not shown) |
| **cpu0-5** | Kryo Silver, **1497 MHz** each (PMU cycle counter over 10 ms; ~1497.6 MHz OSM row, below the 1804.8 MHz top row) |
| **cpu6** | `MIDR 0x51df804e` = **Kryo Gold (Cortex-A76 based)**, `MPIDR 0x81000600`, **299 MHz**: ABL leaves the gold cluster at its lowest clock |
| **cpu7** | `CPU_ON` returned 0, but **no answer within 200 ms** |
| PMU | The EL1 cycle counter works (no trap from the hypervisor) |

Consequences:
- The A76 must be clocked up by us (OSM PERF_STATE for the gold domain, as ios-sweet does in 0126/0247) before any
  audio work: 299 MHz would leave ~8× less headroom than the upstream A2-Full figures assume.
- The image is not loaded in the upper bank. Fine for diagnostics; the audio runtime moves itself or its arenas to
  `0x1_0000_0000+` as planned.
- cpu7: INFERENCE (unverified): CPU_ON was issued while cpu6, in the same cluster, was still in CPU_OFF. The next
  bootdiag starts cores one at a time (waits for AFFINITY_INFO = OFF), waits 2 s, and prints the PSCI state of a core
  that does not answer.

## 2026-12-01: M3 `bootdiag` third boot (`41082b9-dirty`: one core at a time, cpu7 diagnosis)

Image `13bbe51c…`. OBSERVED (screen photo): all values as in the second boot, plus:

| Core | Result |
| --- | --- |
| cpu1-5 | Kryo Silver, 1497 MHz, answered within 10 ms (= the 10 ms cycle measurement), AFFINITY_INFO = OFF after CPU_OFF |
| cpu6 | Kryo Gold, 299 MHz, answered in 11 ms, OFF after CPU_OFF |
| **cpu7** | `CPU_ON` = 0 but **no answer in 2 s**; PSCI `AFFINITY_INFO` = **2 (ON_PENDING)**: the secure firmware accepted the request, but the core never reached our entry point |

- Ruled out: cpu7 being started while cpu6 was still turning off (cpu6 was OFF this time).
- ios-sweet's XNU started all eight cores with the same PSCI CPU_ON and target `0x700` ("SWEET CPU: 8/8") but never
  turned a core off: its cores stayed on, and cpu6 was still running when cpu7 started. INFERENCE (unverified):
  starting cpu7 after the gold cluster's only running core has turned off fails (a cluster power-down/up path in
  the secure firmware). Next test: start cpu7 **first**, and keep every core parked in `wfe` instead of CPU_OFF (the
  runtime's real mode).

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
