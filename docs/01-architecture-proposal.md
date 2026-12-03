# SweetOne3K: architecture proposal (Phase 1, for review)

Status: **proposal**, revised 2026-12-01 after the user's hardware decisions. Nothing here is implemented. It
builds on the facts and labels in [`00-phase0-audit.md`](00-phase0-audit.md). Estimates are marked **ESTIMATE**.

## 0. Decisions so far

| Topic | Decision | Source |
| --- | --- | --- |
| Guitar input | Passive guitar adapter rewired onto the USB-C plug of an active headphone. It enumerates as the **AB13X USB Audio** chip (UAC1, full speed, 48 kHz mono 16-bit capture, **asynchronous** endpoint, mic gain 0…+32 dB) | User; descriptors VERIFIED on the PC (audit §4.5) |
| Output | Headphones on the **phone's own 3.5 mm jack** (WCD9375 HPH) | User |
| ADSP firmware | From the **local copy** on the PC, packed into the temporary boot image (`local/adsp/`, gitignored) | User |
| Model | **A2-Full** (TONE3000 `nam_a2full`, Cortex-A76 engine, unmodified) | User |
| Licence of sweetone3k | **open** | — |
| Permission to adapt ios-sweet's own code (`shim/`, `userspace/adsp/`) | **open** | — |

## 1. Shape of the system

One bare-metal AArch64 image, booted temporarily by the stock bootloader. It has no OS, no scheduler, no heap in
the audio path, no filesystem and no storage writes.

```text
ABL (stock, unlocked)
  └─ fastboot boot build/sweetone3k-boot.img      (temporary: nothing flashed)
       boot.img v2:  kernel  = our Image (arm64 Image header only; no Linux code)
                     ramdisk = payload: ADSP firmware segments + model bank (.namb)  [built from local/, gitignored]
                     dtb     = stock DTB (local, gitignored)
       └─ EL1 entry, MMU off, x0 = live FDT
            ├─ cpu0 (A55)  control core: bring-up, USB control transfers, ADSP/APR control plane, UI, log
            ├─ cpu6 (A76)  audio core: polled real-time loop (USB IN → drift control → A2-Full chain → ADSP PCM out)
            └─ other cores never started
```

Session flow: the phone boots over the PC cable. The screen asks the user to unplug the PC. The runtime sees VBUS
disappear, switches the port to host/source, turns VBUS on once a sink is detected on CC, then enumerates the guitar
plug.

### Runtime layers (each its own directory, independent build)

| Layer | Contents | Origin |
| --- | --- | --- |
| `boot/` | `start.S` (Image header, EL1 entry, vectors, stacks), linker script, boot.img packing | New. Follows the ABL contract the ios-sweet shim proved |
| `platform/` | MMU (4 KB granule, identity map: our RAM **Normal WB**, DMA pool **Normal NC**, MMIO **Device-nGnRE**, everything else unmapped), GICv3 + arch timer, PSCI SMP, cache/FPSIMD enable, OSM CPU-frequency set, framebuffer console, panic screen, FDT reader | New; facts from ios-sweet |
| `soc/` | SMC/SCM (PAS, hyp_assign), RPMh RSC + cmd-db, AOP QMP, apps-SMMU stream setup, SMEM, SMP2P, GLINK, (QRTR/pd-mapper/servreg if needed), TLMM/LPI TLMM, **SPMI** (buttons, **SMB5 Type-C + VBUS**) | Adapted from ios-flame (MIT) + re-implemented sequences |
| `usb/` | DWC3 global setup + QSCRATCH, **host mode**, **xHCI** (command/event/transfer rings, one device slot, control EP0 + one isochronous IN endpoint), USB enumeration, **UAC1 class driver** (select interface 2 alt 1, SET_CUR sampling frequency 48 kHz, feature-unit mute/volume for mic gain) | New, from the public xHCI 1.2, USB 2.0 and UAC 1.0 specifications |
| `audio/` | APR client; AFE (clocks, **CDC DMA RX_0** config + start); ASM/ADM (or AFE proxy) **playback**; Bolero RX macro (+ VA/TX clocks as required); SoundWire masters; **WCD9375 HPH** only; hearing-safety limiter | New (Linux as documentation) |
| `dsp/` | `third_party/tone3000-embedded` (**A2-Full** A76 engine + `.namb` reader, **unmodified**); the pedal chain ported from `t3k-diy-pedal` (gate, gain staging, EQ, optional cab IR via daisyConvol); **drift resampler** | MIT upstream, attributed; resampler new |
| `rt/` | audio-core loop, SPSC lock-free queues, parameter snapshots, meters, cycle accounting | New |
| `ui/` | framebuffer pedal screen; volume/power keys first, touch later | New |
| `apps/` | build targets: `bootdiag`, `usbdiag`, `audiodiag`, `pedal` | New |
| `libc-min/` | `memcpy/memmove/memset/memcmp`, `fmaxf` via builtins | New |

## 2. Memory plan (ESTIMATE: fixed in M3)

All our memory is in the upper DDR bank `0x1_0000_0000 .. +0xfcc00000` (above every Qualcomm carve-out, OBSERVED).

| Region | Size | Attributes | Use |
| --- | --- | --- | --- |
| Image + stacks + .bss | ~4 MiB | Normal WB | code, per-core stacks, **A2-Full**: weights 47.5 KB, instance 2.2 KB, **state ~267 KB per instance** (two instances for gapless switching; up to two blocks per preset → ≤ 4 instances ≈ 1.1 MB) |
| Payload copy | ~40 MiB | Normal WB | ramdisk contents moved out of ABL's ramdisk area |
| DMA pool | 4 MiB | **Normal non-cacheable** | xHCI rings, device context, isochronous IN buffers; APR buffers; ASM PCM buffers; SMMU page tables |
| Framebuffer | ABL splash `0x9c000000` | Normal NC | console + UI |
| ADSP region | `0x95700000` + `0x2600000` | **never mapped** by us | ADSP firmware (TZ PAS copies into it) |

## 3. Audio path

```text
guitar ─► passive adapter ─► AB13X mic input (ADC, own clock, mic gain 0..+32 dB)
            ─► USB full speed, isochronous IN EP 0x83, 47/48/49 samples per 1 ms frame
            ─► DWC3 xHCI (host) ─► IN ring in DMA pool (non-cacheable)
                                         │ polled by the audio core (cpu6)
                         S16 → float · fill-level servo · adaptive resampler (USB clock → LPASS clock)
                         noise gate → INPUT → calibration → A2-Full [→ A2-Full | cab IR] → EQ → OUTPUT → limiter
                                         │ shared memory (apps SMMU SID 0x1b21)
                         ADSP: ASM/ADM playback (ULL, MMAP if accepted) → AFE CDC DMA RX_0 (0xB030)
                                         │
headphones ◄── WCD9375 HPH L/R (class-H) ◄── SoundWire RX ◄── RX macro INT0/INT1
```

### 3.1 Capture: USB host (new)

1. **Port role.** The PM6150 SMB5 Type-C block over SPMI. Wait for VBUS absent (PC unplugged). Configure source
   (Rp) and detect a sink (Rd) on CC. Enable the OTG boost (`smb5-vbus`) with a current limit. Disable on detach.
   Register details come from the Xiaomi `smb5-lib.c` sources already in ios-sweet's research tree, used as
   documentation.
2. **DWC3 → host.** ABL leaves the GDSC, clocks and QUSB2 PHY on in device mode (OBSERVED). Soft-reset the core,
   set `GCTL.PRTCAPDIR = host`, keep the PHY settings ABL made. Whether the PHY needs host-specific tuning is UNKNOWN.
3. **xHCI** at the DWC3 base: halt/reset, DCBAA, command ring, one event ring (polled, interrupter masked), port
   reset. Device slot, address device, read descriptors, set configuration.
4. **UAC1.** Interface 2 alt 1, `SET_CUR` sampling frequency 48000 on EP 0x83, mic mute off, mic gain set from the
   UI. Queue isochronous TRBs for several frames ahead. The audio core consumes completed TRBs and re-queues them.
   (Whether the chip needs the playback interface active too is UNKNOWN; we can open it with silence if needed.)
5. **Diagnostics before audio:** device and configuration descriptors on screen, then a level meter of the
   isochronous IN data, then the measured sample rate against `CNTVCT` (gives the ppm offset).

### 3.2 Playback: ADSP + WCD9375 headphones

- **Control plane (cpu0):** ADSP boot (PAS 1 from the local firmware copy), GLINK, APR, AFE clocks (RX macro core/NPL,
  VA MCLK as the stock routing shows), CDC DMA RX_0 configuration and start, ASM/ADM stream open/run. Then the codec
  on the AP: LPI GPIO24 reset, supplies via RPMh, SoundWire enumeration (RX `0x01170224`, TX `0x01170223` for
  register access, INFERENCE), RX macro `RX0/RX1 ← AIF1_PB`, `INT0/INT1`, class-H, `HPHL/HPHR`. Order and values
  follow the vendor mixer paths and Linux drivers as documentation.
- **Data plane (cpu6):** writes processed blocks into the ASM shared buffer and polls the DSP position (no-IRQ MMAP
  mode if the firmware accepts it, an INFERENCE from `msm-pcm-dsp-noirq` in the DT; otherwise ULL write commands
  issued from cpu0 on the audio core's behalf).
- **Diagnostic shortcuts:** a quiet AP-generated tone to the headphones before any capture work. The two halves
  (USB in, HPH out) are brought up and verified **independently**, then joined.

### 3.3 Clock drift (confirmed requirement)

The capture endpoint is **asynchronous**, so input samples arrive at the AB13X's rate while the DAC consumes them at
the LPASS rate.

- An intermediate FIFO sits between USB IN and the processing block. Its fill level is low-pass filtered, and a PI
  controller sets the resampling ratio (expected offset: tens of ppm).
- Resampler: a short polyphase or cubic-Hermite fractional delay, tuned for low latency (a few samples of delay).
  Its quality must stay well below the 16-bit capture's noise floor.
- First implementation (M7): drop/insert one sample at zero crossings, logged, to prove the loop. The resampler
  replaces it in M12.

### 3.4 Hearing safety (mandatory in every audio target)

- HPH digital gain starts at −40 dB. The output passes a hard peak limiter at −6 dBFS before the DAC.
- Codec power-up and power-down in the documented order, outputs muted, ramps ≥ 20 ms.
- Any underrun, USB detach or desync: output faded to zero immediately; buffers are never repeated.
- No headphones on the ears for the first tone tests.

## 4. Real-time design

| Topic | Choice |
| --- | --- |
| Core | cpu6 (A76) dedicated, IRQs masked, never shared. cpu0 handles everything else |
| CPU clock | A76 domain and L3 fixed at their top OSM rows (2304 MHz OBSERVED in ios-sweet) during a session |
| Timing | Busy-poll on xHCI transfer events / TRB status and the ASM position; `CNTVCT_EL0` timestamps. No timers in the loop |
| Block | 48 frames (1 ms) matches USB's 1 ms frames and the engine's default tuning (`NAM_A2FULL_BLOCK_HINT=48`, `MAX_BUFFER_SIZE=48`). 32/16 to be tried |
| Memory | Static, 64-byte aligned; DMA rings non-cacheable; engine state cacheable |
| Cross-core | SPSC rings and double-buffered parameter snapshots; no locks |
| Logging | The audio core only increments counters and writes a fixed event ring; cpu0 draws them |
| Model switch | Load + `reset` + `prewarm` a second instance on cpu0, then swap the pointer at a block boundary |
| Budget (ESTIMATE) | A2-Full ≈ 1981-2157 cycles/sample (upstream RK3588 A76) → ≈ 4-4.5 % of a 2.3 GHz A76 per block; two A2-Full blocks + IR + EQ + resampler likely < 15 %. Not yet measured on sweet: L2/L3 sizes differ from RK3588 |

### Latency: what will be measured, and an honest estimate

- **Measurement:** a loop from the headphone jack back into the guitar plug's input (with an attenuator, since line
  level into a mic input will clip), plus an impulse. Cross-correlation on cpu0 gives the round trip in samples.
- **ESTIMATE (not measured):** AB13X ADC + decimation + its internal buffering (`bDelay` 1 frame) ~1.5-3 ms; USB
  frame + isochronous scheduling ~1-2 ms; drift FIFO ~0.5-1 ms; processing block 1 ms; ASM/AFE/CDC DMA playback
  ~2-4 ms; WCD DAC ~0.5-1 ms. Plausible total **≈ 7-12 ms** round trip. The ADSP playback side is the largest
  uncertainty.

## 5. Model and preset handling

- `.namb` A2-Full files are packed into the ramdisk at build time from `local/models/` (gitignored). At boot:
  `namb_parse` + `namb_verify_crc` + `namb_check_a2full`. Any A2 download from TONE3000 contains both sizes; we
  select the Full one. No filesystem, no storage access.
- Preset format follows the DIY pedal's chain (block 1 A2-Full, block 2 A2-Full or cab IR, gate/EQ/levels,
  calibration metadata).
- **Calibration:** our dBu-at-0-dBFS depends on the AB13X mic gain setting and must be **measured** (a sine of known
  voltage at the plug's input). Until then, captures run at unity (upstream's behaviour without calibration data).

## 6. Build system

- `make` + the host's `aarch64-linux-gnu-gcc` 15.2.1 (VERIFIED present; the A2-Lite A76 engine compiled freestanding.
  A2-Full is in the same package, compile to be confirmed in M3) + `mkbootimg` (present) + `python3`.
- Outputs only in `build/`. Local inputs in `local/` (gitignored): `local/stock-dtb`, `local/adsp/adsp.mdt` +
  `adsp.bNN`, `local/models/*.namb`. The build fails clearly if one is missing. It never reads from the ios-sweet tree.
- Third-party code: `third_party/tone3000-embedded` git submodule pinned to v2.0.0 (`b84b60c6`), LICENSE/NOTICE kept,
  `THIRD_PARTY.md`.
- Host tests: engine golden test against the upstream vectors (AArch64 user-mode emulation or an AArch64 host);
  byte-exact unit tests for the APR/AFE/ASM builders, xHCI TRB builders, the UAC1 request encoders and the drift
  servo (simulated ppm offsets).
- SHA-256 of every boot image recorded in `build/`.

## 7. Milestones with exit criteria

| # | Milestone | Exit criterion ("verified" means observed on the phone unless stated) |
| --- | --- | --- |
| 1 | Repository audit | `docs/00-phase0-audit.md` |
| 2 | Architecture | This document, after review |
| 3 | Minimal standalone boot (`bootdiag`) | `fastboot boot` shows our console; EL, MPIDR, timer frequency, memory map, FDT summary printed; power key resets to fastboot |
| 4 | Hardware diagnostics | cpu6 up via PSCI with FPSIMD + caches; OSM clock read back; keys read over SPMI; **A2-Full golden test on the phone** (matches the upstream reference) with cycle counts |
| 5a | USB diagnostics (`usbdiag`) | PC unplug detected; source role + VBUS on with a sink attached; AB13X enumerated, descriptors shown; level meter from EP 0x83; measured capture rate in ppm |
| 5b | ADSP diagnostics (`audiodiag`) | ADSP READY, GLINK + APR up, `ADSP_EVENT_GET_STATE` = 1, AFE clock set status 0 |
| 6 | Playback feasibility | WCD937x chip ID read over SoundWire; quiet tone audible on the headphones; ASM position advancing |
| 7 | Real-time loop | Guitar → headphones passthrough ≥ 10 min, 0 xruns (drift control active); **measured** round-trip latency |
| 8 | A2-Full port | Engine in the loop; on-device output matches the host reference for a test file |
| 9 | Model loading | `.namb` bank from the ramdisk, validated; gapless switching |
| 10 | Integrated pedal | Gate, gain staging, 2 blocks / IR, EQ, levels, mic gain; control via keys |
| 11 | UI | Framebuffer pedal screen; touch if the GT9896 bring-up succeeds |
| 12 | Latency optimization | Block size, ASM mode, isochronous scheduling depth, resampler delay: measured numbers |
| 13 | Hardware validation | Long run, thermal/battery, noise floor, max input level, VBUS current |
| 14 | Documentation | Build, boot, safety, results |

The USB track (5a) and the playback track (5b/6) are independent and can alternate between boots.

### 7.1 Added 2026-12-03 (USER: "now we gotta add bluetooth (or wifi), then an interface for nam2namb.py and for adding tones to the phone"; both tracks in parallel)

| # | Milestone | Exit criterion |
| --- | --- | --- |
| T1 | Tone manager on the PC (`tools/tonemgr.py`) | Drop a TONE3000 A2 `.nam` on the page, name it, choose Full/Lite and order, build and boot; the phone lists the tones in that order |
| T2 | Tones over USB at boot | While the PC is still plugged in (before Phase B) the phone fetches the chosen `.namb` files over the USB link: adding a tone needs no rebuild |
| B1 | `btdiag`: WCN3990 Bluetooth controller from bare metal | Rails, pins, QUP0 SE3 UART, power pulses, HCI Reset + Read Local Version answered, rampatch + NVM downloaded, BD address read |
| B2 | BLE peripheral | Advertises; a PC (BlueZ) connects and reads a GATT characteristic |
| B3 | Tones and controls over BLE | A `.namb` sent from the tone manager loads while playing; GAIN/GATE/VOL/capture readable and settable |

Facts for B1 (OBSERVED working in ios-sweet's xnu patch 0154, which ports Bergamota's MIT WCN3990 code; re-implemented
here like the touch driver, not copied): QUP0 SE3 GENI UART at 0x88c000 (GCC vote bit 13, CBCR 0x173c0, RCG 0x173c4),
TLMM south GPIO 38-41, RPMh rails L10A (vdd-io), L1C (xtal), L2C (core), L10C (pa); power-off pulse at 2400 baud,
power-on pulse at 115200, then HCI; firmware `crbtfw21.tlv` + `crnv21.bin` (from the phone's bluetooth partition,
copied to `local/bt/`, gitignored). Never vote an RPMh rail off (an off vote also drops ABL's vote; ios-sweet boot
0116hw panicked). Wi-Fi is not planned for now: on this SoC its firmware runs in the modem. ios-sweet had it working
(DHCP on 2026-10-25, image 0145; later regressed: the modem's WLAN PD stayed UNINIT on 2026-11-19), but with iOS
supplying WPA2, DHCP and the IP stack; bare metal would need the modem boot, the WLAN firmware's QMI/WMI interface,
a WPA2 supplicant and an IP stack of our own. Tones sent over the air live in RAM only (nothing is written to storage).

## 8. Open questions

1. **Licence for sweetone3k:** MIT recommended (fits TONE3000 and ios-flame), as long as no GPL driver code is copied.
2. **ios-sweet's own code** (`shim/`, `userspace/adsp/`) has no licence. May it be adapted here (you hold the rights?),
   or should those parts be rewritten?
3. **PC check of the guitar plug** (recommended before building the USB stack): record ~10 s on the PC while you
   play, to check level, clipping, noise and whether the AB13X applies AGC or noise suppression to its mic input.
