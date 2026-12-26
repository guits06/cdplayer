---
name: cdplayer-modules-ui
description: >-
  Guides changes to HTTP API routes (src/server.rs), JSON state serialization
  (src/state.rs), dynamic plugin modules under modules/, web UI files
  (index.html, app.js, style.css, visualizer.html), and compatibility with the
  native C++ touch panel (touch-panel/cdpanel.cpp). Use this skill whenever
  adding endpoints, modifying JSON fields, managing modules, or editing UI code.
---

# HTTP API, Plugin Modules & UI Compatibility

Key files: `src/main.rs`, `src/server.rs`, `src/state.rs`, `src/modules.rs`, `index.html`, `app.js`, `style.css`, `visualizer.html`, `modules/`, `touch-panel/cdpanel.cpp`.

## Dual HTTP Servers

`src/main.rs` binds two Axum servers sharing `AppContext` (`state`, `modules`, `bluetooth`):
- `0.0.0.0:8000` -> default file `index.html` (main web controller + REST API).
- `0.0.0.0:8001` -> default file `visualizer.html` (visualizer + REST API).
- Permissive CORS (`*`) and `no-cache` headers via `src/server.rs`.

## Strict JSON & Endpoint Contract

- `src/state.rs` defines the serialized snapshot returned by `/api/status` and POST state-changing endpoints; `index.html`/`app.js` and `touch-panel/cdpanel.cpp` parse those exact JSON keys (including `state`, `current_track`, `tracks`, `dac_name`, `elapsed_time`, `error_message`, `pc_audio_active`, `buffer_ms`, `buffer_fill_pct`, `album_title`, `album_artist`, `cover_url`, `bluetooth_active`, `bt_*`, `study_*`, `aux_volume`, `vol_l`, `vol_r`, `mute_l`, `mute_r`, `bit_perfect`, `voip_module_enabled`, `study_module_enabled`, `capabilities`, `modules`).
- Do **not** rename or remove existing JSON keys or change their types without updating every consumer (web UI, `touch-panel/cdpanel.cpp`, and `android_app/` if affected).
- Keep `parse_params` compatibility for endpoints that accept either query params or JSON bodies.
- Preserve existing routes in `src/server.rs::create_router` (`/api/status`, `/api/interfaces`, `/api/volume*`, `/api/tracks`, `/api/play`, `/api/pause`, `/api/resume`, `/api/stop`, `/api/prev`, `/api/next`, `/api/seek`, `/api/lookup`, `/api/eject`, `/api/load`, `/api/refresh`, `/api/set_buffer`, `/api/set_release`, `/api/select_interface`, `/api/speedtest`, `/api/pc_audio/*`, `/api/modules*`, `/api/bluetooth/*`, `/api/study/*`).

## Module System (`modules/`)

- Config persistence: `/etc/cdplayer_modules.json` (fallback `modules_config.json` locally).
- Each module lives in `modules/<id>/` with required `module.json` (`id`, `name`, `version`, `description`, `author`, `icon`, `capabilities`, optional `service`, `web`, `backend`, `ui`).
- Current bundled modules:
  - `modules/study_mode/` (`id: "study_mode"`, `capabilities: ["study"]`, `ui`: `ui.html`/`ui.js` in slot `"dashboard"`, `panel_plugin.cpp`, legacy `study_backend.py`; active HTTP routes live in `src/server.rs`).
  - `modules/cisco_voip/` (`id: "cisco_voip"`, `capabilities: ["telephony"]`, `service: "cisco-gateway"`, `web.port: 8088`, `cisco_gateway.c`, `cisco_sync.py`).
- Endpoints: `GET /api/modules`, `GET /api/modules/:id/ui`, `POST /api/modules/toggle`, `POST /api/modules/:id/toggle`, `POST /api/modules/voip`.
- See `modules/README.md` for full manifest conventions.

## Verification Checklist

1. Check `GET http://127.0.0.1:8000/api/status`, `GET /api/modules`, and `GET /api/modules/study_mode/ui`.
2. Confirm port `8000` serves `index.html` and port `8001` serves `visualizer.html`.
3. If JSON fields changed, verify parsing in `app.js` and `touch-panel/cdpanel.cpp` (`rg` for the field name across the repo) and check `cdpanel.service` on the Pi if deployed.
