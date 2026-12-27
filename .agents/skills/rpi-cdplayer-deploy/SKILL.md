---
name: rpi-cdplayer-deploy
description: >-
  Builds, validates, deploys, restarts, and smoke-tests the cdplayer Rust/C backend
  and native C++ touch panel on the Raspberry Pi (root@192.168.0.212). Use this
  skill whenever compiling, copying code to the Pi, restarting cdplayer.service
  or cdpanel.service, checking deployment logs, or verifying live HTTP endpoints.
---

# Raspberry Pi `cdplayer` & `cdpanel` Deploy & Verification

Target host: `root@192.168.0.212`
Backend directory: `/home/guille/cdplayer` (`cdplayer.service`, logs to `/home/guille/cdplayer/main.log`, `CPUAffinity=2 3`, `Nice=-10`, `LimitRTPRIO=99`).
Touch panel directory: `/home/guille/panel` (`cdpanel.service`, `SDL_VIDEODRIVER=kmsdrm`, `CPUAffinity=1`, `Nice=10`).
Reference doc: [docs/DEPLOYMENT_AND_SERVICES.md](../../../docs/DEPLOYMENT_AND_SERVICES.md).

## Workflow (Local Cross-Compile Only — ZERO Compilation on Pi SD)

> **MANDATORY**: Never run `cargo`, `rustc`, `gcc`, `g++`, or `make` on the Raspberry Pi. Compiling on the SD card wears/corrupts it quickly. All ARM64 binaries are compiled locally using `clang`/`lld` against the read-only Pi sysroot at `/opt/rpi-sysroot` and verified against Debian Trixie `GLIBC <= 2.41`.

### 1. First-Time / After-APT Sysroot Sync (Read-Only on Pi)
```bash
./scripts/sync-rpi-sysroot.sh
```
Reads `/lib/aarch64-linux-gnu`, `/usr/lib/aarch64-linux-gnu`, `/usr/lib/gcc/aarch64-linux-gnu/14`, and `/usr/include` into `/opt/rpi-sysroot` and converts absolute symlinks to relative ones.

### 2. Local Validation & ARM64 Cross-Compilation
```bash
./scripts/build-rpi.sh
```
This script:
1. Runs `gcc -Wall -Wextra -fsyntax-only cdda_engine.c` and host `cargo test`.
2. Cross-compiles `cdplayer` and `rpi_audio_receiver` (`--release --target aarch64-unknown-linux-gnu`) using `scripts/rpi-clang.sh` + `llvm-ar` + `lld`, and strips with `llvm-strip`.
3. Cross-compiles `touch-panel/cdpanel.cpp` -> `touch-panel/cdpanel.arm64` (`-O3 -Wall -Wextra -std=c++17`) using `scripts/rpi-clang++.sh` and strips with `llvm-strip`.
4. Verifies `file` (`ARM aarch64`) and `readelf -V` (max `GLIBC_ <= 2.41`).

Expect exit code `0` and zero code warnings.

### 3. Deploy Pre-Built Binaries (Atomic Swap)
```bash
./scripts/deploy-rpi.sh          # builds locally and deploys
./scripts/deploy-rpi.sh --skip-build  # deploys already-built binaries
```
Copies only stripped binaries (`cdplayer.new`, `cdpanel.new`), static web assets (`index.html`, `app.js`, `style.css`, `visualizer.html`), and `docs/`, then atomically stops/swaps/starts `cdplayer.service` and `cdpanel.service`. Never overwrites `main.log`, `.git/`, or `/home/guille/panel/config.json`.

### 5. Live Smoke Tests
Note: `jq` is not installed on the Pi — format JSON with `python3 -m json.tool`.
```bash
ssh root@192.168.0.212 '
  curl -sf http://127.0.0.1:8000/api/status | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/lyrics | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/interfaces | python3 -m json.tool
  curl -s -o /dev/null -w "8000=%{http_code}\n" http://127.0.0.1:8000/
  curl -s -o /dev/null -w "8001=%{http_code}\n" http://127.0.0.1:8001/
  ps -eo pid,psr,ni,pcpu,pmem,comm | grep -E "cdpanel|cdplayer|bluealsa"
  tail -n 30 /home/guille/cdplayer/main.log
  journalctl -u cdpanel -n 20 --no-pager
'
```
Verify:
- `cdplayer.service`, `cdpanel.service`, `bluealsa.service` are `active`.
- `/api/status` returns valid JSON with expected `dac_name`, `bit_perfect`, `state`, empty `error_message`, and no removed `modules`/`study_*`/`voip_*` fields.
- `/api/lyrics` returns valid JSON.
- Both port `8000` (`index.html`) and port `8001` (`visualizer.html`) respond HTTP `200`.

### 6. Git Discipline
Do **not** run `git commit` or `git push` unless the user explicitly authorizes it.
