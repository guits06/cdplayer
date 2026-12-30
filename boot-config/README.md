# Boot Splash Config (Plymouth `cdplayer`)

Tema animado de arranque en Plymouth (`800x480`, estilo *Contraportada*) que sustituye el antiguo splash de texto (`boot-splash*.service`, eliminado y conservado solo en el historial de Git).

## Estructura

- `plymouth/install.sh` — instala `plymouth` y `plymouth-themes`, retira el antiguo `boot-splash*.service`, añade `i2c-bcm2835`, `snd-soc-hdmi-codec` y `vc4` a `/etc/initramfs-tools/modules`, copia el tema, configura `cmdline.txt` / `config.txt` / `plymouthd.conf` (`DeviceTimeout=8`) y reconstruye `initramfs8`.
- `plymouth/cdplayer/` — definición del tema (`cdplayer.plymouth`, `cdplayer.script`, `panel.png`, `bar.png`, `disc0.png`..`disc35.png`).

> **Nota Raspberry Pi 3B (`MODULES=dep`)**: el hook de `plymouth` incluye `i2c-brcmstb` (Pi 4/5) en lugar de `i2c-bcm2835` (controlador DDC HDMI `3f805000.i2c` de la Pi 3B). Sin `i2c-bcm2835` en `initramfs8`, `vc4-drm` pospone su carga hasta `~17 s`, superando `DeviceTimeout` y dejando Plymouth en texto/cursor.

## Instalación en la Raspberry Pi

```bash
sudo sh boot-config/plymouth/install.sh
```

Además, `touch-panel/cdpanel.service` coordina la entrega limpia de `/dev/dri/card0` (KMS/DRM) desde `plymouthd` hacia SDL2 mediante:
- `After=cdplayer.service getty@tty1.service plymouth-quit.service`
- `ExecStartPre=-/usr/bin/plymouth quit`

El servicio `cdpanel.service` mantiene `CPUAffinity=1` y `Nice=10` en `/etc/systemd/system/cdpanel.service.d/override.conf`.

## Verificación antes de reiniciar

```bash
plymouth-set-default-theme
lsinitramfs /boot/firmware/initramfs8 | grep -E "themes/cdplayer/|script\.so"
wc -l /boot/firmware/cmdline.txt   # debe ser 1
```

## Rollback

Los originales se guardan en `/boot/firmware/cmdline.txt.bak` y `/boot/firmware/config.txt.bak`. Para restaurar el tema anterior o desactivar Plymouth:

```bash
sudo cp /boot/firmware/cmdline.txt.bak /boot/firmware/cmdline.txt
sudo cp /boot/firmware/config.txt.bak /boot/firmware/config.txt
sudo plymouth-set-default-theme -R text
```
