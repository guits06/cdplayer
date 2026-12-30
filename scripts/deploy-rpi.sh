#!/usr/bin/env bash
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PI_HOST="${PI_HOST:-root@192.168.0.212}"
TARGET="aarch64-unknown-linux-gnu"
SKIP_BUILD=0

for arg in "$@"; do
  case "$arg" in
    --skip-build) SKIP_BUILD=1 ;;
    *) echo "Uso: $0 [--skip-build]" >&2; exit 1 ;;
  esac
done

if [ "$SKIP_BUILD" -eq 0 ]; then
  "${REPO}/scripts/build-rpi.sh"
fi

CDPLAYER_BIN="${REPO}/target/${TARGET}/release/cdplayer"
PANEL_BIN="${REPO}/touch-panel/cdpanel.arm64"

if [ ! -f "$CDPLAYER_BIN" ] || [ ! -f "$PANEL_BIN" ]; then
  echo "ERROR: Faltan binarios compilados en local. Ejecuta ./scripts/build-rpi.sh" >&2
  exit 1
fi

echo "[deploy-rpi] Subiendo binarios precompilados (CERO compilación en la Pi)..."
scp "$CDPLAYER_BIN" "${PI_HOST}:/home/guille/cdplayer/target/release/cdplayer.new"
scp "$PANEL_BIN" "${PI_HOST}:/home/guille/panel/cdpanel.new"

echo "[deploy-rpi] Sincronizando activos web estáticos, fuentes y docs/..."
ssh "$PI_HOST" "mkdir -p /home/guille/panel/fonts"
rsync -av "${REPO}/touch-panel/fonts/" "${PI_HOST}:/home/guille/panel/fonts/"
rsync -av --checksum \
  --include='index.html' \
  --include='app.js' \
  --include='style.css' \
  --include='visualizer.html' \
  --include='rip.html' \
  --include='tr.html' \
  --exclude='*' \
  "${REPO}/" "${PI_HOST}:/home/guille/cdplayer/"
rsync -av "${REPO}/docs/" "${PI_HOST}:/home/guille/cdplayer/docs/"

echo "[deploy-rpi] Reemplazo atómico y reinicio de servicios..."
ssh "$PI_HOST" '
  set -euo pipefail
  chmod +x /home/guille/cdplayer/target/release/cdplayer.new /home/guille/panel/cdpanel.new
  systemctl stop cdplayer.service cdpanel.service
  mv -f /home/guille/cdplayer/target/release/cdplayer.new /home/guille/cdplayer/target/release/cdplayer
  mv -f /home/guille/panel/cdpanel.new /home/guille/panel/cdpanel
  systemctl start cdplayer.service cdpanel.service
  systemctl is-active cdplayer.service cdpanel.service bluealsa.service
'

echo "[deploy-rpi] Despliegue completado."
