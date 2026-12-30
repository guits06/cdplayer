#!/usr/bin/env bash
set -euo pipefail

SYSROOT="${RPI_SYSROOT:-/opt/rpi-sysroot}"
is_compile=0
for arg in "$@"; do
  if [ "$arg" = "-c" ] || [ "$arg" = "-E" ] || [ "$arg" = "-S" ] || [ "$arg" = "-fsyntax-only" ]; then
    is_compile=1
    break
  fi
done

if [ "$is_compile" -eq 1 ]; then
  exec clang \
    --target=aarch64-linux-gnu \
    -mcpu=cortex-a53 \
    --sysroot="$SYSROOT" \
    -isystem "$SYSROOT/usr/include/aarch64-linux-gnu" \
    "$@"
else
  exec clang \
    --target=aarch64-linux-gnu \
    --sysroot="$SYSROOT" \
    -isystem "$SYSROOT/usr/include/aarch64-linux-gnu" \
    -fuse-ld=lld \
    --gcc-install-dir="$SYSROOT/usr/lib/gcc/aarch64-linux-gnu/14" \
    -L"$SYSROOT/usr/lib/aarch64-linux-gnu" \
    -L"$SYSROOT/lib/aarch64-linux-gnu" \
    "$@"
fi
