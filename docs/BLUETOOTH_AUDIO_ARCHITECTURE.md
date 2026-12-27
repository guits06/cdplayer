# Arquitectura de Audio Bluetooth en Raspberry Pi 3B (BlueALSA 5.0.0)

> Índice general: [docs/README.md](./README.md).

Documento técnico con el análisis de códecs, investigación de fuentes primarias, diagnóstico del cuello de botella hardware, migración controlada a **BlueALSA v5.0.0**, comparativa empírica real con **Google Pixel 7** y procedimiento de cambio/rollback.

---

## 1. Resumen Ejecutivo

- **Códec activo por defecto en producción**: **FDK-AAC (44,1 kHz, estéreo, VBR5)** servido por **BlueALSA v5.0.0** instalado en paralelo en `/opt/bluealsa-5` (con **SBC** como respaldo automático).
- **Por qué no Opus como predeterminado en el Pixel 7 de fábrica**: BlueALSA v5.0.0 corrige el bug de bitfield de `v4.3.1` y nuestro parche [bluealsa5-opus-fix.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-opus-fix.patch) corrige un desbordamiento de búfer estéreo en `src/a2dp-opus.c` además de añadir Opus PLC. Aunque el Pixel 7 anuncia Opus (`0x000000E0 / 0x0001 / 0x92`) y acepta `SET_CONFIGURATION`, `DELAY_REPORT` y `OPEN` a 48 kHz, **el firmware stock del Pixel 7 reconfigura automáticamente a AAC (o SBC)** al iniciar la reproducción debido a la política AOSP `persist.bluetooth.opus.enabled` (por defecto `false` fuera de dispositivos autorizados como Pixel Buds o ajuste manual en Opciones de desarrollador).
- **Por qué AAC frente a aptX 44.1 kHz, LDAC y SBC**:
  - **Medición real en UART PL011 (460800 baud)**: AAC consume **`284,0 kbps` (`61,6%`)**, frente a **`425,1 kbps` (`92,3%`)** en SBC y **`447,2 kbps` (`97,0%`)** en aptX 44,1 kHz.
  - **Calidad perceptual**: FDK-AAC VBR5 (~220–256 kbps MDCT psicoacústico) ofrece mejor respuesta de frecuencias altas y menor piso de ruido que SBC 328k, aptX clásico (ADPCM 4 subbandas sin modelo psicoacústico) y LDAC 330k (filtro paso bajo ~15–17 kHz).
  - **Estabilidad y CPU**: `3,69%` de CPU total (`bluealsad` 2,95% + `bluealsa-aplay` 0,74%) y **38,4% de margen libre** en la UART sin RTS/CTS.
  - En la prueba prolongada `aac_30m` (interrumpida a los **518 s / 8 min 38 s** a petición del usuario para no esperar 30 min), se registraron **`Running: true` el 100% del tiempo**, `1` aviso preventivo `Draining ALSA playback PCM to avoid underrun` (en `14:06:49`, coincidiendo con `oe=2`, `0` XRUNs en journald de `cdplayer`) y **7 min 38 s consecutivos con `0` `oe`, `0` `Missing RTP` y `0` errores de decodificación**.
- **Compatibilidad y rollback inmediato**: Debian `bluez-alsa-utils 4.3.1-3` permanece intacto en `/usr/bin/` y [bt-codec-switch.sh](file:///home/guille/Documentos/github/cdplayer/scripts/bt-codec-switch.sh) permite alternar entre `aac`, `opus`, `opus-aac`, `aptx44`, `sbc` y `rollback-4.3.1` en un solo comando.

---

## 2. Investigación de Códecs Disponibles (Fuentes Primarias)

### A. Opus (Android 13+ A2DP Vendor Codec)
- **Identificadores**: Vendor `0x000000E0` (Google), Codec `0x0001`.
- **Capabilities reales del Pixel 7 (`sep6`)**: `[7, 224, 0, 0, 0, 1, 0, 146]`, byte de configuración `146 = 0x92 = 0b100_10_010` (`48000 Hz`, frame `20 ms`, `STEREO`).
- **Bitrate real en AOSP**: En `platform/packages/modules/Bluetooth/system/stack/a2dp/a2dp_vendor_opus.cc:387-405` (`A2DP_VendorGetBitRateOpus`) y `a2dp_vendor_opus_encoder.cc:217-249`, Android fija **256 kbps** estéreo (`128 kbps` mono) para frames de 20 ms y complejidad por defecto `5` (`OPUS_SET_COMPLEXITY(5)`).
- **Gating en AOSP**: En `system/stack/a2dp/a2dp_codec_config.cc:645-670`:
  `bool opus_enabled = osi_property_get_bool("persist.bluetooth.opus.enabled", false);`
  y además exige `bluetooth::audio::a2dp::is_opus_supported()` (AIDL HAL).
- **Bug de BlueALSA `v4.3.1` y fix en `v5.0.0`**:
  - `v4.3.1` (`src/shared/a2dp-codecs.h:697-719`) declaraba `sampling_freq:1` en el bit 5 y `rfa:2` en los bits 6..7, descartando el bit 7 (`0x80`) de `0x92` → error `Opus: No supported sampling frequencies: 0`.
  - `v5.0.0` (commit `f93a6e81`, `src/shared/bluetooth-a2dp.h:724-749`) corrige el campo a `sampling_freq:3` (bits 5..7), por lo que `0x92` se decodifica correctamente como `48000 Hz | 20 ms | STEREO`.
- **Bug crítico detectado en `v5.0.0` `src/a2dp-opus.c` y parcheado localmente**:
  - En `a2dp_opus_dec_thread` (líneas 284 y 298) y `a2dp_opus_enc_thread` (líneas 138–139), faltaba multiplicar por `channels`, reservando la mitad del búfer PCM en estéreo (`960` muestras `int16_t` = `1920` bytes en lugar de `3840` bytes).
  - Además, línea 342 pasaba `ffb_blen_in(&pcm)` (**bytes**, no muestras por canal) como `frame_size` a `opus_decode()`, provocando un desbordamiento de heap garantizado en el primer frame estéreo, y en caso de error ejecutaba `break;` matando el hilo decodificador.
  - Nuestro parche [scripts/bluealsa5-opus-fix.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-opus-fix.patch) corrige ambos cálculos, reserva espacio para el frame máximo RFC 6716 (120 ms @ 48 kHz = 5760 frames/canal), valida paquetes truncados, implementa **Opus PLC** ante paquetes RTP perdidos (máximo 5 frames consecutivos = 100 ms) y recupera ante errores de decodificación sin cerrar el hilo.
- **Resultado empírico con Pixel 7 (traza `btmon`)**:
  - Con `bluealsad` exponiendo únicamente `SBC` y `Opus`, el Pixel 7 **aceptó** `AVDTP SET_CONFIGURATION` (`62 03`), `AVDTP DELAY_REPORT` (`72 0d`) y `AVDTP OPEN` (`82 06`) en `sep6` (`Selected codec: Opus, Rate: 48000 Hz`), realizó consultas `GET_ALL_CAPABILITIES` y SDP `PnP Information (0x1200)` (respuesta `0x1d6b:0x0246`, Linux BlueZ).
  - Sin embargo, al iniciar reproducción (`/api/bluetooth/play`), el Pixel 7 reconfiguró de vuelta a **`SBC 44100 Hz`** (o a **`AAC 44100 Hz`** cuando AAC estaba anunciado), confirmando que el emisor no mantiene Opus activo de fábrica con un receptor no-Pixel-Buds sin desactivar A2DP offload / forzar Opus en Android.

### B. LDAC
- **Estado en BlueALSA `v5.0.0`**: Sí incluye decodificador A2DP Sink nativo (`src/a2dp-ldac.c`, salida `S32_4LE`), condicionado a `ldacBT-dec >= 2.0.0` (`configure.ac:224-230`).
- **AOSP oficial (`libldac`)**: Sony solo publica codificador (`libldacBT_enc` + `libldacBT_abr`, Apache 2.0), no decodificador.
- **`anonymix007/libldacdec`**: Implementación por ingeniería inversa ("stripped down, streaming only ATRAC9") en etapa temprana, **sin archivo `LICENSE` en la raíz del repositorio** y con cabeceras tipo decompilador (`undefined4`). Además, su propio `README.md` exige parchear el kernel Linux (`net/bluetooth/l2cap_sock.c`: `chan->imtu = 0`), cambio que **NO está presente** en Linux `6.18` (línea 1864 sigue siendo `chan->imtu = L2CAP_DEFAULT_MTU;`).
- **Ancho de banda vs UART PL011**:
  - `990 kbps`: requiere `1278,8 kbaud` (`277,5%` de 460800 baud, `138,8%` de 921600 baud) — **inviable**.
  - `660 kbps`: requiere `852,5 kbaud` (`185,0%` de 460800, `92,5%` de 921600 con ventana FIFO de solo `86,8 µs`) — **inviable sin RTS/CTS**.
  - `330 kbps` (`303 kbps` @ 44,1 kHz): `391,6`–`426,3 kbaud` (`85,0`–`92,5%` de 460800). No mejora el margen frente a SBC, aplica un filtro paso bajo agresivo (~15–17 kHz) con calidad inferior a AAC 256 kbps, y Android ABR tiende a intentar negociar 660/990 kbps salvo fijarlo manualmente en Opciones de desarrollador.

### C. AAC (FDK-AAC)
- **Disponibilidad**: `libfdk-aac-dev 2.0.3-1` en Debian Trixie `non-free` (`arm64`), compilado directamente en BlueALSA `v5.0.0` con `--enable-aac` (incluye el fix `6ccf455e` que corrige un `SIGSEGV` por `LIB_INFO` corto en `fdk-aac`).
- **Codificador en Pixel 7**: `system/stack/a2dp/a2dp_aac_encoder.cc:22,349` enlaza directamente Fraunhofer FDK-AAC con modo VBR5 por defecto (capado al máximo calculado por MTU).
- **Ancho de banda real medido**: **`284,0 kbps`** en cable 8N1 (`61,6%` de `460800` baud), ~`218–256 kbps` útiles de audio, `38,2 ms` de latencia de decodificación.
- **Compatibilidad**: Nativa y automática en Google Pixel 7, Android, iOS y macOS.

### D. aptX y aptX HD (`libfreeaptx`)
- **Disponibilidad**: `libfreeaptx-dev 0.2.2-1` en Debian Trixie `main` (`arm64`). BlueALSA `v5.0.0` soporta `--enable-aptx --enable-aptx-hd --with-libfreeaptx`.
- **Sincronización y pérdida de bytes**: `src/codec-aptx.c` invoca `aptx_decode_sync()`, que **sí recupera sincronización automáticamente** detectando patrones de paridad de subbandas y descartando bytes desalineados (un byte perdido no rompe la sincronización de forma permanente).
- **Causa real de los problemas previos**:
  - `aptX @ 48 kHz` (`384 kbps` audio, sin RTP): **`486,5 kbaud`** = **`105,6%`** de `460800` baud → físicamente imposible sin subir el baudrate.
  - `aptX @ 44,1 kHz` (`--a2dp-force-audio-cd`, `352,8 kbps` audio, sin RTP): **`447,0 kbaud` teóricos (`97,0%`)** — medido en vivo en `aptx44_smoke` como **`447,2 kbaud` (`97,0%`)**. Funcionó con **`0` errores en 181 s sin tráfico SSH**, pero deja únicamente **`3,0%` de margen** en la UART (1 ráfaga de `-84` ocurrió en cuanto se abrió SSH tras el test) y usa ADPCM 4-subbandas sin modelo psicoacústico.
  - `aptX HD @ 48 kHz` (`576 kbps` + RTP): **`742,9 kbaud`** (`161,2%` de `460800` baud) → inviable.

### E. LHDC
- **Descartado por incompatibilidad de versión verificada**:
  - En BlueALSA `v5.0.0` (`src/a2dp-lhdc.c:428-445`), el decodificador solo soporta **LHDC v3** (`error("LHDC v5 is not supported yet");`) y requiere la biblioteca propietaria `lhdcBT-dec >= 4.0.2`.
  - El Pixel 7 (`sep7`: `[11, 58, 5, 0, 0, 53, 76, 53, 6, 17, 64, 0]`) anuncia únicamente Vendor `0x0000053A` (Savitech), Codec `0x4C35` = **LHDC v5**.

### F. Otras alternativas descartadas
- **SBC-XQ (Dual Channel 452 kbps)**: requiere `584,0 kbaud` (`126,7%` de `460800` baud) y AOSP stock (`a2dp_sbc.cc:767`) limita `max_bitpool` a `53` Joint Stereo (`328 kbps`).
- **LC3 / Bluetooth LE Audio**: requiere canales isócronos (ISO) y Bluetooth 5.2+; el chip integrado BCM43438 es **Bluetooth 4.1 (`HCI Version: 4.1`)**.

---

## 3. Cuello de Botella Hardware en Raspberry Pi 3B Rev 1.2

Hardware verificado en vivo (`root@192.168.0.212`):
- **SoC / Kernel**: BCM2837, Linux `6.18.34+rpt-rpi-v8` (`aarch64`, `CONFIG_PREEMPT=y`, `HZ=250`), gobernador `performance` (`1200 MHz`), `temp ≈ 57–59 °C`, `throttled=0x20000` (marca histórica desde el arranque; sin limitación activa en este momento).
- **Controlador BT**: Broadcom `BCM43438` por **PL011 UART0** (`3f201000.serial`, `ttyAMA1`, reloj `48 MHz`, FIFO RX de **16 bytes**).
- **Sin control de flujo hardware (RTS/CTS)**: `pinctrl get 14-17,30-33` confirma que los GPIO `30` (`CTS0`) y `31` (`RTS0`) están en modo entrada sin conectar; únicamente `GPIO32/33` (`TXD0/RXD0`) están en `ALT3`.
- **Margen de interrupción FIFO (`UART011_IFLS_RX4_8`)**: En `drivers/tty/serial/amba-pl011.c:128,1966`, el umbral RX por defecto es la mitad del FIFO (8 bytes restantes antes de desbordar).
  - A `460800` baud (error de divisor `-0,080%`, `IBRD=6, FBRD=33`): `1 B = 21,7 µs`, **8 B = `173,6 µs`**, 16 B = `347,2 µs`.
  - A `921600` baud (error `+0,160%`, `IBRD=3, FBRD=16`): `1 B = 10,9 µs`, **8 B = `86,8 µs`**, 16 B = `173,6 µs`. Subir a `921600` reduce a la mitad la tolerancia a latencia de interrupción, provocando picos de overruns `oe` sin RTS/CTS.
  - (`500000` baud tendría `0,000%` de error de divisor, pero `160,0 µs` de margen — menos que `460800` — y requiere verificar soporte en firmware BCM43438).
- **Por qué no se habilita DMA RX en BCM2837**: Aunque el hardware expone `DREQ 12/14` para UART0, `drivers/tty/serial/amba-pl011.c:969` exige `dmaengine_pause()`, operación **no implementada** en `drivers/dma/bcm2835-dma.c` (`device_pause` ausente; solo define `device_tx_status` y `device_terminate_all`).
- **Por qué `smp_affinity` no aísla la IRQ 99 (`uart-pl011`)**: `drivers/irqchip/irq-bcm2836.c:94-114` (`bcm2836_arm_irqchip_spin_gpu_irq`) enruta todas las IRQs de periféricos GPU (`uart-pl011`, `dwc_otg`, `dwc_otg_sim-fiq`, `mmc0`, `vc4`) a través de una única línea compartida rotada entre CPU 0–3. Por eso en `/proc/interrupts` las 4 CPUs muestran contadores prácticamente idénticos y ráfagas de Ethernet (`smsc95xx` vía SSH) o tarjeta SD (`mmc0` vía `journalctl`) retrasan la atención de `uart-pl011` > `173,6 µs`.
- **Contención USB (`dwc_otg`)**: Con `arm_64bit=1` no existe FIQ nativo ARM32, por lo que `dwc_otg_sim-fiq` genera alta carga de interrupciones compartidas con el DAC SMSL SU-1 y Ethernet `smsc95xx`.

### Ancho de banda teórico en UART 8N1 (10 bits/byte + H4 1B + ACL 4B + L2CAP 4B + RTP 12B + MPH 1B)

| Códec | Audio (kbps) | Payload + cabeceras/pkt | Bytes/s cable | Baud mínimo (8N1) | % @ 460800 | % @ 921600 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Opus 48 kHz 20 ms Stereo (Pixel 7) | 256,0 | 640 + 22 B (50 pkt/s) | 33 100 | 331 000 | 71,8% | 35,9% |
| AAC-LC 44,1 kHz 256k (teórico máx.) | 256,0 | 743 + 21 B (43,1 pkt/s) | 32 903 | 329 027 | 71,4% | 35,7% |
| AAC-LC 44,1 kHz (medido real Pixel 7) | ~218–225 | VBR5 LATM + 21 B | 28 399 | 283 990 | **61,6%** | 30,8% |
| SBC 44,1 kHz JS BP=53 (5 f/pkt) | 328,0 | 595 + 22 B (68,9 pkt/s) | 42 515 | 425 152 | 92,3% | 46,1% |
| LDAC 44,1 kHz 303k (6 f/pkt) | 303,0 | 660 + 22 B (57,4 pkt/s) | 39 162 | 391 617 | 85,0% | 42,5% |
| LDAC 48 kHz 330k (6 f/pkt) | 330,0 | 660 + 22 B (62,5 pkt/s) | 42 625 | 426 250 | 92,5% | 46,3% |
| aptX Classic 44,1 kHz (sin RTP) | 352,8 | 660 + 9 B (66,8 pkt/s) | 44 701 | 447 014 | 97,0% | 48,5% |
| aptX Classic 48 kHz (sin RTP) | 384,0 | 660 + 9 B (72,7 pkt/s) | 48 655 | 486 545 | **105,6%** | 52,8% |
| SBC-XQ 44,1 kHz Dual BP=38 | 452,0 | 656 + 22 B (86,1 pkt/s) | 58 398 | 583 980 | **126,7%** | 63,4% |
| aptX HD 48 kHz (con RTP) | 576,0 | 660 + 21 B (109,1 pkt/s) | 74 291 | 742 909 | **161,2%** | 80,6% |
| LDAC 48 kHz 660k (3 f/pkt) | 660,0 | 660 + 22 B (125 pkt/s) | 85 250 | 852 500 | **185,0%** | 92,5% |
| LDAC 96 kHz 990k (2 f/pkt) | 990,0 | 660 + 22 B (187,5 pkt/s) | 127 875 | 1 278 750 | **277,5%** | **138,8%** |

### Taxonomía de las 5 capas de error
1. **Overrun UART (`oe:` en `/proc/tty/driver/ttyAMA`)**: el FIFO PL011 de 16 B se llenó antes de atender la IRQ 99 (> `173,6 µs` a 460800 baud). Causa raíz física.
2. **Error de reensamblado HCI (`Frame reassembly failed (-84/-90)` en `dmesg`)**: consecuencia directa de bytes perdidos por `oe` en la trama H4/ACL.
3. **Pérdida RTP (`Missing RTP packets` en `bluealsad`)**: se descarta un paquete L2CAP/RTP truncado o corrupto.
4. **Error de decodificación (`AAC decode frame error`, `SBC decoding error`, etc.)**: payload incompleto/corrupto que no supera la validación del decodificador; se descarta el frame afectado y se reanuda en el siguiente.
5. **XRUN ALSA (`underrun`/`xrun`/`broken pipe` en `bluealsa-aplay` / `cdplayer`)**: el búfer de salida `bt_vol` (`--pcm-buffer-time=250000 --pcm-period-time=50000`) se queda sin muestras. **En todas nuestras pruebas fue `0`**.

---

## 4. Comparativa Técnica (Calidad Perceptual vs Viabilidad)

| Códec | Calidad perceptual | Eficiencia | Frec. / Prof. | Margen UART @ 460800 | Pixel 7 stock | Decodificador abierto | Integración BlueALSA 5.0 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **Opus 256k** | Máxima (transparente) | Excelente | 48 kHz / 16-bit | 28,2% libre | Bloqueado de fábrica* | Sí (`libopus`) | Sí (con parche local) |
| **FDK-AAC VBR5 (~220–256k)** | Muy alta (casi transparente) | Muy alta | 44,1 kHz / 16-bit | **38,4% libre** | **Sí (automático)** | Sí (`libfdk-aac`, non-free) | **Sí (nativo)** |
| **aptX 44,1 kHz (352,8k)** | Buena (piso de ruido ADPCM mayor) | Media | 44,1 kHz / 16-bit | 3,0% libre (crítico) | Sí (forzando `--a2dp-force-audio-cd`) | Sí (`libfreeaptx`) | Sí |
| **SBC JS BP=53 (328k)** | Media-buena | Baja | 44,1 kHz / 16-bit | 7,7% libre | Sí (fallback universal) | Sí (`libsbc`) | Sí (fallback) |
| **LDAC 330k** | Media (filtro paso bajo ~15–17 kHz) | Baja en 330k | 44,1/48 kHz | 7,5–15% libre | Manual (ABR sube a 660/990) | Inmaduro (`libldacdec`, sin licencia) | Requiere parche kernel MTU |
| **LDAC 660/990k** | Transparente | Media | 48/96 kHz / 24-bit | Inviable (185–277%) | Sí | Inmaduro | Inviable en 460800 |
| **aptX HD (576k)** | Alta | Media | 48 kHz / 24-bit | Inviable (161%) | Sí | Sí (`libfreeaptx`) | Inviable en 460800 |
| **LHDC v5** | Alta | Alta | 48–192 kHz | Depende de bitrate | Solo v5 (`0x4C35`) | No (solo v3 propietario) | Incompatible (v3 ≠ v5) |
| **SBC-XQ (452k)** | Alta | Baja | 44,1 kHz / 16-bit | Inviable (126,7%) | Limitado a BP=53 | Sí (`libsbc`) | Inviable en 460800 |
| **LC3 (LE Audio)** | Alta | Muy alta | 48 kHz | N/A | Sí | Sí (`liblc3`) | Requiere BT 5.2 (no BCM43438) |

*\*El Pixel 7 anuncia Opus y acepta negociación AVDTP, pero el stack Android stock con `persist.bluetooth.opus.enabled=false` reconfigura automáticamente a AAC o SBC al iniciar reproducción.*

---

## 5. Migración Controlada a BlueALSA 5.0.0

### Cambios incompatibles frente a `v4.3.1`
- Binario servidor: `bluealsa` → **`bluealsad`**.
- Herramienta CLI: `bluealsa-cli` → **`bluealsactl`**.
- Política D-Bus: `bluealsa.conf` → **`/etc/dbus-1/system.d/org.bluealsa.conf`**.
- `bluealsa-aplay`: mantiene el nombre, pero **`--profile-a2dp` se elimina** y pasa a **`--profile=A2DP`** (commit `07b59d7f`); `--resampler` por defecto es `none`.
- Flags `-c NAME`: en `v5.0.0` son **aditivos** sobre los códecs por defecto (`SBC`, `AAC`, `Opus`). Para aislar códecs se deben deshabilitar explícitamente con `-c -NOMBRE` (ej. `-c -Opus -c -aptX -c -aptX-HD -c AAC -c SBC`).

### Cambios aplicados en este proyecto
- Instalación aislada de BlueALSA **`v5.0.0-3-g43d417d-dirty`** (commit `43d417d0` con validación de longitud de cabecera RTP `rtp_a2dp_get_payload(rtp_header, len)`, evitando el underflow de `size_t` que provocaba `SIGSEGV` ante tramas corruptas por `oe`) en **`/opt/bluealsa-5`**, aplicando además:
  - [scripts/bluealsa5-opus-fix.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-opus-fix.patch): corrección de heap overflow estéreo en `src/a2dp-opus.c` + Opus PLC.
  - [scripts/bluealsa5-aac-safety.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-aac-safety.patch): corrige `aacDecoder_DecodeFrame()` en `src/a2dp-aac.c` para pasar muestras (`ffb_len_in(&pcm)`) en vez de bytes (`ffb_blen_in(&pcm)`), rebobina el búfer `latm` y activa `AACDEC_INTR` tras pérdidas RTP o errores de decodificación, y valida límites de `info->frameSize`/`info->numChannels` antes de escribir PCM.
  - Debian `bluez-alsa-utils 4.3.1-3` se mantiene intacto en `/usr/bin/`.
- **Producción actual A2DP-only (`bluealsad`)**: `scripts/bt-codec-switch.sh` lanza BlueALSA `v5.0.0` únicamente con `-p a2dp-sink` (sin `-p hfp-hf`, evitando que el Pixel 7 quede en modo HFP sin transporte `MediaTransport1` A2DP). Además, `src/bluetooth.rs` incorpora un watchdog de autorrecuperación A2DP (si lleva `>= 5 s` conectado en modo `music` sin `MediaTransport1`, invoca `ConnectProfile(AUDIO_SOURCE_UUID)` cada `15 s`), mantiene el sondeo D-Bus a `1000 ms` y escalona (`450 ms`) las portadas compactas (`250×250`, limitadas a `32 KB/s` en `cdpanel.cpp`).
- Symlink `/opt/bluealsa-5/var/lib/bluealsa -> /var/lib/bluealsa` para compatibilidad con `ProtectSystem=strict` en `bluealsa.service`.
- Respaldo previo guardado en `/etc/systemd/system/bluealsa.service.d/override.conf.sbc-4.3.1`.
- [src/bluetooth.rs](file:///home/guille/Documentos/github/cdplayer/src/bluetooth.rs):
  - `resolve_bluealsa_aplay()` detecta automáticamente si `override.conf` apunta a `/opt/bluealsa-5/bin/bluealsad` y selecciona `/opt/bluealsa-5/bin/bluealsa-aplay --profile=A2DP`, o hace fallback a `bluealsa-aplay --profile-a2dp` si se revierte a 4.3.1.
  - Watchdog de propietario D-Bus `org.bluealsa` (`GetNameOwner`): si `bluealsad` se reinicia, `cdplayer` detecta el cambio de nombre único y reinicia `bluealsa-aplay` automáticamente para que nunca quede huérfano ni mudo el DAC.
  - `process_cover_art()` ejecuta `nice -n 19 ffmpeg` para evitar que la conversión de carátulas compita con la UART durante cambios de pista.
- Scripts creados:
  - [scripts/bluealsa5-opus-fix.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-opus-fix.patch)
  - [scripts/bluealsa5-aac-safety.patch](file:///home/guille/Documentos/github/cdplayer/scripts/bluealsa5-aac-safety.patch)
  - [scripts/bt-codec-switch.sh](file:///home/guille/Documentos/github/cdplayer/scripts/bt-codec-switch.sh) (instalado en `/usr/local/bin/bt-codec-switch.sh`)
  - [scripts/bt-bench-monitor.sh](file:///home/guille/Documentos/github/cdplayer/scripts/bt-bench-monitor.sh) (instalado en `/usr/local/bin/bt-bench-monitor.sh`)

---

## 6. Resultados Empíricos Reales (Pixel 7 → RPi 3B → SMSL SU-1)

Condiciones comunes: `Raspberry Pi 3B Rev 1.2`, PL011 `460800` baud, gobernador `performance` (`1200 MHz`), `bluealsad` con `--io-rt-priority=50`, `CPUAffinity=2 3`, `Nice=-10`, `bt_vol` (`--pcm-buffer-time=250000 --pcm-period-time=50000`), `vol_l=vol_r=100`, **sin tráfico SSH durante las ventanas de medición**.

### A. Comparativa directa (3 min cada códec)

| Métrica | `aac_smoke` | `aptx44_smoke` | `sbc_smoke` |
| --- | --- | --- | --- |
| Códec negociado | **AAC** (`44100 Hz`, 2 ch, `S16_LE`) | **aptX** (`44100 Hz`, 2 ch, `S16_LE`) | **SBC** (`44100 Hz`, 2 ch, `S16_LE`) |
| Duración / muestras no-running | 180 s (`0/6`) | 181 s (`0/6`) | 181 s (`0/6`) |
| Ancho de banda UART (8N1) | **`284,0 kbps` (`61,6%`)** | `447,2 kbps` (`97,0%`) | `425,1 kbps` (`92,3%`) |
| Paquetes HCI ACL RX | 7 864 (~43,7 pkt/s) | 12 075 (~66,7 pkt/s) | 12 526 (~69,2 pkt/s) |
| UART `oe` delta | 1 (en 13:54:42) | **0** | 1 (en 14:01:39) |
| `dmesg` `-84` delta* | -1 (rotación de anillo) | 0 (ráfaga al abrir SSH en 13:59:48) | -1 (rotación de anillo) |
| `Missing RTP` delta | 1 (`[6088 != 6087]: 1`) | **0** (sin RTP) | 1 (`[7014 != 7011]: 3`) |
| Errores de decodificación | 1 (`Unsupported gain control data`) | **0** | **0** |
| XRUNs ALSA | **0** | **0** | **0** |
| CPU (`bluealsad` / `bluealsa-aplay`) | **2,95% / 0,74%** | 5,24% / 0,93% | 2,26% / 1,75% |
| `Delay` / `ClientDelay` | `38,2 ms` / `156,1 ms` | `0,0 ms` / `168,6 ms` | `0,0 ms` / `162,1 ms` |
| Temperatura / throttled | 58,5 °C / `0x20000` | 58,5 °C / `0x20000` | 58,0 °C / `0x20000` |

*\*En las pruebas de 3 min el script inicial consultaba `dmesg`/`journalctl` dentro del bucle cada 30 s (lo que introducía lecturas a `mmc0` y rotación del anillo de `dmesg`). Ese defecto se corrigió antes de la prueba prolongada `aac_30m`.*

### B. Prueba prolongada AAC (`aac_30m`, solo RAM en el bucle, sin SSH ni I/O a disco)

La ejecución se lanzó para 1800 s, pero se detuvo a los **518 s (8 min 38 s)** a petición del usuario (`"30m no quiero esperar"`):

- **Intervalo**: `2026-12-27 14:05:49` → `14:14:27` (8 muestras de 60 s registradas + verificación final).
- **Códec**: `AAC`, `44100 Hz`, 2 ch, `S16_LE`, `Running: true` en `8/8` muestras y al final.
- **Tasa UART estable**: `280–285 kbps` (`28 065`–`28 553 B/s`, ~**`61,5%`** de `460800` baud).
- **Errores exactos (`journalctl --since`)**:
  - `uart_oe_delta`: **`2`** (ambos en el primer minuto `0..61 s`, `14:06:49`), **`0` en los 7 min 38 s siguientes**.
  - `hci_reassembly_failed`: **`168`** (asociados al evento de `14:06:49`).
  - `missing_rtp`: **`1`** (`Missing RTP packets [3468 != 3465]: 3` en `14:06:49`).
  - `decode_errors`: **`1`** (`AAC decode frame error: Invalid codebook` en `14:06:49`, autorrecuperado de inmediato).
  - `alsa_xruns`: **`0`** en `journalctl -b -u cdplayer`; **`1`** aviso preventivo en `main.log` (`2026-12-27T13:06:49.381836Z`: `bluealsa-aplay: W: Draining ALSA playback PCM to avoid underrun`, coincidiendo con el único evento `oe=2`). Tras finalizar la ventana sin SSH, ocurrió otro aviso idéntico al reconectar SSH (`13:15:56Z`).
- **CPU**: `bluealsad` **`2,85–2,97%`**, `bluealsa-aplay` **`0,70–0,75%`**.
- **Latencia**: `Delay: 38,2 ms`, `ClientDelay: 157,5 ms → 181,7 ms`.
- **Temperatura**: `56,9 °C` estable (`throttled=0x20000`, solo histórico).

---

## 7. Operación, Recompilación y Vuelta Atrás (Rollback)

### Cambiar códec o revertir a SBC / BlueALSA 4.3.1
```bash
# Estado actual, binario activo y PCM negociado
sudo /usr/local/bin/bt-codec-switch.sh status

# Producción actual: FDK-AAC + respaldo automático SBC (BlueALSA 5.0.0)
sudo /usr/local/bin/bt-codec-switch.sh aac

# Alternativa: aptX forzado a 44.1 kHz + respaldo SBC (BlueALSA 5.0.0)
sudo /usr/local/bin/bt-codec-switch.sh aptx44

# Alternativa: Opus + respaldo SBC (si se habilita Opus en Android Developer Options o Linux/PipeWire)
sudo /usr/local/bin/bt-codec-switch.sh opus

# Alternativa: Opus + AAC + SBC (BlueALSA 5.0.0)
sudo /usr/local/bin/bt-codec-switch.sh opus-aac

# Vuelta atrás a SBC en BlueALSA 5.0.0
sudo /usr/local/bin/bt-codec-switch.sh sbc

# Vuelta atrás completa a Debian BlueALSA 4.3.1 + SBC
sudo /usr/local/bin/bt-codec-switch.sh rollback-4.3.1
```

### Recompilación reproducible de BlueALSA `43d417d0` (5.0.0 + fix RTP) en `/opt/bluealsa-5`
```bash
git clone --depth 25 https://github.com/arkq/bluez-alsa.git /tmp/bluez-alsa-build
cd /tmp/bluez-alsa-build
git checkout 43d417d0
git apply /home/guille/cdplayer/scripts/bluealsa5-opus-fix.patch
git apply /home/guille/cdplayer/scripts/bluealsa5-aac-safety.patch
autoreconf --install --force
mkdir build && cd build
../configure \
  --prefix=/opt/bluealsa-5 \
  --enable-opus --enable-aac --enable-aptx --enable-aptx-hd \
  --with-libfreeaptx --enable-msbc --enable-lc3-swb \
  --with-libsamplerate --enable-rfcomm --enable-a2dpconf --enable-hcitop \
  --disable-manpages \
  --with-dbusconfdir=/etc/dbus-1/system.d \
  --with-alsaplugindir=/opt/bluealsa-5/lib/alsa-lib \
  --with-alsaconfdir=/opt/bluealsa-5/share/alsa/alsa.conf.d
make -j4 && make install
mkdir -p /opt/bluealsa-5/var/lib && ln -sfn /var/lib/bluealsa /opt/bluealsa-5/var/lib/bluealsa
systemctl reload dbus
rm -rf /tmp/bluez-alsa-build
```

---

## 8. Fuentes Primarias Consultadas

- **BlueALSA `v5.0.0`** (`github.com/arkq/bluez-alsa`, tag `v5.0.0`, commit `1935d6dcb8975f2d7a51aaafe61538d157224623`): `NEWS.md`, `src/a2dp-opus.c`, `src/a2dp-aac.c`, `src/a2dp-ldac.c`, `src/a2dp-lhdc.c`, `src/a2dp-aptx.c`, `src/codec-aptx.c`, `src/shared/bluetooth-a2dp.h`, `src/rtp.c`, `src/rtp.h`, `utils/aplay/aplay.c`, `misc/systemd/bluealsa.service.in`, commits `f93a6e81`, `07b59d7f`, `6ccf455e`.
- **AOSP Bluetooth (`android.googlesource.com/platform/packages/modules/Bluetooth`)**: `system/stack/a2dp/a2dp_vendor_opus.cc`, `a2dp_vendor_opus_encoder.cc`, `a2dp_vendor_opus_constants.h`, `a2dp_aac_encoder.cc`, `a2dp_sbc.cc`, `a2dp_codec_config.cc`, `system/include/hardware/bt_av.h`.
- **`libldacdec`** (`github.com/anonymix007/libldacdec`, ramas `master` `c90094b15e` y `fixedpoint` `61509f05e9`): `README.md`, `Makefile`, `kernel.patch`, `libldacdec.c`, `libldacBT_dec.h`.
- **Linux Kernel**: `torvalds/linux` `v6.18` `net/bluetooth/l2cap_sock.c:1864`; `raspberrypi/linux` `rpi-6.18.y` `drivers/tty/serial/amba-pl011.c`, `drivers/dma/bcm2835-dma.c`, `drivers/irqchip/irq-bcm2836.c`, `arch/arm/boot/dts/broadcom/bcm283x.dtsi`, `bcm2710-rpi-3-b.dts`.
- **Debian Trixie (`arm64`)**: `bluez-alsa-utils 4.3.1-3`, `libfdk-aac-dev 2.0.3-1`, `libfreeaptx-dev 0.2.2-1`, `libopus-dev 1.5.2-2`, `libsbc-dev 2.1-1`, `liblc3-dev 1.1.3+dfsg-1`, `libspandsp-dev 0.0.6+dfsg-2.2`, `bluez 5.82-1.1+rpt2`.
