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

## 2026-12-01: M3 `bootdiag` fourth boot (`25834db-dirty`: cpu7 first, cores parked)

Image `b733eb39…`. OBSERVED (screen photo): order cpu7, cpu6, cpu1-5, each parked in `wfe` (no CPU_OFF):

| Core | Result |
| --- | --- |
| cpu7 | Kryo Gold `0x51df804e`, `MPIDR 0x81000700`, 299 MHz, up in 11 ms, PSCI state 0 (ON) |
| cpu6 | Kryo Gold, `0x81000600`, 299 MHz, 11 ms, ON |
| cpu1-5 | Kryo Silver, 1497 MHz, 10 ms, ON |

- **All 8 cores run our code.** cpu7 fails only when started after cpu6 turned off (boots 2 and 3). INFERENCE: a
  gold-cluster power-down/up path in the secure firmware. Runtime rule: start the cores once, park them, never
  CPU_OFF.

## 2026-12-01: M4 `enginetest`: TONE3000 A2-Full engine on the phone, golden test PASSES

Image `f071e4b6…` (build `25834db-dirty`): `tone-3000/embedded` v2.0.0 (`b84b60c6`, unmodified) cortex-a76 A2-Full
engine, `-O3 -mcpu=cortex-a76 -ffast-math`, `NAM_A2FULL_MAX_BUFFER_SIZE=48`, `BLOCK_HINT=48`; upstream's
`weights/a2full.namb` (12,146 weights) over `test/golden_input.raw` (96,000 frames, 2 s), compared with
`test/golden_a2full_output.raw` (NeuralAmpModelerCore). Pass = max abs error ≤ 1e-4 × reference peak (upstream's
selftest rule). MMU on (`SCTLR 0x00c0180d`), payload copied to `0x1_0000_0000`. OBSERVED (screen photo):

| Run | Result | Max abs error | ESR | Cycles/sample | One 48-frame block (budget 1000 µs) |
| --- | --- | --- | --- | --- | --- |
| cpu0 Kryo Silver (A55) @ 1497 MHz, block 48 | **PASS** | 4.17e-07 | −133.7 dB | 9,451 | 303.0 µs |
| cpu0, block 16 | **PASS** | 4.17e-07 | −133.7 dB | 10,538 | 337.8 µs |
| cpu0, block 1 | **PASS** | 4.17e-07 | −133.7 dB | 37,702 | 1208.8 µs (over budget) |
| **cpu6 Kryo Gold (A76) @ 299 MHz, block 48** | **PASS** | 4.17e-07 | −133.7 dB | **2,759** | 442.9 µs |

- The genuine A2-Full engine runs on the phone with NeuralAmpModelerCore-equivalent output (upstream reports
  ≈ −134 dB on its reference hardware).
- A76 cost: 2,759 cycles/sample vs upstream's 1,981 on RK3588 (+39 %). INFERENCE, not measured: A2-Full's ~267 KB
  state does not fit this A76's private L2, and/or a single cold pass vs upstream's best-of-7. To be measured
  again at full clock.
- Real time: at 299 MHz the A76 already needs only ~44 % of a 1 ms block. ESTIMATE at 2304 MHz (same cycles per
  sample): ~57 µs per 48-frame block (~6 %). The A55 at 1497 MHz manages ~30 % at block 48.
- Also proven on hardware: PIE self-relocation at entry (10 RELATIVE fixups from `namb_reader.c`'s string table),
  the MMU (image block WB, framebuffer NC, upper bank WB) and secondary-core MMU entry, FP/NEON at EL1, and a raw
  (uncompressed) ramdisk payload at `0x85537000`.

## 2026-12-01: M5b `audiodiag` stage 1: the ADSP boots from bare metal and stays READY

Image `1ef8d25e…` (build `51a2db7-dirty`, 20 MB: the ADSP firmware from `local/adsp` as the payload; MMU off).
OBSERVED (screen photo; a few digits are hidden behind the panel line and marked `?`):

| Step | Result |
| --- | --- |
| Payload | ramdisk at `0x8434c000`, 28 files, 19,606,656 bytes |
| SMEM | 4 partitions visible to apps, apps-ADSP partition present; no ADSP `slave-kernel` entry before boot |
| RPMh | RSC id `0x10100` (v1), 8 TCS, 16 commands per TCS; cmd-db at `0x85f20000` (size `0x1?78`) |
| Proxy votes | `lcx.lvl` @ `0x30030` level index 5 of 16 → 0; `lmx.lvl` @ `0x30040` level 4 of 16 → 0 (each acked in < 1 ms) |
| SMP2P | outbound item 429 allocated at `0x861?f030`, 2 entries ("master-kernel", "sleepstate" = awake) |
| PAS 1 | 28 program headers, hash = segment 1, relocatable, metadata 8,860 B; `init_image` 0/0; `mem_setup` 0/0; 26 segments, 19,586,305 bytes copied (Device writes, MMU off) in 2,893 ms; AOP `load_state adsp on` acked; `auth_and_reset` 0/0 in 98 ms |
| ADSP state | `slave-kernel` = 2 (**READY**) at 0 ms after auth_and_reset returned; = 6 (READY + proxy-unvote) at 2 ms; **no ERR-FATAL during 30 s** |
| GLINK SMEM items | 478 present, 479 absent, 480 present (480 = the ADSP's FIFO; 479 = ours to allocate) |

- The ADSP firmware boots without iOS, XNU, Linux or Android: TrustZone PAS, RPMh, AOP QMP and SMP2P all work from
  our bare-metal EL1 code. Comparable to ios-sweet's ~110-139 ms to READY (98 ms auth_and_reset, which includes
  the boot here).
- Not yet known: whether the audio PD inside the ADSP has started (it may wait for QRTR/pd-mapper on the `lpass`
  GLINK edge). Stage 2 opens GLINK, answers QRTR/pd-mapper, then opens `apr_audio_svc` and asks APR for the ADSP state.

## 2026-12-01: M5b `audiodiag` stage 2: GLINK, QRTR, pd-mapper and APR work; the ADSP's audio service answers

Image `4f617780…` (commit `0fdacf2`), confirmed by screen photo; then reproduced with image `a6641e6e…`
(`0fdacf2-dirty` + USB log), whose complete log arrived over USB (`local/logs/usblog-first.txt`, not in git).
OBSERVED (values from the USB log):

```text
PAS: INIT 0 SETUP 0 AUTH 0, 19586305 BYTES
SLAVE-KERNEL 2 AFTER 13 MS
    0 GLINK DESC TX 0/0 RX 0/0
 1502 AFTER 1500 MS: TX 0/0 RX 0/0
 1505 GLINK REMOTE VERSION 1 FEAT 7
 1508 GLINK VERSION ACKED (1, 1)
 1511 OPEN "glink_ssr"            1515 OPEN "IPCRTR"           1518 OPEN "fastrpcglink-apps-dsp"
 1523 OPEN "LOOPBACK_CTL_LPASS"   1527 OPEN "apr_audio_svc"    1531 OPEN "apr_apps2"
 1543 QRTR HELLO FROM NODE 5; PD-MAPPER + TFTP ANNOUNCED
 1549 ADSP SERVER 769 INST 0      1551 ADSP SERVER 66 INST 4a   1554 ADSP SERVER 43 INST 14
 1557/1559/1562 ADSP SERVER 15 INST 20 / 21 / 22
 1565 PD-MAPPER "avs/audio" -> 1
 1568 PD-MAPPER "tms/pdr_enabled" -> 0
 1572 APR: GET_STATE SENT
 1574 SLAVE-KERNEL 6
 1577 PD-MAPPER "tms/pddump_disabled" -> 0
 1580 APR: ADSP STATE 1 (RUNNING)
CHANNELS 6: glink_ssr(0) IPCRTR(14) fastrpcglink-apps-dsp(0) LOOPBACK_CTL_LPASS(0) apr_audio_svc(1) apr_apps2(0)
QRTR: HELLO 1 LOOKUPS 0 SERVERS 10 PDM 3 TFTP 0
RESULT: APR ANSWERS, ADSP RUNNING (STATE 1), NO FAULT
```

- **The ADSP's audio service (APR, AVCS) answers `ADSP_EVENT_GET_STATE` with 1 = running**, 8 ms after the request,
  ~1.6 s after the edge opened. No ERR-FATAL, no PD failure report, no TFTP file request during the 20 s watch.
- The ADSP asked pd-mapper for `avs/audio` (1 domain: `msm/adsp/audio_pd`), `tms/pdr_enabled` and
  `tms/pddump_disabled` (0 domains each); it never looked up a service of ours (LOOKUPS 0).
- QRTR servers the ADSP announced (service numbers in decimal): 769, 66 (instance 0x4a = 74, the service-registry
  notifier per the .jsn instance id: INFERENCE), 43, and 15 (instances 0x20-0x22). Their meaning is not needed yet.
- Channels the ADSP opened: `glink_ssr`, `IPCRTR`, `fastrpcglink-apps-dsp`, `LOOPBACK_CTL_LPASS`, `apr_audio_svc`,
  `apr_apps2`.

## 2026-12-01: USB log (CDC-ECM) from bare metal

Same image `a6641e6e…`. `platform/usbnet.c` restarts the DWC3 in device mode after ABL (soft reset, own event buffer,
ep0, QSCRATCH VBUS override, run) and presents a CDC-ECM USB Ethernet device (VID:PID 1209:0001). OBSERVED:

- The PC enumerated it (`enp0s20f0u1`, MAC 02:00:5e:77:ee:01) and NetworkManager's existing `sweet-usb-log` profile
  brought up 192.168.7.1/24. The phone reported "PC CONNECTED AFTER 7986 MS", DSTS speed 0 (= high speed), 2 bus
  resets during enumeration.
- `tools/usblog.py` received the complete log (1,288 bytes incl. the replay from the start of the ring).
- `ping 192.168.7.2`: 3/3 replies, rtt 0.22-0.26 ms.
- The phone keeps servicing USB after the test (halt loop polls), so the log can be fetched at any time until reset.

## 2026-12-01: hands-free test loop: reboot to fastboot on a USB command

Image `e873c276…` (`d12ce11-dirty`). `reboot_to_fastboot()` now does what ios-sweet's working `sweetreboot fastboot`
does: PM6150 `PON_SOFT_RB_SPARE` (SPMI SID 0, 0x88f) read-modify-write with reason "bootloader" (2 << 1), IMEM
`restart_reason` = 0x77665500, PSCI SYSTEM_RESET. The PC triggers it with UDP "reboot-fastboot" to 192.168.7.2:5141
(`tools/usblog.py --reboot-when-done` sends it after the test's last line). OBSERVED:

```text
REBOOT TO FASTBOOT: PON SPARE 0 -> 4 (READ BACK 4; RC 0 0 0), IMEM 77665500
usblog: fastboot back
```

- SPMI arbiter v5 access from bare metal works (APID lookup, EE-0 ownership check, write channel, observer read).
- The phone returned to ABL fastboot without anyone touching it: a test cycle is now `usblog.py --reboot-when-done`
  + `fastboot boot`. (First attempt: the PC-side command failed with ENETUNREACH while NetworkManager re-activated
  the profile; the tool now retries for 10 s.)

## 2026-12-02: M5b `audiodiag` stage 3a: digital codec clocked, WCD9375 found on both SoundWire buses

Image `d0582caf…` (`d2902dc-dirty`), run hands-free over the USB log. Sequence and register layouts from the vendor
audio-kernel (`MiCode/vendor_qcom_opensource_audio-kernel`, branch `sweet-r-oss`, read-only reference under
`local/ref/`, not committed) and the sweet DT (`sm6150-audio-overlay.dtsi`, `sm6150-lpi.dtsi`):

1. AFE `REMOTE_LPASS_CORE_HW_VOTE_REQUEST` (block 3 "LPASS_HW_MACRO"), as the `lpass_core_hw_vote` clock.
2. AFE clock set (v1 `AFE_SVC_CMD_SET_PARAM`) TX core MCLK 0x30C and TX NPL 0x30D at 19.2 MHz: every Bolero macro's
   MCLK_MUX0 is the TX macro, so RX register access needs only these two (`bolero_mclk_mux_tbl`).
3. Bolero: SoundWire pad slew registers (0x62b6f000 = 0x3333, +4 = 0xf), TX/RX macro MCLK + FS counter, TX/RX SWR clock
   (reset pulse + enable).
4. LPI pins 18-23 to their SoundWire functions (8 mA, keeper); both SoundWire masters initialised (`swrm_master_init`:
   9.6 MHz bus, 50 x 2 frame, auto-enumeration).
5. RPMh VRM `ldoa10` (PM6150 L10, WCD937x rxtx LDO + vddpx-1): 1800 mV, HPM, enabled. BOB (micbias) and L15A (buck,
   needed for the headphone amplifier later) not touched.
6. WCD937x reset (LPI gpio24) low, then high; poll enumeration.
7. Codec registers read through the TX slave's command FIFO.

OBSERVED:

```text
 3584 AFE LPASS CORE HW VOTE: STATUS 0 HANDLE 22
 3591 AFE CLOCK 30c 19200000 HZ: V1 STATUS 0
 3596 AFE CLOCK 30d 19200000 HZ: V1 STATUS 0
 3599 CDC BEFORE: TX MCLK 0 FS 0 SWR 0, RX MCLK 0 FS 0 SWR 0, SLEW 0 0
 3605 CDC AFTER:  TX MCLK 1 FS 1 SWR 1, RX MCLK 3 FS 1 SWR 1, SLEW 3333 f
 3611 LPI BEFORE: 18=401/0 19=401/0 20=401/0 21=401/0 22=401/0 23=401/0 24=401/0
 3617 SWRM TX: VERSION 1050000 PARAMS 36840c1 INTR 0 SLV 0 FIFO 0
 3622 SWRM RX: VERSION 1050000 PARAMS 2684026 INTR 0 SLV 0 FIFO 0
 3628 RPMH ldoa10 @41e00: 1800 MV MODE 7 ON (RC 0 0 0)
 3635 LPI AFTER: 18=4ca/1 19=4ce/1 20=4ca/1 21=4ca/1 22=4ca/0 23=4ca/1 24=7c8/2
 3646 SWRM TX: VERSION 1050000 PARAMS 36840c1 INTR 6 SLV 4 FIFO 0
 3651 SWRM RX: VERSION 1050000 PARAMS 2684026 INTR 6 SLV 4 FIFO 0
 3657 SWR TX SLAVE: 0 DEV 1 ID a:1170223 STATUS 1 AFTER 15 MS
 3662 SWR RX SLAVE: 0 DEV 1 ID a:1170224 STATUS 1
 3669 SCP DEVID: 23 2 17 1 a 0
 3673 WCD937X CHIP ID 1 0 a 1, EFUSE a: VARIANT 5 (WCD9375)
 3678 STAGE 3A: 7 OF 7 STEPS
RESULT: ADSP RUNNING, WCD9375 FOUND ON BOTH SOUNDWIRE BUSES, NO FAULT
```

- Both SoundWire masters are v1.5 (0x01050000). The WCD937x attached as device 1 on each bus 15 ms after reset release
  (interrupt status 6 = new slave attached + enumeration status changed); IDs match the DT slave addresses
  0x01170223 (TX) and 0x01170224 (RX). The bytes contain MIPI manufacturer 0x0217 (Qualcomm) and part 0x010a, which
  is the WCD937x SoundWire ID in mainline Linux.
- Chip ID 01 00 0a 01 matches the driver's register defaults; efuse variant 5 = WCD9375.
- The ADSP stayed up with no fault for the 10 s watch afterwards.
- Read-back notes (interpretation, not documented): LPI VAL bit 10 reads 1 on every pin and DIR bit 0 seems to
  reflect the input level; the written fields (function, drive, pull, output) read back as written.
- Nothing analog was enabled: no class-H buck, no HPH/EAR/AUX amplifier.

## 2026-12-02: M5b `audiodiag` stage 3b, run 1: headphone path powers up; the apps-SMMU read hangs the CPU

Image `ebb2de7d…` (`09bac4b-dirty`). Stage 3a as before (7/7), then, 10 s later:

```text
13688 RPMH ldoa15 @42300: 1800 MV MODE 7 ON (RC 0 0 0)
13715 AFE CDC DMA RX0 CONFIG V1: STATUS 0
13722 AFE CDC DMA RX0 START: STATUS 0
HPH UP: SWR BANK 1
WCD: RX_SUPPLIES c3 HPH fc L_EN a4 R_EN a4 L_TEST e1 R_TEST e1 DIG_CLK b ANA_CLK 3 INTR0 0
RX MACRO: RX0 CTL 24 CFG0 48 VOL ec DSM 9, RX1 CTL 24 CFG0 48 VOL ec, INT0 MUX 5 INT1 MUX 6 CLSH 1
13813 BCM SN15 @5007c: VOTE 1/1 RC 0
13816 BCM CN0 @500a8: VOTE 1/1 RC 0
```

- The ADSP accepts the codec DMA port (AFE_PARAM_ID_CODEC_DMA_CONFIG v1: 48 kHz, 16 bit, 2 channels, mask 0x3) and
  starts it (status 0).
- The headphone path came up as written (class AB, compander off): WCD937x RX supplies 0xc3 (buck, flyback, RX bias,
  AB), ANA_HPH 0xfc (both PAs, both enables, mode AB), test bits set; RX macro INT0/INT1 unmuted with the path clock
  on (CTL 0x24 = clock + 48 kHz), digital volume 0xec (-20 dB), inputs RX0/RX1. The RX SoundWire bus switched to
  bank 1 (50 x 16 frame) with the HPH port programmed. No sample data reached it yet, so nothing audible is claimed.
- Then, right after the two BCM votes ios-sweet used (SN15 + CN0, both acknowledged), the first read of the apps
  SMMU (0x15000000, sCR0) never completed: no further log line, no exception, no USB, the reboot command could not
  run. The phone had to be reset by hand. ios-sweet saw the same stall from userland on XNU while its kernel read worked
  (20 s after boot, 50 ms after the votes); the cause is not known.
- Next run: the SMMU reads move to a spare core (PSCI CPU_ON, cpu1, then cpu2 with SN0/SH0/SN1 votes added), cpu0
  waits with a timeout, and the headphone path is powered down again whatever happens.

## 2026-12-02: M5b `audiodiag` stage 3b, run 2: cpu1 reads the apps SMMU; cpu0's read hangs again

Image `9de957dd…` (`09bac4b-dirty`). Stages 1, 2 and 3a as before (7/7), headphone path up as in run 1, then:

```text
13810 BCM SN15 @5007c: VOTE 1/1 RC 0
13813 BCM CN0 @500a8: VOTE 1/1 RC 0
13867 PROBE CPU1 (CPU_ON 0, STARTED 1): 4 OF 4 READS
13872   15182000 = 0
13874   15000000 = 250406
13876   15000020 = 4c017e4f
13879   15000024 = 6000003d
```

- OBSERVED: cpu1, started with PSCI CPU_ON for the probe, read all four registers. sCR0 0x250406; ID0 0x4c017e4f
  (79 stream-match groups); ID1 0x6000003d (61 context banks, 4 KB pages, 128-page global space). These look like
  real SMMUv2 values.
- OBSERVED: the next step, `smmu_probe()` on **cpu0** (first read: sCR0 at 0x15000000 again, ~10 ms later),
  never returned. No further log line, the phone stopped answering ping, and it could not be sent back to fastboot.
  The phone has to be reset by hand again.
- INFERENCE (two runs, one per core): cpu0 hangs on the apps SMMU and cpu1 does not. Why is not known. Not tested:
  whether timing matters, or whether a core reading while the others are off (run 1) or in WFE (run 2) is what hangs.
- Next run (image `b9e49213…`): the secondary cores stay in a job loop after the probe reads (WFE/SEV), and all apps-SMMU
  work (`smmu_probe`, `smmu_map_adsp`, `smmu_fault`) runs on cpu1 with a timeout; cpu0 only logs and drives APR.

## 2026-12-02: M5b `audiodiag` stage 3b, runs 3-5: the hang was a writeback load; tone played 300/300 buffers

- Run 3 (`b9e49213…`): all apps-SMMU work moved to cpu1 (job loop with WFE/SEV, timeout on cpu0). cpu1's probe reads
  answered again, then its `smmu_probe` job hung too: "JOB CPU1: NO ANSWER IN 300 MS". cpu0 powered the headphone
  path down and sent the phone back to fastboot itself. So the hang was **not** a cpu0 problem.
- Run 4 (`db6e7412…`): cpu1 read sCR0 **200 times over 398 ms** without trouble, then entered `smmu_probe` (marker
  set 0 ms after the request) and hung inside it.
- Cause (from the disassembly; INFERENCE, strong): GCC compiled `smmu_probe`'s first read as `ldr w8, [x1], #32`, a
  post-indexed load with base **writeback**. The probe reads were plain loads. The apps SMMU's global registers are
  trapped by the hypervisor at stage 2; for a load with writeback the abort syndrome has ISV = 0, so it cannot be
  emulated, and the core never returns. This also explains runs 1 and 2. Fix: `rd32`/`wr32` (platform/sys.h) are now
  inline-asm `ldr`/`str` without writeback, as Linux's `__raw_readl`/`__raw_writel`. (The Makefile does not track headers:
  clean rebuild needed after changing sys.h.)
- Run 5 (`f808f3e7…`), OBSERVED:

```text
14287 SMMU: SCR0 2d0406 ID0 4c017e4f ID1 6000003d: 79 SMRS 61 CBS PAGE-COUNT 128 (0)
14297 SMMU: SID 1B21 a0000000(+100000000) -> 800a1000: RC 0 CB 4 SMR 6 (80001b21 / 4)
14344 PCM: STEP 6 SENT 8 DONE 0 HANDLE b0dc8458 COPP 0 STATUS 0
17315 PCM: STEP 7 SENT 300 DONE 300 HANDLE b0dc8458 COPP 0 STATUS 0
17347 PCM: DONE FAILED 0 STATUS 0 SENT 300 COMPLETED 300 MAPPED 0 STREAM 0 COPP 0
17353 SMMU CB4: FSR 400 FAR 1d65d23ebfff3 FSYNR0 460863
17409 STAGE 3B: 6 OF 6 STEPS
RESULT: TONE PLAYED THROUGH THE HEADPHONE PATH: 300/300 BUFFERS, NO DSP OR SMMU FAULT
```

  - The ADSP read the 1 kHz buffers through our SMMU mapping (context bank 4, SMR 6 for SID 0x1b21) and returned all
    300 x 10 ms write buffers in 2.97 s (real time). FSR 0x400 = format field only, no fault (the FAR value is stale).
  - ASM/ADM sequence (map, open, COPP on CDC_DMA_RX_0, route, format, run, writes, teardown) status 0 throughout.
  - sCR0 differs between boots (0x250406 runs 2-3, 0x2d0406 runs 4-5): someone else (hypervisor/TZ) sets it. Not ours.
  - **Audible output: CONFIRMED by the user** ("I heard the tone", run 6, 2026-12-02): the 1 kHz tone comes out of the
    phone's 3.5 mm headphone jack. First sound from the SweetOne3K bare-metal runtime.
  - The phone returned to fastboot by the USB command after every run 3-5 (no manual reset needed).
- Run 6: same image, same result (300/300, FSR 0x400, 6 of 6 steps): repeatable.

## 2026-12-02: M5a `usbdiag` dry run (read-only Type-C status), runs 1-2

New target `apps/usbdiag` (`make usbdiag`): reads only (PMIC SID 0: DCDC 0x1100, USBIN 0x1300, TYPEC 0x1500 and
DWC3 DSTS), no register writes, no VBUS. It asks the user on screen to unplug the PC, plug the AB13X in and out,
and plug the PC back in, and prints every status change.

Configuration as left by ABL (OBSERVED, both runs):

| Register | Value | Meaning (smb5-reg.h) |
| --- | --- | --- |
| TYPE_C_MODE_CFG 0x1544 | 0x02 | **sink only** (EN_SNK_ONLY); no try.src/try.snk |
| DCDC_OTG_CFG 0x1153 | 0x22 | bit 1 OTG_EN_SRC_CFG = 1: OTG enable under **Type-C hardware control** (Linux clears it: software control) |
| DCDC_OTG_CURRENT_LIMIT_CFG 0x1152 | 0x02 | OTG current limit code 2 (value in mA not decoded yet) |
| OTG_FAULT_CONDITION_CFG 0x1156 | 0x3f | |
| TYPE_C_CFG 0x1358 | 0xc0 | |
| VCONN / CCOUT control | 0x00 / 0x00 | VCONN off |
| TYPEC_U_USB_CFG 0x1570 | 0x00 | |

Baseline with the PC attached: USBIN_RT 0x10 (VBUS present), MISC_STS 0x2b (CC attached on CC2, sink/UFP),
SNK_STS 0x08 (Rp default = standard USB current), SRC_STS 0, OTG_CMD 0, PATH 0x95.

- Run 1 (`a16c8d68…`): unplug seen (VBUS gone, about 90 s in), AB13X phase run, PC back. **The USB log lost
  datagrams around the unplug** (lines cut in half, the "VBUS GONE" line and all Phase C changes missing). Causes in
  `platform/usbnet.c`: (1) the log position advanced when a datagram was queued, so one in flight at the unplug was
  lost; (2) `host_seen` was only cleared on a disconnect event, which never came (VBUS override), so after the
  replug the phone sent before the PC's interface was up. Fixed: rewind to the last datagram the PC took on every
  USB reset, and wait for the PC's probe again. usbdiag also keeps a RAM table of all changes and prints it after the
  PC is back.
- Run 2 (`43834a60…`): the PC cable was not unplugged within the 120 s window (the user had not seen the prompt
  yet): baseline only, identical to run 1. Phase B now waits 300 s.
- Run 3 (`ee09d0ee…`, 2026-12-02 16:07): **complete**, full history received (12 changes, the RAM table and the live log
  agree; the usbnet fix works). OBSERVED:
  - Unplug (9.86 s): USBIN_RT 0x10 -> 0x26 (plugin bit gone; UV/VASHDN bits set), APSD 0, CC open (MISC_STS 0x02),
    SM_STS 0x23 -> 0x01, TYPEC_RT 0x40 -> 0, PATH 0x95 -> 0x02, DCDC_RT 0xa0 -> 0. DWC3 link state went to 3 (U3,
    suspend), no disconnect event: as expected with the VBUS override.
  - **AB13X plugged in and out (Phase C, 40 s): no change in any Type-C register.** Expected for sink-only: both
    ends present Rd, nobody toggles to Rp, so there is nothing to detect. (INFERENCE that the user plugged it in
    as asked; the log cannot show it.)
  - Replug (62.2 s): SM_STS 0x02, then VBUS (0x10) 30 ms later, CC attached on **CC1** this time (cable flipped;
    MISC_STS 0x29), SNK_STS 0x08 (Rp default), APSD done 0.9 s later; USB log back at 63.15 s.
- `usbvbus` run 1 (`4aa209ff…`, step 2: source role + VBUS, 16:12): the PC cable was not unplugged within the
  300 s window, so the VBUS step never started and **nothing was written** (no WRITE lines; the step also refuses
  to start while VBUS or CC is present). The result line wrongly said "restored NO" in that case; fixed.
- `usbvbus` run 2 (`6ef67187…`, 2026-12-02 16:26): **source role + VBUS for the AB13X works.** OBSERVED:

```text
 17985 WRITE OTG_ILIM (500 MA) 1152 <- 0: RC 0, READ BACK 0 (RC 0)
 17992 WRITE OTG_CFG (SOFTWARE ENABLE) 1153 <- 20: RC 0, READ BACK 20 (RC 0)
 17999 WRITE MODE_CFG (SOURCE ONLY) 1544 <- 4: RC 0, READ BACK 4 (RC 0)
VBUS STEP: SINK SEEN AT 18141 MS (SRC_STS 8 MISC cb), VBUS ON 18142 -> OFF 38146 MS (20004 MS), OFF BECAUSE: TIME LIMIT;
  DCDC_RT AT OFF 0; 4760 POLLS, SLOWEST 12817 US; REGISTERS RESTORED: YES
RESULT: VBUS STEP OK: SINK DETECTED, VBUS ON 20004 MS, OFF BECAUSE TIME LIMIT, ABL VALUES RESTORED YES
```

  - All four PMIC writes were accepted (the APIDs are owned by the apps EE) and read back as written; the restore
    to ABL's values also read back.
  - The AB13X was detected as a sink (SRC_STS 0x08 = Rd/open; MISC_STS bit 6 = we are source, CC1) ~130 ms after
    the role switch. OTG on 1 ms later. Then POWER_PATH 0x02 -> 0x82, OTG_CMD 1, SRC_STS 0x08 -> 0x28 (bit 5,
    SRC_HIGH_BATT). The sink stayed attached for the full 20 s; DCDC_RT stayed 0 (no otg-fail / overcurrent bit).
  - NOT observed: the VBUS voltage itself (USBIN_RT does not show the plugin bit for our own OTG output) or the AB13X
    working. That needs the USB host step (enumeration) or a measurement.
  - Loop timing: 4760 polls in 20 s = **~4.2 ms per poll on average, slowest 12.8 ms** (each SPMI read is slow and the
    quiet change-sampler reads 14 registers every 10 ms). So the detach reaction is up to ~13 ms, not ~1 ms as
    planned. Fine for 500 mA; the host step should poll fewer registers.
  - UNKNOWN: MISC_STS bit 7 (TYPEC_WATER_DETECTION_STATUS in smb5-reg.h) came on when the role switched to source
    (0xc0) and stayed set after the restore and the PC replug (0x82, 0xa2, 0xa9). It was never set in the dry runs.
    The PC enumerated normally afterwards. Possibly latched; watch it in the next runs.
  - After the restore to sink-only the AB13X no longer shows as attached (both ends Rd), so its physical unplug is not
    in the log. PC replug: normal enumeration, APSD done, USB log back at 60.0 s.
- PM6150 uses the PM8150B parameter table in qpnp-smb5.c: OTG current limit = 500 mA + 500 mA x code, so ABL's
  0x02 = **1.5 A**.
- Consequence for host mode (INFERENCE): the port must be switched from sink-only to source (or DRP), OTG enable
  to software control, and then the OTG boost enabled by our code. Not done yet: needs the user's review.

## 2026-12-02: M5a `usbhost` run 1: the AB13X enumerates over our own xHCI host

Image `ddcb373f…` (`483dd20-dirty`, `make usbhost`): usbvbus + `platform/xhci.c` (polled xHCI on the DWC3: core
soft reset, PRTCAPDIR = host, QSCRATCH VBUS override off, stock-DT quirks dis_u2_susphy / dis_enblslpm /
disable-clk-gating; HCRST, 1 scratchpad page, command ring, event ring, Enable Slot, Address Device, GET_DESCRIPTOR).
After the host step the DWC3 goes back to device mode (`usbnet_restart`) for the USB log. OBSERVED:

```text
VBUS STEP: SINK SEEN AT 18799 MS ..., VBUS ON 18799 -> OFF 19990 MS (1191 MS), OFF BECAUSE: HOST STEP DONE; DCDC_RT AT OFF 0
HOST: RC 0 STAGE 11 ERR 0 IN 888 MS; DWC3 GSNPSID 5533320a GCTL BEFORE 112000; RESTART DEVICE MODE 0
XHCI 110: HCS1 2000340 HCS2 c0000f1 HCC1 230fe65 PAGESIZE 1 SCRATCH 1; USB2 PORTS 1+1, USB3 PORTS 2+1
PORTSC: AFTER RUN 2a0, CONNECT 206e1 AFTER 207 MS, AFTER RESET 220603 (50 MS); SPEED 1 (FULL)
SLOT 1; CC ENABLE 1 ADDRESS 1 EVAL 1; DEV8 1 DEV18 1 CFG9 1 CFG 1
DEVICE: USB 2.00 CLASS 0/0/0 EP0 64, VID:PID 001f:0b21 REL 100, CONFIGS 1
```

- DWC3 3.20a (GSNPSID 0x5533320a); xHCI 1.10, 64-byte contexts, one USB 2 port (1) and one USB 3 port (2). HCRST
  completed although the USB 3 PHY was never touched by us.
- The AB13X connected 207 ms after RUN, port reset 50 ms, **full speed**; EP0 64 bytes (Evaluate Context worked).
- Configuration (221 bytes, 4 interfaces, 100 mA): AC interface 0 (input terminal 4 -> **feature unit 5**, mute +
  volume on the master channel -> output terminal 6; playback path 1 -> FU 2 -> 3); **capture = interface 2 alt 1:
  1 channel, 16 bit, 48000 Hz only, isoch IN EP 0x83 (asynchronous), max 208 bytes, interval 1 (1 ms)**, endpoint
  supports a sampling-frequency control; playback = interface 1 alt 1, 2 channels, 44100/48000, isoch OUT EP 0x03
  (adaptive); HID interface 3 with interrupt EP 0x82.
- The whole host step needed VBUS for 1.19 s. The PC enumerated normally afterwards (the controller back in device mode).
- Next (built, `87ca5ac3…`): SET_CONFIGURATION, Configure Endpoint (isoch IN), SET_INTERFACE 2/1, SET_CUR 48 kHz,
  15 s of isoch capture with per-packet analysis (levels per 100 ms, measured rate against CNTVCT, completion codes).

## 2026-12-02: M5a `usbhost` run 2: isochronous capture streams, but 3.1x too many packets (SIA scheduling)

Image `87ca5ac3…` (`483dd20-dirty`): run 1 + SET_CONFIGURATION 1, Configure Endpoint (DCI 7, isoch IN, interval
field 3 = 2^3 x 125 us), SET_INTERFACE 2/1, SET_CUR 48 kHz, 32 isoch TDs with **SIA = 1** (start as soon as
possible), polled for 15 s. Guitar connected and played. OBSERVED:

```text
CAPTURE: FOUND 1 IFACE 2 ALT 1 EP 83 MPS 208 INTERVAL 1; START RC 0 (SETCFG 1 CFGEP 1 SETIF 1 SETCUR 1 GETCUR 1 RATE READ 48000); FU5 MUTE 0 (CC 1) VOLUME 8191/256 DB (CC 1)
CAPTURE: 15005 MS, 46874 PACKETS (28 EMPTY), 2248608 SAMPLES; LENGTHS 0..96 (<96: 0, 96: 46846, >96: 0); RAN TO THE END
CAPTURE: MEASURED RATE 149909.795 HZ (AGAINST CNTVCT); COMPLETION CODES: 13 x46874
CAPTURE: PEAK 7749 (-13 DBFS), RMS 214 (-44 DBFS), DC -1
```

- Every control request succeeded; the rate reads back as 48000; FU 5 is unmuted at volume 8191 (+32 dB), as left on the PC.
- Streaming ran the full 15 s without a single error event (all short-packet completions, 96 bytes = 48 samples).
- **3124 packets/s instead of 1000** (one per 320 us). INFERENCE: with SIA this DWC3 does not hold back the next TD
  until the next 1 ms service interval, so it issues INs back to back, limited by our polling. The AB13X answered each
  one with 96 bytes, so the data is not usable as 48 kHz audio. Linux sets explicit Frame IDs when HCC1.CFC is set
  (it is: HCC1 bit 11), so the next image does the same: one TD per 1 ms frame, starting MFINDEX/8 + 4.
- Levels (from that stream, so only rough): −40 dBFS peaks for the first 4 s, −27…−33 dBFS peaks afterwards.

## 2026-12-02: M5a `usbhost` run 3: transaction error on the configuration read (no capture)

Image `9faa73ea…` (`483dd20-dirty`): run 2 with explicit Frame IDs, plus a raw dump of the capture over the USB log
(`tools/rawlog.py` makes a WAV of it). OBSERVED: `DEV8 1 DEV18 1 CFG9 1 CFG 4`, i.e. the 221-byte GET_DESCRIPTOR
(configuration) ended in **USB Transaction Error** even after the controller's own three retries (EP0 CErr 3), so
the probe stopped at stage 10 and nothing was streamed. VBUS on 1.20 s, registers restored, PC log back.
The same read worked in runs 1 and 2. INFERENCE: a burst of bus errors right after plug-in (connector settling or a
VBUS dip). A transaction error also halts EP0 in xHCI, and the code had no recovery. The next image
(`53c022d1…`) recovers EP0 (Reset Endpoint + Set TR Dequeue Pointer) and repeats a control transfer up to three
times after babble or a transaction error, and reports how many halts it recovered.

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

## 2026-12-02: M5a `usbhost` run 4: frames are 3.125x too short; the audio itself is intact

Image `53c022d1…` (`483dd20-dirty`): Frame-ID scheduling + EP0 recovery + raw dump. Guitar: open low E, then
playing, then muted. OBSERVED:

```text
SLOT 1; CC ENABLE 1 ADDRESS 1 EVAL 1; DEV8 1 DEV18 1 CFG9 1 CFG 1
EP0 HALTS RECOVERED 0 (LAST CC 0; RESET EP CC 0, SET DEQ CC 0)
CAPTURE: 15005 MS, 46872 PACKETS (26 EMPTY), 2248608 SAMPLES; LENGTHS 0..96 (<96: 0, 96: 46846, >96: 0); RAN TO THE END
CAPTURE: 3124.9 PACKETS/S (EXPECTED 1000), SCHEDULE RESTARTS 0, MISSED-SERVICE TDS 0
RAW END 768000 SAMPLES, 2000 LINES, SUM 216e2c55      (tools/rawlog.py: 0 gaps, checksum MATCH)
```

- Explicit Frame IDs changed nothing (3124.9/s, no missed-service TDs), so the controller's own frame is ~320 us.
- Raw dump (first 16 000 packets ≈ 5.1 s real time, `local/logs/usbhost-4.wav`): **10 750 of 16 000 packets are all
  zeros**; the AB13X fills only about one IN in three with real samples. Dropping the zero packets leaves continuous
  audio (mean step across packet boundaries 7.8 vs 7.6 inside packets) with a steady **~79.5 Hz** fundamental from
  2.5 s on (open low E = 82.4 Hz). INFERENCE: the capture path works end to end; the device rate-locks to the bad
  SOF timing (≈ 1025 data packets/s ≈ 49.2 kHz), which would explain the pitch ~3.5 % flat.
- The whole raw dump (≈ 2 MB of text over the USB log) arrived without a lost line.

## 2026-12-02: M5a `usbclk` run 1: ABL leaves the DWC3 reference clock at 60 MHz, the core assumes 19.2 MHz

Image `3249bf93…` (`483dd20-dirty`, `make usbclk`): hands-free, PC plugged in. Stops the USB log, xHCI host up
without VBUS, measures MFINDEX in three clock setups, restores everything, back to device mode. OBSERVED:

```text
FOUND: GUCTL 0d00c010 (REFCLKPER 52 NS) GFLADJ 8c80c8a0 GCTL 00112000
FOUND: MOCK UTMI RCG CMD 00000000 CFG 00000113 (GPLL0 600 MHZ, HID 19 = 60000 KHZ) CBCR 00000001
V0 AS FOUND: RC 0, 0 MICROFRAMES/S
V1 UTMI CLK -> XO 19.2 MHZ: RC 0, 0 MICROFRAMES/S; ... UTMI CFG 00000001
V2 GUCTL/GFLADJ FOR 60 MHZ: RC 0, 0 MICROFRAMES/S; GUCTL 0400c010 GFLADJ 049458a0 UTMI CFG 00000113
RCG SWITCH RC 0, BACK RC 0; AT END: GUCTL 0d00c010 GFLADJ 8c80c8a0 UTMI CFG 00000113 (ALL AS FOUND)
```

- **The cause**: GCC_USB30_PRIM_MOCK_UTMI_CLK_SRC (the stock DT's dwc3 `utmi_clk`) runs at **60 MHz** (GPLL0 / 10),
  but GUCTL.REFCLKPER = 52 ns and GFLADJ (240 MHz decrement 2 x 12 + 1 = 25, REFCLK_LPM_SEL = 1) describe a
  **19.2 MHz** reference. 60 / 19.2 = **3.125**, exactly the packet-rate error. OBSERVED values; the link between
  them and the SOF timing is INFERENCE (strong).
- MFINDEX did not move in any variant with no device on the port (INFERENCE: the DWC3 does not run the frame counter
  with the port idle), so this run could not measure the fix. The RCG switch and the register writes all read back
  as intended, and everything was restored. The USB log came back after 653 ms of host mode.
- Fix chosen: in host mode, run the mock-UTMI clock from XO (19.2 MHz, matching the core's defaults; the downstream
  dwc3-msm driver sets utmi_clk to 19.2 MHz as far as we know); `xhci_stop` restores ABL's 60 MHz for the device-mode
  USB log. The capture now also measures MFINDEX against CNTVCT. Image `6587f87d…`.

## 2026-12-02: M5a `usbhost` run 5: **guitar captured from the AB13X at a true 48 kHz** (M5a capture works)

Image `6587f87d…` (`483dd20-dirty`): run 4 + mock-UTMI clock on XO (19.2 MHz) while in host mode, restored in
`xhci_stop`; MFINDEX measured during the capture. Guitar: open low E, then a note, then muted. OBSERVED:

```text
FRAME CLOCK: MOCK UTMI CFG 113 -> 1 (RC 0); GUCTL 0d00c010 GFLADJ 8c80c8a0
CAPTURE: FOUND 1 IFACE 2 ALT 1 EP 83 MPS 208 INTERVAL 1; START RC 0 (SETCFG 1 CFGEP 1 SETIF 1 SETCUR 1 GETCUR 1 RATE READ 48000); FU5 MUTE 0 (CC 1) VOLUME 8191/256 DB (CC 1)
CAPTURE: 15005 MS, 14997 PACKETS (4 EMPTY), 719664 SAMPLES; LENGTHS 0..96 (<96: 0, 96: 14993, >96: 0); RAN TO THE END
CAPTURE: MEASURED RATE 47987.048 HZ (AGAINST CNTVCT); COMPLETION CODES: 13 x14997
CAPTURE: 999.9 PACKETS/S (EXPECTED 1000), SCHEDULE RESTARTS 0, MISSED-SERVICE TDS 0
CAPTURE: MFINDEX 7999 MICROFRAMES/S (EXPECTED 8000)
CAPTURE: PEAK 8202 (-13 DBFS), RMS 453 (-38 DBFS), DC -3
RAW END 719664 SAMPLES, 1875 LINES, SUM d4905518      (tools/rawlog.py: 0 gaps, checksum MATCH)
RESULT: VBUS STEP OK: SINK DETECTED, VBUS ON 16198 MS, OFF BECAUSE HOST STEP DONE, ABL VALUES RESTORED YES
```

- **The clock fix works**: 7999 microframes/s, 999.9 packets/s, every packet 96 bytes (48 samples), no error,
  missed-service or ring events in 15 s. Measured sample rate 47 987 Hz against CNTVCT (the ~0.03 % includes our
  timestamping at packet completion; the AB13X is an asynchronous source and never sent 47 or 49 samples).
- Raw audio (`local/logs/usbhost-5.wav`, 14.99 s): open low E at **81.6–82.5 Hz** (82.4 Hz expected) for 4.5 s, then a
  steady **98 Hz** (G2), then muted strings. Only the first 37 packets (37 ms) are all zeros (start-up); after that
  the stream is continuous. Levels match the PC recordings of 2026-12-01 (peaks −13 dBFS, mic volume 8191).
- VBUS was on for 16.2 s in total and everything was restored; the PC log came back.
- Not yet measured: the round-trip latency budget, longer runs (minutes), and the AB13X clock drift against the
  ADSP playback clock (needs both running at once).

## 2026-12-02: M5c `passthru` run 1: guitar -> headphones streams cleanly for 9.5 s, then the ADSP's sensor PD dog fires

Image `12cbfd2c…` (uncommitted; `make passthru`): audiodiag stages 1-3a + `out_up(-10 dB)` (headphone path, PCM
buffer mapped) while the PC log is up; then PC out, source role + VBUS (`platform/otg.c`), xHCI host + AB13X capture
(frame clock fix), FIFO -> ASM stream (480-frame periods, at most 3 queued, 960-sample prefill, 200 ms fade-in,
mono duplicated to both channels). OBSERVED:

```text
14304 OUTPUT: 0 (0 = HEADPHONE PATH UP, PCM BUFFER MAPPED)
30327 >>> PLAY! PASSTHROUGH FOR 60 S (CLEAN GUITAR, NO EFFECTS)
31333 PT  0 S: FIFO 0..912 IN-PEAK 8203 WRITES 83 DONE 80 PAD 1632 TRIM 0
32333 PT  1 S: FIFO 0..480 IN-PEAK 551 WRITES 100 DONE 100 PAD 0 TRIM 0
...   (seconds 2-8 identical in shape: 100 writes, 100 done, FIFO 0..480, no padding, no trimming)
REASON: err_qdi.c:1040:EF:sensor_process:0x1:TMR_CLNT_1:0xe5:dog_virtual_user.c:240:USER-PD DOG detects stalled initialization,
OUT: 952 WRITES (3 QUEUED AT MOST), 456960 SAMPLES, 1632 PADDED, 0 TRIMMED; WRITE-DONE GAP 4743..11733 US; FIRST WRITE 217 MS AFTER THE FIRST PACKET; 9503 MS STREAMED
OTG: BEGIN 0, VBUS ON 13737 MS, OFF BECAUSE ADSP FATAL, RESTORED YES; 1497 POLLS, SLOWEST 3772 US, READ ERRORS 0
```

- **The audio path works end to end**: 100 periods/s written and completed, WRITE_DONE every ~10 ms (4.7-11.7 ms),
  no padding after the first second (1632 samples at the start only) and no trimming, so no measurable AB13X/codec
  clock drift over 9 s. The FIFO swings 0..480 (it empties at each write: the ADSP takes a period as soon as one
  is free). Capture had no bad completion codes.
- **ADSP ERR-FATAL ~40 s after the ADSP booted**, not related to audio: the sensors user PD (`sensor_process`)
  never finishes its initialization and its virtual dog kills the ADSP. Seen before in ios-sweet (NOTES 2026-11-05
  and 2026-11-16): it needs a reverse-FastRPC listener (fastrpcglink-apps-dsp, translating SMMU bank for SID
  0x1b23) that serves the sensor registry/config files; with the listener but no files it dies with SNS_REG_INIT
  instead; with both (ios-sweet wland 0024 + the phone's /vendor sensor files) it ran with 0 ERR-FATAL.
  Earlier audiodiag runs ended before 40 s, so they never met it.
- After the fatal: AFE stop timed out (-1), the teardown could not complete, VBUS off and registers restored, PC log
  back.

## 2026-12-02: sensors PD fix (FastRPC listeners + vendor sensor files): ADSP alive past 90 s, registry rebuilt

Image `29d7de2e…` (uncommitted; `make audiodiag`, hands-free): after APR answers, SID 0x1b23 gets a translating
bank for a 512 KB FastRPC buffer (IOVA 0x80000000 | 3 << 32), then `platform/fastrpc.c` (port of ios-sweet 0010
step 6) attaches the root PD, opens/registers/inits its adsp_default_listener, then the same for the sensors PD,
and serves their apps_std calls from `platform/sensorfs.c`: the phone's /vendor/etc/sensors (119 files) and
/vendor/lib/rfsa/adsp (35 libraries) packed into the payload from local/sensors (never committed; checked against
ios-sweet's device SHA-256 list), fixed soc0 values (hw_platform SWEET, soc_id 365, ...) and a RAM /persist/sensors.
Stage 3b tone as before, then the ADSP watched until 90 s after boot. OBSERVED:

```text
 4063 SMMU: SID 1B23 80000000(+300000000) -> 80200000: CB 4 SMR 6 (80001b23 / 4)
RPC: ROOT PD ATTACH -> 0 ... LISTENER INIT2 -> 0, SERVING
RPC: SENSORS PD ATTACH -> 0 ... LISTENER INIT2 -> 0, SERVING
17638 SMMU: SID 1B21 a0000000(+100000000) -> 80283000: RC 0 CB 5 SMR 7 (80001b21 / 5)
22664 PCM: DONE FAILED 0 STATUS 0 SENT 300 COMPLETED 300 MAPPED 0 STREAM 0 COPP 0
62840 RPC: ROOT SERVING 2, SENSORS SERVING 1364; 1362 FILE CALLS, 11 ERRORS; 358 WRITES, 158 PERSIST FILES
90011 RPC: ROOT SERVING 2, SENSORS SERVING 1364; ... (unchanged since ~60 s)
RPC: APPS_STD: fclose x249 fread x179 fwrite x358 fopen_with_env x252 opendir x2 closedir x2 readdir x61 stat x60 frename x199
SFS: 256 OPENS (5 FAILED), ... PERSIST 158 FILES 54285 BYTES, POOL 350208 OF 3145728
SFS: 5 MISSING: .../lowi//lowi_lp.conf (all five ADSP_LIBRARY_PATH directories)
RESULT: TONE PLAYED THROUGH THE HEADPHONE PATH: 300/300 BUFFERS, NO DSP OR SMMU FAULT
```

- **No ERR-FATAL in 90 s** (SLAVE-KERNEL stayed 6); without the listeners the sensors PD dog fired at ~40 s.
- The sensors PD rebuilt its registry in RAM in ~55 s (158 files; ios-sweet's rebuild: 157 files, 399 writes) and
  then went quiet. The 11 errors: 10 stats of the not-yet-existing sns_reg_version (expected on a fresh registry)
  and lowi_lp.conf (not in the vendor set; also absent in ios-sweet's pull).
- Both apps-SMMU banks coexist (1b23 on CB 4, 1b21 on CB 5); the tone is unchanged.
- The registry is rebuilt on every boot (RAM persist); ~1.4 k reverse calls, cheap.

## 2026-12-02: M5c `passthru` run 2: full 60 s, ADSP survives; first 29 s starved by slow FastRPC serving

Image `d31f439e…` (`0bf0d32` + run-1 settings: -10 dB codec, 3 periods queued, FIFO trimmed only above 60 ms).
USER: "I could hear faint sound of the guitar.. very slightly delayed tho..". OBSERVED:

```text
PT  1 S: FIFO 0..1440 IN-PEAK 495 WRITES 33 DONE 33 PAD 480 TRIM 2016     (seconds 0-28: 30-36 writes/s, ~350 packets/s)
PT 30 S: FIFO 1008..1488 IN-PEAK 4641 WRITES 100 DONE 100 PAD 0 TRIM 0   (seconds 29-59: clean)
PASSTHROUGH: RC 0, END BECAUSE TIME; ... OTG: VBUS ON 61046 MS, OFF BECAUSE TIME, RESTORED YES
CAPTURE: ... 41072 PACKETS (200 SKIPPED, 3 ZERO-LENGTH, 324 BAD), 1961856 SAMPLES IN, 0 FIFO OVERFLOW
PCM: DONE FAILED 0 STATUS 0 SENT 4021 COMPLETED 4021 ...; OUT: ... 9312 PADDED, 38304 TRIMMED; 59605 MS STREAMED
RPC: ... SENSORS SERVING 1364 (registry rebuilt at ~68 s); 0 ERR-FATAL
```

- **Sensors fix holds under load**: 60 s of passthrough, no ADSP fatal, teardown complete, VBUS restored.
- **Seconds 0-28 broken**: the main loop ran only ~11 times/s (352 packets/s = 11 x 32 queued TDs, 324 capture
  events lost), so only ~33 periods/s reached the ADSP (the rest padded/trimmed: choppy). It ended exactly when the
  sensors registry rebuild finished. Cause: every reverse FastRPC call zeroed and copied the whole 64 KB next2
  buffer byte by byte on Device memory (MMU off), tens of ms per call.
- Seconds 29-59: 100 periods/s, no padding, but the FIFO settled at 1008-1488 samples (21-31 ms) on top of 3 queued
  periods: the run-1 trim threshold (60 ms) never cut it back after the start-up transient.
- Next image `c30b2736…`: FastRPC copies only the bytes the DSP packed, 8 bytes at a time, no zeroing of out
  buffers; codec 0 dB + software x2 (saturating); 2 periods queued; FIFO held at one period + at most 4 ms at each
  write; per-second lost-capture and slowest-loop counters.

## 2026-12-02: M5c `passthru` run 3: clean 60 s (no lost packets, 100 periods/s); delay now the main complaint

Image `c30b2736…`: run 2 + FastRPC copies fixed, 0 dB codec + x2 software gain, 2 periods queued, FIFO held at one
period + 4 ms. USER: "the audio got slightly louder, the delay is much more obvious now". OBSERVED:

```text
CAPTURE: ... 60026 PACKETS (200 SKIPPED, 2 ZERO-LENGTH, 0 BAD), 2871648 SAMPLES IN, 0 FIFO OVERFLOW
PCM: DONE FAILED 0 STATUS 0 SENT 5983 COMPLETED 5983 ...
OUT: GAIN CODEC 0 DB + SOFTWARE X2, 0 CLIPPED SAMPLES; FIFO SLACK 192 SAMPLES
OUT: 5983 WRITES (2 QUEUED AT MOST), 2871840 SAMPLES, 3936 PADDED, 2304 TRIMMED; WRITE-DONE GAP 1130..14508 US
P  1     0   480   645 1000 100 100    0    0  12   0   6     (every second: 1000 packets, 100 writes, FIFO 0..480)
P 10     0   480  2036 1000 100 100  384  384  10   0  14     (s 10/20/30/40/50: the 10 s RPC status line, 14 ms)
P 17     0   480  4012 1000 100 100   48   48  14   0   8     (a few 48-sample pads: zero FIFO slack)
RESULT: PASSTHROUGH RAN 60 S: GUITAR -> HEADPHONES, NO DSP FAULT
```

- The FastRPC fix works: the registry rebuild no longer disturbs audio (0 lost packets, 100 periods every second).
- Our own buffering is now at most ~10 ms FIFO + 2 x 10 ms queued; the delay the USER hears is mostly elsewhere
  (INFERENCE: the ADSP's legacy ASM -> COPP -> AFE pipeline; louder output also makes the delay against the
  acoustic string sound more noticeable).
- Remaining glitches: the console lines while streaming (6-14 ms each) and zero FIFO slack (the start-up filled
  both queue slots from a one-period prefill).
- Next image `8934a91e…`: nothing printed while streaming; prefill = queue x period + 3 ms; ASM GET_SESSIONTIME
  every 250 ms (written - rendered = DSP pipeline); and an A/B in one run: 25 s legacy mode with 10 ms periods,
  then the stream reopened in low-latency mode (ASM 0x10000000, ADM 0x2000, as q6asm/q6adm LOW_LATENCY_PCM_MODE)
  with 5 ms periods.

## 2026-12-02: M5c `passthru` run 4: A/B legacy vs low-latency mode, both clean; session time refused

Image `8934a91e…`: run 3 + nothing printed while streaming, prefill = queue x period + 3 ms, two parts of 25 s:
(1) legacy ASM/ADM, 10 ms periods, 2 queued; (2) low-latency mode (ASM open mode_flags 0x10000000, ADM open flags
0x2000, as q6asm/q6adm LOW_LATENCY_PCM_MODE), 5 ms periods, 2 queued. OBSERVED:

```text
PART 1 (LEGACY MODE, 10 MS PERIODS, 2 QUEUED): END TIME; PCM DONE FAILED 0 STATUS 0 SENT 2483 COMPLETED 2483; 24782 MS STREAMED
PART 1: 2483 WRITES, 1680 PADDED, 480 TRIMMED, 0 CLIPPED; WRITE-DONE GAP 3555..12402 US
PART 2 (LOW-LATENCY MODE, 5 MS PERIODS, 2 QUEUED): END TIME; PCM DONE FAILED 0 STATUS 0 SENT 5001 COMPLETED 5001; 24993 MS STREAMED
PART 2: 5001 WRITES, 192 PADDED, 240 TRIMMED, 12076 CLIPPED; WRITE-DONE GAP 2586..7411 US
PART 1/2: DSP PIPELINE ... 0 READINGS (99 REFUSED)
P 27 2     0   240  1238 1000 200 200    0    0   5   0   2   (part 2: 200 periods/s, FIFO 0..240, loop max 2 ms)
CAPTURE: ... 50055 PACKETS (200 SKIPPED, 3 ZERO-LENGTH, 0 BAD) ... RESULT: PASSTHROUGH RAN 60 S ... NO DSP FAULT
```

- **Low-latency mode works on this firmware** with the NULL COPP topology (no fallback to the default topology):
  200 x 5 ms periods per second, WRITE_DONE every 2.6-7.4 ms, padding/trimming only at the start of each part.
  Our part of the latency in part 2: FIFO 0-5 ms (+3 ms slack) + 2 x 5 ms queued.
- Main loop now at most 2-3 ms per pass (no console output while streaming); 0 lost capture packets.
- Part 2's input reached full scale (in-peak 32768 at s 35, 39, 45-46; raw AB13X samples before our x2 gain):
  12 076 output samples clipped. Cause unknown (hard picking or an input transient).
- ASM_SESSION_CMD_GET_SESSIONTIME_V3 refused every time. This kernel reads the session time as ASM
  GET_MTMX_STRTR_PARAMS_V2 (0x10DCF) module AVSYNC 0x10DC6, param SESSION_TIME_V3 0x12F0B (reply 0x10DD0); next
  image `ff03621e…` uses that.

## 2026-12-02: M5c `passthru` run 5: DSP pipeline measured: 50 ms legacy vs 12.6 ms low-latency

Image `ff03621e…`: run 4 + session time read as ASM GET_MTMX_STRTR_PARAMS_V2 (module AVSYNC, SESSION_TIME_V3),
every 250 ms; "pipeline" = audio written to the ASM stream - session time rendered (our queued periods included),
taken from 2 s after each part's start. OBSERVED:

```text
PART 1 (LEGACY MODE, 10 MS PERIODS, 2 QUEUED): ... SENT 2483 COMPLETED 2483; 24782 MS STREAMED
PART 1: 2483 WRITES, 1680 PADDED, 480 TRIMMED, 0 CLIPPED; WRITE-DONE GAP 3553..12414 US
PART 1: DSP PIPELINE (WRITTEN - SESSION TIME) 50000..50000 US, MEAN 50000 US OVER 92 READINGS (0 REFUSED)
PART 2 (LOW-LATENCY MODE, 5 MS PERIODS, 2 QUEUED): ... SENT 5001 COMPLETED 5001; 24993 MS STREAMED
PART 2: 5001 WRITES, 240 PADDED, 240 TRIMMED, 0 CLIPPED; WRITE-DONE GAP 2596..7402 US
PART 2: DSP PIPELINE (WRITTEN - SESSION TIME) 10000..14000 US, MEAN 12641 US OVER 92 READINGS (0 REFUSED)
CAPTURE: ... 50055 PACKETS (200 SKIPPED, 2 ZERO-LENGTH, 0 BAD) ... 0 ERR-FATAL
```

- **Legacy: 50 ms in the DSP path, constant** (session time moves in 10 ms steps). **Low-latency: 10-14 ms, mean
  12.6 ms** (1 ms steps), of which 2 x 5 ms are our own queued periods: the LL path itself adds only ~2-3 ms.
- Estimated guitar-to-ear in LL (INFERENCE): AB13X ADC + USB ~2-3 ms (its own internal delay unknown) + FIFO
  ~3-8 ms + 12.6 ms + codec/DAC ~1 ms: roughly 20-25 ms. Legacy ~60 ms.
- Both parts clean after their start (padding/trimming only in each part's first second); 0 clipped this time
  (run 4's full-scale input not repeated).
- Next: LL as the default; smaller periods (2 x 2.5 ms would make the DSP side ~7-8 ms); a soft limiter instead of
  hard clipping.

## 2026-12-02: M5c `passthru` run 6: NAM A2-Full engine live on cpu6 (MMU on) in the passthrough; 2.5 ms periods

Image `7f10364d…`: run 5 + low-latency mode for all parts, soft limiter (linear below -6 dBFS) instead of hard
clipping, and the TONE3000 A2-Full engine (upstream example capture `weights/a2full.namb`) on cpu6 (Kryo Gold / A76,
at ABL's 299 MHz): that core alone turns its MMU on (`mmu_build_engine`: image blocks WB for code, 0x1_0000_0000
GB WB private, 0x1_4000_0000 GB non-cacheable shared rings; `mmu_run_on` switches to a private stack first); cpu0
and the others stay MMU-off. 48-frame blocks, in/out rings of 4096 samples. Three parts of 20 s. OBSERVED:

```text
17347 ENGINE CPU6: STATE 2 ERR 0 NAMB 0 (12146 WEIGHTS), PREWARM 58547 US, 65 MS AFTER THE START
ENGINE (A2-FULL ON CPU6): 20006 BLOCKS OF 48, PER BLOCK MEAN 441 US MAX 457 US (BUDGET 1000 US), 0 CLIPPED, 0 INPUT OVERRUNS
ENGINE: STOP DONE (JOB RC 0), STATE 3
PART 1 (CLEAN, 5 MS PERIODS): ... SENT 3960 COMPLETED 3960; DSP PIPELINE 9000..13000 US, MEAN 10916 US
PART 2 (CLEAN, 2.5 MS PERIODS): ... SENT 8000 COMPLETED 8000; WRITE-DONE GAP 544..4868 US; DSP PIPELINE 7000..9500 US, MEAN 8041 US
PART 3 (NAM A2-FULL (EXAMPLE CAPTURE), 5 MS PERIODS): ... SENT 4001 COMPLETED 4001; DSP PIPELINE 9000..13000 US, MEAN 12305 US
CAPTURE: ... 60059 PACKETS (200 SKIPPED, 4 ZERO-LENGTH, 0 BAD) ...; 0 ERR-FATAL; RESULT: PASSTHROUGH RAN 60 S
```

- **The NAM engine runs live** next to the MMU-off I/O cores: same cycles per sample as the M4 golden test
  (441 us per 48 frames at 299 MHz = 2,750 cycles/sample, 44 % of one A76), no overruns, clean stop.
- 2.5 ms periods work: 400 writes/s, no padding after the start; DSP pipeline 8.0 ms vs 10.9 ms at 5 ms periods.
- NAM part adds the 48-frame block framing (up to 1 ms) + 0.44 ms processing.
- Every part padded/trimmed only in its first second.

## 2026-12-02: M5c `passthru` run 7: the default (NAM A2-Full, 2.5 ms periods) for 2 minutes, louder

Image `13ccd813…`: one part, NAM through the engine, low-latency mode, 2.5 ms periods, 120 s; louder after the
USER's request: WCD "HPHL/HPHR Volume" 24 (the top; vendor default 20) and software x4 into the soft limiter
(run 6: x2, never limited); per-second output peak. OBSERVED:

```text
ENGINE (A2-FULL ON CPU6): 119801 BLOCKS OF 48, PER BLOCK MEAN 441 US MAX 459 US (BUDGET 1000 US), 0 CLIPPED, 0 INPUT OVERRUNS
OUT: CODEC DIGITAL 0 DB, HPH VOLUME 24, SOFT LIMITER ABOVE 16384; ...
PART 1 (NAM A2-FULL, 2.5 MS PERIODS): END TIME; PCM DONE FAILED 0 STATUS 0 SENT 47920 COMPLETED 47920; 119793 MS STREAMED
PART 1: GAIN X1024/256, 47920 WRITES, 216 PADDED, 120 TRIMMED, 29343 LIMITED; WRITE-DONE GAP 620..4874 US
PART 1: DSP PIPELINE (WRITTEN - SESSION TIME) 6500..9500 US, MEAN 7976 US OVER 472 READINGS (0 REFUSED)
CAPTURE: ... 120014 PACKETS (200 SKIPPED, 4 ZERO-LENGTH, 0 BAD) ...; 0 ERR-FATAL
```

- Two minutes clean: padding only in seconds 0 and 2 (216 samples), 0 lost packets, loop at most 2 ms per pass.
- Output peaks per second: max 24,909 (-2.4 dBFS), typically ~18,000 (-5 dBFS); 0.5 % of samples in the
  limiter. Software gain is now at the top: more level needs codec/analog gain or a hotter model input.

## 2026-12-02: `touchdiag` run 1: GT9896 touchscreen works from bare metal, 10 fingers, 0 errors

Image `87e49b68…` (`make touchdiag`; PC plugged in): `platform/touch.c`, a port of ios-sweet's sweet_touch.c (sweet
path): GCC vote for QUP wrapper 1 + SE1 clocks, SE clock source XO, GENI SE7 (0x00a84000) in FIFO-mode I2C at
100 kHz with Linux's 8-bit packing; IRQ GPIO 9 input, reset GPIO 8 held low; L11C 3.2 V over RPMh ("ldoc11");
GPIO 90 (digital enable) high; reset pulse (2 ms low); 300 ms; product id at 0x4022; then polled event frames at
0x4180 (IRQ low = pending), checksummed, acknowledged by writing 0. Squares drawn under the fingers for 60 s.
OBSERVED:

```text
   806 TOUCH PREPARE: RC 0 STAGE 3; GCC VOTE 40bc0000 RCG 0 CFG 100000; SE FW 303 HW TX 20102964 RX 20104800
   819 RPMH ldoc11 @41a00: 3200 MV MODE 7 ON (RC 0 0 0)
  1139 TOUCH START: RC 0 STAGE 6; PRODUCT "9896" FW 03.02.00.0c
 18663 TOUCH: 9 FINGERS #0 (740,1541) #1 (825,1801) ... #8 (890,774)
RESULT: TOUCH WORKS: 2074 FRAMES, 40 TOUCH-DOWNS, UP TO 10 FINGERS; 0 ERRORS (0 NACK, 0 TIMEOUT, 0 CHECKSUM), 0 ABORTS
```

- USER: "it drew where I touched", "touch is working fine". Coordinates match the 1080 x 2400 framebuffer as is.
- Our own power-up works from a cold ABL handoff (ios-sweet's driver only worked while a previous OS had left the
  chip running): the I2C engine came up with ABL's SE firmware (proto 3, 32-bit FIFOs), no GSI/DMA needed.

## 2026-12-02: M5c UI run 1: touch UI on cpu3 (AMP/BYPASS, meters, STOP) over the NAM passthrough, ~4 min

Image `b7952917…`: the passthrough default + touchscreen (bring-up before the PC is unplugged) + the UI on cpu3
(MMU off like cpu0; `apps/audiodiag/ui.c`): model card, AMP/BYPASS button (re-routes samples live), IN/OUT meters
(-48..0 dBFS, peak hold, LIMIT lamp), status (time, DSP latency, engine load, glitches), STOP (ends the session;
at most 30 min). cpu0 publishes peaks every 20 ms through `struct ui_shared`; the console is muted while the UI
owns the screen. OBSERVED:

```text
17685 TOUCH: RC 0 STAGE 6, PRODUCT 9896 FW 03.02.00.0c
PASSTHROUGH: RC 0, END BECAUSE STOP TAPPED; ...; OTG: VBUS ON 237476 MS, OFF BECAUSE STOP TAPPED, RESTORED YES
CAPTURE: ... 236408 PACKETS (200 SKIPPED, 5 ZERO-LENGTH, 0 BAD) ...
ENGINE (A2-FULL ON CPU6): 217716 BLOCKS OF 48, PER BLOCK MEAN 441 US MAX 460 US (BUDGET 1000 US), 0 CLIPPED, 0 INPUT OVERRUNS
PART 1 (NAM A2-FULL, 2.5 MS PERIODS): END STOP TAPPED; ... SENT 94477 COMPLETED 94477; 236186 MS STREAMED
PART 1: GAIN X1024/256, 94477 WRITES, 528 PADDED, 408 TRIMMED, 26643 LIMITED; DSP PIPELINE MEAN 7802 US
UI: CORE 3 RC 0, STARTED 1 EXITED 1, 7005 FRAMES, 9 TAPS; TOUCH RC 0; 6 AMP/BYPASS TOGGLES; 13 GLITCHES
TOUCH: 90 FRAMES, 0 ERRORS (0 NACK, 0 TIMEOUT, 0 CHECKSUM), 0 ABORTS
```

- The UI core redraws at ~30 Hz without disturbing the audio core (main loop at most 2-4 ms per pass).
- Glitches cluster at the AMP/BYPASS toggles (seconds 40-65): switching re-points the FIFO feed (engine ring vs
  direct), so each toggle pads or trims once. A crossfade would hide it.
- Sessions now end on STOP; VBUS was on for 237 s and was restored.

## 2026-12-02: M5c UI run 2: noise gate + GAIN/GATE/VOL controls, 8.3 min session

Image `54bbc55a…`: UI run 1 + (USER after run 1: "too much static noise", "also give me gain control") a noise
gate on the raw input (10 ms mean-|x| envelope, open above the threshold, close 4 dB lower after 60 ms, 1 ms
attack, 100 ms release; default -46 dBFS from the measured floor: muted strings -52 dBFS mean, playing p10 -41;
checked offline on usbhost-5.wav: muted part gated, sustained open E kept), GAIN (drive into the model, -12..+24 dB)
and VOL (output before the limiter, -24..+12 dB) as -/+ rows on the screen; GATE lamp. OBSERVED:

```text
PASSTHROUGH: RC 0, END BECAUSE STOP TAPPED; ... OTG: VBUS ON 499631 MS, OFF BECAUSE STOP TAPPED, RESTORED YES
CAPTURE: ... 498578 PACKETS (200 SKIPPED, 4 ZERO-LENGTH, 0 BAD) ...
ENGINE (A2-FULL ON CPU6): 370415 BLOCKS OF 48, PER BLOCK MEAN 441 US MAX 460 US (BUDGET 1000 US), 0 CLIPPED, 0 INPUT OVERRUNS
PART 1: GAIN X1024/256, 199345 WRITES, 408 PADDED, 240 TRIMMED, 2395478 LIMITED; DSP PIPELINE MEAN 7802 US
CONTROLS AT THE END: GAIN 18 DB, GATE -44 DB, VOL 3 DB; GATE OPEN 93% OF THE TIME
UI: CORE 3 RC 0, STARTED 1 EXITED 1, 14748 FRAMES, 231 TAPS; TOUCH RC 0; 4 AMP/BYPASS TOGGLES; 9 GLITCHES
TOUCH: 3043 FRAMES, 0 ERRORS (0 NACK, 0 TIMEOUT, 0 CHECKSUM), 0 ABORTS
```

- The USER settled on +18 dB drive, gate -44 dB, +3 dB output; at those settings ~10 % of output samples were in
  the soft limiter (compression at loud moments).
- 8.3 min without a lost packet; 9 glitches (start-up and the AMP/BYPASS toggles).

## 2026-12-03: M5c models run 1: capture selector, first TONE3000 capture of the user's (VOX AC30), 6.1 min

Image `c0d9df06…`: UI run 2 + capture selector on the model card (‹ / ›; the UI core stages the `.namb` in
non-cacheable memory, the engine core loads it into the A2-Full or A2-Lite engine by its shape and prewarms it;
a failed load keeps the previous capture), A2-Lite engine linked next to A2-Full, the user's captures from
`local/models/` first in the payload, smoother gate (150 ms hold, exponential release, -40 dB after ~400 ms), the
model name shrinks to fit. New `tools/nam2namb.py`: A2 `.nam` (also SlimmableContainer) -> `.namb`, model block
from upstream's example of the same size after checking every architecture field; it rebuilds upstream's
`a2full.namb` / `a2lite.namb` byte for byte from their own weights and metadata. The user's
"1964 VOX AC30 Top Boost Super Twin - Edge of Breakup - A2" (TONE3000, amalgamaudio) holds an A2-Lite and an
A2-Full submodel; both converted. Host render of `usbhost-5.wav` (+18 dB): no NaN, Full/Lite correlation 0.993,
-12.6 dBFS RMS (upstream example -14.9). OBSERVED:

```text
17361 ENGINE CPU6: STATE 2 ERR 0 NAMB 0 KIND 1 (12146 WEIGHTS), LOAD 67097 US, 70 MS AFTER THE START; 4 CAPTURES: [VOX-AC30-EDGE-FULL 49080] [VOX-AC30-EDGE-LITE 7980] [A2-FULL EXAMPLE 49080] [A2-LITE EXAMPLE 7980]
PASSTHROUGH: RC 8, END BECAUSE SINK DETACHED; ...; OTG: VBUS ON 368398 MS, OFF BECAUSE SINK DETACHED, RESTORED YES
CAPTURE: ... 367416 PACKETS (200 SKIPPED, 35 ZERO-LENGTH, 31 BAD), 17624880 SAMPLES IN, 0 FIFO OVERFLOW
ENGINE (A2-FULL ON CPU6): 364248 BLOCKS OF 48, PER BLOCK MEAN 281 US MAX 459 US (BUDGET 1000 US), 0 CLIPPED, 0 INPUT OVERRUNS
PART 1: GAIN X1024/256, 146881 WRITES, 23016 PADDED, 22128 TRIMMED, 474684 LIMITED; ...
CAPTURES: 4 IN THE PAYLOAD; ENGINE LOADS 13, LAST STATUS 0, KIND 1, LAST LOAD 67091 US; UI LOADS 12
CONTROLS AT THE END: GAIN -12 DB, GATE -58 DB, VOL 0 DB; GATE OPEN 94% OF THE TIME
UI: CORE 3 RC 0, STARTED 1 EXITED 1, 10875 FRAMES, 52 TAPS; TOUCH RC 0; 2 AMP/BYPASS TOGGLES; 322 GLITCHES
```

- USER: "its perfect.. the only issue is the noise from the typec (the noise was still present even after
  disconnecting the guitar jack)". So the remaining hiss/noise comes from the AB13X / USB-C side, not the guitar
  or its cable (cause not yet measured: AB13X front end, or VBUS/ground noise from our OTG supply, are guesses).
- 12 switches, all loaded (status 0) in ~67 ms (prewarm). Each switch shows in the per-second table as ~3100 frames
  padded then ~3100 trimmed: the output held its last sample during the load, then the engine played the input that
  had piled up. These account for the glitch count; the 31 bad packets are all in the last second (unplug).
- Fix built, NOT yet run (image after `c0d9df06`): after a load the engine skips the piled-up input; a gap fades the
  held sample out (x31/32 per frame) and the audio after it fades in over 5 ms.

## 2026-12-03: B1 `btdiag` run 1: WCN3990 Bluetooth controller up from bare metal with its firmware, first try

Image `e6525af8…` (`make btdiag`; PC plugged in, nothing to do on the phone): `platform/bt.c`, re-implemented from
ios-sweet's working driver (xnu patch 0154, from Bergamota's MIT code; Linux btqca.c / hci_qca.c / qcom_geni_serial.c):
GCC vote for QUP0 m/s AHB + SE3, GPLL0 check, TLMM south GPIO 38-41 to qup03, GENI UART (FIFO mode, 8N1), rails
L10A 1.8 V / L1C 1.8 V / L2C 1.304 V / L10C 3.312 V (on only), 0xc0 pulse at 2400 baud, 0xfc at 115200, then HCI;
setup as ios-sweet's working settings (sweetbtfast=1 sweetbtibs=1): baud change to 3 Mbaud first, rampatch, NVM
(HCI tag baud code -> 3 Mbaud, in-band sleep + deep sleep on), HCI Reset; then 20 s idle and one command. Firmware
`crbtfw21.tlv` + `crnv21.bin` from `local/bt/` in the payload. OBSERVED:

```text
BT GPLL0: MODE d0100005 L 31 FRAC 4000 USER 103 -> 600000000 HZ, EVEN 300000000 HZ
BT S3 RCG: CMD 0 CFG 100000 DFS 8020
BT SE3: FW 20c, QUP 20000000 (OVERSAMPLING 32), FIFO TX 16 RX 32 WORDS
BT RAIL ldoa10 @41e00: 1800 MV HPM ON (RC 0 0 0)   (ldoc1, ldoc2, ldoc10 likewise RC 0)
BT HCI RESET (ROM): 0e 04 01 03 0c 00
BT LOCAL VERSION (ROM): HCI 8 REV 0, LMP 8 SUB 2be, MANUFACTURER 1d
BT QCA: PRODUCT a PATCH 1 ROM 201 SOC 40020140 -> FILES CRBTFW21.TLV / CRNV21.BIN
BT UART 3000000 BAUD: 96000000 HZ (ROW 8) / DIV 1 / OS 32
BT FW PATCH: DONE IN 1393 MS (230076 bytes, 947 segments, mode 3)
BT FW NVM: DONE IN 40 MS
BT HCI RESET (PATCHED): 0e 04 01 03 0c 00
BT LOCAL VERSION (PATCHED): HCI 10 REV 0, LMP 10 SUB 2be, MANUFACTURER 1d
BT IBS: RX SLEEP_IND / RX WAKE_ACK / RX WAKE_IND
 23003 BT READ LOCAL VERSION AFTER IDLE: OK (0)
RESULT: BLUETOOTH CONTROLLER UP WITH FIRMWARE: RC 0 STAGE 12; ... PATCH 1 -> 2; HCI 10 LMP 10 ...; BAUD 3000000
BT STATS: 977 COMMANDS, 404 RX BYTES, 0 RX FIFO ERRORS, 1 TIMEOUTS, 0 UNMATCHED; IBS: 1 SLEEP_IND, 1 WAKE_IND RX,
  1 WAKE_IND TX, 1 WAKE_ACK TX, 0 WAKE FAILURES
```

- The controller answers at the ROM (Bluetooth 4.2, HCI 8) and, after the 230 kB rampatch at 3 Mbaud (1.4 s) and the
  NVM, as Bluetooth 5.1 (HCI/LMP 10), manufacturer 0x1d (Qualcomm), patch version 1 -> 2.
- In-band sleep works: the controller went to sleep while idle and the 0xfd/0xfc wake handshake brought it back for
  the next command.
- The S3 RCG is not in DFS mode here (dfs 0x8020, bit 0 clear): the clock rows are programmed directly (7.3728 MHz for
  2400/115200, 96 MHz for 3 Mbaud), as in ios-sweet. The one timeout is the baud-change event (Linux drops it too).
- Read BD_ADDR answered (not all zero); the address is a device identifier and is only logged masked. B2 will set
  our own locally administered address.
- Next: B2, an LE peripheral (advertising, one GATT service) that a PC can connect to.

## 2026-12-03: B2 `btdiag` A2DP run 1: the user's phone pairs with SWEETONE3K and streams music, 0 packets lost

Image `a35a35bd…`: B1 + `platform/bthost.c`, a small Classic host (written from the Core / A2DP / AVDTP specs):
discoverable + connectable as a loudspeaker (class 0x240414, EIR name + Audio Sink UUID), SSP Just Works
(NoInputNoOutput, general bonding), link keys in RAM, L2CAP basic mode (signaling, information, config), SDP server
with one A2DP Sink record, AVDTP sink SEP (SBC 44.1/48 kHz, all modes, bitpool 2-53), RTP/SBC media; `bt.c` now
frames H4 events and ACL packets into queues and tracks ACL buffers (Number Of Completed Packets). The SBC stream is
recorded (30 s) and dumped into the USB log ("S" lines; `tools/sbclog.py` rebuilds the .sbc and decodes it with
ffmpeg). No decoding or playback on the phone yet. PC plugged in; the USER paired their phone and played music.
OBSERVED:

```text
BT ACL: RC 0, 1024 BYTES X 7 BUFFERS
BT HOST: EVENT MASK 0 NAME 0 CLASS 0 SSP 0 POLICY 0 EIR 0 SCAN 0
BT CONNECTED: HANDLE 1 (DEVICE XX:XX:XX:XX:XX:XX)
BT SIMPLE PAIRING COMPLETE: STATUS 0
BT PAIRED: LINK KEY TYPE 4 STORED (RAM ONLY)
BT ENCRYPTION ON: STATUS 0
BT L2CAP: AVDTP SIGNALING CHANNEL OPEN (PSM 19)
BT AVDTP SET CONFIGURATION: SBC 44100 HZ, 2 CH (MODE 3), 16 BLOCKS, 8 SUBBANDS, LOUDNESS, BITPOOL 2-53
BT L2CAP: AVDTP MEDIA CHANNEL OPEN (PSM 19)
BT AVDTP START
A2DP: 1 CONNECTIONS, 1 PAIRINGS (0 FAILED), ..., 8 L2CAP CHANNELS, 8 SDP REQUESTS, 5 AVDTP COMMANDS (0 REJECTED), 1 STARTS
A2DP MEDIA: 1348 PACKETS, 10311 SBC FRAMES, 1227009 BYTES, 0 LOST, 0 BAD; RECORDED 1227009 BYTES
SBC END 1227009 BYTES, 1598 LINES, SUM 99ae623      (tools/sbclog.py: 0 gaps, checksum MATCH)
```

- ffmpeg decodes the recording as 29.9 s of 44.1 kHz stereo music (mean -34 dB, peak -6.9 dB); the recording stays
  in `local/logs/` (it is the user's music).
- Pairing (type 4 = unauthenticated P-192 key, i.e. Just Works), encryption, SDP, AVDTP setup and the media channel
  all worked on the first attempt; ~40 kB/s of SBC over the 3 Mbaud UART with 0 lost and 0 bad packets.
- USER: "it paired and played music. no audio from the phone tho": expected, this stage only records. Next (B3):
  decode SBC on the phone and mix it into the headphone output under the guitar.

## 2026-12-03: noise run 1: AB13X with nothing in its jack, on the phone vs on the PC

Same AB13X, nothing in the guitar jack, mic volume 8191 (full) on both. Phone: `usbhost` image `6cba0ac7…`
(15 s capture over our xHCI host, VBUS from the phone's OTG boost, PC unplugged). PC: `arecord -D hw:1,0`, 15 s.
Recordings stay in `local/logs/` (`usbhost-noise-1.wav`, `pc-noise-1.wav`). OBSERVED (100 ms RMS windows, first
second skipped):

```text
PC     median -69.1 dBFS, min -72.3 (louder windows only while the cable was being handled: first ~2.5 s, end)
PHONE  median -45.2 dBFS, min -46.3, max -43.3: constant for all 14 s
Band power, phone minus PC: 20-100 Hz +16 dB, 100-300 +19, 0.3-1 kHz +22, 1-3 kHz +28, 3-8 kHz +30,
                            8-16 kHz +1, 16-24 kHz +1; no tone stands out (no line 10 dB above its neighbours)
```

- The phone side adds ~24 dB of broadband noise, only below ~8 kHz (the AB13X's voice-band input filter); above
  8 kHz both match, so the AB13X's converter is equally quiet on both: the noise enters at its analog input.
  GUESS: ripple on VBUS from the phone's OTG boost (light load) reaching the mic bias/input. Not yet tested.
- The earlier PC figure (-69..-77 dBFS, 2026-12-01) matches this PC median.
- Facts for the next step, from Linux's smb5 driver (LineageOS sm6150 kernel, smb5-reg.h / smb5-lib.c):
  DCDC_FSW_SEL_REG 0x1150 (switching frequency; chg_freq_list raw 7/8/11/15; Linux sets its OTG value
  "800 kHz" = raw 11 via freq_switcher when the boost current is set), DCDC_OTG_CURRENT_LIMIT 0x1152,
  DCDC_OTG_CFG 0x1153, DCDC_ENG_SDCDC_CFG5 0x11C4 (BOOST_MODE_THRESH, Linux writes 0xC0). Our OTG code never
  writes 0x1150. No PFM/PWM register in that header.

## 2026-12-03: noise run 2: the OTG boost's switching frequency sets the hiss (fix found)

`usbhost` image `54360060…` (`-DSPMI_ALLOW_FSW`): same as run 1 (AB13X, nothing in the jack, VBUS from the phone),
and during the 15 s capture DCDC_FSW_SEL (0x1150) stepped every 3 s through the values of Linux's smb5 table, then
restored. OBSERVED:

```text
FSW TEST: READ RC 0; BOOTLOADER DCDC_FSW_SEL 8, ENG_SDCDC_CFG5 77, OTG ILIM 0; 0 WRITE FAILURES
0x1150 = 08 (bootloader)  0-3 s    100 ms RMS -45..-47 dBFS, peaks -34..-37
0x1150 = 0B (Linux OTG)   3-6 s    -71..-75 dBFS (two windows -79), peaks -54..-68
0x1150 = 07               6-9 s    -62..-63 dBFS
0x1150 = 0F               9-12 s   -72..-79 dBFS
0x1150 = 08 (restored)    12-15 s  -44..-46 dBFS
RESULT: VBUS STEP OK ... ABL VALUES RESTORED YES
```

- The boost's switching frequency decides the hiss: with the bootloader's 0x08 the AB13X's input gets ~24 dB of
  broadband noise; with 0x0B (the value Linux's smb5 driver uses for OTG) it is -72..-75 dBFS, as quiet as the
  same adapter on the PC (-69 dBFS, run 1). Each change makes one ~100 ms click (-23..-28 dBFS peak).
- Fix: `platform/otg.c` writes 0x1150 = 0x0B before VBUS goes on and restores the bootloader's value in
  `otg_end` / `otg_emergency` (0x1150 added to the SPMI_ALLOW_OTG write whitelist). Passthru image `8b62f695…`
  carries it; not yet heard with the guitar.
- The gate default (-46 dB) was set against the old floor (muted strings -52 dBFS mean): probably too high now.

## 2026-12-03: M5c `passthru` B3 run 1: hiss gone, Bluetooth track plays, but cpu0 overloaded (grainy, slow)

Image `8b62f695…`: noise fix (boost FSW 0x0B) + B3 (Bluetooth up before the ADSP, host on cpu4, SBC decoding on
the engine core, resampling + mixing on cpu0). The USER paired their phone, played a backing track and the guitar
for 6.3 min. USER: "the hiss is completely gone. Bluetooth connects and plays music BUT its extremely grainy and
slowed down, and makes the guitar sound grainy as well". OBSERVED:

```text
BLUETOOTH: RC 0 STAGE 12: DISCOVERABLE AS SWEETONE3K (BLUETOOTH CORE STARTED)
OTG: BEGIN 0 (BOOST FSW 8 -> 0B), VBUS ON 381600 MS, OFF BECAUSE STOP TAPPED, RESTORED YES
ENGINE (A2-FULL ON CPU6): 379858 BLOCKS OF 48, PER BLOCK MEAN 313 US MAX 460 US (BUDGET 1000 US), 0 INPUT OVERRUNS
PART 1: GAIN X1024/256, 148631 WRITES, 17640 PADDED, 414960 TRIMMED, 675579 LIMITED
CONTROLS AT THE END: GAIN 12 DB, GATE -56 DB, VOL -9 DB; GATE OPEN 74% OF THE TIME
UI: ... 2489 GLITCHES
BLUETOOTH: RC 0, CORE 4 JOB RC 0; 2 CONNECTIONS, 2 PAIRINGS (0 FAILED), 10 AVDTP COMMANDS, 3 STARTS, 3 SUSPENDS;
  MEDIA 2191 PACKETS, 0 LOST, 0 BAD, 0 NOT QUEUED
TRACK: DECODED 17528 SBC FRAMES (0 ERRORS, 0 PCM OVERRUNS) AT 44100 HZ, 2 CH, SLOWEST PACKET 348 US; 3 STARTS,
  0 UNDERRUNS, 19 RESYNCS, 2069621 FRAMES OUT; SERVO -59..1000 PPM (NOW 542); TRACK LEVEL 0 DB
per second while the track played (from s 93): WRITES 324..354 (normal 400 = 2.5 ms periods), TRIM ~7500
  samples/s, LOOP-MAX 7-8 ms (before: 4)
```

- Noise fix confirmed by ear: no hiss.
- Bluetooth inside the passthrough works: pairing, AVDTP, 0 lost packets, decoder 0 errors; decode costs <= 348 us
  per packet on the engine core, inside its budget (block max 460 us of 1000).
- Cause of the grainy, slow sound: the Catmull-Rom resampler ran per output frame on cpu0, whose memory is
  uncached (MMU off): cpu0 filled only ~336 of 400 periods/s, so the DSP starved and the guitar FIFO was trimmed;
  the track was consumed too slowly (servo at +1000 ppm, 19 resyncs). Fix (image `2822d1d4…` and later): the
  resampler and servo run on the engine core, which keeps 20 ms of 48 kHz track ready; cpu0 only adds one word per
  frame. GATE default -46 -> -56 dB (the USER's setting in this run).

## 2026-12-03: M5c `passthru` B3 run 2: backing track over Bluetooth under the guitar, clean (USER: "perfect")

Image `48aefecf…`: run 1 with the resampler + servo moved to the engine core, GATE default -56. 13 min (VBUS on
792 s), the USER's phone streaming a backing track while they played. USER: "this is amazing its perfect".
OBSERVED:

```text
ENGINE (A2-FULL ON CPU6): 787719 BLOCKS OF 48, PER BLOCK MEAN 319 US MAX 460 US (BUDGET 1000 US), 0 INPUT OVERRUNS
PART 1: GAIN X1024/256, 316107 WRITES, 12624 PADDED, 240 TRIMMED, 1924549 LIMITED; WRITE-DONE GAP 1333..4876 US
CONTROLS AT THE END: GAIN 24 DB, GATE -56 DB, VOL -9 DB; GATE OPEN 85% OF THE TIME
UI: ... 36 TAPS; 2 AMP/BYPASS TOGGLES; 123 GLITCHES
BLUETOOTH: RC 0, CORE 4 JOB RC 0; 2 CONNECTIONS, 2 PAIRINGS (0 FAILED), 12 AVDTP COMMANDS, 4 STARTS, 4 SUSPENDS;
  MEDIA 24037 PACKETS, 0 LOST, 0 BAD, 0 NOT QUEUED
TRACK: DECODED 192212 SBC FRAMES (1 ERRORS, 0 PCM OVERRUNS) AT 44100 HZ, 2 CH, SLOWEST PACKET 338 US; 4 STARTS,
  0 UNDERRUNS, 0 RESYNCS, 26778821 FRAMES OUT (ENGINE CORE); SERVO -531..610 PPM (NOW -515); TRACK LEVEL 0 DB
per second: WRITES 399-400 throughout, LOOP-MAX 3-4 ms, TRIM 0 except one second (120)
```

- The fix works: cpu0 keeps 400 periods/s with the track playing (run 1: ~336), no trimming, 0 track resyncs or
  underruns over ~9.3 min of music; the clock servo stays within +-610 ppm (about 1 cent).
- 123 glitches in 13 min (the previous models run: 322 in ~6 min); single padded periods, mostly at playback starts.
- 1 SBC frame failed to decode in 192212 (skipped).

## 2026-12-03: C1 `passthru` run 1: the PC controls the playing amp over Bluetooth

Image `50afdd6e…`: B3 + the control channel (L2CAP PSM 0x1001, encrypted links only; `docs/03-bt-control.md`).
The USER's music phone connected first; the PC (Fedora, BlueZ 5.84, Intel adapter) paired with `tools/btctl.py pair`
while the amp was DISCOVERABLE, then the USER started playing. OBSERVED on the PC (addresses masked):

```text
btctl.py pair    -> removed the old pairing / scanning ... / paired with SWEETONE3K
btctl.py status  -> playing, Bluetooth audio connected; GAIN +18 dB, GATE -68 dB, VOL -12 dB, TRACK -6 dB; 4 captures
btctl.py put full.namb --name "VOX AC30 BT" --select
                 -> sent 49080 bytes in 0.9 s as capture 5; now playing capture 5 (uploaded)
btctl.py set --track -3   -> TRACK -3 dB
btctl.py select 1         -> back on VOX AC30 EDGE
```

- Pairing (Just Works), encryption and the control channel worked on the first attempt; upload ~55 KB/s.
- The phone's own log (PC CONTROL line, glitches during the upload) was not yet received when this was written.
