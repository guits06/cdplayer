# CD Player Project Rules

These rules apply to the entire `cdplayer` repository. Always follow the global `verified-engineering` skill (`~/.gemini/config/skills/verified-engineering/SKILL.md`) in addition to the project rules below.

## Mandatory Skill Routing

Before planning edits, modifying code, running hardware diagnostics, or deploying to the Raspberry Pi, **read and follow** every matching project skill:

| Task / Files Touched | Required Skill |
| --- | --- |
| `cdda_engine.c`, `cdda_engine.h`, `src/cdda_ffi.rs`, `src/cd_monitor.rs`, `src/musicbrainz.rs`, `/dev/sr0`, drive speed/noise, Enhanced CD / Mixed-Mode TOC, optical `udev` rules | `.agents/skills/cdda-optical-hardware/SKILL.md` |
| `src/hardware.rs`, `src/playback.rs`, `src/pc_audio.rs`, `src/pc_audio_ffi.rs`, `pc_audio_engine.c`, `pc_audio_engine.h`, `pc_send/`, `src/bluetooth.rs`, `src/bin/rpi_audio_receiver.rs`, ALSA/SMSL SU-1 DAC, L/R volume/mute, UDP/TCP PC Audio, BlueZ/`bluealsa-aplay`, Study Mode audio streams (`src/modules.rs`) | `.agents/skills/audio-modes-debug/SKILL.md` |
| `src/server.rs`, `src/state.rs`, `modules/`, `index.html`, `app.js`, `style.css`, `visualizer.html`, `touch-panel/cdpanel.cpp` | `.agents/skills/cdplayer-modules-ui/SKILL.md` |
| Compiling for or deploying to `root@192.168.0.212:/home/guille/cdplayer`, restarting `cdplayer.service`, reading Pi logs, running live API smoke tests | `.agents/skills/rpi-cdplayer-deploy/SKILL.md` |

If a task spans multiple rows (for example, editing `cdda_engine.c` and deploying to the Pi), read all matching skills before acting.

## Non-Negotiable Invariants

1. **Optical bridge safety (`Initio 13fd:0840` + `HL-DT-ST DVDRAM GT30N`)**: NEVER send SCSI `SET STREAMING (0xB6)` or `START STOP UNIT (0x1B)` via `CDROM_SEND_PACKET` — `0xB6` jumps speed to 24x and wedges the USB-SATA bridge until a physical 5 V power-cycle. Keep `/etc/udev/rules.d/59-cdplayer-no-blkid.rules` active on the Pi.
2. **Bit-perfect CD output**: Preserve bit-perfect 16-bit 44.1 kHz output whenever `vol_l >= 100 && vol_r >= 100 && !mute_l && !mute_r`.
3. **API & UI compatibility**: Keep full HTTP/JSON contract compatibility across ports `8000` (`index.html`), `8001` (`visualizer.html`), and `touch-panel/cdpanel.cpp`. Do not rename/remove JSON fields in `src/state.rs` without checking all consumers.
4. **Build cleanliness**: Changes to `cdda_engine.c` / `cdda_engine.h` must pass `gcc -Wall -Wextra -fsyntax-only cdda_engine.c` with 0 warnings; Rust changes must pass `cargo check` / `cargo build --release` with 0 warnings wherever `cargo` is available.
5. **No unauthorized Git or Pi side effects**: Never run `git commit` or `git push` unless explicitly requested. Never overwrite `target/`, `.git/`, `main.log`, compiled `.so`/binaries, or `touch-panel/config.json` when syncing with the Pi.
6. **Legacy files**: Keep `main.py` / `main_legacy.py` untouched unless explicitly requested; active backend code lives in Rust (`src/`) + C (`cdda_engine.c`, `cdda_engine.h`).

## Repository Map

- `Cargo.toml`, `build.rs`: Builds `cdplayer` (`src/main.rs`) and `rpi_audio_receiver` (`src/bin/rpi_audio_receiver.rs`), statically compiling `cdda_engine.c` and `pc_audio_engine.c` via `cc` and linking `asound` and `m`.
- `cdda_engine.c`, `cdda_engine.h`: Native C CDDA engine (ring buffer `RING_BUFFER_SECTORS = 7500`, `85% / 20%` refill hysteresis, Enhanced CD `CDROM_DATA_TRACK` + `CDROMMULTISESSION -11400`).
- `pc_audio_engine.c`, `pc_audio_engine.h`, `pc_send/pc_protocol.h`: Native C11 PC Audio ALSA receiver engine (`hw:AUDIO,0` `S32_LE` bit-perfect, drift compensation, `PCM24_LE`/`PCM16_LE`/`ADPCM4` + legacy RFC 3190 RTP L24).
- `src/`: Axum servers (`server.rs`), state (`state.rs`), FFI (`cdda_ffi.rs`, `pc_audio_ffi.rs`), optical monitor (`cd_monitor.rs`), MusicBrainz (`musicbrainz.rs`), ALSA/DAC (`hardware.rs`), playback (`playback.rs`), PC Audio TCP/UDP `4010` control (`pc_audio.rs`), Bluetooth (`bluetooth.rs`), modules & Study Mode (`modules.rs`).
- `modules/`: Bundled plugins `study_mode/` and `cisco_voip/` (see `modules/README.md`).
- `index.html`, `app.js`, `style.css`, `visualizer.html`: Web UIs served on ports `8000` and `8001`.
- `touch-panel/`: Native C++ KMS/DRM panel (`cdpanel.cpp`, `cdpanel.service`) and legacy kiosk files.
- `android_app/`, `pc_send/`, `boot-config/`: Companion Android app, PC RTP streamers, and boot splash units.
