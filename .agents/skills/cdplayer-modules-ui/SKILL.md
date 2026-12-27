---
name: cdplayer-modules-ui
description: >-
  Guides changes to HTTP API routes (src/server.rs), JSON state serialization
  (src/state.rs), Better Lyrics fetching (src/lyrics.rs), web UI files
  (index.html, app.js, style.css, visualizer.html), and the native C++ touch
  panel (touch-panel/cdpanel.cpp). Use this skill whenever adding endpoints,
  modifying JSON fields, working on lyrics, or editing UI code.
---

# HTTP API, Lyrics & UI Compatibility

Key files: `src/main.rs`, `src/server.rs`, `src/state.rs`, `src/lyrics.rs`, `index.html`, `app.js`, `style.css`, `visualizer.html`, `touch-panel/cdpanel.cpp`, `touch-panel/Makefile`.
Reference doc: [docs/TOUCH_PANEL_AND_LYRICS.md](../../../docs/TOUCH_PANEL_AND_LYRICS.md) and [docs/ARCHITECTURE.md](../../../docs/ARCHITECTURE.md).

> Note: Dynamic plugin modules (`modules/`, `src/modules.rs`, `study_mode`, `cisco_voip`, `panel_plugin.h`) have been permanently removed.

## Dual HTTP Servers

`src/main.rs` binds two Axum servers sharing `AppContext` (`state`, `lyrics`, `bluetooth`):
- `0.0.0.0:8000` -> default file `index.html` (main web controller + REST API).
- `0.0.0.0:8001` -> default file `visualizer.html` (visualizer + REST API).
- Permissive CORS (`*`) and `no-cache` headers via `src/server.rs`.

## Strict JSON & Endpoint Contract

- `src/state.rs` defines the serialized snapshot returned by `/api/status` and POST state-changing endpoints: `state`, `current_track`, `tracks`, `dac_name`, `elapsed_time`, `error_message`, `pc_audio_active`, `buffer_ms`, `buffer_fill_pct`, `album_title`, `album_artist`, `cover_url`, `bluetooth_active`, `bt_mode`, `bt_connected`, `bt_device_name`, `bt_title`, `bt_artist`, `bt_album`, `bt_status`, `bt_duration`, `bt_elapsed`, `vol_l`, `vol_r`, `mute_l`, `mute_r`, `bit_perfect`.
- Do **not** rename or remove existing JSON keys or change their types without updating every consumer (`app.js`, `visualizer.html`, `touch-panel/cdpanel.cpp`, and `android_app/` if affected).
- Keep `parse_params` compatibility for endpoints that accept either query params or JSON bodies.
- Preserve routes in `src/server.rs::create_router` (`/api/status`, `/api/interfaces`, `/api/volume*`, `/api/lyrics`, `/api/tracks`, `/api/play`, `/api/pause`, `/api/resume`, `/api/stop`, `/api/prev`, `/api/next`, `/api/seek`, `/api/lookup`, `/api/eject`, `/api/load`, `/api/refresh`, `/api/set_buffer`, `/api/set_release`, `/api/select_interface`, `/api/speedtest`, `/api/pc_audio/*`, `/api/bluetooth/*`).

## Better Lyrics (`src/lyrics.rs`)

- Fetches synced lyrics from Better Lyrics Unison (`https://unison.betterlyrics.org/lyrics`) and LRCLIB (`https://lrclib.net/api/get` & `/api/search`) with cleaned-title retry, Kangxi radical -> CJK normalization, CJK-aware word spacing, and plain-text fallback. Never use Turnstile-gated endpoints.
- Writes atomically (`.tmp` -> `rename`) to `/tmp/current_lyrics.lrc` (`# status: loading`, `# source: ...`, `# wordsync: 1`, `# status: plain`), consumed by `touch-panel/cdpanel.cpp`.
- Exposes `GET /api/lyrics`.

## Touch Panel (`touch-panel/cdpanel.cpp`)

- "Contraportada" 800×480 SDL2 KMS/DRM UI deployed to `/home/guille/panel/cdpanel` (`cdpanel.service`, `CPUAffinity=1`, `Nice=10`).
- Views: `V_CD`, `V_CD_LYRICS`, `V_NODISC`, `V_LOADING`, `V_BT`, `V_BT_LYRICS`, `V_PC`, plus `SCREEN_DAC` and `SCREEN_VOLUME`.
- Supports Japanese/CJK via per-run `FontPair` fallback (`DejaVuSans-Bold` + `NotoSansCJK`/`DroidSansFallbackFull`) and unlimited multi-line UTF-8/CJK lyric wrapping (never truncates lyric lines with `"…"`).
- Frame pacing tuned for Pi 3B: `30 FPS` during transitions/loading/drag/karaoke/scroll, `20 FPS` while playing, `10 FPS` idle. Never add heavy per-frame disk reads or software circle fills.
- Never overwrite `/home/guille/panel/config.json`.

## Verification Checklist

1. Check `GET http://127.0.0.1:8000/api/status` and `GET http://127.0.0.1:8000/api/lyrics`.
2. Confirm port `8000` serves `index.html` and port `8001` serves `visualizer.html`.
3. If JSON fields changed, grep every consumer (`app.js`, `visualizer.html`, `touch-panel/cdpanel.cpp`).
4. Cross-compile locally with `./scripts/build-rpi.sh` (`-O3 -Wall -Wextra -std=c++17`, 0 warnings, `GLIBC <= 2.41`), deploy via `./scripts/deploy-rpi.sh` (never compile on the Pi SD card), confirm `cdpanel` stays on CPU `1` (`Nice=10`), and uses low CPU % without impacting Bluetooth UART `oe`.
