#!/usr/bin/env bash
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="${RPI_SYSROOT:-/opt/rpi-sysroot}"
TARGET="aarch64-unknown-linux-gnu"
OUT_DIR="${REPO}/target/${TARGET}/release"
PANEL_OUT="${REPO}/touch-panel/cdpanel.arm64"

if [ ! -d "$SYSROOT/usr/lib/aarch64-linux-gnu" ]; then
  echo "ERROR: Sysroot no encontrado en ${SYSROOT}. Ejecuta primero: ./scripts/sync-rpi-sysroot.sh" >&2
  exit 1
fi

echo "[build-rpi] 1/4 Validación sintáctica C y tests unitarios host..."
gcc -Wall -Wextra -fsyntax-only "${REPO}/cdda_engine.c"
(cd "$REPO" && cargo test)

echo "[build-rpi] 2/4 Compilación cruzada Rust + C (${TARGET} --release, Cortex-A53)..."
RUSTFLAGS="-C target-cpu=cortex-a53" \
CC_aarch64_unknown_linux_gnu="${REPO}/scripts/rpi-clang.sh" \
AR_aarch64_unknown_linux_gnu="llvm-ar" \
CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER="${REPO}/scripts/rpi-clang.sh" \
cargo build --manifest-path "${REPO}/Cargo.toml" --release --target "$TARGET"

llvm-strip "${OUT_DIR}/cdplayer"
llvm-strip "${OUT_DIR}/rpi_audio_receiver"

echo "[build-rpi] 3/4 Compilación cruzada touch-panel/cdpanel.cpp -> cdpanel.arm64 (Cortex-A53)..."
"${REPO}/scripts/rpi-clang++.sh" \
  -O3 -mcpu=cortex-a53 -Wall -Wextra -std=c++17 \
  -I"${SYSROOT}/usr/include/SDL2" -D_REENTRANT \
  "${REPO}/touch-panel/cdpanel.cpp" \
  -o "$PANEL_OUT" \
  -lSDL2 -lSDL2_ttf -lSDL2_image -lcurl -lpthread

llvm-strip "$PANEL_OUT"

echo "[build-rpi] 4/4 Verificación de arquitectura y versión máxima de GLIBC (<= 2.41)..."
for bin in "${OUT_DIR}/cdplayer" "${OUT_DIR}/rpi_audio_receiver" "$PANEL_OUT"; do
  finfo="$(file "$bin")"
  echo "  -> $finfo"
  echo "$finfo" | grep -q "ARM aarch64" || { echo "ERROR: $bin no es ARM aarch64" >&2; exit 1; }
  max_glibc="$(readelf -V "$bin" | grep -oE 'GLIBC_[0-9]+\.[0-9]+(\.[0-9]+)?' | sort -uV | tail -n 1 || true)"
  echo "     max ${max_glibc:-none}"
  if [ -n "$max_glibc" ]; then
    ver="${max_glibc#GLIBC_}"
    if ! python3 -c "import sys; v=tuple(map(int, sys.argv[1].split('.'))); sys.exit(0 if v <= (2, 41) else 1)" "$ver"; then
      echo "ERROR: $bin requiere $max_glibc (> GLIBC 2.41 de Debian Trixie en la Pi)" >&2
      exit 1
    fi
  fi
done

echo "[build-rpi] OK. Binarios listos en:"
echo "  ${OUT_DIR}/cdplayer"
echo "  ${OUT_DIR}/rpi_audio_receiver"
echo "  ${PANEL_OUT}"
