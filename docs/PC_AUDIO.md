# PC Audio Nativo (C11 + Protocolo TCP/UDP 4010)

Sistema de transmisión de audio de baja latencia y alta fidelidad desde PCs Linux (PipeWire/PulseAudio) y Windows (WASAPI + VB-Cable) hacia el DAC SMSL SU-1 en la Raspberry Pi.

## Componentes

- `pc_send/pc_protocol.h`: Cabecera compartida del protocolo (`PC_HDR_SIZE = 24`, magia `"PCAU"`, versión `1`), perfiles de códec y utilidades little-endian.
- `pc_audio_engine.c`, `pc_audio_engine.h`, `src/pc_audio_ffi.rs`: Motor receptor nativo C11 compilado dentro de `cdplayer` con kernels AArch64 NEON (`native/arm64/pcm_s24_aarch64.S`, `pcm_s16_aarch64.S`, `gain_q31_aarch64.S`). Abre `hw:AUDIO,0` directamente en `S32_LE` a la frecuencia exacta entrante (`44100`, `48000`, `88200` o `96000 Hz`), con fallback `plughw:AUDIO -> stream_vol -> plughw:Headphones -> default`, compensación de drift y bypass bit-perfect estricto al `100%` sin mute (o atenuación Q31 `sqdmulh` L/R en caso contrario).
- `src/pc_audio.rs`: Servidor de control TCP y discovery UDP en puerto `4010` + compatibilidad manual legacy UDP `3000`/`3001`.
- `pc_send/pc_sender_linux.c`: Emisor daemon para Linux (`install_linux.sh`, `cdplayer-sender.service`).
- `pc_send/pc_sender_windows.c`: Emisor daemon para Windows (`build_windows.bat`, `install_windows.bat`).
- `src/bin/rpi_audio_receiver.rs`: Binario CLI independiente (`--dac`, `--port`).

## Máquina de Estados y Protocolo (`4010`)

1. **Discovery UDP (`4010`)**:
   - PC -> Pi: `PC_AUDIO_DISCOVER_V1`
   - Pi -> PC: `PC_AUDIO_HERE_V1 4010`
2. **Comprobación de ocupación TCP (`4010`)**:
   - PC -> Pi: `CHECK_BUSY\n`
   - Pi -> PC: `0\n` (libre) o `1 No disponible: <motivo>\n` (ocupado: sesión PC activa, cooldown manual, **Bluetooth activo incluso sin móvil conectado** o CD reproduciendo/iniciando).
   - Si no está disponible (`1 ...`), el PC muestra el motivo exacto y reintenta cada `20 s` mientras siga detectando audio.
3. **Reserva de puerto UDP**:
   - PC -> Pi: `REQ_PORT <host> <sample_rate>\n`
   - Pi -> PC: `PORT <udp_port>\n` (rango dinámico `4020..=4050`) o `BUSY No disponible: <motivo>\n` (nunca desactiva Bluetooth ni interrumpe reproducción).
   - Al concederse, limpia `/tmp/current_lyrics.lrc` y detiene CDDA.
   - Si una sesión activa es desplazada desde la Pi (por ejemplo al activar Bluetooth), la Pi envía `UNAVAILABLE No disponible: <motivo>\n` antes de cerrar el socket TCP.
4. **Sondeo de ancho de banda/RTT (UDP)**:
   - 12 paquetes `PC_PKT_PROBE` de `1400` bytes + `PC_PKT_PROBE_END` -> `PC_PKT_PROBE_ACK`.
   - Selecciona el perfil óptimo entre `PC_FMT_PCM24_LE`, `PC_FMT_PCM16_LE` (TPDF dither) o `PC_FMT_ADPCM4`.
   - PC envía `STREAM <rate> <codec> <kbps> <rtt>\n` para actualizar el estado mostrado en la UI (`album_artist` muestra `<host> • <codec> • <rtt>ms`).
5. **Keepalive y liberación**:
   - TCP `PING`/`PONG` cada `2 s` (timeout de `8 s` en la Pi).
   - Tras `60 s` continuos de silencio, el emisor envía `BYE\n` y cierra el socket, dejando el DAC libre al instante.
6. **Activación/desactivación manual HTTP**:
   - `POST /api/pc_audio/enable`: enlaza UDP `3000` (y `PING`/`PONG` legacy en `3001`, compatible con la app Android RTP L24).
   - `POST /api/pc_audio/disable`: aplica un cooldown manual de `30 s` (`pc_manual_block_until`) para evitar reconexión inmediata del PC.

## Pruebas Rápidas

```bash
python3 - <<'EOF'
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(2)
s.sendto(b"PC_AUDIO_DISCOVER_V1", ("192.168.0.212", 4010))
print("UDP:", s.recvfrom(256))
t = socket.create_connection(("192.168.0.212", 4010), timeout=2)
t.sendall(b"CHECK_BUSY\n")
print("TCP CHECK_BUSY:", t.recv(64))
t.close()
EOF
```
