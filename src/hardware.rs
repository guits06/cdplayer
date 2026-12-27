use crate::cdda_ffi;
use crate::pc_audio_ffi;
use crate::state::AudioInterface;
use glob::glob;
use std::fs;
use std::os::unix::fs::MetadataExt;
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::io::AsRawFd;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::thread;
use std::time::Duration;

pub const CDROMEJECT: libc::c_ulong = 0x5309;
pub const CDROM_SELECT_SPEED: libc::c_ulong = 0x5322;
pub const CDROM_DRIVE_STATUS: libc::c_ulong = 0x5326;
pub const CDROM_LOCKDOOR: libc::c_ulong = 0x5329;

pub const CDS_NO_DISC: libc::c_int = 1;
pub const CDS_TRAY_OPEN: libc::c_int = 2;
pub const CDS_DRIVE_NOT_READY: libc::c_int = 3;
pub const CDS_DISC_OK: libc::c_int = 4;

pub fn get_cd_device() -> String {
    // 1. Check persistent USB optical drive symlinks
    let patterns = ["/dev/disk/by-id/usb-*DVD*", "/dev/disk/by-id/usb-*CD*"];
    for pat in &patterns {
        if let Ok(entries) = glob(pat) {
            for entry in entries.flatten() {
                if let Ok(real) = fs::canonicalize(&entry) {
                    return real.to_string_lossy().to_string();
                }
            }
        }
    }

    // 2. Search /dev/sr* devices and select the newest mtime
    if let Ok(entries) = glob("/dev/sr*") {
        let mut devices: Vec<PathBuf> = entries.flatten().collect();
        devices.sort_by(|a, b| {
            let mtime_a = fs::metadata(a).map(|m| m.mtime()).unwrap_or(0);
            let mtime_b = fs::metadata(b).map(|m| m.mtime()).unwrap_or(0);
            mtime_b.cmp(&mtime_a)
        });
        if let Some(first) = devices.first() {
            if let Ok(real) = fs::canonicalize(first) {
                return real.to_string_lossy().to_string();
            }
        }
    }

    "/dev/sr0".to_string()
}

pub fn set_drive_speed(speed: i32) {
    let dev = get_cd_device();
    if !Path::new(&dev).exists() {
        return;
    }

    // 1. Direct Linux CD-ROM ioctl (unlock manual door button + clamp speed)
    if let Ok(file) = fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NONBLOCK)
        .open(&dev)
    {
        let fd = file.as_raw_fd();
        unsafe {
            libc::ioctl(fd, CDROM_LOCKDOOR, 0 as libc::c_ulong);
            libc::ioctl(fd, CDROM_SELECT_SPEED, speed as libc::c_ulong);
        }
        return;
    }

    // 2. Userspace fallback
    let _ = Command::new("setcd")
        .args(["-x", &speed.to_string(), &dev])
        .output();
}

pub fn eject_cd_tray(was_playing: bool) -> Result<(), String> {
    let dev = get_cd_device();
    if !Path::new(&dev).exists() {
        return Err(format!("Unidad óptica no encontrada: {}", dev));
    }

    if was_playing {
        // Give the Initio 13fd:0840 bridge a brief settle window after closing cd_fd
        thread::sleep(Duration::from_millis(80));
    }

    let mut last_err = String::new();
    for attempt in 1..=2 {
        match fs::OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NONBLOCK)
            .open(&dev)
        {
            Ok(file) => {
                let fd = file.as_raw_fd();
                unsafe {
                    libc::ioctl(fd, CDROM_LOCKDOOR, 0 as libc::c_ulong);
                }
                thread::sleep(Duration::from_millis(25));
                let ret = unsafe { libc::ioctl(fd, CDROMEJECT, 0 as libc::c_ulong) };
                if ret == 0 {
                    tracing::info!(
                        "[Optical] Bandeja abierta via CDROMEJECT ({}, intento {})",
                        dev,
                        attempt
                    );
                    return Ok(());
                }
                let os_err = std::io::Error::last_os_error();
                last_err = format!("CDROMEJECT fallo en {}: {}", dev, os_err);
                tracing::warn!("[Optical] {} (intento {})", last_err, attempt);
            }
            Err(e) => {
                last_err = format!("No se pudo abrir {}: {}", dev, e);
                tracing::warn!("[Optical] {} (intento {})", last_err, attempt);
            }
        }
        if attempt < 2 {
            thread::sleep(Duration::from_millis(200));
        }
    }

    // Userspace fallback: strictly -m (no unmount stall) and -r (CD-ROM ioctl only, NEVER -s SCSI)
    match Command::new("eject").args(["-m", "-r", &dev]).output() {
        Ok(out) if out.status.success() => {
            tracing::info!("[Optical] Bandeja abierta via eject -m -r {}", dev);
            Ok(())
        }
        Ok(out) => {
            let stderr = String::from_utf8_lossy(&out.stderr).trim().to_string();
            let msg = format!(
                "eject -m -r {} falló ({}): {} (prev: {})",
                dev, out.status, stderr, last_err
            );
            tracing::error!("[Optical] {}", msg);
            Err(msg)
        }
        Err(e) => {
            let msg = format!("Error ejecutando eject -m -r {}: {} (prev: {})", dev, e, last_err);
            tracing::error!("[Optical] {}", msg);
            Err(msg)
        }
    }
}

pub fn check_cd_inserted(current_presence: bool) -> bool {
    let dev = get_cd_device();
    if !Path::new(&dev).exists() {
        return false;
    }

    // 1. Fast non-blocking kernel ioctl (< 1ms)
    if let Ok(file) = fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NONBLOCK)
        .open(&dev)
    {
        let fd = file.as_raw_fd();
        let st = unsafe { libc::ioctl(fd, CDROM_DRIVE_STATUS, 0 as libc::c_ulong) };
        if st == CDS_DISC_OK {
            return true;
        }
        if st == CDS_NO_DISC || st == CDS_TRAY_OPEN {
            if current_presence {
                // Debounce transient bus glitch before confirming disc ejection
                thread::sleep(Duration::from_millis(100));
                let st2 = unsafe { libc::ioctl(fd, CDROM_DRIVE_STATUS, 0 as libc::c_ulong) };
                if st2 == CDS_DISC_OK {
                    return true;
                }
            }
            return false;
        }
        if st == CDS_DRIVE_NOT_READY {
            return current_presence;
        }
    }

    // 2. Fallback to setcd -i
    if let Ok(out) = Command::new("setcd").args(["-i", &dev]).output() {
        let combined = format!(
            "{}{}",
            String::from_utf8_lossy(&out.stdout),
            String::from_utf8_lossy(&out.stderr)
        )
        .to_lowercase();
        if combined.contains("disc found") {
            return true;
        }
        if combined.contains("no disc is inserted") || combined.contains("tray is open") {
            return false;
        }
        if combined.contains("drive is not ready") {
            return current_presence;
        }
    }

    current_presence
}

pub fn get_audio_interfaces() -> Vec<AudioInterface> {
    let mut interfaces = vec![AudioInterface {
        id: "default".to_string(),
        name: "Salida por Defecto (ALSA)".to_string(),
    }];

    if let Ok(content) = fs::read_to_string("/proc/asound/cards") {
        let re = regex::Regex::new(r"(?m)^\s*(\d+)\s*\[(\w+)\s*\]:\s*(.*?)$").unwrap();
        for cap in re.captures_iter(&content) {
            let card_id = cap[2].to_string();
            let card_desc = cap[3].trim();
            let card_name = if let Some(idx) = card_desc.rfind(" - ") {
                &card_desc[idx + 3..]
            } else {
                card_desc
            };
            interfaces.push(AudioInterface {
                id: card_id.clone(),
                name: format!("{} ({})", card_name, card_id),
            });
        }
    }

    interfaces
}

pub fn resolve_alsa_device(dac_id: &str, softvol_alias: Option<&str>) -> String {
    if dac_id == "AUDIO" {
        if let Some(alias) = softvol_alias {
            if Path::new("/etc/asound.conf").exists() {
                return alias.to_string();
            }
        }
        return "plughw:AUDIO".to_string();
    }
    if dac_id != "default" && dac_id != "disconnected" && !dac_id.is_empty() {
        return format!("plughw:{}", dac_id);
    }
    // Avoid broken root PipeWire ALSA 'default' by falling back to hardware Headphones if present
    if Path::new("/proc/asound/Headphones").exists() {
        return "plughw:Headphones".to_string();
    }
    "default".to_string()
}

pub fn refresh_usb_dac(s: &mut crate::state::PlayerState) -> String {
    let prev_name = s.dac_name.clone();
    let detected = detect_usb_dac(&mut s.manual_dac, &prev_name);
    s.dac_name = detected.clone();
    detected
}

pub fn detect_usb_dac(manual_dac: &mut bool, manual_dac_name: &str) -> String {
    if *manual_dac {
        let interfaces = get_audio_interfaces();
        if interfaces.iter().any(|i| i.id == manual_dac_name) {
            return manual_dac_name.to_string();
        }
        *manual_dac = false;
    }

    if let Ok(content) = fs::read_to_string("/proc/asound/cards") {
        let re_usb = regex::Regex::new(r"(?m)^\s*(\d+)\s*\[(\w+)\s*\]:\s*USB-Audio").unwrap();
        if let Some(cap) = re_usb.captures(&content) {
            return cap[2].to_string();
        }

        let re_smsl =
            regex::Regex::new(r"(?mi)^\s*(\d+)\s*\[(\w+)\s*\]:\s*.*(?:SMSL|AUDIO)").unwrap();
        if let Some(cap) = re_smsl.captures(&content) {
            return cap[2].to_string();
        }
    }

    "disconnected".to_string()
}

pub fn sync_external_volume(vol_l: i32, vol_r: i32, mute_l: bool, mute_r: bool, dac_name: &str) {
    let eff_l = if mute_l { 0 } else { vol_l };
    let eff_r = if mute_r { 0 } else { vol_r };

    // 1. Sync to native C engines (CDDA and PC Audio)
    unsafe {
        cdda_ffi::cdda_set_channel_volume(vol_l, vol_r);
        cdda_ffi::cdda_set_channel_mute(if mute_l { 1 } else { 0 }, if mute_r { 1 } else { 0 });
        pc_audio_ffi::pc_audio_set_volume(
            vol_l,
            vol_r,
            if mute_l { 1 } else { 0 },
            if mute_r { 1 } else { 0 },
        );
    }

    // 2. Sync to ALSA softvol controls (Stream and Bluetooth) if the ALSA card exists
    let card = if dac_name != "default" && dac_id_is_valid(dac_name) {
        dac_name
    } else {
        "AUDIO"
    };

    if !Path::new(&format!("/proc/asound/{}", card)).exists() {
        return;
    }

    let stream_val = format!("{}%,{}%", eff_l, eff_r);

    let res = Command::new("amixer")
        .args(["-c", card, "set", "Stream", &stream_val])
        .output();

    if let Ok(o) = res {
        if !o.status.success() {
            let _ = Command::new("alsactl").arg("restore").output();
            let _ = Command::new("amixer")
                .args(["-c", card, "set", "Stream", &stream_val])
                .output();
        }
    }

    let _ = Command::new("amixer")
        .args(["-c", card, "set", "Bluetooth", &stream_val])
        .output();
}

fn dac_id_is_valid(dac_name: &str) -> bool {
    dac_name != "disconnected" && !dac_name.is_empty()
}

/// Spawns a background thread reading child stderr, logging each non-empty line and
/// recording the most recent line for error reporting.
pub fn spawn_stderr_logger(
    tag: &'static str,
    stderr: Option<std::process::ChildStderr>,
) -> std::sync::Arc<std::sync::Mutex<String>> {
    let last_line = std::sync::Arc::new(std::sync::Mutex::new(String::new()));
    if let Some(err_stream) = stderr {
        let last_clone = last_line.clone();
        thread::spawn(move || {
            use std::io::{BufRead, BufReader};
            let reader = BufReader::new(err_stream);
            for line in reader.lines().map_while(Result::ok) {
                let trimmed = line.trim();
                if !trimmed.is_empty() {
                    tracing::warn!("[{}] {}", tag, trimmed);
                    if let Ok(mut guard) = last_clone.lock() {
                        *guard = trimmed.to_string();
                    }
                }
            }
        });
    }
    last_line
}

/// Kills and synchronously reaps child processes off the Tokio runtime so file descriptors
/// (including ALSA PCM handles) are guaranteed closed before returning.
pub async fn kill_children_blocking(mut children: Vec<std::process::Child>) {
    if children.is_empty() {
        return;
    }
    let _ = tokio::task::spawn_blocking(move || {
        for child in &mut children {
            let _ = child.kill();
            let _ = child.wait();
        }
    })
    .await;
}

/// Maps optical drive model strings (from sysfs) to verified AccurateRip read offsets (samples).
pub fn offset_for_drive_model(model: &str) -> i32 {
    let up = model.trim().to_ascii_uppercase();
    if up.contains("GT30N") {
        // Verified +103 samples (100% agreement across 1,040 submissions on accuraterip.com)
        103
    } else {
        0
    }
}

/// Detects the AccurateRip read offset correction (in stereo samples) for the optical drive.
/// Honours `CDPLAYER_DRIVE_OFFSET` if explicitly set.
pub fn detect_drive_read_offset(dev_path: &str) -> i32 {
    if let Ok(raw) = std::env::var("CDPLAYER_DRIVE_OFFSET") {
        if let Ok(val) = raw.trim().parse::<i32>() {
            return val.clamp(-4096, 4096);
        }
    }
    let dev_name = fs::canonicalize(dev_path)
        .ok()
        .and_then(|p| p.file_name().map(|f| f.to_string_lossy().into_owned()))
        .or_else(|| Path::new(dev_path).file_name().map(|f| f.to_string_lossy().into_owned()));
    let Some(name) = dev_name else {
        return 0;
    };
    let sysfs_model = format!("/sys/block/{}/device/model", name);
    match fs::read_to_string(sysfs_model) {
        Ok(model) => offset_for_drive_model(&model),
        Err(_) => 0,
    }
}

#[cfg(test)]
mod tests {
    use super::offset_for_drive_model;

    #[test]
    fn offset_for_drive_model_matches_gt30n_and_defaults_to_zero() {
        assert_eq!(offset_for_drive_model("DVDRAM GT30N    "), 103);
        assert_eq!(offset_for_drive_model("HL-DT-ST DVDRAM_GT30N"), 103);
        assert_eq!(offset_for_drive_model("UNKNOWN DRIVE"), 0);
    }
}
