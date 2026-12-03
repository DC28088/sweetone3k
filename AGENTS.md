# Working on SweetOne3K

- Read `NOTES.md` first (status, test routine, next action), then the newest entries of `docs/02-hardware-log.md`.
- The user switches agents often: update `NOTES.md` ("Active handoff") after each milestone and before stopping,
  and add dated hardware results to `docs/02-hardware-log.md`. Separate observations from guesses.
- Commit or push only when the user asks.
- The phone is only booted temporarily (`fastboot boot`). No flashing and no partition writes. Never vote an RPMh rail
  off.
- `ios-sweet` (a separate project) is a read-only hardware reference: never modify, commit to or branch it. Its code
  has no licence: re-implement from the facts it documents, don't copy it.
- The repository is public. Never commit device dumps, serial numbers or other device/SIM identifiers, raw device
  logs, the stock DTB, ADSP/Bluetooth firmware, vendor files or downloaded captures. They belong in `local/`
  (gitignored). Review staged diffs, including docs and commit messages, before pushing.
