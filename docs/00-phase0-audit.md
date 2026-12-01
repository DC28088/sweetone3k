# SweetOne3K: Phase 0 audit

Date: 2026-12-01. Status: audit only. No runtime code has been written and nothing has run on the phone.

Every fact below carries one of these labels:

- **OBSERVED**: read from a file, a device tree, source code or a log, or measured on the phone by the ios-sweet project.
- **VERIFIED HERE**: checked during this audit on the development PC.
- **INFERENCE**: a conclusion drawn from observed facts. It has not been tested.
- **GUESS / UNKNOWN**: no evidence yet.

## 1. Repository state

| Item | Finding |
| --- | --- |
| `DC28088/sweetone3k` | Public and **empty** (no commits, no default branch). Created 2026-12-01 15:41 UTC. Cloned to `/home/dan/sweetone3k`. VERIFIED HERE |
| Contents before this audit | None: no README, build system, code or licence |
| `DC28088/ios-sweet` | Used read-only. Local clone `/home/dan/ios-sweet`, `main` at `a669078`, 1089 commits. Its working tree has uncommitted user changes (`xnu/patches/0224-…`, `userspace-out/`, `--help`, `.claude/`). This project did not touch them. |
| ios-sweet licence | **No LICENSE file** in ios-sweet. Its remotes are `dipa-studio/ios-sweet` (origin) and `DC28088/ios-sweet` (fork). See §7: code copied from it needs the copyright holder's permission. |

## 2. Inventory of ios-sweet (read-only reference)

ios-sweet boots XNU and the iOS 16/26 userland on the same phone. Nothing in it runs without XNU except the boot shim. Its value here is (a) the bare-metal shim, (b) the hardware facts in `NOTES.md` (8279 lines) and `docs/`, and (c) the userland ADSP/audio code. That code drives the hardware through raw physical memory, so it ports well to bare metal.

| Component | Path in ios-sweet | Relevance | Notes |
| --- | --- | --- | --- |
| Boot shim (bare metal, C + asm, ~1.6 kLOC) | `shim/` (`start.S`, `shim.c`, `mmu.c`, `console.c`, `fdt.c`, `ufs.c`, `loader.c`, `build.sh`) | **High.** It is the closest model of our runtime's entry | Linux arm64 Image header so ABL accepts it; entered at **EL1, MMU and D-cache off, x0 = DTB** (OBSERVED, `start.S`). It has an EL1 stage-1 MMU, FDT reader, framebuffer text console, GICv3 and virtual-timer IRQ, PSCI SMP probe, and a read-only UFS probe. Packed as Android boot.img v2 with `mkbootimg`. |
| ADSP + audio userland (`wland`) | `userspace/wifi/patches/0006-0018` on top of donor `Yofuness/ios-flame@f09fdb58` (`phone/wifi/*`); `userspace/adsp/*` | **High**: the only **proven** ADSP audio path on this phone | It accesses hardware through `/dev/pmem` ioctls: physical read/write, DMA alloc, raw SMC, RPMh vote, SMMU stream setup (`research/ios-flame-reference/phone/wifi/pmem.c`). It uses no interrupts: everything is polled. On bare metal those primitives are direct MMIO, `smc`, and our own RPMh/SMMU code. |
| Kernel helpers used by `wland` | `xnu/patches/0138` (`sweet_pmem.c`), `0141`/`0195` (RPMh votes incl. ADSP LPI `lcx`/`lmx`), `0206` (apps-SMMU streams for the ADSP) | Medium (logic only) | XNU code. We must not use XNU, so the **register sequences are re-implemented**, not copied (§7). |
| Speaker amplifier control | `xnu/patches/0197`, `0214`, `0248`; `userspace/adsp/sweet_aw2032.c` | Low (a fallback output only) | The Awinic AW88263S on I²C QUP SE4 needs a **private Xiaomi ACF parameter blob** for its stock volume levels. Not needed for headphones. |
| Touch / buttons / display | `xnu/patches/0060`, `0062`, `0063`; README "Key hardware facts" | Medium (UI phase) | Goodix GT9896 on GENI I²C SE7 (`0xa84000`), addr `0x5d`, rail PM6150L LDO11 via RPMh. Power/vol-down on the PM6150 PON block, vol-up on PM6150L GPIO2 (SPMI SID 4). Panel 1080×2400 DSC video mode with continuous splash from ABL at `0x9c000000`. |
| CPU clocks | NOTES 2026-11-25 22:20 IST (OSM read-back), `xnu/patches/0247` | Medium (latency) | OSM PERF_STATE registers. A55 top row 1804.8 MHz, A76 top row 2304 MHz, L3 domain `0x18321000` (OBSERVED). |
| Persistent log ring | end of `userdata` (4 MiB) | **Do not use** | It is a UFS **write**, and `userdata` now holds the iOS root. Out of scope: no storage writes (§8). |
| Stock DTB / live FDT / partition backups | `dtb/boot_unpacked/`, `backup/` (not in git) | Required input, local only | ABL needs a DTB in the boot image. These files contain device-specific data: never commit them. |
| Vendor audio config (read-only copy) | `research/vendor-0190/etc/` (`mixer_paths_*.xml`, `audio_platform_info*.xml`, `acdbdata/`) | High (codec routing) | Not in git (Xiaomi/Qualcomm files). Used here only to read routing facts. |
| ADSP firmware | `research/sweet-firmware-20261023/audio/adsp.mdt` + `.bNN` (from the phone's modem partition) | **Required at run time** | Qualcomm proprietary. Must **never** be committed (§6.4). |

## 3. SoC, CPU, memory, interrupts

| Fact | Label | Source |
| --- | --- | --- |
| SM7150 (Snapdragon 732G): 6× Cortex-A55 (cpu0-5, ≤1.8 GHz), 2× Kryo 470 Gold / Cortex-A76-class (cpu6-7, ≤2.3 GHz). ARMv8.2, **no pointer authentication**. MPIDR uses Aff1 for the core number. | OBSERVED | ios-sweet README "Key hardware facts", NOTES (OSM LUT) |
| ABL enters the image at **EL1**. The hypervisor (QHEE) owns EL2 and TrustZone owns EL3. We cannot run at EL2/EL3. | OBSERVED | `shim/start.S` comment; PSCI works via `smc` |
| PSCI via `smc` (CPU_ON for the secondaries works; the shim's milestone 2 and XNU `cpus=8` "SWEET CPU: 8/8") | OBSERVED | `shim/shim.c`, NOTES 2026-11-13 |
| GICv3, GICD `0x17a00000`, GICR `0x17a60000` (stride 0x20000). Timer 19.2 MHz, virtual timer = **INTID 19** (not 27), Group 1 IRQ (not FIQ) | OBSERVED | `shim/shim.c` |
| RAM (live FDT): `0x80000000` + 2 GiB (Qualcomm carve-outs live here) and **`0x1_0000_0000` + `0xfcc00000` (~3.95 GiB) usable**. All fixed reserved-memory regions are in the low bank. | OBSERVED | NOTES "HIGHMEM" entry (handoff section, ~line 7726) |
| Qualcomm XPUs fault (reset) on speculative or explicit access to protected carve-outs. The shim maps everything Device/XN except its own image. Reading MDP registers from iOS userland once **froze the phone**. | OBSERVED | `shim/mmu.c` header; NOTES "Reading MDP … FROZE the phone" |
| No hardware watchdog bite seen: panic screens stay up for many minutes (msm-watchdog bark 20 s in DT, but it is evidently not armed by ABL for our image) | OBSERVED under XNU images | NOTES "Watchdog ruled out" |
| No UART: the debug UART pins are wired as SPI on this board. Diagnostics go to the **framebuffer** (ABL splash `0x9c000000`). | OBSERVED | ios-sweet README |
| A76 big-core start: PSCI CPU_ON per core; the XNU builds run them. Whether **our** image can bring up cpu6/7 at full OSM clock is **not yet tested** in a bare-metal context. | INFERENCE (likely) | |

## 4. Audio hardware

### 4.1 Topology (OBSERVED: live FDT `backup/live-fdt.dtb`, vendor `mixer_paths_wcd9375*.xml`, ios-sweet `docs/audio-plan.md`)

```text
                 +------------------ LPASS (audio subsystem) ---------------------+
 3.5 mm TRRS     |                                                                |
 jack  ---- WCD9375 (wcd937x) ==SoundWire RX (0x62ef0000)== RX macro 0x62ee0000 --+-- CDC DMA RX_0 (AFE 0xB030)
 (HPH L/R,  |    codec, reset = LPI GPIO24  ==SoundWire TX (0x62ed0000)== TX macro 0x62ec0000 --+-- CDC DMA TX_3 (AFE 0xB037)
  mic/AMIC2)|    supplies via PMIC LDOs                                                (VA macro 0x62f20000: VA_MCLK)
            |                                                                |
 speakers --+-- 2× Awinic AW88263S (I2C SE4 0x34/0x35) <== Primary MI2S (AFE 0x1000) |
                 |        ADSP (Hexagon Q6) owns AFE/ADM/ASM, LPAIF DMA, clocks |
                 +-------------------------------------------------------------+
                          ^ GLINK over SMEM, APR service "apr_audio_svc"
                          | shared-memory PCM through apps SMMU SID 0x1b21 (mask 0xf)
                     Application CPU (our runtime)
```

| Item | Value | Label |
| --- | --- | --- |
| Codec | **WCD9375** (`qcom,wcd937x-codec`), SoundWire slaves RX `0x01170224` and TX `0x01170223` | OBSERVED (FDT) |
| Bolero macros | RX `0x62ee0000`, TX `0x62ec0000`, VA `0x62f20000`; WSA macro `0x62f00000` **disabled** (the speakers use MI2S instead) | OBSERVED (FDT) |
| SoundWire masters | TX `0x62ed0000` (IRQ SPI 0x128 + wake 0x1f4), RX `0x62ef0000` (IRQ SPI 0x129) | OBSERVED (FDT) |
| LPI TLMM | `0x62b40000`, 32 GPIOs; WCD937x reset = LPI **gpio24**; needs clock `lpass_core_hw_vote` | OBSERVED (FDT) |
| Mic bias | micbias1/2/3 = 2750 mV (`0xabe`) | OBSERVED (FDT) |
| Jack detection | MBHC with `hphl-swh = 1`, `gnd-swh = 1` (normally-closed switches) | OBSERVED (FDT) |
| Stock headphone path | `RX_MACRO RX0/RX1 MUX = AIF1_PB`, `RX_CDC_DMA_RX_0` 2 ch, `RX INT0/1 … DEM MUX = CLSH_DSM_OUT`, compander on, `HPHL/HPHR_RDAC` on; HPH mode `CLS_H_LOHIFI` (hi-quality) or `CLS_H_ULP` | OBSERVED (vendor mixer_paths). **Which** `mixer_paths_*.xml` sweet actually loads is UNKNOWN (`wcd9375` vs `wcd9375qrd`; both list the same headphone path). |
| Stock headset-mic path | `amic2`: `TX DEC0 MUX = SWR_MIC`, `TX SMIC MUX0 = ADC2`, `ADC2 MUX = INP2`, `TX_CDC_DMA_TX_3` 1 ch | OBSERVED (vendor mixer_paths) |
| Low-latency use cases | `audio-ull-playback headphones` = `RX_CDC_DMA_RX_0 … MultiMedia8`; `low-latency-record` = `MultiMedia8 Mixer TX_CDC_DMA_TX_3`; DT platform list includes `msm-pcm-dsp-noirq` (ULL MMAP) | OBSERVED. That the ADSP firmware build supports ULL streams is an INFERENCE from the DT. |
| Headphone jack present on the phone | Phone spec + MBHC/HPH nodes in the DT | OBSERVED (DT); not exercised by any project yet |

### 4.2 What has actually been proven on this phone (by ios-sweet, under XNU)

| Step | Result | Label |
| --- | --- | --- |
| ADSP boot via TZ PAS (id 1) into `0x95700000` + `0x2600000`, AOP QMP `load_state adsp`, RPMh `lcx`/`lmx` votes | Works (READY after ~139 ms) | OBSERVED (NOTES 2026-11-05, wland 0013) |
| GLINK edge `lpass` over SMEM + APR channel `apr_audio_svc` | Works | OBSERVED |
| AFE: Primary MI2S clock, I2S config, port start | All status 0 | OBSERVED |
| Speaker playback (ASM/ADM → AFE PRI_MI2S → AW88263S) | **Works**. User: "sound works perfectly, its instant no delay" | OBSERVED (NOTES 2026-11-09 01:15) |
| Speaker latency | Never measured. The design estimate was ~0.15-0.25 s (iOS HAL FIFO + 80 ms DSP queue). | ESTIMATE only |
| **Headphone output (WCD9375 HPH)** | **Never attempted** ("Headphone jack … untouched", "wired headphones unconfirmed") | OBSERVED absence |
| **Microphone / headset-mic capture** | **Never built.** Needs the LPASS TX macro, SoundWire master and WCD937x on the AP: "thousands of lines" in Linux. | OBSERVED absence |
| Full-duplex capture + playback | **Never attempted** | — |

**Consequence:** the hardest parts of SweetOne3K are new work. With the input decided as USB (§4.5), they are a **bare-metal USB host for capture** and **SoundWire + WCD9375 + RX macro bring-up for headphone playback**. The engine port is easy by comparison (§5).

### 4.3 Dependencies of the ADSP path (what our runtime must provide instead of XNU + /dev/pmem)

1. Physical memory access and Device/Normal-NC mappings (our MMU).
2. Raw `smc` for TZ PAS (`init_image`, `mem_setup`, `auth_and_reset`) and `hyp_assign` (MP_ASSIGN) memory sharing. OBSERVED in `scm.c` and wland.
3. **RPMh** writes (`lcx`/`lmx` ARC votes for the ADSP LPI domain, plus **PMIC LDO votes for the codec supplies**). A minimal RSC TCS writer and a cmd-db lookup are needed.
4. **AOP QMP** mailbox (`load_state adsp on`).
5. **Apps SMMU** context bank for the ADSP's SID 0x1b21 (identity or translated). XNU did this in kernel mode. ios-sweet NOTES 0141/0191c say **reading the SMMU from iOS userland stalled a CPU** while kernel access worked. INFERENCE: mapping attributes and/or access width matter.
6. SMEM item allocation, SMP2P (items 443/429, IPC bit 26) and GLINK (items 478/479/480, IPC bit 24) through the APCS IPC register `0x17c0000c`.
7. Possibly **QRTR + pd-mapper + service registry** answers on the ADSP's `IPCRTR` channel before its audio PD serves APR, and possibly **tftp/rmtfs-style file requests**. wland implements these. Which of them the audio PD needs **without** the modem is UNKNOWN.
8. The ADSP firmware image itself (proprietary; §6.4).

### 4.4 Codec register access from the AP

| Question | Answer | Label |
| --- | --- | --- |
| Can the AP write Bolero RX/TX/VA macro and SoundWire master registers by MMIO? | In Qualcomm's downstream (`bolero`, `swr-mstr-ctrl`) and mainline (`lpass-rx/tx/va-macro`, `soundwire/qcom.c`) drivers the AP does exactly that, after clocks are voted through the ADSP AFE (`AFE_PARAM_ID_CLOCK_SET`, LPASS core HW vote). | INFERENCE (strong, from driver design). Not yet tested on sweet; an XPU fault would reset the phone. |
| Can the AP drive LPAIF codec-DMA itself, with no ADSP (as Chromebook SC7280 `lpass-cpu` does)? | UNKNOWN. On a phone the LPAIF is normally ADSP-owned and may be XPU-protected. Not planned as the main path. | GUESS |
| WCD937x register access | Over the **TX SoundWire** slave interface (register map via SoundWire) | INFERENCE (Linux `wcd937x.c` design) |
| Codec supply rails | DT phandles `0x31` (ldo-rxtx, vddpx-1, 1.8 V), `0x404` (buck, 1.8 V), `0x40f` (mic-bias). Which PM6150/PM6150L regulators these are has **not** been resolved yet. | OBSERVED (phandles) / UNKNOWN (mapping) |

### 4.5 Input and output hardware (user decisions, 2026-12-01)

**User report:** the guitar adapter was a passive TRRS adapter. The user rewired it onto the **USB-C male plug of
an active USB-C wired headphone**. **Decided:** output is headphones on the **phone's own 3.5 mm jack**.

VERIFIED HERE (plug connected to the development PC on 2026-12-01; `lsusb -v`, `/proc/asound/card1/stream0`,
`amixer -c 1`): the plug **still contains the headphone's USB audio chip**. The guitar enters that chip's **mic
input**, so the phone must act as a **USB host**. (Analog audio over USB-C would not have worked on sweet: the analog
USB-C switch `fsa4480@43` on I²C `0xa8c000` is `status = "disabled"` in the live FDT.)

| Property of the guitar plug | Value | Label |
| --- | --- | --- |
| Identity | VID:PID `001f:0b21`, manufacturer "Generic", product "AB13X USB Audio" (lsusb's name database lists it as "AB13X Headset Adapter"). VID `0x001f` does not look like a properly assigned vendor ID. INFERENCE: a Bluetrum AB13x-family chip, as in many cheap USB-C dongles | VERIFIED HERE / INFERENCE |
| Bus | `bcdUSB 2.00` but **full speed (12 Mbit/s)**; bus-powered, **MaxPower 100 mA**; 1 configuration, 4 interfaces | VERIFIED HERE |
| Class | **USB Audio Class 1.0** (`bcdADC 1.00`), plus a HID interface (if 3, interrupt EP 0x82, 16 B; headset buttons; not needed) | VERIFIED HERE |
| **Capture** (the guitar) | Interface 2 alt 1; **EP 0x83 isochronous IN, Asynchronous**, `wMaxPacketSize` 208 B, `bInterval` 1 (every 1 ms frame); **48000 Hz only, mono, S16_LE**; `bDelay` 1 frame; sample-rate control supported | VERIFIED HERE |
| Capture controls | Feature unit 5 on the mic: mute + volume; ALSA maps it to **0 … +32 dB** (raw 0…8191). It was at maximum (+32 dB) on the PC | VERIFIED HERE |
| Playback (not used: output goes to the phone's jack) | Interface 1 alt 1; EP 0x03 isochronous OUT, Adaptive, 44.1/48 kHz, stereo S16_LE; feature unit 2 mute + volume (−45 … 0 dB) | VERIFIED HERE |
| Analog behaviour of the mic input with a guitar (impedance, bias, max level, AGC/noise suppression/high-pass, noise floor) | Not measured yet | UNKNOWN |
| Whether capture runs without the playback interface also streaming | Not tested | UNKNOWN |

| Fact | Value | Label |
| --- | --- | --- |
| USB controller | `ssusb@a600000`, DWC3 (`snps,dwc3`, reg `0xa600000`+`0xcd00`), **`dr_mode = "otg"`**, **`maximum-speed = "high-speed"`** (USB 2.0 only; SS PHY `ssphy@88e8000` disabled) | OBSERVED (FDT) |
| USB PHY | `qusb@88e2000` (`qcom,qusb2phy-v2`) | OBSERVED (FDT) |
| USB DMA | `iommus = <0x30 0x540 0>`: apps-SMMU stream 0x540 | OBSERVED (FDT) |
| State ABL leaves | USB30_PRIM GDSC and all 7 USB clocks on, DWC3 v3.20a (GSNPSID `0x5533320a`) in **device** mode, QUSB2 PHY alive | OBSERVED (ios-sweet NOTES, patch 0072) |
| DMA from DWC3 to our physical memory | Worked in **device** mode (ios-sweet 0073/0074: own polled event buffer and TRBs, enumeration at high speed). INFERENCE: stream 0x540 does not block physically addressed DMA as ABL leaves it. Host mode untested | OBSERVED (device) / INFERENCE (host) |
| Type-C / VBUS | PM6150 SMB5 `qcom,typec@1500` (CC state, attach/detach, VBUS change, try-src/snk interrupts) and regulator `smb5-vbus` (OTG boost) over SPMI | OBSERVED (FDT). Never used by any project. ios-sweet wrote SMB5 charger registers (0199 charging, ICL) |
| Analog audio over USB-C | Not supported (`fsa4480` disabled) | OBSERVED (FDT) |

Consequences:

- **Capture** = USB host (DWC3 in host mode → its xHCI) + USB Audio Class (UAC1 or UAC2) isochronous IN, plus PMIC
  Type-C source role + VBUS 5 V. All of it is new work, but the xHCI, USB 2.0 and UAC specifications are public (no
  GPL entanglement).
- **Playback** = ADSP → CDC DMA RX_0 → RX macro → WCD9375 HPH, as in §4.1. The WCD's **ADC / TX audio path is no longer
  needed**. INFERENCE: the TX SoundWire master is probably still needed, because Linux `wcd937x.c` reaches the codec's
  registers through the TX slave device.
- **Two clocks (confirmed):** the capture endpoint is **Asynchronous**, so the chip's ADC runs from its own
  oscillator, while the headphone DAC runs from the phone's LPASS clock. The rates will differ by an unknown amount
  (typically tens to ~±100 ppm). USB delivers 47/48/49-sample packets that track the chip's clock. The real-time
  loop therefore needs **drift control**: measure the fill level, then use a small adaptive fractional resampler (or,
  first, a crude sample insert/drop). Without it, a buffer under- or overruns every few seconds to minutes.
- **Full-speed device on a high-speed root port:** the xHCI drives it directly (no transaction translator on a
  root port). One 1 ms isochronous IN transfer per frame. Bandwidth is trivial (≤208 B/ms).
- **One USB port:** during a session the phone cannot also be connected to the PC. `fastboot boot` uses the cable,
  then the user swaps it for the guitar plug. The runtime must detect PC detach and only **then** become a source.
- **VBUS safety:** never enable the OTG boost while VBUS is present (PC or charger), and only after CC shows a sink
  (Rd) attached. Limit current. No charging during sessions (battery only).

Next non-destructive check (on the PC, before any phone work): record from the plug while the guitar is played, to
see level, clipping, noise floor and whether the chip applies AGC, noise suppression or a high-pass filter. If the
chip mangles guitar signal (AGC/NS), the input hardware needs reconsidering **before** the USB host stack is built.

## 5. TONE3000 DIY pedal and the A2-Lite engine (OBSERVED: sources cloned to the scratchpad, not into this repo)

| Item | Finding |
| --- | --- |
| Pedal firmware | `github.com/tone-3000/t3k-diy-pedal` @ `42815e9b`, **MIT**. `t3k_pedal.cpp` (1227 lines, libDaisy app), `eq3band.h`, `pack_models.py`, `convert_ir.py`, web app, KiCad hardware. |
| Engine | Submodule `github.com/tone-3000/embedded` @ `b84b60c6` (**v2.0.0**), **MIT**, © 2026 TONE3000. Dependency-free C, no allocation, no C++, no JSON. |
| A2-Lite | A NAM "Architecture 2" WaveNet capture size: 3 channels, 23 layers, kernel sizes 6/15, dilations 1-239, LeakyReLU 0.01, head kernel 16, **1871 weights**, float32, **48 kHz fixed**, receptive field 6346 samples. The DIY pedal accepts only A2-Lite. |
| Relation to NAM | A2-Lite **is** a Neural Amp Modeler architecture. "Do not substitute NAM" is therefore read as: do not substitute NeuralAmpModelerCore or another engine. The engine used must be TONE3000's own `nam_a2lite` from `tone-3000/embedded`, which upstream reports matches NeuralAmpModelerCore to ESR ≈ −134/−135 dB. |
| **Targets shipped upstream** | `engines/cortex-m7/{a2lite,a2lite-b16,a2full}` (the Daisy pedal) and **`engines/cortex-a76/{a2lite,a2full}`** (NEON + generated AArch64 tap loops) |
| A76 cost (upstream measurement, RK3588S A76 @ 2.3 GHz, Linux) | A2-Lite **447 cycles/sample at block 48 (0.9 % of one core)**, 519 at block 16 (1.1 %). A2-Full 1981 / 2157. Prewarm < 2 ms on an A76. |
| Memory per instance | weights 7.3 KB, instance ~1.0 KB (A76), state ~100 KB at max block 48 (ring buffers). Static. |
| Runtime needs | `<math.h>` (only `fmaxf`), `<string.h>` (`memcpy`, `memmove`, `memset`), `<stdint.h>`, NEON. VERIFIED HERE: `nam_a2lite.c` (A76) compiles with this PC's `aarch64-linux-gnu-gcc 15.2.1 -O3 -mcpu=cortex-a76 -ffreestanding` with two stub headers; undefined symbols are only `memcpy`, `memmove`, `memset`; text 47.6 KB. `namb_reader.c` likewise (needs `memcpy`, `memset`). **Not executed**: the upstream golden test was not run in this audit. |
| Model format | `.namb` (compact binary NAM, CRC-protected; spec and `nam2namb` in `tone-3000/nam-binary-loader`, licence **not yet checked**). Example capture `weights/a2lite.namb` 7980 B. Any A2 download from TONE3000 contains a Lite model. |
| Daisy-specific parts of the pedal | `daisy_seed.h`/libDaisy (audio callback, ADC knobs, switch, LEDs, QSPI flash, USB DFU), `NAM_DTCM`/ITCM placement macros, `daisyconvol_daisy` (CMSIS FFT backend, **Apache-2.0** file `cmsis_bitreversal.c`), the M7 Thumb-2 kernels. |
| Portable DSP parts of the pedal | Signal chain: noise gate → INPUT → input calibration → NAM 1 → hand-off/loudness normalize → (NAM 2 or cab IR) → 3-band EQ (`eq3band.h`) → OUTPUT. Gain-staging maths for `input_level_dbu`/`output_level_dbu`/`loudness`. **Cab IR**: `daisyConvol` (VZtec, **MIT**) partitioned convolver with a portable reference FFT backend (`fft_backend_ref.cpp`). |
| Calibration constant | The pedal's analog front end is defined as 0 dBFS = 1.0 Vrms = **+2.2 dBu**. **Our** front end (AB13X mic input at a chosen mic gain) has a different, still **unknown** dBu-per-dBFS figure. It must be measured to keep calibrated captures accurate. |
| **Model chosen (user, 2026-12-01)** | **A2-Full** (8 channels, 12,146 weights, `.namb` ~49 KB). The same upstream package, API and licence as A2-Lite (`engines/cortex-a76/a2full`). Note: the Daisy DIY pedal itself only runs A2-Lite (the M7 cannot run A2-Full in real time); on the A76 it is ~4 % of a core. A2-Full state is ~267 KB per instance at max block 48, which may exceed one A76's private L2 on SM7150 (size not verified here); expect it to sit partly in L3. Upstream's 1981 cycles/sample were measured on RK3588 and are not yet measured on sweet. |

## 6. Constraints, interpretation and conflicts

1. **"No Linux kernel / Linux userspace / Android userspace / XNU / iOS components."** The runtime is a single bare-metal AArch64 image. The *Linux arm64 Image header* is only a 64-byte format that ABL requires; it contains no Linux code. Linux/Qualcomm driver sources are used **only as documentation**.
2. **Unavoidable non-project firmware** (not Linux/Android/iOS, but proprietary): XBL/ABL (boots us), TrustZone + QHEE hypervisor (always resident), **AOP** (power), and the **ADSP firmware** (owns the audio interface DMA and clocks). The audio path cannot work without the ADSP image unless §4.4's AP-owned LPAIF were possible (unknown).
3. **No destructive operations.** Only `fastboot boot` of temporary images. No flashing, no partition writes, no UFS writes. **Decided (user, 2026-12-01):** the ADSP firmware comes from the **local copy** on the PC (`local/adsp/`, gitignored) and is packed into the temporary boot image's ramdisk.
4. **ADSP firmware and device data out of git.** `.gitignore` covers `local/`, `firmware/` and `build/`. The stock DTB (needed by ABL) is supplied locally.
5. **ios-sweet untouched.** This audit only read files there. No files, branches, commits or build changes were made in ios-sweet.

## 7. Licensing of reusable material

| Source | Licence | Reuse plan |
| --- | --- | --- |
| `tone-3000/embedded` (A2 engines, `.namb` reader) | MIT © 2026 TONE3000 | Vendor as a **git submodule pinned to v2.0.0** (or a verbatim copy with LICENSE/NOTICE). Engine code unmodified. |
| `tone-3000/t3k-diy-pedal` (gate, EQ, gain staging) | MIT © TONE3000 | Port the portable DSP pieces with attribution. Daisy glue is not used. |
| `VZtec/daisyConvol` | MIT (CMSIS backend file Apache-2.0) | Optional, for cab IRs: core + reference FFT only. |
| `Yofuness/ios-flame` / `dipa-studio` ios-flame (`wland`: smem, glink, scm, PAS loader, ADSP edge) | MIT © 2026 dipa-studio (checked: `research/ios-flame-reference/LICENSE`) | Adapt with attribution. |
| ios-sweet patches to wland and `userspace/adsp/*` (APR/AFE builders, PCM FIFO) | **No licence file** | **Needs the copyright holder's permission** before copying. Otherwise re-implement from the documented protocol facts. |
| ios-sweet `shim/` | **No licence file** | Same. If you are the author, a one-line grant (or adding a licence to ios-sweet, which you would do yourself) settles it. |
| ios-sweet XNU patches | Added to the APSL-2.0 XNU tree; authorship/licence unclear | Do not copy. Use as documentation of register sequences only. |
| Linux mainline / Qualcomm downstream audio drivers (`wcd937x.c`, `lpass-*-macro.c`, `soundwire/qcom.c`, `q6afe.c`, `q6asm.c`) | GPL-2.0 | Reference only, unless this project chooses GPL-2.0 (decision for you). Register **values and sequences** are hardware facts. Copying **code** would impose the GPL. |
| ios-redfin (sensor client) | MIT | Not needed. |

**A licence for sweetone3k itself has not been chosen.** MIT fits the upstream engine, provided no GPL code is copied.

## 8. Unknowns and hardware risks (ranked)

| # | Unknown / risk | Impact | How to retire it |
| --- | --- | --- | --- |
| 1 | **Guitar input = USB (AB13X UAC1 plug, §4.5)**: needs a bare-metal USB **host** (DWC3 host mode + xHCI + UAC1 isochronous IN) plus the PMIC **Type-C source role and VBUS boost**. No project has done host mode or OTG VBUS on sweet | Without it, no input | Steps: DWC3 → host, xHCI reset/rings, port status (with PC VBUS absent), VBUS on, enumerate, descriptors on screen, then an isochronous IN level meter |
| 2 | WCD9375 + SoundWire + RX macro bring-up from scratch, bare metal (**playback only now**; TX SoundWire likely still needed for codec register access) | Largest output work item: no prior success by any project on this phone | Incremental diagnostics: read the WCD937x chip ID over SoundWire first, then a quiet HPH tone |
| 3 | Whether the ADSP audio PD comes up and serves APR with **no modem**, no pd-mapper/servreg, no file server | Could block headphone output | Diagnostic step: boot the ADSP and watch SMP2P bits, GLINK channel opens, `IPCRTR` traffic, APR `ADSP_EVENT_GET_STATE` |
| 4 | Electrical fit of a guitar to the **AB13X mic input** (bias, impedance, max level, possible AGC/noise suppression/HPF), 16-bit capture only | Tone quality, clipping, noise | Measure on the PC first (recording while playing); later the same on the phone |
| 5 | **Clock drift** between the asynchronous USB capture and the LPASS playback clock (confirmed by descriptor) | Periodic xruns without compensation | Fill-level servo + adaptive resampler in the real-time loop; measure the ppm offset on the phone |
| 5b | VBUS back-feed / over-current while switching from the PC cable to the guitar plug | Hardware damage in the worst case | Enable the boost only with VBUS absent and a sink detected on CC; current limit; disable on detach |
| 6 | XPU-protected registers (LPASS, SMMU, PMIC) | Instant reset (not destructive, but costs a reboot each time) | One new register region per diagnostic boot; log before touching |
| 7 | Apps-SMMU programming from bare metal for the ADSP's DMA into our buffers | ASM PCM buffers unreachable | Reproduce XNU 0206's identity bank, kernel-style |
| 8 | Duplex latency through ADSP ASM/ADM/AFE | Real latency floor unknown | Measure. ULL / no-IRQ MMAP streams are the candidates. Fallback: AFE RT-proxy ports |
| 9 | Hearing safety: HPH gain and full-scale pops at codec power-up | User's ears / headphones | Default output attenuation ≥ −30 dB, soft ramps, a hard limiter before the DAC, and mute during reconfiguration |
| 10 | ABL boot.img constraints (DTB required, ramdisk size, header v2) | Boot failure | Same layout as the proven shim image |
| 11 | No UART, no persistent log | Slow debugging | Framebuffer console. Optional later: a RAM log that survives a warm reset (UNKNOWN whether DDR keeps contents across reboot-to-fastboot) |
| 12 | Hexagon ADSP crashes taking down other subsystems (seen on ios-sweet: an ADSP sensor-PD stall crashed the modem) | In our runtime the modem is never started | Do not start the sensor PD; do not start the modem |

## 9. Summary of reusability

- **Re-use (adapt):** the ABL entry contract, the boot.img v2 layout, the EL1 MMU approach, GICv3/timer/PSCI and the framebuffer console (subject to permission, §7); the ADSP boot/GLINK/APR stack from ios-flame (MIT) with the sweet edge constants; the DWC3/QSCRATCH facts from ios-sweet's device-mode bring-up; the TONE3000 **A2-Full** A76 engine (MIT) unmodified.
- **New work:** **USB host** (DWC3 host mode, xHCI, UAC1 isochronous capture) with **PMIC Type-C source + VBUS**; a bare-metal RPMh/AOP/SMMU minimum; AFE CDC-DMA RX configuration and LPASS codec clocks; **SoundWire + WCD9375 + RX macro** (HPH L/R only); ASM/ADM or AFE-proxy playback; a polled real-time loop on an A76 core with **drift compensation**; the pedal's DSP chain; diagnostics; build system.
- **Not used:** XNU, any iOS component, the iOS root in `userdata`, the WCD9375 ADC/TX audio path and MBHC, the Awinic speaker path (except perhaps as a fallback diagnostic), Wi-Fi/modem.
