---
name: audio-modes-debug
description: >-
  Troubleshooting and architecture guide for ALSA routing, SMSL SU-1 USB DAC
  detection, independent L/R channel volume and mute, native C11 PC Audio
  (pc_audio_engine.c + TCP/UDP 4010 auto-connect + pc_send/ Linux/Windows
  daemons + rpi_audio_receiver), and Bluetooth (BlueZ D-Bus / BlueALSA 5.0.0
  bluealsa-aplay). Use this skill whenever debugging or changing
  src/hardware.rs, src/playback.rs, src/pc_audio.rs, src/pc_audio_ffi.rs,
  pc_audio_engine.c, pc_audio_engine.h, pc_send/, src/bluetooth.rs, or
  src/bin/rpi_audio_receiver.rs.
---

# Audio Modes, DAC Routing & Diagnostics

Key files: `src/hardware.rs`, `src/playback.rs`, `src/pc_audio.rs`, `src/pc_audio_ffi.rs`, `pc_audio_engine.c`, `pc_audio_engine.h`, `pc_send/pc_protocol.h`, `pc_send/pc_sender_linux.c`, `pc_send/pc_sender_windows.c`, `src/bluetooth.rs`, `src/state.rs`, `src/bin/rpi_audio_receiver.rs`.
Reference docs: [docs/PC_AUDIO.md](../../../docs/PC_AUDIO.md), [docs/BLUETOOTH_AUDIO_ARCHITECTURE.md](../../../docs/BLUETOOTH_AUDIO_ARCHITECTURE.md), [docs/ARCHITECTURE.md](../../../docs/ARCHITECTURE.md).

## ALSA Device Resolution & SMSL SU-1 (`AUDIO`)

- `get_audio_interfaces()` and `detect_usb_dac()` parse `/proc/asound/cards` (prioritizing `USB-Audio` and `SMSL`/`AUDIO`, honoring `manual_dac`).
- **Native PC Audio (`pc_audio_engine.c`)**: Opens `hw:AUDIO,0` directly in `SND_PCM_FORMAT_S32_LE` at the exact incoming stream rate (`44100`, `48000`, `88200`, or `96000 Hz`), falling back to `plughw:AUDIO` -> `stream_vol` -> `plughw:Headphones` -> `default`. Performs pure bit-perfect output at `100%` unmuted and 64-bit integer L/R scaling/mute otherwise.
- **Bluetooth (`bt_vol`)**: `resolve_alsa_device(dac_id, Some("bt_vol"))` routes through `/etc/asound.conf` softvol when `AUDIO` is connected, falling back to `plughw:Headphones` or `default`.

## Independent L/R Channel Volume & Mute

- `sync_external_volume()` pushes unmuted `vol_l`/`vol_r` and separate `mute_l`/`mute_r` to:
  1. `cdda_set_channel_volume` / `cdda_set_channel_mute` (native CDDA C engine).
  2. `pc_audio_set_volume` (native PC Audio C engine).
  3. ALSA softvol controls: `amixer -c <card> set Stream <eff_l>%,<eff_r>%` (with `alsactl restore` retry) and `amixer -c <card> set Bluetooth <eff_l>%,<eff_r>%`.
- `bit_perfect` in `src/state.rs` is `self.vol_l >= 100 && self.vol_r >= 100 && !self.mute_l && !self.mute_r`.

## Mode Exclusivity

- Modes (CD, PC Audio, Bluetooth `music`) share the ALSA output and are mutually exclusive.
- Always stop the previous mode (`stop_playback_unsafe` stops both `cdda_ffi::cdda_stop` and `pc_audio_ffi::pc_audio_stop_session`) and reap child processes synchronously off the Tokio runtime (`kill_children_blocking`) before opening the ALSA PCM in another mode to prevent `-EBUSY`.

## Mode-Specific Diagnostics

### Native PC Audio (`pc_audio_engine.c` + `src/pc_audio.rs` + `pc_send/`)
- Control & discovery port: **TCP/UDP `4010`** (`PC_AUDIO_DISCOVER_V1` -> `PC_AUDIO_HERE_V1 4010`).
- TCP state machine: `CHECK_BUSY` -> `0` (free) or `1 No disponible: <motivo>` (`bluetooth_active` ALWAYS blocks PC Audio even if no phone is connected; 20 s PC retry cancelled on local pause >= 1.5 s), `REQ_PORT <host> <rate>` -> `PORT <udp_port>` or `BUSY No disponible: <motivo>`, 12-packet `1400`-byte UDP speed/RTT probe (`PKT_PROBE`/`PKT_PROBE_END`/`PKT_PROBE_ACK`), `STREAM <rate> <codec> <kbps> <rtt>`, 2 s `PING`/`PONG` keepalive (8 s TCP timeout on Pi), `UNAVAILABLE No disponible: <motivo>` on preemption, `BYE` after 60 s continuous silence.
- Wire codecs (`pc_send/pc_protocol.h`): `PC_FMT_PCM24_LE`, `PC_FMT_PCM16_LE` (TPDF dither), `PC_FMT_ADPCM4`, plus legacy RFC 3190 RTP L24 (48 kHz BE, Android app on UDP `3000`).
- Manual `POST /api/pc_audio/enable` binds UDP `3000` (with legacy `3001` `PING`/`PONG`); manual `POST /api/pc_audio/disable` applies a 30 s cooldown (`pc_manual_block_until`) so auto-streaming PCs do not immediately re-acquire.
- Standalone CLI binary: `src/bin/rpi_audio_receiver.rs` (`--dac`, `--port`).
- Check `/home/guille/cdplayer/main.log` for `[pc_audio_engine]` and `PC Audio` lines.

### Bluetooth (BlueZ D-Bus + BlueALSA 5.0.0 `/opt/bluealsa-5`)
- Uses `zbus` against `org.bluez` with `AUDIO_SOURCE_UUID` (`0000110a-0000-1000-8000-00805f9b34fb`) and `HFP_AG_UUID` (`0000111f-0000-1000-8000-00805f9b34fb`).
- Modes: `music` and `off` (any non-`"off"` value normalizes to `"music"`, disconnecting HFP after 1.2 s settle).
- Production daemon on the Pi is **BlueALSA v5.0.0** (`/opt/bluealsa-5/bin/bluealsad`, CLI `/opt/bluealsa-5/bin/bluealsactl`, default codec **FDK-AAC** with **SBC** fallback; Debian `4.3.1` stays intact in `/usr/bin/` for rollback). Switch codecs or roll back via `/usr/local/bin/bt-codec-switch.sh {aac|opus|opus-aac|aptx44|sbc|rollback-4.3.1|status}` (note `-c NAME` in 5.0.0 is additive, so unused codecs require `-c -NAME`). See [docs/BLUETOOTH_AUDIO_ARCHITECTURE.md](../../../docs/BLUETOOTH_AUDIO_ARCHITECTURE.md) and `scripts/bluealsa5-*.patch`.
- `resolve_bluealsa_aplay()` in `src/bluetooth.rs` auto-selects `/opt/bluealsa-5/bin/bluealsa-aplay --profile=A2DP` when `override.conf` points to `/opt/bluealsa-5/bin/bluealsad`, or falls back to `bluealsa-aplay --profile-a2dp` for 4.3.1.
- Includes `org.bluealsa` D-Bus `GetNameOwner` watchdog in `monitor_loop` to auto-respawn `bluealsa-aplay` when `bluealsad` restarts.
- Routed via `resolve_alsa_device(&dac_id, Some("bt_vol"))` and monitors stderr via `spawn_stderr_logger("bluealsa-aplay", ...)`.
- Converts cover art via `nice -n 19 ffmpeg` to `/tmp/current_cover.bmp` (`240x240`), triggers `LyricsManager` on track change, and cleans `/tmp/current_cover.{bmp,jpg}` + `/tmp/current_lyrics.lrc` on stop/disconnect.

## Verification Checklist

1. Check `/api/status`, `/api/lyrics`, and `/api/interfaces` on `127.0.0.1:8000`.
2. Inspect `/proc/asound/cards`, `/proc/asound/AUDIO/stream0`, and `amixer -c AUDIO` on the Pi.
3. Verify UDP `4010` discovery (`PC_AUDIO_DISCOVER_V1` -> `PC_AUDIO_HERE_V1 4010`) and TCP `CHECK_BUSY` (`0` when free, `1` when busy).
4. Verify mode switching cleanly stops the prior mode (`main.log` shows no `-EBUSY` or lingering `bluealsa-aplay` processes).
5. Verify channel volume/mute changes update `vol_l`, `vol_r`, `mute_l`, `mute_r`, and `bit_perfect` in `/api/status`.
