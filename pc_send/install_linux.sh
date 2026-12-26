#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_SRC="$SCRIPT_DIR/rpi_streamer_linux"
BIN_DST="$HOME/.local/bin/rpi_streamer_linux"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT_DST="$UNIT_DIR/cdplayer-sender.service"

cmd="${1:-install}"

case "$cmd" in
  install)
    if [ ! -f "$BIN_SRC" ]; then
      echo "Compilando rpi_streamer_linux..."
      make -C "$SCRIPT_DIR" all
    fi
    mkdir -p "$HOME/.local/bin" "$UNIT_DIR"
    cp "$BIN_SRC" "$BIN_DST"
    chmod +x "$BIN_DST"
    cp "$SCRIPT_DIR/cdplayer-sender.service" "$UNIT_DST"
    systemctl --user daemon-reload
    systemctl --user enable --now cdplayer-sender.service
    echo "Instalado y activo: cdplayer-sender.service"
    systemctl --user status --no-pager cdplayer-sender.service || true
    ;;
  uninstall)
    systemctl --user disable --now cdplayer-sender.service 2>/dev/null || true
    rm -f "$UNIT_DST" "$BIN_DST"
    systemctl --user daemon-reload
    echo "Desinstalado cdplayer-sender.service"
    ;;
  status)
    systemctl --user status --no-pager cdplayer-sender.service
    ;;
  *)
    echo "Uso: $0 [install|uninstall|status]"
    exit 1
    ;;
esac
