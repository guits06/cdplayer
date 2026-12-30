# Motor Óptico CDDA y Restricciones de Hardware

## Hardware Verificado

- Unidad óptica: `HL-DT-ST DVDRAM GT30N` (`/dev/sr0`).
- Puente USB-SATA: `Initio INIC-1618L` (`13fd:0840`).

## Prohibiciones de Hardware (No Negociables)

- **NUNCA enviar SCSI `SET STREAMING (0xB6)` vía `CDROM_SEND_PACKET`**: En `HL-DT-ST DVDRAM GT30N` + `Initio 13fd:0840`, `0xB6` eleva `CURRENT_READ` de `10.0x (1764 KB/s)` a `24.0x (4234 KB/s)` y bloquea el puente USB-SATA (`DID_ERROR host=0x7`, `INQUIRY result too short (5)`) hasta desconectar físicamente los 5 V USB.
- **NUNCA enviar SCSI `START STOP UNIT (0x1B)` ni hacer polling agresivo `GESN (0x4A)`**.
- Usar exclusivamente ioctls estándar Linux: `CDROM_LOCKDOOR (0x5329)`, `CDROM_SELECT_SPEED (0x5322)` y `CDROM_DRIVE_STATUS (0x5326)`.

## Regla `udev` en la Raspberry Pi

Debe permanecer activa `/etc/udev/rules.d/59-cdplayer-no-blkid.rules`:

```udev
SUBSYSTEM=="block", KERNEL=="sr[0-9]*", ENV{UDEV_DISABLE_PERSISTENT_STORAGE_BLKID_FLAG}="1"
```

Evita que `60-persistent-storage.rules` lance `blkid` sobre discos Enhanced CD (provocando lecturas 24x con errores `Sense Key 0x5 ASC=0x64` durante minutos).

## Arquitectura de `cdda_engine.c`

- **Ring buffer en RAM**: `RING_BUFFER_SECTORS = 7500` (~17.6 MB, ~100 s de audio CDDA `44.1 kHz / 16-bit / estéreo`).
- **Histéresis de rellenado (`refill_hold`)**: Como el firmware del `GT30N` fija un mínimo de lectura de `10.0x`, el lector llena el buffer hasta el `85%` y detiene las lecturas hasta bajar al `20%`, permitiendo que el motor baje revoluciones de forma natural.
- En pausa con `>= 10%` en buffer, el hilo lector permanece inactivo.
- Comprobaciones de extracción `is_disc_removed_fd` espaciadas (~5 s en pausa, ~3 s al drenar EOF).
- **Enhanced CD / Mixed-Mode**: Se filtran pistas con `CDROM_DATA_TRACK`. Si hay pistas de datos finales y `CDROMMULTISESSION` (`CDROM_LBA`) confirma `ms.xa_flag != 0 && ms.addr.lba == first_trailing_data_lba && first_trailing_data_lba > 11400`, se restan `11400` sectores al `leadout_lba`. El fallback `cd-info` en `src/cd_monitor.rs` aplica la misma regla.
- **Salida bit-perfect**: `cdda_engine.c` intenta abrir `hw:<card>,0` directamente (por ejemplo `hw:AUDIO,0`) con `snd_pcm_hw_params_set_rate_resample(..., 0)` para omitir `plug` por completo, cayendo a `plughw:<card>` solo si `hw:` falla. Emite PCM 16-bit 44.1 kHz estéreo (alineación MSB exacta `<< 16` en contenedor `S32_LE`) cuando `vol_l >= 100 && vol_r >= 100 && !mute_l && !mute_r`.
- **Tee secuencial de ripeo en una sola pasada (`cdda_play_and_rip`)**: `cdda_engine.c` expone `cdda_play_and_rip(track, seek_sec, alsa_device)`, `cdda_rip_read(out_buf, max_bytes, timeout_ms)`, `cdda_rip_get_error(out_msg, max_len)` y `cdda_rip_stop()`. Al arrancar con ripeo, `rip_ring_reset(..., true)` habilita atómicamente un segundo buffer circular `RipRingBuffer` (`RIP_RING_SECTORS = 2048`, ~4.6 MiB / ~27.3 s, mutex hoja que nunca adquiere otros locks, `not_empty` con `CLOCK_MONOTONIC`) antes de crear los hilos; `reader_thread_func()` lee cada sector de `/dev/sr0` una sola vez (cero *seeks* extra, manteniendo `refill_hold` `85%/20%` silencioso), duplica el lote hacia `rip_ring` y deshabilita `cdda_read_sectors`. Ante error óptico durante ripeo reintenta hasta 8 veces por sector y jamás oculta sectores ilegibles con ceros hacia el FLAC (notifica error explícito `-1` en `rip_ring`).
- **Offset de lectura AccurateRip (`GT30N = +103`)**: según `accuraterip.com/driveoffsets.htm` (`1040` envíos, `100%` de acuerdo), el lector `HL-DT-ST DVDRAM GT30N` tiene corrección de offset de lectura **`+103` muestras** (no `+667`). `src/hardware.rs::detect_drive_read_offset()` lo autodetecta leyendo `/sys/block/<dev>/device/model` (configurable vía `CDPLAYER_DRIVE_OFFSET`), y `src/ripper.rs::plan_track_offset()` lo aplica de forma continua a lo largo del stream sin romper la alineación de `2352 B/sector` (descarta `+103` muestras al inicio de la pista 1 y rellena con `+103` muestras en silencio al final de la última pista, dentro de las `2940` muestras ignoradas por AccurateRip).
- **Decodificación CD-TEXT (`Latin-1` / `Windows-1252` + `UTF-8`)**: `src/cdda_ffi.rs::decode_cdtext_bytes()` conserva UTF-8 válido (japonés/internacional) y convierte a Unicode los bytes ISO-8859-1 / Windows-1252 (charset IEC 61866 `0x00`, habitual en CDs españoles/europeos) tanto en la lectura SCSI nativa como en el fallback `cd-info` de `src/cd_monitor.rs`, evitando `U+FFFD` en títulos como `Cómo no te voy a querer`.
- **Resistencia a errores de API, reanudación de ripeos parciales, estructura Jellyfin (multi-CD + `cover.jpg`) y `rip.log`**: en `src/ripper.rs`, cada pista se reintenta hasta `3` veces (`2 s`, `5 s` de backoff) desde `/dev/shm` ante errores de red, `408`/`429`/`5xx`, cabeceras inválidas o cortes de descarga sin releer el CD; si una pista sigue fallando tras los reintentos, se marca `"error"`, se registra y **continúa ripeando el resto del álbum** (solo errores ópticos o de NFS son fatales). Al iniciar un ripeo (`start_rip_job`), `detect_existing_tracks()` escanea `dest_dir` buscando archivos FLAC ya válidos (`>= 4096 B` + magia `fLaC`, tanto `XX - Título.flac` como `XX.Título.flac`) y **reanuda automáticamente desde la primera pista pendiente** (salvo `overwrite: true` en `rip.html`), aplicando el offset `+103` en `stream_idx == 0` (`plan_track_offset_in_stream`) para conservar alineación bit-perfect AccurateRip al reanudar. Además parsea `x-accuraterip-offset-mode` / `x-accuraterip-pressing-offset`, distingue `"mismatch"` (`AR !` en `cdpanel.cpp`) frente a `"not_found"` (`Lista`) y escribe `rip.log` (`1000:1000`, `0644`) en `dest_dir` al terminar. La salida sigue la convención oficial de Jellyfin Music: `<Artista>/<Álbum>/<XX> - <Título>.flac` (o `<Artista>/<Álbum>/Disc <N>/<XX> - <Título>.flac` en multi-CD, omitiendo `Disc 1` si `1/1`), más `<Artista>/<Álbum>/cover.jpg` (`1000:1000`, `0644`, normalizada a JPEG en la raíz del álbum) y `disc_number`/`disc_total` enviados al VPS y a `rip.log`. Al expulsar o insertar un disco distinto, `clear_disc_state()` / `reset_rip_for_disc_change()` reinician `rip` a `"idle"` (incluso si estaba en `"done"` o `"error"`), y `mark_cancelled`/`fail_rip`/finalización validan `Arc::ptr_eq` sobre `rip_cancel` para que una tarea antigua nunca pise el estado del disco nuevo.
- **Prioridad de tiempo real del hilo de reproducción (`cdda_engine.c`)**: `player_thread_func()` solicita `SCHED_FIFO` prio `40` (como `pc_audio_engine.c`) para que ráfagas de IRQ USB/Ethernet/panel no retrasen la alimentación del DAC; el hilo lector óptico se mantiene en `SCHED_OTHER`. Requiere `LimitRTPRIO>=40` (`cdplayer.service` ya fija `99`); si falla, registra un aviso y continúa con prioridad normal. Pendiente de validar en la Pi con un CD (XRUNs ALSA y `chrt -p`).\n- **Despertar de unidad y pausa durante arranque (`cdda_engine.c`)**: `open_cd_device_with_fallback()` espera hasta `40` intentos (`4.0 s`) si `/dev/sr0` está despertando tras reposo (por ejemplo después de PC Audio), y `cdda_pause()` acepta tanto `state == 1` (`Playing`) como `state == 3` (`Starting`); `player_thread_func()` respeta `pause_requested` al abrir ALSA para no sobrescribir una pausa temprana ni reiniciar desde `0:00`.

## Apertura de Bandeja (`eject`)

- `/etc/sysctl.d/99-cdplayer-cdrom.conf` fija `dev.cdrom.lock = 0` para que el kernel no vuelva a bloquear la puerta al abrir `/dev/sr0`.
- `src/hardware.rs::eject_cd_tray()` espera `80 ms` si estaba reproduciendo (estabilización de `Initio 13fd:0840`), abre `/dev/sr0` con `O_NONBLOCK`, ejecuta `CDROM_LOCKDOOR(0)` + `CDROMEJECT (0x5309)` con hasta 2 intentos, y como respaldo usa exclusivamente `eject -m -r` (sin desmontaje ni `-s` SCSI). `POST /api/eject` espera el resultado y refresca `last_eject_time` al finalizar.

## MusicBrainz y Portadas

- `src/musicbrainz.rs` suma `+150` frames de pre-gap a los offsets y al `leadout_lba`.
- Si el CD no tiene CD-TEXT, `auto_enrich_musicbrainz()` consulta `https://musicbrainz.org/ws/2/discid/-?toc=...&fmt=json&inc=artist-credits+recordings+release-groups`, selecciona el lanzamiento con menor `duration_diff` (`<= max(15, num_tracks * 4)`), rellena **año** (`rel.date` o `release-group.first-release-date`) y **número/total de CD** (si `disc_total > 1`), dispara la descarga de letra en `src/lyrics.rs` y llama a `resolve_album_enrichment()` para obtener portada, año y género.
- `resolve_album_enrichment()` / `resolve_cover_art_url()` evitan bloqueos y timeouts de TLS/HTTP/2 en `coverartarchive.org` probando primero CDNs rápidas con verificación por coincidencia (`score_cover_match`): **Deezer Album Search** (`500×500` + `GET /album/{id}` para `release_date` y género) -> **Deezer Track Search** (`500×500`) -> **iTunes Search API** (`default` y `country=jp`, escalada a `500×500bb`, con `releaseDate` y `primaryGenreName`) -> fallback **Cover Art Archive** (`release` / `release-group`).
- Los discos con CD-TEXT también obtienen portada, año y género (y número de CD vía MusicBrainz si es multi-CD) en segundo plano mediante `enrich_cd_cover_only()` sin sobrescribir sus títulos locales ni el artista. En Bluetooth, `src/state.rs` aísla `bt_cover_url` respecto a `cover_url` del CD (mismo campo JSON `cover_url` en `PlayerStateSnapshot`) para conservar la portada del disco y resolver automáticamente carátulas de YouTube Music cuando AVRCP no envía `ArtUrl`.

## Verificación Rápida

```bash
gcc -Wall -Wextra -fsyntax-only cdda_engine.c
ssh root@192.168.0.212 'udevadm test /sys/block/sr0 2>&1 | grep -E "UDEV_DISABLE_PERSISTENT_STORAGE_BLKID_FLAG|blkid"'
ssh root@192.168.0.212 'dmesg -T | tail -n 25'
```
