# CD Player Project Rules

These rules apply to the entire `cdplayer` repository. Always follow the global `verified-engineering` skill (`~/.gemini/config/skills/verified-engineering/SKILL.md`) in addition to the project rules below.

## Mandatory AI Orientation & Documentation Maintenance

Before planning or editing any file:

1. **Read `docs/README.md` first** and inspect the relevant `docs/*.md` guide(s) for the subsystem you are touching:
   - `docs/ARCHITECTURE.md` — backend Rust (`src/`), HTTP/JSON contract, dual ports `8000`/`8001`, ALSA/DAC & bit-perfect invariant.
   - `docs/CDDA_AND_OPTICAL.md` — optical drive (`HL-DT-ST DVDRAM GT30N` + `Initio 13fd:0840`), `cdda_engine.c`, `udev`, Enhanced CD, MusicBrainz.
   - `docs/PC_AUDIO.md` — native C11 `pc_audio_engine.c`, TCP/UDP `4010` protocol, Linux/Windows senders (`pc_send/`).
   - `docs/BLUETOOTH_AUDIO_ARCHITECTURE.md` — BlueALSA `v5.0.0` (`/opt/bluealsa-5`), FDK-AAC/SBC, BCM43438 UART bottleneck, patches, D-Bus watchdog, rollback.
   - `docs/TOUCH_PANEL_AND_LYRICS.md` — `touch-panel/cdpanel.cpp` ("Contraportada" 800×480 SDL2 KMS/DRM), Pi 3B CPU/IRQ budget, Better Lyrics engine (`src/lyrics.rs`, `/tmp/current_lyrics.lrc`, `/api/lyrics`).
   - `docs/DEPLOYMENT_AND_SERVICES.md` — Pi SSH paths, `systemd` services (`cdplayer`, `cdpanel`, `bluealsa`, `boot-splash*`), build/deploy workflow, protected files.
2. **Active vs legacy folders**:
   - **Active**: `src/`, `cdda_engine.{c,h}`, `pc_audio_engine.{c,h}`, `pc_send/`, `touch-panel/`, `index.html`, `app.js`, `style.css`, `visualizer.html`, `scripts/`, `boot-config/`, `android_app/`, `docs/`, `.agents/skills/`.
   - **Legacy (do NOT modify unless explicitly requested)**: `main.py`, `main_legacy.py`.
   - **Removed (do NOT recreate)**: `modules/`, `src/modules.rs`, `study_mode`, `cisco_voip`, `touch-panel/panel_plugin.h`.
3. **Keep `docs/` up to date**: Whenever you change architecture, HTTP endpoints, JSON fields, hardware rules, `systemd` services, or deployment paths, update the matching `docs/*.md` file(s) in the same task.

## Mandatory Skill Routing

Before planning edits, modifying code, running hardware diagnostics, or deploying to the Raspberry Pi, **read and follow** every matching project skill:

| Task / Files Touched | Required Skill |
| --- | --- |
| `cdda_engine.c`, `cdda_engine.h`, `src/cdda_ffi.rs`, `src/cd_monitor.rs`, `src/musicbrainz.rs`, `/dev/sr0`, drive speed/noise, Enhanced CD / Mixed-Mode TOC, optical `udev` rules | `.agents/skills/cdda-optical-hardware/SKILL.md` |
| `src/hardware.rs`, `src/playback.rs`, `src/pc_audio.rs`, `src/pc_audio_ffi.rs`, `pc_audio_engine.c`, `pc_audio_engine.h`, `pc_send/`, `src/bluetooth.rs`, `src/bin/rpi_audio_receiver.rs`, ALSA/SMSL SU-1 DAC, L/R volume/mute, UDP/TCP PC Audio, BlueZ/`bluealsa-aplay` | `.agents/skills/audio-modes-debug/SKILL.md` |
| `src/server.rs`, `src/state.rs`, `src/lyrics.rs`, `index.html`, `app.js`, `style.css`, `visualizer.html`, `touch-panel/cdpanel.cpp`, `touch-panel/Makefile` | `.agents/skills/cdplayer-modules-ui/SKILL.md` |
| Cualquier cambio visible en `touch-panel/cdpanel.cpp` (pantallas, botones, listas, modales, avisos, iconos, colores, fuentes, gestos o animaciones) | `.agents/skills/touch-panel-design/SKILL.md` |
| Compiling for or deploying to `root@192.168.0.212:/home/guille/cdplayer` or `/home/guille/panel`, restarting `cdplayer.service`/`cdpanel.service`, reading Pi logs, running live API smoke tests | `.agents/skills/rpi-cdplayer-deploy/SKILL.md` |

If a task spans multiple rows (for example, editing `cdda_engine.c` and deploying to the Pi), read all matching skills before acting.

## Non-Negotiable Invariants

1. **Optical bridge safety (`Initio 13fd:0840` + `HL-DT-ST DVDRAM GT30N`)**: NEVER send SCSI `SET STREAMING (0xB6)` or `START STOP UNIT (0x1B)` via `CDROM_SEND_PACKET` — `0xB6` jumps speed to 24x and wedges the USB-SATA bridge until a physical 5 V power-cycle. Keep `/etc/udev/rules.d/59-cdplayer-no-blkid.rules` active on the Pi.
2. **Bit-perfect CD output**: Preserve bit-perfect 16-bit 44.1 kHz output whenever `vol_l >= 100 && vol_r >= 100 && !mute_l && !mute_r`.
3. **API & UI compatibility**: Keep full HTTP/JSON contract compatibility across ports `8000` (`index.html`), `8001` (`visualizer.html`), and `touch-panel/cdpanel.cpp`. Do not rename/remove JSON fields in `src/state.rs` without checking all consumers.
4. **Pi 3B panel budget**: Keep `cdpanel.service` pinned to `CPUAffinity=1` + `Nice=10` and avoid heavy per-frame CPU/GPU work so `vc4` KMS/DRM IRQs never starve `uart-pl011` Bluetooth or `dwc_otg` USB DAC/PC Audio.
5. **Local-only compilation (protect the Pi SD card)**: **NEVER** run `cargo`, `rustc`, `gcc`, `g++`, or `make` on the Raspberry Pi. ALL compilation (including ARM64 `cdplayer`, `rpi_audio_receiver`, and `touch-panel/cdpanel`) MUST run locally using `./scripts/build-rpi.sh` against `/opt/rpi-sysroot`, and deploy stripped pre-built binaries with `./scripts/deploy-rpi.sh`.
6. **Build cleanliness**: Changes to `cdda_engine.c` / `cdda_engine.h` must pass `gcc -Wall -Wextra -fsyntax-only cdda_engine.c` with 0 warnings; Rust changes must pass `cargo test` and local ARM64 release build with 0 code warnings; `touch-panel/cdpanel.cpp` must cross-compile cleanly with `-O3 -Wall -Wextra -std=c++17` (0 warnings); `readelf -V` must require `GLIBC_ <= 2.41`.
7. **No unauthorized Git or Pi side effects**: Never run `git commit` or `git push` unless explicitly requested. Never overwrite `target/`, `.git/`, `main.log`, compiled `.so`/binaries (except via atomic swap in `scripts/deploy-rpi.sh`), or `/home/guille/panel/config.json` when syncing with the Pi.
8. **Legacy files**: Keep `main.py` / `main_legacy.py` untouched unless explicitly requested; active backend code lives in Rust (`src/`) + C (`cdda_engine.c`, `cdda_engine.h`, `pc_audio_engine.c`, `pc_audio_engine.h`).

## Repository Map

- `Cargo.toml`, `build.rs`: Builds `cdplayer` (`src/main.rs`) and `rpi_audio_receiver` (`src/bin/rpi_audio_receiver.rs`), statically compiling `cdda_engine.c` and `pc_audio_engine.c` via `cc` and linking `asound` and `m`.
- `cdda_engine.c`, `cdda_engine.h`: Native C CDDA engine (ring buffer `RING_BUFFER_SECTORS = 7500`, `85% / 20%` refill hysteresis, Enhanced CD `CDROM_DATA_TRACK` + `CDROMMULTISESSION -11400`).
- `pc_audio_engine.c`, `pc_audio_engine.h`, `pc_send/pc_protocol.h`: Native C11 PC Audio ALSA receiver engine (`hw:AUDIO,0` `S32_LE` bit-perfect, drift compensation, `PCM24_LE`/`PCM16_LE`/`ADPCM4` + legacy RFC 3190 RTP L24).
- `src/`: Axum servers (`server.rs`), state (`state.rs`), FFI (`cdda_ffi.rs`, `pc_audio_ffi.rs`), optical monitor (`cd_monitor.rs`), MusicBrainz (`musicbrainz.rs`), ALSA/DAC (`hardware.rs`), playback (`playback.rs`), PC Audio TCP/UDP `4010` control (`pc_audio.rs`), Bluetooth (`bluetooth.rs`), Better Lyrics (`lyrics.rs`).
- `index.html`, `app.js`, `style.css`, `visualizer.html`: Web UIs served on ports `8000` and `8001`.
- `touch-panel/`: Native C++ KMS/DRM panel (`cdpanel.cpp`, `Makefile`, `cdpanel.service`) deployed to `/home/guille/panel/` on the Pi.
- `scripts/`: BlueALSA 5.0.0 patches (`bluealsa5-*.patch`), codec switcher (`bt-codec-switch.sh`), benchmark monitor (`bt-bench-monitor.sh`).
- `docs/`: Living technical documentation (start at `docs/README.md`).
- `android_app/`, `pc_send/`, `boot-config/`: Companion Android app, PC streamers, and boot splash units.
