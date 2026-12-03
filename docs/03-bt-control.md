# SWEETONE3K control over Bluetooth (C1)

The PC (or any Bluetooth host) controls the running amp over a private L2CAP channel. The phone side is
`apps/audiodiag/passthru.c` (`bt_ctl`, on the Bluetooth core) and `platform/bthost.c`; the PC side is
`tools/btctl.py` (command line) and the "Phone over Bluetooth" panel of `tools/tonemgr.py`.

## Link

- Bluetooth Classic, L2CAP **PSM 0x1001**, basic mode, one message per SDU. The phone accepts the channel only on an
  **encrypted** link (paired; BlueZ socket option `BT_SECURITY` = medium) and only one at a time; otherwise it answers
  "security block" / "no resources".
- The phone offers MTU 1024 for what it receives and uses the PC's MTU (BlueZ: 672) for what it sends.
- Pairing is Secure Simple Pairing "Just Works". The phone keeps link keys in RAM only, so after each phone boot the PC
  must forget and pair again (`btctl.py pair` does both). The phone's Bluetooth address is a device identifier: the
  tools look it up by name and never print or store it.

## Messages

Request: `cmd u8, seq u8, payload`. Reply: `cmd | 0x80, seq, status u8, payload`. Little-endian.

| cmd | Request payload | Reply payload (status 0) |
|---|---|---|
| 1 HELLO | none | status block |
| 2 PUT_BEGIN | length u32 (64 .. 256 KiB), name (ASCII, at most 23) | status block |
| 3 PUT_DATA | offset u32 (= bytes received so far), data (at most 1018) | bytes received u32 |
| 4 PUT_END | CRC-32 (zlib) of the whole file u32 | capture index u8 |
| 5 SELECT | capture index u8 (0-based) | status block (loading set) |
| 6 SET | gain, gate, vol, track: i8 dB each, 127 = unchanged; GATE/TRACK below their range = off | status block |

Status: 0 ok, 1 bad request, 2 the amp is not playing yet (the touch UI is not running: every command but HELLO
needs it), 3 too big, 4 upload out of step, 5 CRC mismatch, 6 not a .namb ("NAMB" magic; the engine checks the
rest when it loads), 7 no free capture slot (16 in all), 8 no upload in progress.

Status block: version u8 (1), flags u8 (1 playing, 2 a switch is loading, 4 the last switch failed), number of
captures u8, current capture u8, engine kind u8 (1 A2-Full, 2 A2-Lite), gain i8, gate i8 (-99 off), vol i8,
track i8 (-99 off), Bluetooth audio state u8 (0 off, 1 waiting, 2 connected, 3 streaming), then for each capture:
name length u8, name, flags u8 (1 = uploaded over Bluetooth), size u32. Captures that do not fit the MTU are left out.

## Phone side

- An upload is received into `ENG_NC_PA + 0x1400000`, checked (length, CRC, magic) and copied into one of 16 slots
  of 256 KiB at `ENG_NC_PA + 0x1000000`; it becomes a new capture on the selector, or replaces an uploaded capture of
  the same name. Uploaded captures live in RAM until the phone powers off; to keep one, build it into the image with
  the tone manager.
- SELECT and SET are carried out by the UI core (`ui.remote_sel`, `ui.remote_seq`), so the screen stays in step; a
  switch is the same engine load as a tap on `<` / `>`.
- The summary line `PC CONTROL:` counts channels, messages and uploads.
