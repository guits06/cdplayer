#!/usr/bin/env bash
set -euo pipefail

PI_HOST="${PI_HOST:-root@192.168.0.212}"
SYSROOT="${RPI_SYSROOT:-/opt/rpi-sysroot}"

mkdir -p "$SYSROOT"

echo "[sysroot] Sincronizando (solo lectura en Pi, preservando symlinks) desde ${PI_HOST} -> ${SYSROOT} ..."
# Sync only merged-usr ARM64 target libraries/GCC runtime and headers (no -L duplication, no -z Pi CPU overhead).
rm -rf "${SYSROOT:?}/lib" "${SYSROOT:?}/usr"
rsync -aR --delete \
  --include='libgcc*.a' \
  --include='libc_nonshared.a' \
  --include='libpthread*.a' \
  --include='librt*.a' \
  --include='libdl*.a' \
  --include='libutil*.a' \
  --include='libm*.a' \
  --include='libanl*.a' \
  --include='libstdc++*.a' \
  --include='libsupc++.a' \
  --exclude='dri/' \
  --exclude='llvm-*/' \
  --exclude='libLLVM*' \
  --exclude='libWPEWebKit*' \
  --exclude='libwebkit*' \
  --exclude='libjavascriptcore*' \
  --exclude='libgallium*' \
  --exclude='libicudata*' \
  --exclude='libdnnl*' \
  --exclude='libgs.*' \
  --exclude='*.a' \
  "${PI_HOST}:/usr/lib/aarch64-linux-gnu" \
  "${PI_HOST}:/usr/lib/gcc/aarch64-linux-gnu/14" \
  "${PI_HOST}:/usr/lib/linux/uapi" \
  "${PI_HOST}:/usr/include" \
  "$SYSROOT/"

# Debian Trixie uses merged-usr (/lib -> usr/lib) and /lib/ld-linux-aarch64.so.1.
ln -sfn usr/lib "$SYSROOT/lib"
ln -sfn aarch64-linux-gnu/ld-linux-aarch64.so.1 "$SYSROOT/usr/lib/ld-linux-aarch64.so.1"

echo "[sysroot] Normalizando symlinks absolutos a relativos dentro de ${SYSROOT} ..."
python3 - "$SYSROOT" <<'EOF'
import os, sys

sysroot = os.path.realpath(sys.argv[1])
fixed = 0
for root, dirs, files in os.walk(sysroot):
    for name in list(dirs) + list(files):
        path = os.path.join(root, name)
        if not os.path.islink(path):
            continue
        target = os.readlink(path)
        if os.path.isabs(target):
            new_abs = os.path.join(sysroot, target.lstrip("/"))
            # Handle merged-usr Debian symlinks (/lib/aarch64-linux-gnu -> usr/lib/aarch64-linux-gnu)
            if not os.path.lexists(new_abs) and target.startswith("/lib/"):
                alt = os.path.join(sysroot, "usr", target.lstrip("/"))
                if os.path.lexists(alt):
                    new_abs = alt
            rel = os.path.relpath(new_abs, os.path.dirname(path))
            os.unlink(path)
            os.symlink(rel, path)
            fixed += 1

print(f"[sysroot] Symlinks absolutos convertidos a relativos: {fixed}")
EOF

chmod -R a+rX "$SYSROOT"
echo "[sysroot] Listo en ${SYSROOT}."
