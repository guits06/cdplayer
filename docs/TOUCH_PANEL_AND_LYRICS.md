# Panel Táctil "Contraportada" (SDL2 KMS/DRM) y Letras Better Lyrics

## Panel Táctil (`touch-panel/cdpanel.cpp`)

Aplicación nativa C++17 renderizada directamente sobre KMS/DRM (`SDL_VIDEODRIVER=kmsdrm`, `800x480`) y ejecutada por `cdpanel.service` desde `/home/guille/panel/cdpanel`. Selecciona explícitamente el modo `800×480` mediante `SDL_GetDisplayMode(0, ...)` (evitando el fallback a `1024×768` en paneles HDMI sin EDID), crea la ventana con `SDL_WINDOW_OPENGL` (ES 2.0) para evitar `SDL_RecreateWindow()` y el aviso `Could not restore CRTC`, aplica `SDL_RenderSetLogicalSize(800, 480)` solo si la salida difiere, y captura `SIGTERM`/`SIGINT` para cerrar con `SDL_Quit()`.

### Pantallas y Vistas

- **`SCREEN_PLAYER` ("Contraportada")**:
  - **Paleta dinámica**: extrae colores dominantes/acento en una rejilla `16×16` al cargar la portada (o usa paletas por defecto por modo: CD carmesí/coral, BT cobalto/cian, PC esmeralda/turquesa, Sin disco pizarra-índigo con tarjetas marcadas en color) con crossfade suave (`dt * 4.5`) y degradados verticales acelerados por GPU (textura streaming `1×16`).
  - `V_CD`: portada descargada en un hilo dedicado no bloqueante (`cover_worker_func`, `IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG)`, `libcurl` IPv4 con `CURLOPT_HTTP_VERSION = CURL_HTTP_VERSION_1_1`, `CURLOPT_SSL_EC_CURVES = "X25519:P-256:P-384"`, timeouts `6000 ms / 15000 ms`, corte definitivo de reintentos ante `404`/`410`, backoff exponencial `15s -> 45s -> 120s`, limpieza inmediata al cambiar URL/modo y logs `[Cover]`), lista de 5 pistas centrada en la pista actual (búsqueda por `track_num`), barra de progreso con color de acento dinámico, mini ecualizador de 4 barras en la fila activa, transporte con pulso de acento al reproducir y botonera inferior (`Bluetooth`, `Audio PC`, `Expulsar` con feedback inmediato `"Abriendo…"`). Cuando existe un ripeo activo, finalizado o con error (`rip.active || rip_status == "done"|"error"` en modo CD), muestra una píldora inferior translúcida (`y=438..480`) con barra de progreso y acceso directo (`^ Subir` / toque).
  - `V_CD_LYRICS` / `V_BT_LYRICS`: panel lateral estilo Better Lyrics con degradado derivado de la portada, **relleno karaoke progresivo palabra por palabra** solo cuando existen marcas `<mm:ss.xx>` (`# wordsync: 1`, insignia `SYNC`, usando `SDL_RenderSetClipRect` sobre texturas en caché blanca moduladas por color); cuando no hay sync palabra a palabra (line-sync o texto plano), **todo el verso activo se ilumina a la vez** (y en CD la tasa baja a `20 FPS` una vez asentado el scroll). **Ajuste multilínea ilimitado UTF-8/CJK** (`max_w = 412`, nunca recorta ni añade `"…"` a ningún verso), **scroll vertical suave en píxeles** sin solapamiento ni líneas partidas en los bordes, barra lateral de acento del alto completo del verso activo, seek táctil directo sobre la barra de progreso en `V_CD_LYRICS`, badges `ES` / `SYNC` y pistas discretas de gestos en la columna izquierda (`Doble toque: traducir`, `Mantén un verso: editar`, `Desliza: tamaño`), y **soporte completo de japonés/CJK** mediante `FontPair` por segmento (`DejaVuSans-Bold` + `NotoSansCJK`/`DroidSansFallbackFull`). Tocar la portada abre las letras; dentro de la letra, el toque simple ya **no** cierra la vista (se vuelve con `Ver pistas` / `Ocultar letra`): **doble toque** activa/oculta la traducción progresiva al español (`POST /api/lyrics/translate`, agrandando el `# romaji:` y mostrando `# tr:` en español debajo), **mantener pulsado un verso (`650 ms`)** abre el modal `Editar traducción` (`Cerrar` / `Quitar` / `Retraducir` + URL `/tr.html` para escribir una traducción manual desde móvil/PC; teclado: `E`, `ESC`), **swipe arriba** reduce el tamaño de letra (`XS..XL`) y **swipe abajo** lo agranda (teclado: `T`, `-`, `+`/`=`).
  - `V_NODISC`: accesos directos a `Bluetooth`, `Audio PC` y `Abrir bandeja`.
  - `V_LOADING`: textura estática de disco pre-renderizada con indicador orbital ligero de 12 segmentos (`SDL_RenderFillRect`, sin `sqrt` ni rellenos circulares por frame); distingue estado `offline` cuando `cdplayer` no responde.
  - `V_BT`: portada desde `/tmp/current_cover.bmp` cuando AVRCP entrega `ArtUrl` (sondeada cada `500 ms` por `mtime`/`ino`) o mediante el mismo `cover_worker_func` cuando `cover_url` apunta a una CDN remota resuelta por `bt_cover_url` (manteniendo separada la portada del CD), nombre de dispositivo (`bt_device_name` / alias `nasfuruiBT`), mini ecualizador, progreso estabilizado y transporte AVRCP.
  - **Estabilización de tiempo de pista (BT y karaoke)**: `BtPlaybackClock` en `src/state.rs` / `src/bluetooth.rs` mantiene un reloj monotónico continuo disciplinado por `org.bluez.MediaPlayer1.Position` (sondeo a `500 ms` conectado en `music`, banda muerta `±0.50 s`, confirmación de 2 lecturas consecutivas para correcciones hacia atrás, filtro de `None`/`u32::MAX`/posiciones fuera de rango y descarte de `Position` obsoleta tras cambio de pista). En el panel, `ui_clock_pos` aplica un reloj monotónico con aceleración suave y freno a `0.5x` (sin retrocesos en el diente de sierra de `250 ms`).
  - `V_PC`: degradado esmeralda, mini ecualizador y resumen activo enviado por `pc_audio.rs` (`<host> • <codec> • <rtt>ms`).
- **`SCREEN_DAC`** ("Contraportada"): panel izquierdo oscuro (`UI_INK`) con dispositivo, estado y descripción; columna derecha (`UI_PAPER`) con tabla de 6 filas (`Salida`, `Fuente`, `Formato`, `Máximo`, `Frecuencias`, `Kernel`) leídas de `/proc/asound/cards` y `stream0` (refresco `1000 ms`) y botones `Volumen` / `Reproductor`.
- **`SCREEN_VOLUME`** ("Contraportada"): barras verticales planas L/R (`192×316`, `VOL_Y=72`, acento dinámico) con botones `Silenciar L/R`, tabla derecha (`Estado`, `Balance`), `Restaurar 100 %`, `Silenciar ambos` y navegación `Ficha DAC` / `Reproductor`. Sin bucles de esquinas redondeadas ni círculos por software.
- **`SCREEN_RIP`** ("Contraportada", se abre automáticamente cuando `rip.active` pasa de `false -> true` — tanto desde los modales como desde `rip.html` — y también mediante swipe hacia arriba desde `V_CD` cuando hay ripeo activo/terminado/error): panel izquierdo oscuro (`lerp_color(bg_deep, UI_INK, 0.55)`) con miniatura de portada, álbum/artista, porcentaje hero (`Archivo 60 pt`), ETA en minutos, barra segmentada por pista, pista en reproducción (`" · bloqueo ripeo"` mientras ripea) y controles de transporte (`A_PLAY` siempre activo; `A_PREV`/`A_NEXT` atenuados y bloqueados durante `rip.active`). Panel derecho `UI_PAPER` con estado general, lista deslizable de 5 pistas (progreso en la pista en copia, `Lista`/`Error`; `A_TRACK` bloqueado mientras `rip.active`), acceso `Desliza hacia arriba: detalles` y botones `Cancelar` (confirmación en 2 toques -> `POST /api/rip/cancel`) / `Cerrar` (`POST /api/rip/dismiss`) y `Volver al CD`. Mientras `rip.active` es `true`, `V_CD` y `V_CD_LYRICS` también atenúan y bloquean `Prev`/`Next`, `A_TRACK`, `A_SEEK`, `Bluetooth` y `Audio PC`. Un segundo swipe hacia arriba (o tocar el pie) abre la hoja de detalles técnicos `g_rip_details` en rejilla `2×4` (`Velocidad`, `Tamaño`, `Formato`, `Espacio libre`, `Integridad`, `AccurateRip`, `VPS`, `Buffer óptico` y `Destino`/`Error`). Tipografía principal: `Archivo_500Medium.ttf` y `Archivo_800ExtraBold.ttf` (`touch-panel/fonts/` -> `/home/guille/panel/fonts/`, fallback a `DejaVuSans-Bold`).
- **Pulsación larga en Pausa/Play (`750 ms`) y 3 popups de ripeo (`draw_rip_modal`)**: mantener pulsado `A_PLAY` en `V_CD`/`V_CD_LYRICS` (barra blanca de carga superior; consume el evento `UP` para no pausar) abre la secuencia: (1) `¿Desea copiar el disco?` (`NO` / `SÍ`) -> (2) `¿Quieres mantener estos metadatos?` (`NO · Editar en web` / `SÍ · Empezar`) -> (3) URL del editor web `rip.html` (`POST /api/rip/prepare`, `http://192.168.0.212:8000/rip.html`). Se cierra automáticamente cuando `rip.active` pasa a `true` o si se expulsa el disco. (Teclado: `R` abre popup, `ESC` cierra modal antes de salir.) Soporta renderizado offline headless con `SDL_VIDEODRIVER=dummy cdpanel --preview-rip|--preview-rip-details|--preview-cd-rip|--preview-lyrics-romaji|--preview-lyrics-es|--preview-lyrics-line|--preview-rip-modal1|--preview-rip-modal2|--preview-rip-modal3|--preview-tr-modal <out.bmp>` (con modificadores opcionales `--preview-no-cover`, `--preview-light-cover`, `--preview-long-title`).

### Interacción Táctil vs Gestos

- `SDL_HINT_TOUCH_MOUSE_EVENTS=0` y `SDL_HINT_MOUSE_TOUCH_EVENTS=0` + filtrado de `SDL_TOUCH_MOUSEID` para evitar eventos duplicados del controlador `wch.cn USB2IIC_CTP_CONTROL` (`event0` + `mouse0`).
- Despacho HTTP inmediato con `std::condition_variable` (`< 5 ms` en lugar de esperar el ciclo de `250 ms`).
- Deslizamiento horizontal (`|dx| > 50`, `|dx| > |dy| * 1.3`, `< 700 ms`) cicla con transición deslizante (`280 ms` ease-out) entre `SCREEN_PLAYER` -> `SCREEN_DAC` -> `SCREEN_VOLUME`.
- Deslizamiento vertical (`|dy| > 50`, `|dy| > |dx| * 1.3`, `< 700 ms`): sobre el panel de letras (`x >= 320` en `V_CD_LYRICS`/`V_BT_LYRICS`), swipe arriba reduce el tamaño de la fuente (`XS..XL`) y swipe abajo la agranda. Fuera del panel de letras, swipe hacia arriba (`dy < 0`) desde `SCREEN_PLAYER` abre `SCREEN_RIP` cuando hay ripeo activo/terminado/error (`can_open_rip`); un segundo swipe hacia arriba dentro de `SCREEN_RIP` abre la hoja de detalles (`g_rip_details`), y swipe hacia abajo (`dy > 0`) cierra primero los detalles y luego vuelve a `SCREEN_PLAYER`. (Teclado: `↑`/`W` y `↓`/`S`.)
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
  - `# romaji: <lectura hepburn>` inmediatamente debajo de cada línea con japonés (generado mediante `POST https://cdplayer-api.nasfurui.es/api/romanize`, configurable con `CDPLAYER_API_URL`, timeout `3500 ms` y fallback silencioso al LRC original; omitido si no hay líneas japonesas). `lyrics_panel` lo renderiza en pequeño (`rom`) — o agrandado (`rom_lg`) cuando está activa la traducción al español — justo debajo del verso principal tanto en el verso activo como en los adyacentes.
  - `# tr_status: loading|ready` y `# tr: <traducción al español>` bajo demanda (`POST /api/lyrics/translate` -> `POST https://cdplayer-api.nasfurui.es/api/translate`, respaldado por `llama-translate` `gemma-3-4b-it-Q4_K_M.gguf` con caché versionada `llm-v1` y fallback silencioso a LibreTranslate). Envía lotes contiguos de `5` líneas en el orden natural de la canción (`source: "auto"`, sin separar japonés e inglés) priorizando desde `start_time`, con `artist`, `title`, hasta `2` líneas vecinas antes y después en `context_lines`, y `TRANSLATE_TIMEOUT = 150 s` (bajo el límite `180 s` de Nginx). Saneamiento multilínea (`sanitize_single_line_translation` + `normalize_llm_batch_translations`): evita saltos de línea incrustados en `# tr:` y recupera bloques de `N` líneas devueltos duplicados idénticamente por el LLM repartiéndolos `1:1`. `lyrics_panel` muestra el español en `tr` justo debajo del `# romaji:` (o debajo del verso original si no es japonés).
  - **Overrides manuales por verso (`lyrics_tr_overrides.json`, configurable con `CDPLAYER_TR_OVERRIDES_PATH`)**: clave `song_key||orig_line` (valor `""` oculta explícitamente la traducción; ausente usa la API). Escritura atómica `.tmp` (`0644`, `1000:1000`). Las líneas con override local no se reenvían a la API y se respetan al recargar la canción. El editor web `tr.html` (`http://<ip>:8000/tr.html`) permite escribir una traducción manual, quitarla o retraducir solo ese verso (`force_refresh: true`, reenviando best-effort `POST /api/translate/override` al VPS).
  - `# status: plain` cuando solo existen letras sin sincronizar.
  - Eliminado al detener, expulsar, desconectar Bluetooth o activar PC Audio.
- Endpoints de inspección y edición:
  - `GET /api/lyrics` (`status`, `source`, `synced`, `word_synced`, `artist`, `title`, `album`, `line_count`, `lrc`).
  - `GET /api/lyrics/edit` (estado del verso seleccionado en `/tr.html`, `editor_url` y lista completa `lines`).
  - `POST /api/lyrics/edit/prepare` (`line_index`, `line_text` — prepara el borrador desde el panel táctil).
  - `POST /api/lyrics/override` (`line_text`, `translation` — guarda/limpia el override local, actualiza `/tmp/current_lyrics.lrc` al instante y notifica best-effort al VPS).
  - `POST /api/lyrics/retranslate_line` (`line_index`, `line_text` — elimina el override y solicita retraducción individual con `force_refresh: true` y hasta `2` líneas de contexto).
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
