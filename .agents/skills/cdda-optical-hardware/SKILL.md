---
name: cdda-optical-hardware
description: >-
  Hardware constraints, architecture, and verification runbook for the native C
  CDDA engine (cdda_engine.c, cdda_engine.h), Rust FFI (src/cdda_ffi.rs), disc
  monitor (src/cd_monitor.rs), MusicBrainz TOC enrichment (src/musicbrainz.rs),
  the HL-DT-ST DVDRAM GT30N drive, and Initio INIC-1618L (13fd:0840) USB-SATA
  bridge. Use this skill whenever modifying CD reading, drive speed, optical
  polling, Enhanced CD / Mixed-Mode TOC parsing, bit-perfect CD output, or sr0
  udev rules.
---

# CDDA Optical Engine & Hardware Constraints

Key files: `cdda_engine.h`, `cdda_engine.c`, `build.rs`, `src/cdda_ffi.rs`, `src/cd_monitor.rs`, `src/musicbrainz.rs`.
Observed hardware on Pi: `HL-DT-ST DVDRAM GT30N` behind `Initio INIC-1618L (13fd:0840)` USB-SATA bridge at `/dev/sr0`.

## Hard Hardware Prohibitions

- **NEVER send SCSI `SET STREAMING (0xB6)` via `CDROM_SEND_PACKET`**: On this `HL-DT-ST` + `Initio 13fd:0840` combination, `0xB6` raises `MODE SENSE 2A` `CURRENT_READ` from `10.0x (1764 KB/s)` up to `24.0x (4234 KB/s)` and wedges the USB-SATA bridge (`DID_ERROR host=0x7`, `INQUIRY result too short (5)`), requiring a physical 5 V USB power-cycle (neither `usbreset` nor hub `port1/disable` cuts VBUS).
- **NEVER send SCSI `START STOP UNIT (0x1B)` or active high-frequency `GESN (0x4A)` polling workarounds**: Use only standard Linux CD-ROM ioctls (`CDROM_LOCKDOOR`, `CDROM_SELECT_SPEED`, `CDROM_DRIVE_STATUS`).

## Drive Speed, Noise & Buffering Design

- `set_hardware_speed()` (`cdda_engine.c`) calls only `ioctl(fd, CDROM_LOCKDOOR, 0)` (keeps manual eject working) and `ioctl(fd, CDROM_SELECT_SPEED, speed)`. On `HL-DT-ST DVDRAM GT30N`, firmware floors `CDROM_SELECT_SPEED(2)` at `10.0x (1764 KB/s)`.
- Because the spindle cannot spin slower than `10.0x` while reading, quiet playback relies on a large RAM ring buffer (`RING_BUFFER_SECTORS = 7500` in `cdda_engine.h`, ~17.6 MB / ~100 s of audio) and **refill hysteresis** (`refill_hold` in `reader_thread_func`): fill to `85%`, then stop issuing reads until fill drops to `20%` so drive firmware spins down naturally.
- While paused with `>= 10%` buffered, `reader_thread_func` stays idle.
- Keep `is_disc_removed_fd` checks spaced out: every ~5 s in pause (`pause_ticks >= 100`) and ~3 s during EOF drain (`eof_check_counter >= 130`).

## Pi `udev` Rule (Prevent `blkid` Thrashing)

Keep `/etc/udev/rules.d/59-cdplayer-no-blkid.rules` on the Pi:
```udev
SUBSYSTEM=="block", KERNEL=="sr[0-9]*", ENV{UDEV_DISABLE_PERSISTENT_STORAGE_BLKID_FLAG}="1"
```
Without this, `60-persistent-storage.rules` invokes `blkid` on Enhanced CDs, triggering 24x full-stroke `READ(10)` (`0x28`, `Sense Key 0x5 ASC=0x64`) errors for minutes.

## Enhanced CD (CD-Extra) & Mixed-Mode TOC Rules

- In `cdda_engine.c::read_disc_info_fd`:
  - Check `te.cdte_ctrl & CDROM_DATA_TRACK` to skip leading data tracks and stop before trailing data tracks.
  - Keep audio track numbering contiguous (`track - first_track` indexing across C and Rust).
  - For trailing data tracks, query `CDROMMULTISESSION` (`CDROM_LBA`). When `ms.xa_flag != 0 && ms.addr.lba == first_trailing_data_lba && first_trailing_data_lba > 11400`, subtract `11400` sectors (2:32 Blue Book Session 1 lead-out + Session 2 lead-in gap) for `leadout_lba`.
- Keep the `cd-info` fallback in `src/cd_monitor.rs` consistent with the same `-11400` trailing-data rule, and start auto-playback at `tracks[0].track` instead of hardcoded `1`.
- MusicBrainz TOC calculation adds the `+150` frame pre-gap offset to tracks and `leadout_lba`.

## Bit-Perfect & FFI ABI Invariants

- CD playback is bit-perfect (16-bit 44.1 kHz stereo; exact `<< 16` MSB alignment when opening `S32_LE`) whenever `vol_l >= 100 && vol_r >= 100 && !mute_l && !mute_r`.
- Any struct or function change in `cdda_engine.h` must match `#[repr(C)]` layouts and `extern "C"` declarations in `src/cdda_ffi.rs` (`build.rs` compiles `cdda_engine.c` statically via `cc` and links `asound`).

## Verification Checklist

1. Local C syntax check: `gcc -Wall -Wextra -fsyntax-only cdda_engine.c` (0 warnings).
2. Local/Pi Rust check: `cargo check` / `cargo build --release`.
3. On Pi (when `/dev/sr0` is attached):
   - `udevadm test /sys/block/sr0 2>&1 | grep -E "UDEV_DISABLE_PERSISTENT_STORAGE_BLKID_FLAG|blkid"` shows `=1` and no `blkid` invocation.
   - `dmesg -T | tail -n 25` shows no new `I/O error, dev sr0` entries.
   - SCSI `MODE SENSE (10)` Page `0x2A` confirms `CURRENT_READ=1764 KB/s (10.0x)` (not `24.0x`).
   - With an Enhanced CD, `/api/status` excludes data tracks, gives exact audio duration for the last audio track, and populates MusicBrainz metadata.
   - Verify `/sys/block/sr0/stat` read counter freezes during `refill_hold` (`85% -> 20%`).
