# CD Player — Documentación Técnica

Índice central de arquitectura, hardware, protocolos, UI y despliegue de `cdplayer` en la Raspberry Pi 3 Model B Rev 1.2 (`root@192.168.0.212`).

> **Regla de mantenimiento para IAs y desarrolladores**: Antes de planificar cambios o editar código, lee este índice y los documentos de la tabla inferior que correspondan al área que vas a tocar. Siempre que modifiques arquitectura, rutas HTTP, contratos JSON, servicios `systemd`, configuración de hardware o rutas de despliegue, **actualiza el documento correspondiente en `docs/`** para evitar deriva documental.

## Mapa de Documentación

| Documento | Contenido | Archivos clave |
| --- | --- | --- |
| [ARCHITECTURE.md](./ARCHITECTURE.md) | Backend Rust (`tokio`/`axum`), enlace C vía `build.rs`, puertos `8000`/`8001`, contrato HTTP/JSON, ALSA/SMSL SU-1, volumen L/R e invariante bit-perfect | `src/main.rs`, `src/server.rs`, `src/state.rs`, `src/hardware.rs`, `src/playback.rs`, `index.html`, `app.js`, `visualizer.html` |
| [CDDA_AND_OPTICAL.md](./CDDA_AND_OPTICAL.md) | Unidad `HL-DT-ST DVDRAM GT30N`, puente `Initio 13fd:0840`, prohibiciones SCSI, regla `udev`, ring buffer `7500` sectores, Enhanced CD y MusicBrainz | `cdda_engine.c`, `cdda_engine.h`, `src/cdda_ffi.rs`, `src/cd_monitor.rs`, `src/musicbrainz.rs` |
| [PC_AUDIO.md](./PC_AUDIO.md) | Receptor C11 `pc_audio_engine.c`, protocolo TCP/UDP `4010` auto-connect, códecs `PCM24_LE`/`PCM16_LE`/`ADPCM4`/RTP `3000`, clientes Linux y Windows | `pc_audio_engine.c`, `pc_audio_engine.h`, `src/pc_audio.rs`, `src/pc_audio_ffi.rs`, `pc_send/` |
| [BLUETOOTH_AUDIO_ARCHITECTURE.md](./BLUETOOTH_AUDIO_ARCHITECTURE.md) | BlueALSA `v5.0.0` (`/opt/bluealsa-5`), FDK-AAC + SBC, cuello de botella UART BCM43438 @ `460800` baud, parches Opus/AAC, watchdog D-Bus y rollback a `4.3.1` | `src/bluetooth.rs`, `scripts/bluealsa5-*.patch`, `scripts/bt-codec-switch.sh`, `scripts/bt-bench-monitor.sh` |
| [TOUCH_PANEL_AND_LYRICS.md](./TOUCH_PANEL_AND_LYRICS.md) | Panel táctil nativo C++ SDL2 KMS/DRM ("Contraportada" 800×480), vistas, animaciones y presupuesto CPU/IRQ en Pi 3B, y motor de letras Better Lyrics (Unison + LRCLIB) | `touch-panel/cdpanel.cpp`, `touch-panel/Makefile`, `src/lyrics.rs` |
| [DEPLOYMENT_AND_SERVICES.md](./DEPLOYMENT_AND_SERVICES.md) | Rutas en la Pi, unidades `systemd`, afinidad de CPU, compilación, despliegue seguro, archivos protegidos y pruebas en vivo | `Cargo.toml`, `build.rs`, `boot-config/`, `.agents/skills/rpi-cdplayer-deploy/SKILL.md` |

## Mapa de Carpetas del Repositorio

| Carpeta / Archivo | Estado | Propósito |
| --- | --- | --- |
| `src/` | Activo | Backend Rust (`cdplayer` y CLI `rpi_audio_receiver`) |
| `cdda_engine.c`, `cdda_engine.h` | Activo | Motor nativo C de lectura CDDA bit-perfect y ring buffer RAM (~17.6 MB) |
| `pc_audio_engine.c`, `pc_audio_engine.h` | Activo | Motor nativo C11 receptor de PC Audio ALSA `S32_LE` |
| `pc_send/` | Activo | Protocolo compartido (`pc_protocol.h`) y emisores nativos Linux/Windows |
| `touch-panel/` | Activo | Interfaz táctil nativa C++ (`cdpanel.cpp`, `Makefile`, `cdpanel.service`); desplegado en `/home/guille/panel/` en la Pi |
| `index.html`, `app.js`, `style.css`, `visualizer.html` | Activo | Interfaces web servidas en `:8000` y `:8001` |
| `scripts/` | Activo | Parches de BlueALSA 5.0.0 y utilidades de cambio/benchmark Bluetooth |
| `boot-config/` | Activo | Unidades y scripts de pantalla de arranque (`boot-splash*`) |
| `android_app/` | Activo | Aplicación complementaria Android (emisión RTP legacy UDP `3000`) |
| `docs/` | Activo | Esta documentación técnica viva |
| `.agents/skills/` | Activo | Guías operativas obligatorias para agentes IA |
| `main.py`, `main_legacy.py` | Legacy | **No modificar** salvo petición explícita; mantenidos solo como referencia histórica |

> Nota: El antiguo sistema de módulos/plugins (`modules/`, `src/modules.rs`, `study_mode`, `cisco_voip`, `panel_plugin.h`) fue eliminado por completo tanto en el repositorio como en la Raspberry Pi.
