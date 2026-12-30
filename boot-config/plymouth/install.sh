#!/bin/sh
# Uso en la Raspberry Pi: sudo sh install.sh
set -eu
[ "$(id -u)" = 0 ] || { echo "Ejecuta con sudo"; exit 1; }

BOOT=/boot/firmware
[ -f "$BOOT/cmdline.txt" ] || BOOT=/boot
THEME_DIR=/usr/share/plymouth/themes/cdplayer
SRC_DIR="$(cd "$(dirname "$0")" && pwd)/cdplayer"

# Deshabilitar antiguo splash de texto si existe
systemctl disable --now boot-splash.service boot-splash-clear.service 2>/dev/null || true
rm -f /etc/systemd/system/boot-splash.service /etc/systemd/system/boot-splash-clear.service \
      /usr/local/bin/boot-splash.sh /usr/local/bin/boot-splash-clear.sh
systemctl daemon-reload

DEBIAN_FRONTEND=noninteractive apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y plymouth plymouth-themes
apt-get clean

rm -rf "$THEME_DIR"
mkdir -p "$THEME_DIR"
cp "$SRC_DIR"/* "$THEME_DIR"/
chmod 0755 "$THEME_DIR"
chmod 0644 "$THEME_DIR"/*

[ -f "$BOOT/cmdline.txt.bak" ] || cp "$BOOT/cmdline.txt" "$BOOT/cmdline.txt.bak"
[ -f "$BOOT/config.txt.bak" ] || cp "$BOOT/config.txt" "$BOOT/config.txt.bak"

# Añadir parámetros en una sola línea sin duplicados
CMDLINE="$(tr -d '\r\n' < "$BOOT/cmdline.txt")"
for opt in quiet splash plymouth.ignore-serial-consoles; do
  case " $CMDLINE " in
    *" $opt "*) ;;
    *) CMDLINE="$CMDLINE $opt" ;;
  esac
done
printf '%s\n' "$CMDLINE" > "$BOOT/cmdline.txt"

if ! grep -q "^disable_splash=1" "$BOOT/config.txt"; then
  if grep -q "^\[all\]" "$BOOT/config.txt"; then
    awk '{print} /^\[all\]$/ && !done {print "disable_splash=1"; done=1}' "$BOOT/config.txt" > "$BOOT/config.txt.tmp"
    mv "$BOOT/config.txt.tmp" "$BOOT/config.txt"
  else
    printf '\n[all]\ndisable_splash=1\n' >> "$BOOT/config.txt"
  fi
fi

# Incluir dependencias DRM/HDMI de la Pi 3B en initramfs (evita defer de vc4 bajo MODULES=dep)
for mod in i2c-bcm2835 snd-soc-hdmi-codec vc4; do
  grep -qx "$mod" /etc/initramfs-tools/modules 2>/dev/null || echo "$mod" >> /etc/initramfs-tools/modules
done

mkdir -p /etc/plymouth
cat > /etc/plymouth/plymouthd.conf <<'EOF'
[Daemon]
Theme=cdplayer
ShowDelay=0
DeviceTimeout=8
EOF

plymouth-set-default-theme -R cdplayer
echo "Listo. Reinicia para verlo."
