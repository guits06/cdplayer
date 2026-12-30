# Despliegue y Servicios en Raspberry Pi

Host de producción: `root@192.168.0.212` (Raspberry Pi 3 Model B Rev 1.2, Debian Trixie `arm64`, 4 núcleos Cortex-A53 @ 1200 MHz `performance`).

## Rutas en la Raspberry Pi

| Ruta | Propósito | Protegido |
| --- | --- | --- |
| `/home/guille/cdplayer/` | Fuentes y binario `target/release/cdplayer` | `target/`, `.git/`, `main.log` |
| `/home/guille/panel/` | Fuentes (`fonts/Archivo_*.ttf`) y binario `cdpanel` (`SDL2` KMS/DRM) | **`config.json`** |
| `/opt/bluealsa-5/` | BlueALSA `v5.0.0` (FDK-AAC + SBC, patches en `scripts/`) | Symlink `var/lib/bluealsa -> /var/lib/bluealsa` |
| `/etc/asound.conf` | Softvol `stream_vol` y `bt_vol` -> `plughw:AUDIO` (`resolution 193`, `0.00 dB`) | No borrar |
| `/etc/udev/rules.d/59-cdplayer-no-blkid.rules` | Evita que `blkid` golpee Enhanced CDs | No borrar |
| `/usr/local/bin/bt-codec-switch.sh` | Cambio de códec BlueALSA o rollback a `4.3.1` | — |
| `/usr/local/bin/bt-bench-monitor.sh` | Benchmark Bluetooth sin E/S de disco | — |
| `/usr/share/plymouth/themes/cdplayer/` | Tema Plymouth `cdplayer` (800×480, `boot-config/plymouth/`) | — |
| `/srv/data500gb/` | Montaje NFSv4.2 (`192.168.0.21:/srv/data500gb`, `automount`, `nofail,soft,timeo=30,retrans=2,noatime`) | Datos remotos (no borrar) |

## Servicios `systemd` y Afinidad de CPU

| Servicio | Ejecutable | Afinidad / Prioridad | Notas |
| --- | --- | --- | --- |
| `cdplayer.service` | `/home/guille/cdplayer/target/release/cdplayer` | `CPUAffinity=2 3`, `Nice=-10`, `LimitRTPRIO=99` | Logs en `/home/guille/cdplayer/main.log` |
| `cdpanel.service` | `/home/guille/panel/cdpanel` | `CPUAffinity=1`, `Nice=10` (via `override.conf`) | `SDL_VIDEODRIVER=kmsdrm`, `TTYPath=/dev/tty1`, `After=... plymouth-quit.service`, `ExecStartPre=-/usr/bin/plymouth quit` |
| `bluealsa.service` | `/opt/bluealsa-5/bin/bluealsad` (override) | Default | Debian `4.3.1` intacto en `/usr/bin/` para rollback |
| `plymouth-start.service` / `plymouth-quit.service` | `/usr/sbin/plymouthd` (`cdplayer`) | — | Ver `boot-config/README.md`; sustituye al antiguo `boot-splash*.service` |

Servicios eliminados permanentemente: `cisco-gateway.service`, `cisco-sync.service`, `cisco-dnsmasq.service` (junto con `/home/guille/cdplayer/modules/`, `/home/guille/cdplayer/study_backgrounds/`, `/etc/cdplayer_modules.json` y `/home/guille/panel/panel_plugin.h`).

## Flujo de Compilación Local y Despliegue (Cero Compilación en la Pi)

> **Regla obligatoria**: **Nunca** ejecutes `cargo`, `rustc`, `gcc`, `g++` ni `make` dentro de la Raspberry Pi. Compilar en la tarjeta SD acelera su desgaste y corrupción.

### 1. Sincronización del Sysroot (solo lectura en Pi, primera vez o tras `apt upgrade`)

```bash
./scripts/sync-rpi-sysroot.sh
```

Copia `/lib/aarch64-linux-gnu`, `/usr/lib/aarch64-linux-gnu`, `/usr/lib/gcc/aarch64-linux-gnu/14` y `/usr/include` hacia `/opt/rpi-sysroot` y convierte los symlinks absolutos a relativos.

### 2. Validación y Compilación Cruzada ARM64 Local

```bash
./scripts/build-rpi.sh
```

1. Ejecuta `gcc -Wall -Wextra -fsyntax-only cdda_engine.c` y `cargo test` en host.
2. Compila `cdplayer` y `rpi_audio_receiver` (`--release --target aarch64-unknown-linux-gnu` con `RUSTFLAGS="-C target-cpu=cortex-a53"`, `lto = "thin"`, `codegen-units = 1`, `panic = "abort"`, `strip = true` y `-mcpu=cortex-a53` en C) usando `scripts/rpi-clang.sh` + `llvm-ar` + `lld`.
3. Compila `touch-panel/cdpanel.cpp` -> `touch-panel/cdpanel.arm64` (`-O3 -mcpu=cortex-a53 -Wall -Wextra -std=c++17`) usando `scripts/rpi-clang++.sh` y lo reduce con `llvm-strip`.
4. Verifica con `file` (`ARM aarch64`) y `readelf -V` (`GLIBC_ <= 2.41`, compatible con Debian Trixie de la Pi).

### 3. Despliegue Atómico de Binarios Precompilados

```bash
./scripts/deploy-rpi.sh              # compila en local y despliega
./scripts/deploy-rpi.sh --skip-build # despliega binarios ya compilados
```

Solo sube los binarios reducidos (`cdplayer.new`, `cdpanel.new`), las fuentes de `touch-panel/fonts/` (`/home/guille/panel/fonts/`), activos web estáticos (`index.html`, `app.js`, `style.css`, `visualizer.html`, `rip.html`, `tr.html`) y `docs/`. Realiza parada, sustitución atómica y arranque de `cdplayer.service` y `cdpanel.service` sin tocar `main.log`, `.git/` ni `/home/guille/panel/config.json`.

## Smoke Tests Post-Despliegue

```bash
ssh root@192.168.0.212 '
  systemctl is-active cdplayer.service cdpanel.service bluealsa.service
  curl -sf http://127.0.0.1:8000/api/status | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/lyrics | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/interfaces | python3 -m json.tool
  curl -s -o /dev/null -w "8000=%{http_code}\n" http://127.0.0.1:8000/
  curl -s -o /dev/null -w "8001=%{http_code}\n" http://127.0.0.1:8001/
  ps -eo pid,psr,ni,pcpu,pmem,comm | grep -E "cdpanel|cdplayer|bluealsa"
  tail -n 30 /home/guille/cdplayer/main.log
'
```

## Rollback Bluetooth (`BlueALSA 4.3.1` SBC)

```bash
ssh root@192.168.0.212 '/usr/local/bin/bt-codec-switch.sh rollback-4.3.1'
```

## Reglas de Git

Nunca ejecutar `git commit` ni `git push` sin autorización explícita del usuario.
