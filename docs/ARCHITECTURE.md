# Arquitectura General del Backend y Web UI

## Visión de Alto Nivel

`cdplayer` es un binario único en Rust (`tokio` + `axum`) que enlaza estáticamente dos motores nativos en C y una capa DSP en ensamblador AArch64 (`native/`) mediante `cc` en `build.rs`:

- `cdda_engine.c` (`src/cdda_ffi.rs`): Lectura CDDA bit-perfect con buffer circular RAM de ~17.6 MB (~100 s).
- `pc_audio_engine.c` (`src/pc_audio_ffi.rs`): Receptor de red PC Audio en C11 con salida directa `hw:AUDIO,0` `S32_LE`.
- `native/common/` + `native/arm64/*.S`: Kernels DSP bit-exactos en ensamblador AArch64 NEON para Cortex-A53 (`pcm_s16_aarch64.S` `S16→S32`, `pcm_s24_aarch64.S` `PCM24 LE/BE→S32` con `ld1 + 4×tbl`, `gain_q31_aarch64.S` volumen/balance L-R Q31 `sqdmulh` con bypass estricto en `100 %`, `plc_q31_aarch64.S` PLC y *fade-in/out* en punto fijo Q31), más referencia C11 sin UB siempre compilada y suite de verificación/benchmark `native/tests/test_and_bench_dsp.c`.

También se compila el binario auxiliar `rpi_audio_receiver` (`src/bin/rpi_audio_receiver.rs`).

Dependencias del sistema enlazadas: `libasound` (`asound`) y `libm` (`m`).

## Módulos de `src/`

| Archivo | Responsabilidad |
| --- | --- |
| `src/main.rs` | Arranque (`LC_ALL=C`/`LANG=C`), rotación de `main.log` (>2 MB), init de motores C, `LyricsManager`, `BluetoothController`, monitor óptico, servidor PC Audio `4010` y dos servidores HTTP Axum (`:8000` y `:8001`). |
| `src/state.rs` | `PlayerState` y snapshot JSON `PlayerStateSnapshot` serializado por `/api/status` y endpoints POST de control. |
| `src/server.rs` | Router Axum (`create_router`), cabeceras CORS (`*`) y `no-cache`, `parse_params` (query params y/o cuerpo JSON), endpoints REST y fallback de archivos estáticos. |
| `src/hardware.rs` | Descubrimiento de `/dev/sr*`, ioctls ópticos, detección de DAC USB en `/proc/asound/cards`, `resolve_alsa_device()`, `sync_external_volume()` y utilidades de subprocesos (`spawn_stderr_logger`, `kill_children_blocking`). |
| `src/playback.rs` | Orquestación de reproducción CD (motor nativo C + fallback `cd-read -> aplay`), exclusividad mutua frente a Bluetooth/PC Audio, transición de pistas y disparo de letras. |
| `src/cd_monitor.rs` | Sondeo de inserción/expulsión cada 3 s (cooldown de 6 s tras `eject`), lectura de TOC, auto-reproducción de la primera pista de audio y auto-enriquecimiento con MusicBrainz. |
| `src/musicbrainz.rs` | Cálculo TOC (+150 frames), consulta a `musicbrainz.org/ws/2/discid/-` y portada en `coverartarchive.org`. |
| `src/pc_audio.rs` | Servidor UDP discovery y TCP control en puerto `4010` + sesión manual legacy UDP `3000`/`3001`. |
| `src/bluetooth.rs` | Controlador BlueZ D-Bus (`zbus`) y supervisión de `bluealsa-aplay` (incluyendo watchdog del owner D-Bus de `org.bluealsa`). |
| `src/lyrics.rs` | `LyricsManager`: Better Lyrics Unison (`unison.betterlyrics.org`) + LRCLIB (`lrclib.net`), Romaji japonés (`cdplayer-api.nasfurui.es/api/romanize`), traducción progresiva al español bajo demanda (`POST /api/lyrics/translate` -> `cdplayer-api.nasfurui.es/api/translate` con LibreTranslate en caché), caché acotada en RAM y escritura atómica en `/tmp/current_lyrics.lrc` (`# romaji:`, `# tr_status:`, `# tr:`). |
| `src/ripper.rs` | Ripeo FLAC bit-perfect en una sola pasada: consume el tee secuencial `cdda_rip_read()` (iniciado atómicamente vía `cdda_play_and_rip()`), aplica corrección continua de offset (`plan_track_offset`, `+103` muestras para `DVDRAM GT30N`), guarda cada pista en RAM tmpfs (`/dev/shm/cdplayer_rip_tXX_<pid>.pcm`, limpieza RAII `TempPcmFile`), sube en ráfaga (`Content-Length`) a `https://cdplayer-api.nasfurui.es/api/rip/encode`, verifica `x-pcm-bytes`, `x-pcm-sha256`, `x-flac-md5`, `x-sector-aligned`, `x-accuraterip-match` y `x-accuraterip-confidence`, y escribe atómicamente (`.tmp` + `sync_all` + `chown 1000:1000` + `rename`, directorios `0755` / archivos `0644`) en estructura Jellyfin `/srv/data500gb/CDRIP/<Artista>/<Álbum>/[Disc <N>/]<XX> - <Canción>.flac` más `cover.jpg` en la raíz del álbum. |
| `src/cdda_ffi.rs`, `src/pc_audio_ffi.rs` | Enlaces `#[repr(C)]` y `extern "C"` hacia los motores C. |

## Servidores HTTP Duales

- `0.0.0.0:8000` -> sirve `index.html` por defecto (panel de control web + `rip.html` editor de ripeo + API REST).
- `0.0.0.0:8001` -> sirve `visualizer.html` por defecto (visualizador + misma API REST).

### Contrato de Endpoints (`src/server.rs`)

- **GET**: `/api/status`, `/api/interfaces`, `/api/volume`, `/api/lyrics`, `/api/lyrics/edit`, `/api/tracks`, `/api/play`, `/api/pause`, `/api/resume`, `/api/stop`, `/api/lookup`, `/api/rip/draft`, `/api/rip/search`, `/api/rip/cover_proxy`.
- **POST**: `/api/speedtest`, `/api/volume`, `/api/volume/reset`, `/api/volume/mute`, `/api/lyrics/translate`, `/api/lyrics/edit/prepare`, `/api/lyrics/override`, `/api/lyrics/retranslate_line`, `/api/play`, `/api/pause`, `/api/resume`, `/api/stop`, `/api/prev`, `/api/next`, `/api/seek`, `/api/select_interface`, `/api/pc_audio/enable`, `/api/pc_audio/disable`, `/api/bluetooth/mode`, `/api/bluetooth/enable`, `/api/bluetooth/disable`, `/api/bluetooth/toggle`, `/api/bluetooth/play_pause`, `/api/bluetooth/play`, `/api/bluetooth/pause`, `/api/bluetooth/next`, `/api/bluetooth/prev`, `/api/eject`, `/api/load`, `/api/refresh`, `/api/set_buffer`, `/api/set_release`, `/api/rip/cover`, `/api/rip/prepare`, `/api/rip/metadata`, `/api/rip/start`, `/api/rip/cancel`, `/api/rip/dismiss`.

### Campos JSON de `/api/status` (`PlayerStateSnapshot`)

`state`, `current_track`, `tracks`, `dac_name`, `elapsed_time`, `error_message`, `pc_audio_active`, `buffer_ms`, `buffer_fill_pct`, `album_title`, `album_artist`, `cover_url`, `bluetooth_active`, `bt_mode`, `bt_connected`, `bt_device_name`, `bt_title`, `bt_artist`, `bt_album`, `bt_status`, `bt_duration`, `bt_elapsed`, `vol_l`, `vol_r`, `mute_l`, `mute_r`, `bit_perfect`, `rip` (`RipStatus` anidado al final: `active`, `rip_status`, `rip_stage`, `rip_track`, `rip_track_title`, `track_pct`, `disc_pct`, `completed_tracks`, `total_tracks`, `speed_x`, `bitrate_mbps`, `eta_seconds`, `bytes_written`, `est_total_bytes`, `nfs_free_gb`, `dest_dir`, `server_label`, `format_label`, `integrity_label`, `accuraterip_ok`, `accuraterip_checked`, `accuraterip_label`, `track_states`, `rip_error`, `editor_url`, `album_year`, `album_genre`, `disc_number`, `disc_total`).

> No renombres ni elimines claves sin verificar simultáneamente `app.js`, `visualizer.html`, `touch-panel/cdpanel.cpp` y `android_app/`.

## Enrutamiento ALSA y Volumen Independiente L/R

- DAC principal: **SMSL SU-1** (tarjeta ALSA `AUDIO`, USB-Audio).
- `/etc/asound.conf` define `pcm.stream_vol` y `pcm.bt_vol` como `softvol` sobre `plughw:AUDIO` usando el control `Stream` (2 canales, `min_dB -96.0`, `max_dB 0.0`, `resolution 193` -> `max = 192`, pasos exactos de `0.50 dB` para ganancia unitaria real `192 [100%] [0.00dB]`). (Con `resolution 100`, ALSA truncaba el paso a `0.96 dB` y dejaba `100%` en `-0.96 dB`.)
- `sync_external_volume()` actualiza simultáneamente:
  1. `cdda_set_channel_volume` / `cdda_set_channel_mute`.
  2. `pc_audio_set_volume`.
  3. `amixer -c <card> set Stream <eff_l>%,<eff_r>%` (con fallback `alsactl restore`) y `amixer -c <card> set Bluetooth <eff_l>%,<eff_r>%`.
- **Invariante Bit-Perfect**: `bit_perfect == (vol_l >= 100 && vol_r >= 100 && !mute_l && !mute_r)`.

## Exclusividad Mutua de Modos

Los modos **CD**, **Bluetooth (A2DP `music`)** y **PC Audio** comparten el DAC SMSL SU-1 y nunca corren en paralelo. Las transiciones entre motores (`cdda_engine`, `pc_audio_engine`, `bluealsa-aplay`), `pause_playback()` y `resume_playback()` se serializan con `playback::audio_op_lock()`. Antes de abrir el PCM ALSA en un modo nuevo, siempre se detiene el modo anterior (`stop_playback_inner`/`stop_playback_unsafe` detiene `cdda_stop()` y `pc_audio_stop_session()` y recolecta subprocesos fuera del runtime Tokio con `kill_children_blocking`). PC Audio usa su propio campo interno `pc_status_label` para no sobrescribir `album_artist` ni romper la búsqueda de letras del CD al volver atrás, y `busy_reason_locked()` bloquea PC Audio también mientras `rip.active == true`. Mientras `rip.active == true`, `src/server.rs` bloquea con `HTTP 409 Conflict` los cambios de pista, seek, buffer, interfaz y fuente (`/api/play` con pista/seek, `/api/prev`, `/api/next`, `/api/seek`, `/api/set_buffer`, `/api/select_interface`, `/api/pc_audio/enable`, `/api/bluetooth/enable`, `/api/bluetooth/mode` ≠ `off` y `/api/bluetooth/toggle` desde CD), manteniendo activos `/api/pause`, `/api/resume`, `/api/volume*`, `/api/eject` y `/api/rip/cancel`.
