---
name: rpi-cdplayer-deploy
description: >-
  Builds, validates, deploys, restarts, and smoke-tests the cdplayer Rust/C backend
  on the Raspberry Pi (root@192.168.0.212:/home/guille/cdplayer). Use this skill
  whenever compiling, copying code to the Pi, restarting cdplayer.service, checking
  deployment logs, or verifying live HTTP endpoints.
---

# Raspberry Pi `cdplayer` Deploy & Verification

Target host: `root@192.168.0.212`
Remote directory: `/home/guille/cdplayer`
Systemd unit: `/etc/systemd/system/cdplayer.service` (runs `/home/guille/cdplayer/target/release/cdplayer`, logs stdout/stderr to `/home/guille/cdplayer/main.log`, `CPUAffinity=2 3`, `Nice=-10`, `LimitRTPRIO=99`).
Companion panel unit: `cdpanel.service` (`/home/guille/panel/cdpanel`).

## Workflow

### 1. Local Validation
Run before copying anything to the Pi (skip Cargo only if `cargo` is not installed locally, and state that explicitly):
```bash
gcc -Wall -Wextra -fsyntax-only cdda_engine.c
export PATH="$HOME/.cargo/bin:$PATH"
cargo check
cargo build --release
```
Expect exit code `0` and zero warnings.

### 2. Sync Sources to the Pi
Copy only modified source files with `scp` or `rsync` — **never** overwrite `target/`, `.git/`, `main.log`, runtime `.so`/binaries, or `touch-panel/config.json`:
```bash
rsync -av --checksum \
  --include='cdda_engine.c' \
  --include='cdda_engine.h' \
  --include='build.rs' \
  --include='Cargo.toml' \
  --include='Cargo.lock' \
  --include='src/***' \
  --exclude='*' \
  ./ root@192.168.0.212:/home/guille/cdplayer/
```
(Add `modules/` sources or web assets explicitly when modified.)

### 3. Build on the Pi
```bash
ssh root@192.168.0.212 'cd /home/guille/cdplayer && export PATH="/home/guille/.cargo/bin:/root/.cargo/bin:$PATH" && cargo build --release -j 2'
```
Incremental builds on the Pi typically take 4–6 minutes; run asynchronously with a timeout around 420 s.

### 4. Stop, Strip, Restart
```bash
ssh root@192.168.0.212 'systemctl stop cdplayer.service && strip /home/guille/cdplayer/target/release/cdplayer && systemctl start cdplayer.service && systemctl is-active cdplayer.service'
```

### 5. Live Smoke Tests
Note: `jq` is not installed on the Pi — format JSON with `python3 -m json.tool` on the Pi or pipe to local `jq`.
```bash
ssh root@192.168.0.212 '
  curl -sf http://127.0.0.1:8000/api/status | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/interfaces | python3 -m json.tool
  curl -sf http://127.0.0.1:8000/api/modules | python3 -m json.tool
  tail -n 30 /home/guille/cdplayer/main.log
  journalctl -u cdplayer -n 20 --no-pager
'
```
Verify:
- `cdplayer.service` is `active`.
- `/api/status` returns valid JSON with expected `dac_name`, `bit_perfect`, `state`, and empty `error_message`.
- Both port `8000` (`index.html`) and port `8001` (`visualizer.html`) respond HTTP `200`.

### 6. Git Discipline
Do **not** run `git commit` or `git push` unless the user explicitly authorizes it.
