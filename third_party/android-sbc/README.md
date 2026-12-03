# Android SBC decoder (vendored)

The Open Interface SBC decoder as shipped in Android's Bluetooth module (integer-only C, Apache License 2.0; see
`LICENSE` and the copyright headers in every file).

- Source: https://android.googlesource.com/platform/packages/modules/Bluetooth/ , `system/embdrv/sbc/decoder/`
  (`include/`, `srce/`), branch `main` downloaded on 2026-12-03 (main was at `745ee92b87ed62b5a8a1bac47d5df8cad623bf59`).
- Left out: `Android.bp`, `sbcdecoder_fuzzer.c`.
- Unmodified. `compat/stdlib.h` is ours (a freestanding stand-in). SweetOne3K runs it on the engine core
  (`apps/audiodiag/engine.c`, `sbc_step`).
- Checked on the PC (2026-12-03): the user's 30 s A2DP recording (44.1 kHz joint stereo, bitpool 53) decodes to the
  same number of samples as ffmpeg's SBC decoder, at most 5 LSB apart.
