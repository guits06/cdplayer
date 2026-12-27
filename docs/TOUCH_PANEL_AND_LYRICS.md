# Panel Táctil "Contraportada" (SDL2 KMS/DRM) y Letras Better Lyrics

## Panel Táctil (`touch-panel/cdpanel.cpp`)

Aplicación nativa C++17 renderizada directamente sobre KMS/DRM (`SDL_VIDEODRIVER=kmsdrm`, `800x480`) y ejecutada por `cdpanel.service` desde `/home/guille/panel/cdpanel`.

### Pantallas y Vistas

- **`SCREEN_PLAYER` ("Contraportada")**:
  - **Paleta dinámica**: extrae colores dominantes/acento en una rejilla `16×16` al cargar la portada (o usa paletas por defecto por modo: CD carmesí/coral, BT cobalto/cian, PC esmeralda/turquesa, Sin disco pizarra-índigo con tarjetas marcadas en color) con crossfade suave (`dt * 4.5`) y degradados verticales acelerados por GPU (textura streaming `1×16`).
  - `V_CD`: portada descargada en un hilo dedicado no bloqueante (`cover_worker_func`, `IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG)`, `libcurl` IPv4 con `CURLOPT_HTTP_VERSION = CURL_HTTP_VERSION_1_1`, `CURLOPT_SSL_EC_CURVES = "X25519:P-256:P-384"`, timeouts `6000 ms / 15000 ms`, corte definitivo de reintentos ante `404`/`410`, backoff exponencial `15s -> 45s -> 120s`, limpieza inmediata al cambiar URL/modo y logs `[Cover]`), lista de 5 pistas centrada en la pista actual (búsqueda por `track_num`), barra de progreso con color de acento dinámico, mini ecualizador de 4 barras en la fila activa, transporte con pulso de acento al reproducir y botonera inferior (`Bluetooth`, `Audio PC`, `Expulsar` con feedback inmediato `"Abriendo…"`). Cuando existe un ripeo activo, finalizado o con error (`rip.active || rip_status == "done"|"error"` en modo CD), muestra una píldora inferior translúcida (`y=438..480`) con barra de progreso y acceso directo (`^ Subir` / toque).
  - `V_CD_LYRICS` / `V_BT_LYRICS`: panel lateral estilo Better Lyrics con degradado derivado de la portada, **relleno karaoke progresivo palabra por palabra** (`<mm:ss.xx>` usando `SDL_RenderSetClipRect` sobre texturas en caché blanca moduladas por color), **ajuste multilínea ilimitado UTF-8/CJK** (`max_w = 412`, nunca recorta ni añade `"…"` a ningún verso), **scroll vertical suave en píxeles** sin solapamiento ni líneas partidas en los bordes, barra lateral de acento del alto completo del verso activo, seek táctil directo sobre la barra de progreso en `V_CD_LYRICS`, badge `SYNC` en la barra lateral izquierda cuando hay timestamps por palabra y **soporte completo de japonés/CJK** mediante `FontPair` por segmento (`DejaVuSans-Bold` + `NotoSansCJK`/`DroidSansFallbackFull`). Tocar portada o área de letra alterna la vista.
  - `V_NODISC`: accesos directos a `Bluetooth`, `Audio PC` y `Abrir bandeja`.
  - `V_LOADING`: textura estática de disco pre-renderizada con indicador orbital ligero de 12 segmentos (`SDL_RenderFillRect`, sin `sqrt` ni rellenos circulares por frame); distingue estado `offline` cuando `cdplayer` no responde.
  - `V_BT`: portada desde `/tmp/current_cover.bmp` cuando AVRCP entrega `ArtUrl` (sondeada cada `500 ms` por `mtime`/`ino`) o mediante el mismo `cover_worker_func` cuando `cover_url` apunta a una CDN remota resuelta por `bt_cover_url` (manteniendo separada la portada del CD), nombre de dispositivo (`bt_device_name` / alias `nasfuruiBT`), mini ecualizador, progreso estabilizado y transporte AVRCP.
  - **Estabilización de tiempo de pista (BT y karaoke)**: `BtPlaybackClock` en `src/state.rs` / `src/bluetooth.rs` mantiene un reloj monotónico continuo disciplinado por `org.bluez.MediaPlayer1.Position` (sondeo a `500 ms` conectado en `music`, banda muerta `±0.50 s`, confirmación de 2 lecturas consecutivas para correcciones hacia atrás, filtro de `None`/`u32::MAX`/posiciones fuera de rango y descarte de `Position` obsoleta tras cambio de pista). En el panel, `ui_clock_pos` aplica un reloj monotónico con aceleración suave y freno a `0.5x` (sin retrocesos en el diente de sierra de `250 ms`).
  - `V_PC`: degradado esmeralda, mini ecualizador y resumen activo enviado por `pc_audio.rs` (`<host> • <codec> • <rtt>ms`).
- **`SCREEN_DAC`** ("Contraportada"): panel izquierdo oscuro (`UI_INK`) con dispositivo, estado y descripción; columna derecha (`UI_PAPER`) con tabla de 6 filas (`Salida`, `Fuente`, `Formato`, `Máximo`, `Frecuencias`, `Kernel`) leídas de `/proc/asound/cards` y `stream0` (refresco `1000 ms`) y botones `Volumen` / `Reproductor`.
- **`SCREEN_VOLUME`** ("Contraportada"): barras verticales planas L/R (`192×316`, `VOL_Y=72`, acento dinámico) con botones `Silenciar L/R`, tabla derecha (`Estado`, `Balance`), `Restaurar 100 %`, `Silenciar ambos` y navegación `Ficha DAC` / `Reproductor`. Sin bucles de esquinas redondeadas ni círculos por software.
- **`SCREEN_RIP`** ("Contraportada", swipe hacia arriba desde `V_CD` cuando hay ripeo activo/terminado/error): panel izquierdo con degradado dinámico, barra superior `v Volver al CD`, miniatura de portada, cabecera de álbum/artista y pastilla de fase (`RIPEANDO 2.0x` / `CODIFICANDO FLAC -8` / `VERIFICANDO` / `COMPLETADO` / `ERROR`), progreso total del disco con porcentaje hero, ETA, tamaño escrito/estimado, barra plana y matriz visual por pista (`verified` verde, `done` acento suave, `active` pulsante, `error` rojo, `pending` tenue), tarjeta de pista actual con barra y fase detallada, y pie con ruta destino NFS. Panel derecho `UI_PAPER` con 6 filas (`Velocidad`, `Formato`, `VPS`, `Integridad`, `AccurateRip`, `Guardado`), mini barra de `Buffer óptico`, y botones `Cancelar` (confirmación en 2 toques -> `POST /api/rip/cancel`) / `Cerrar` (`POST /api/rip/dismiss`) y `Volver al CD`. Soporta renderizado offline headless con `SDL_VIDEODRIVER=dummy cdpanel --preview-rip <out.bmp>` y `--preview-cd-rip <out.bmp>`.

### Interacción Táctil vs Gestos

- `SDL_HINT_TOUCH_MOUSE_EVENTS=0` y `SDL_HINT_MOUSE_TOUCH_EVENTS=0` + filtrado de `SDL_TOUCH_MOUSEID` para evitar eventos duplicados del controlador `wch.cn USB2IIC_CTP_CONTROL` (`event0` + `mouse0`).
- Despacho HTTP inmediato con `std::condition_variable` (`< 5 ms` en lugar de esperar el ciclo de `250 ms`).
- Deslizamiento horizontal (`|dx| > 50`, `|dx| > |dy| * 1.3`, `< 700 ms`) cicla con transición deslizante (`280 ms` ease-out) entre `SCREEN_PLAYER` -> `SCREEN_DAC` -> `SCREEN_VOLUME`.
- Deslizamiento vertical (`|dy| > 50`, `|dy| > |dx| * 1.3`, `< 700 ms`): swipe hacia arriba (`dy < 0`) desde `SCREEN_PLAYER` abre `SCREEN_RIP` cuando hay ripeo activo/terminado/error (`can_open_rip`), y swipe hacia abajo (`dy > 0`) desde `SCREEN_RIP` regresa a `SCREEN_PLAYER`. (Teclado: `↑`/`W` y `↓`/`S`.)
- En `SCREEN_PLAYER`, las pulsaciones (`g_hits`) se ejecutan al soltar el dedo (`UP`) comprobando `touch_down` o `touch_up` únicamente si el gesto no fue un swipe.
- En `SCREEN_VOLUME`, el arrastre de las barras L/R responde inmediatamente en `DOWN` + `MOTION`.

### Presupuesto de CPU/GPU en Raspberry Pi 3B

El controlador `vc4` KMS/DRM (`IRQ 52/75/84`) comparte la interrupción `ARMCTRL` con `uart-pl011` (`IRQ 99`, Bluetooth) y `dwc_otg` (`IRQ 51/74`, USB DAC + Ethernet). Para evitar cualquier interferencia:

- `/etc/systemd/system/cdpanel.service.d/override.conf` fija `CPUAffinity=1` y `Nice=10`.
- Pacing de frames adaptativo y protección de UART Bluetooth:
  - En CD / PC / reposo: `33 ms` (`30 FPS`) durante karaoke/transiciones/`V_LOADING`/crossfade/arrastre; `50 ms` (`20 FPS`) reproduciendo; `100 ms` (`10 FPS`) en reposo.
  - En Bluetooth activo: `40 ms` (`25 FPS`) en transiciones/word-sync/scroll; `66 ms` (`15 FPS`) en letra line-sync; `100 ms` (`10 FPS`) en `V_BT`/pausa.
- Degradado vertical cacheado (`g_grad_tex` solo ejecuta `SDL_UpdateTexture` cuando cambian `top`/`bot`), portadas compactas en Bluetooth (`250×250` escalonadas `450 ms` tras letras y limitadas a `32 KB/s` en `libcurl` para no saturar `smsc95xx`/`dwc_otg` frente a `uart-pl011`).
- Caché unificada de texturas en blanco (`g_text_cache`, máx. `320` entradas) moduladas con `SDL_SetTextureColorMod` y `SDL_SetTextureAlphaMod` (sin re-rasterizar fuentes durante crossfades ni karaoke).
- `stat("/tmp/current_lyrics.lrc")` limitado a cada `400 ms` (detectando cambios por `mtime`, `ino` y `size`).
- `detect_connected_dac()` limitado a cada `1000 ms`.

## Motor de Letras Better Lyrics (`src/lyrics.rs`)

Implementa en Rust nativo la cadena pública sin Turnstile/CAPTCHA del ecosistema [better-lyrics/better-lyrics](https://github.com/better-lyrics/better-lyrics):

1. **Better Lyrics Unison** (`GET https://unison.betterlyrics.org/lyrics?song=...&artist=...`): soporta `format` `ttml` (parseo de `<body...>...</body>`, preservación de timestamps palabra/sílaba `<span begin="..." end="...">` como Enhanced LRC `[mm:ss.xx]<mm:ss.xx>palabra...<end>`, normalización de los 214 radicales Kangxi `U+2F00..U+2FD5` a ideogramas CJK canónicos para evitar glifos vacíos en japonés, eliminación de `ttm:role="x-bg"` y decodificación de entidades XML), `lrc` y `plain`.
2. **LRCLIB** (`GET https://lrclib.net/api/get` con `album`/`duration` -> bare -> `GET /api/search`): prioriza `hasWordSync: true` + YAML `lyricsfile` (`parse_lrclib_lyricsfile`, origen `"LRCLib (Word-Sync)"`) con marcas por palabra al milisegundo y espaciado inteligente CJK (sin insertar espacios entre kanji/hiragana/katakana), cayendo a `syncedLyrics` (preservando `<mm:ss.xx>` si existen).
3. **Reintento con título/artista limpio**: elimina sufijos como `(Remastered 2011)`, `- 2009 Remaster`, `(feat. ...)`, etc. si la búsqueda exacta no devolvió letra sincronizada por palabra.
4. **Fallback**: línea sincronizada -> instrumental -> letra plana de Unison/LRCLIB con timestamps estimados (`# status: plain`).

### Archivo y API

- Archivo compartido: `/tmp/current_lyrics.lrc` (escritura atómica vía `.tmp` + `rename`, creando nuevo inodo en cada cambio):
  - `# status: loading` mientras consulta la red.
  - `# source: <proveedor>` y `# wordsync: 1` (cuando incluye marcas palabra por palabra), seguido de líneas Enhanced LRC `[mm:ss.xx]<mm:ss.xx>palabra...` o LRC estándar.
  - `# status: plain` cuando solo existen letras sin sincronizar.
  - Eliminado al detener, expulsar, desconectar Bluetooth o activar PC Audio.
- Endpoint de inspección: `GET /api/lyrics` (`status`, `source`, `synced`, `word_synced`, `artist`, `title`, `album`, `line_count`, `lrc`).
- Caché acotada en RAM (`128` entradas; TTL negativo de `10 min`).
- Disparadores automáticos:
  - Inicio/cambio de pista CD (`src/playback.rs`).
  - Resolución automática de metadatos MusicBrainz (`src/cd_monitor.rs`).
  - Cambio manual de edición/metadatos (`POST /api/set_release` en `src/server.rs`).
  - Cambio de pista Bluetooth AVRCP (`src/bluetooth.rs`).

## Compilación Cruzada Local y Despliegue del Panel

No se compila nunca en la Raspberry Pi. Usa el flujo local ARM64:

```bash
./scripts/build-rpi.sh     # genera touch-panel/cdpanel.arm64 (0 warnings, GLIBC <= 2.41)
./scripts/deploy-rpi.sh --skip-build
```

**Nunca** sobrescribas `/home/guille/panel/config.json`.
