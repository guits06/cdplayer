use crate::hardware::{
    kill_children_blocking, refresh_usb_dac, resolve_alsa_device, spawn_stderr_logger,
    sync_external_volume,
};
use crate::lyrics::LyricsManager;
use crate::playback::{audio_op_lock, stop_playback_inner};
use crate::state::PlayerState;
use std::collections::HashMap;
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::time::{Duration, Instant};
use tokio::sync::RwLock;
use zbus::names::{BusName, InterfaceName, MemberName};
use zbus::zvariant::{ObjectPath, OwnedObjectPath, Value};

pub const AUDIO_SOURCE_UUID: &str = "0000110a-0000-1000-8000-00805f9b34fb";
pub const HFP_AG_UUID: &str = "0000111f-0000-1000-8000-00805f9b34fb";

type ManagedObjects = HashMap<
    OwnedObjectPath,
    HashMap<String, HashMap<String, zbus::zvariant::OwnedValue>>,
>;

pub struct BluetoothController {
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Arc<LyricsManager>,
    aplay_proc: Arc<StdMutex<Option<Child>>>,
    aplay_dev: Arc<StdMutex<String>>,
    autoplay_running: Arc<AtomicBool>,
}

fn value_as_str(v: &Value<'_>) -> Option<String> {
    match v {
        Value::Str(s) => Some(s.as_str().to_string()),
        Value::Value(inner) => value_as_str(inner),
        _ => None,
    }
}

fn value_as_bool(v: &Value<'_>) -> Option<bool> {
    match v {
        Value::Bool(b) => Some(*b),
        Value::Value(inner) => value_as_bool(inner),
        _ => None,
    }
}

fn value_as_u32(v: &Value<'_>) -> Option<u32> {
    match v {
        Value::U32(u) => Some(*u),
        Value::U16(u) => Some(*u as u32),
        Value::U8(u) => Some(*u as u32),
        Value::I32(i) => Some(*i as u32),
        Value::Value(inner) => value_as_u32(inner),
        _ => None,
    }
}

fn value_as_str_vec(v: &Value<'_>) -> Vec<String> {
    match v {
        Value::Array(arr) => arr.iter().filter_map(value_as_str).collect(),
        Value::Value(inner) => value_as_str_vec(inner),
        _ => Vec::new(),
    }
}

fn val_to_str(val: &zbus::zvariant::OwnedValue) -> String {
    value_as_str(&**val).unwrap_or_default()
}

fn val_to_bool(val: &zbus::zvariant::OwnedValue) -> bool {
    value_as_bool(&**val).unwrap_or(false)
}

fn val_to_str_vec(val: &zbus::zvariant::OwnedValue) -> Vec<String> {
    value_as_str_vec(&**val)
}

fn is_audio_device_props(
    dev_path: &str,
    dev: &HashMap<String, zbus::zvariant::OwnedValue>,
    player_path: Option<&str>,
) -> bool {
    if let Some(pp) = player_path {
        if pp.starts_with(dev_path) {
            return true;
        }
    }
    let icon = dev.get("Icon").map(val_to_str).unwrap_or_default();
    let addr = dev.get("Address").map(val_to_str).unwrap_or_default();
    if icon == "phone" || addr.eq_ignore_ascii_case("24:95:2F:5C:4E:D3") {
        return true;
    }
    if let Some(uuids_val) = dev.get("UUIDs") {
        let uuids = val_to_str_vec(uuids_val);
        if uuids.iter().any(|u| {
            u.eq_ignore_ascii_case(AUDIO_SOURCE_UUID) || u.eq_ignore_ascii_case(HFP_AG_UUID)
        }) {
            return true;
        }
    }
    false
}

async fn dbus_call<B: serde::Serialize + zbus::zvariant::DynamicType>(
    conn: &zbus::Connection,
    dest: &str,
    path: &str,
    iface: &str,
    method: &str,
    body: &B,
) -> zbus::Result<zbus::message::Message> {
    let p = ObjectPath::try_from(path).map_err(|e| zbus::Error::Failure(e.to_string()))?;
    let b = BusName::try_from(dest).map_err(|e| zbus::Error::Failure(e.to_string()))?;
    let i = InterfaceName::try_from(iface).map_err(|e| zbus::Error::Failure(e.to_string()))?;
    let m = MemberName::try_from(method).map_err(|e| zbus::Error::Failure(e.to_string()))?;
    conn.call_method(Some(b), p, Some(i), m, body).await
}

fn resolve_bluealsa_aplay() -> (&'static str, &'static str) {
    const BA5_APLAY: &str = "/opt/bluealsa-5/bin/bluealsa-aplay";
    const BA5_DAEMON: &str = "/opt/bluealsa-5/bin/bluealsad";
    const OVERRIDE_PATH: &str = "/etc/systemd/system/bluealsa.service.d/override.conf";

    if Path::new(BA5_APLAY).exists() {
        if let Ok(content) = std::fs::read_to_string(OVERRIDE_PATH) {
            if content.contains(BA5_DAEMON) {
                return (BA5_APLAY, "--profile=A2DP");
            }
        }
    }
    ("bluealsa-aplay", "--profile-a2dp")
}

async fn spawn_bluealsa_aplay(
    alsa_dev: &str,
    dac_id: &str,
    aplay_proc: &Arc<StdMutex<Option<Child>>>,
    aplay_dev: &Arc<StdMutex<String>>,
) {
    if dac_id == "disconnected" {
        tracing::warn!(
            "[Bluetooth] DAC SMSL SU-1 no detectado; usando fallback ALSA '{}'",
            alsa_dev
        );
    }

    let (aplay_bin, profile_arg) = resolve_bluealsa_aplay();
    match Command::new(aplay_bin)
        .args([
            "-D",
            alsa_dev,
            "--volume=none",
            profile_arg,
            "--pcm-buffer-time=250000",
            "--pcm-period-time=50000",
        ])
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .spawn()
    {
        Ok(mut child) => {
            let pid = child.id();
            let _ = spawn_stderr_logger("bluealsa-aplay", child.stderr.take());
            {
                let mut lock = aplay_proc.lock().unwrap();
                *lock = Some(child);
            }
            {
                let mut dev_lock = aplay_dev.lock().unwrap();
                *dev_lock = alsa_dev.to_string();
            }
            tracing::info!(
                "[Bluetooth] {} ({}) started on {} (PID: {})",
                aplay_bin,
                profile_arg,
                alsa_dev,
                pid
            );
        }
        Err(e) => {
            tracing::error!(
                "[Bluetooth] Error starting {} ({}) on {}: {}",
                aplay_bin,
                profile_arg,
                alsa_dev,
                e
            );
        }
    }
}

impl BluetoothController {
    pub fn new(state_ref: Arc<RwLock<PlayerState>>, lyrics: Arc<LyricsManager>) -> Self {
        let aplay_proc = Arc::new(StdMutex::new(None));
        let aplay_dev = Arc::new(StdMutex::new(String::new()));
        let autoplay_running = Arc::new(AtomicBool::new(false));

        let ctl = Self {
            state_ref: state_ref.clone(),
            lyrics: lyrics.clone(),
            aplay_proc: aplay_proc.clone(),
            aplay_dev: aplay_dev.clone(),
            autoplay_running: autoplay_running.clone(),
        };

        let sr = state_ref;
        let ly = lyrics;
        let ap = aplay_proc;
        let ad = aplay_dev;
        let ar = autoplay_running;
        tokio::spawn(async move {
            monitor_loop(sr, ly, ap, ad, ar).await;
        });

        ctl
    }

    pub async fn set_mode(&self, mode: &str) {
        let normalized = if mode == "off" { "off" } else { "music" };
        tracing::info!(
            "[Bluetooth] set_mode called with: {} (normalized: {})",
            mode,
            normalized
        );
        if normalized == "off" {
            self.disable().await;
            return;
        }

        let op_guard = audio_op_lock().lock().await;
        stop_playback_inner(self.state_ref.clone()).await;
        {
            let mut s = self.state_ref.write().await;
            s.pc_audio_active = false;
            s.pc_session_connected = false;
            s.pc_client_label.clear();
            s.pc_status_label.clear();
            s.bluetooth_active = true;
            s.state = "bluetooth".to_string();
            s.bt_mode = "music".to_string();
            s.bt_cover_url.clear();
            s.bt_elapsed = 0.0;
            s.bt_clock.reset(Instant::now());
            s.error_message.clear();
        }
        self.start_aplay().await;
        drop(op_guard);
        self.lyrics.clear().await;

        let _ = tokio::process::Command::new("bluetoothctl")
            .args(["power", "on"])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .output()
            .await;

        if let Ok(conn) = zbus::Connection::system().await {
            let _ = dbus_call(
                &conn,
                "org.bluez",
                "/org/bluez/hci0",
                "org.freedesktop.DBus.Properties",
                "Set",
                &("org.bluez.Adapter1", "Powered", Value::from(true)),
            )
            .await;
            set_adapter_properties(&conn, true, true).await;
        }

        let sr = self.state_ref.clone();
        let ar = self.autoplay_running.clone();
        tokio::spawn(async move {
            auto_connect_and_apply(sr, ar).await;
        });
    }

    pub async fn enable(&self) {
        self.set_mode("music").await;
    }

    pub async fn disable(&self) {
        let _op = audio_op_lock().lock().await;
        self.disable_inner().await;
    }

    pub async fn disable_inner(&self) {
        self.stop_aplay().await;

        let was_active = {
            let mut s = self.state_ref.write().await;
            let active = s.bluetooth_active || s.bt_mode != "off" || s.bt_connected;
            s.bluetooth_active = false;
            s.bt_mode = "off".to_string();
            s.bt_connected = false;
            s.bt_device_name.clear();
            s.bt_title.clear();
            s.bt_artist.clear();
            s.bt_album.clear();
            s.bt_status = "stopped".to_string();
            s.bt_duration = 0.0;
            s.bt_elapsed = 0.0;
            s.bt_clock.reset(Instant::now());
            if active {
                s.bt_cover_url.clear();
            }
            if s.state == "bluetooth" {
                s.state = if s.tracks.is_empty() {
                    "no_disc".to_string()
                } else {
                    "idle".to_string()
                };
            }
            active
        };

        if !was_active {
            return;
        }

        self.lyrics.clear().await;

        if let Ok(conn) = zbus::Connection::system().await {
            set_adapter_properties(&conn, false, false).await;

            // Cleanly disconnect any connected BlueZ devices via D-Bus
            if let Ok(reply) = dbus_call(
                &conn,
                "org.bluez",
                "/",
                "org.freedesktop.DBus.ObjectManager",
                "GetManagedObjects",
                &(),
            )
            .await
            {
                if let Ok(objects) = reply.body().deserialize::<ManagedObjects>() {
                    for (path, ifaces) in &objects {
                        if let Some(dev) = ifaces.get("org.bluez.Device1") {
                            let connected = dev.get("Connected").map(val_to_bool).unwrap_or(false);
                            if connected && is_audio_device_props(path.as_str(), dev, None) {
                                if let Err(e) = dbus_call(
                                    &conn,
                                    "org.bluez",
                                    path.as_str(),
                                    "org.bluez.Device1",
                                    "Disconnect",
                                    &(),
                                )
                                .await
                                {
                                    tracing::warn!(
                                        "[Bluetooth] Error disconnecting {}: {}",
                                        path.as_str(),
                                        e
                                    );
                                }
                            }
                        }
                    }
                }
            }

            if let Err(e) = dbus_call(
                &conn,
                "org.bluez",
                "/org/bluez/hci0",
                "org.freedesktop.DBus.Properties",
                "Set",
                &("org.bluez.Adapter1", "Powered", Value::from(false)),
            )
            .await
            {
                tracing::warn!("[Bluetooth] D-Bus Powered=false failed: {}; trying bluetoothctl", e);
                let _ = tokio::process::Command::new("bluetoothctl")
                    .args(["power", "off"])
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .output()
                    .await;
            }
        } else {
            let _ = tokio::process::Command::new("bluetoothctl")
                .args(["power", "off"])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .output()
                .await;
        }

        let _ = std::fs::remove_file("/tmp/current_cover.bmp");
        let _ = std::fs::remove_file("/tmp/current_cover.jpg");
    }

    pub async fn toggle(&self) {
        let (is_active, cur_mode) = {
            let s = self.state_ref.read().await;
            (s.bluetooth_active, s.bt_mode.clone())
        };

        if cur_mode != "off" || is_active {
            self.disable().await;
        } else {
            self.set_mode("music").await;
        }
    }

    pub async fn start_aplay(&self) {
        self.stop_aplay().await;

        let (dac_id, vl, vr, ml, mr) = {
            let mut s = self.state_ref.write().await;
            let d = refresh_usb_dac(&mut s);
            (d, s.vol_l, s.vol_r, s.mute_l, s.mute_r)
        };

        let alsa_dev = resolve_alsa_device(&dac_id, Some("bt_vol"));
        spawn_bluealsa_aplay(&alsa_dev, &dac_id, &self.aplay_proc, &self.aplay_dev).await;
        sync_external_volume(vl, vr, ml, mr, &dac_id);
    }

    pub async fn stop_aplay(&self) {
        let child_opt = {
            let mut lock = self.aplay_proc.lock().unwrap();
            let mut dev_lock = self.aplay_dev.lock().unwrap();
            dev_lock.clear();
            lock.take()
        };
        if let Some(child) = child_opt {
            kill_children_blocking(vec![child]).await;
            tracing::info!("[Bluetooth] bluealsa-aplay stopped");
        }
    }

    pub async fn play(&self) {
        call_media_method("Play").await;
    }

    pub async fn pause(&self) {
        call_media_method("Pause").await;
    }

    pub async fn play_pause(&self) {
        let cur_status = {
            let s = self.state_ref.read().await;
            s.bt_status.clone()
        };
        if cur_status == "playing" {
            self.pause().await;
        } else {
            self.play().await;
        }
    }

    pub async fn next(&self) {
        call_media_method("Next").await;
    }

    pub async fn prev(&self) {
        call_media_method("Previous").await;
    }
}

async fn set_adapter_properties(conn: &zbus::Connection, discoverable: bool, pairable: bool) {
    if let Err(e) = dbus_call(
        conn,
        "org.bluez",
        "/org/bluez/hci0",
        "org.freedesktop.DBus.Properties",
        "Set",
        &(
            "org.bluez.Adapter1",
            "Discoverable",
            Value::from(discoverable),
        ),
    )
    .await
    {
        tracing::warn!("[Bluetooth] Could not set Discoverable={}: {}", discoverable, e);
    }

    if let Err(e) = dbus_call(
        conn,
        "org.bluez",
        "/org/bluez/hci0",
        "org.freedesktop.DBus.Properties",
        "Set",
        &("org.bluez.Adapter1", "Pairable", Value::from(pairable)),
    )
    .await
    {
        tracing::warn!("[Bluetooth] Could not set Pairable={}: {}", pairable, e);
    }
}

async fn call_media_method(method: &str) {
    if let Ok(conn) = zbus::Connection::system().await {
        let (player_path, control_path) = find_player_paths(&conn).await;
        if let Some(path) = player_path {
            if let Err(e) = dbus_call(
                &conn,
                "org.bluez",
                &path,
                "org.bluez.MediaPlayer1",
                method,
                &(),
            )
            .await
            {
                tracing::warn!("[Bluetooth] MediaPlayer1.{} failed: {}", method, e);
            }
        } else if let Some(path) = control_path {
            if let Err(e) = dbus_call(
                &conn,
                "org.bluez",
                &path,
                "org.bluez.MediaControl1",
                method,
                &(),
            )
            .await
            {
                tracing::warn!("[Bluetooth] MediaControl1.{} failed: {}", method, e);
            }
        }
    }
}

async fn find_player_paths(conn: &zbus::Connection) -> (Option<String>, Option<String>) {
    let mut player = None;
    let mut control = None;

    if let Ok(reply) = dbus_call(
        conn,
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects",
        &(),
    )
    .await
    {
        if let Ok(body) = reply.body().deserialize::<ManagedObjects>() {
            for (path, ifaces) in body {
                let p_str = path.as_str().to_string();
                if ifaces.contains_key("org.bluez.MediaPlayer1") {
                    player = Some(p_str.clone());
                }
                if let Some(mc) = ifaces.get("org.bluez.MediaControl1") {
                    let connected = mc.get("Connected").map(val_to_bool).unwrap_or(false);
                    if connected || control.is_none() {
                        control = Some(p_str);
                    }
                }
            }
        }
    }

    (player, control)
}

async fn auto_connect_and_apply(
    state_ref: Arc<RwLock<PlayerState>>,
    autoplay_running: Arc<AtomicBool>,
) {
    tokio::time::sleep(Duration::from_millis(400)).await;

    let conn = match zbus::Connection::system().await {
        Ok(c) => c,
        Err(e) => {
            tracing::warn!("[Bluetooth] Could not connect to system D-Bus: {}", e);
            return;
        }
    };

    let reply = match dbus_call(
        &conn,
        "org.bluez",
        "/",
        "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects",
        &(),
    )
    .await
    {
        Ok(msg) => msg,
        Err(e) => {
            tracing::warn!("[Bluetooth] GetManagedObjects failed: {}", e);
            return;
        }
    };

    let mut candidate_path: Option<String> = None;
    let mut candidate_name = String::new();
    let mut is_connected = false;

    if let Ok(objects) = reply.body().deserialize::<ManagedObjects>() {
        for (path, ifaces) in &objects {
            if let Some(dev) = ifaces.get("org.bluez.Device1") {
                let paired = dev.get("Paired").map(val_to_bool).unwrap_or(false);
                let icon = dev.get("Icon").map(val_to_str).unwrap_or_default();
                let addr = dev.get("Address").map(val_to_str).unwrap_or_default();
                let alias = dev
                    .get("Alias")
                    .or_else(|| dev.get("Name"))
                    .map(val_to_str)
                    .unwrap_or_default();

                if paired && (icon == "phone" || addr.eq_ignore_ascii_case("24:95:2F:5C:4E:D3")) {
                    candidate_path = Some(path.as_str().to_string());
                    candidate_name = alias;
                    is_connected = dev.get("Connected").map(val_to_bool).unwrap_or(false);
                    break;
                }
            }
        }

        if candidate_path.is_none() {
            let fallback_path = "/org/bluez/hci0/dev_24_95_2F_5C_4E_D3";
            if let Some(ifaces) = objects
                .iter()
                .find(|(p, _)| p.as_str() == fallback_path)
                .map(|(_, i)| i)
            {
                candidate_path = Some(fallback_path.to_string());
                candidate_name = "Pixel 7".to_string();
                is_connected = ifaces
                    .get("org.bluez.Device1")
                    .and_then(|d| d.get("Connected"))
                    .map(val_to_bool)
                    .unwrap_or(false);
            }
        }
    }

    let Some(path) = candidate_path else {
        tracing::info!("[Bluetooth] No paired phone found for auto-connect.");
        return;
    };

    {
        let s = state_ref.read().await;
        if s.bt_mode == "off" {
            return;
        }
    }

    tracing::info!(
        "[Bluetooth] Connecting {} ({}) for mode 'music'...",
        candidate_name,
        path
    );

    let mut initial_connected_uuid: Option<&str> = None;
    if !is_connected {
        let init_uuid = AUDIO_SOURCE_UUID;

        if let Err(e) = dbus_call(
            &conn,
            "org.bluez",
            &path,
            "org.bluez.Device1",
            "ConnectProfile",
            &(init_uuid,),
        )
        .await
        {
            tracing::warn!(
                "[Bluetooth] ConnectProfile({}) to {} failed: {}. Trying generic Connect...",
                init_uuid,
                candidate_name,
                e
            );
            if let Err(e2) = dbus_call(
                &conn,
                "org.bluez",
                &path,
                "org.bluez.Device1",
                "Connect",
                &(),
            )
            .await
            {
                tracing::warn!(
                    "[Bluetooth] Generic Connect to {} failed: {}",
                    candidate_name,
                    e2
                );
            }
        } else {
            initial_connected_uuid = Some(init_uuid);
        }
    }

    tokio::time::sleep(Duration::from_millis(300)).await;

    // Avoid duplicate ConnectProfile(A2DP) right after initial connection (prevents br-connection-busy)
    if initial_connected_uuid != Some(AUDIO_SOURCE_UUID) {
        if let Err(e) = dbus_call(
            &conn,
            "org.bluez",
            &path,
            "org.bluez.Device1",
            "ConnectProfile",
            &(AUDIO_SOURCE_UUID,),
        )
        .await
        {
            tracing::warn!("[Bluetooth] ConnectProfile(A2DP) warning: {}", e);
        }
    }
    // Let A2DP codec negotiation settle before disconnecting HFP
    tokio::time::sleep(Duration::from_millis(1200)).await;
    let still_music = {
        let s = state_ref.read().await;
        s.bt_mode == "music"
    };
    if still_music {
        if let Err(e) = dbus_call(
            &conn,
            "org.bluez",
            &path,
            "org.bluez.Device1",
            "DisconnectProfile",
            &(HFP_AG_UUID,),
        )
        .await
        {
            tracing::debug!("[Bluetooth] DisconnectProfile(HFP) warning: {}", e);
        }
    }
    trigger_autoplay(state_ref, autoplay_running);
}

fn trigger_autoplay(state_ref: Arc<RwLock<PlayerState>>, autoplay_running: Arc<AtomicBool>) {
    if autoplay_running
        .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
        .is_err()
    {
        return;
    }

    tokio::spawn(async move {
        for attempt in 0..20 {
            tokio::time::sleep(Duration::from_millis(500)).await;
            {
                let s = state_ref.read().await;
                if !s.bluetooth_active || !s.bt_connected {
                    break;
                }
                if s.bt_status == "playing" {
                    tracing::info!(
                        "[Bluetooth] Auto-play active (status is playing on attempt {})",
                        attempt + 1
                    );
                    break;
                }
            }
            call_media_method("Play").await;
        }
        autoplay_running.store(false, Ordering::SeqCst);
    });
}

async fn monitor_loop(
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Arc<LyricsManager>,
    aplay_proc: Arc<StdMutex<Option<Child>>>,
    aplay_dev: Arc<StdMutex<String>>,
    autoplay_running: Arc<AtomicBool>,
) {
    let mut was_connected = false;
    let mut last_art_url = String::new();
    let mut last_lyrics_track = (String::new(), String::new());
    let mut last_cover_track: (String, String, String) =
        (String::new(), String::new(), String::new());
    let mut dbus_conn: Option<zbus::Connection> = None;
    let mut last_respawn_time: Option<Instant> = None;
    let mut last_bluealsa_owner: Option<String> = None;
    let mut connected_without_a2dp_since: Option<Instant> = None;
    let mut last_a2dp_heal: Option<Instant> = None;

    loop {
        tokio::time::sleep(Duration::from_millis(1000)).await;

        let cur_mode = {
            let s = state_ref.read().await;
            s.bt_mode.clone()
        };

        if dbus_conn.is_none() {
            match zbus::Connection::system().await {
                Ok(c) => dbus_conn = Some(c),
                Err(e) => {
                    tracing::debug!("[Bluetooth] System D-Bus unavailable: {}", e);
                    continue;
                }
            }
        }

        let conn = dbus_conn.as_ref().unwrap();
        let reply = match dbus_call(
            conn,
            "org.bluez",
            "/",
            "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects",
            &(),
        )
        .await
        {
            Ok(r) => r,
            Err(e) => {
                tracing::warn!("[Bluetooth] D-Bus GetManagedObjects error: {}", e);
                dbus_conn = None;
                continue;
            }
        };

        if let Ok(objects) = reply.body().deserialize::<ManagedObjects>() {
            let mut player_path: Option<String> = None;
            for (path, ifaces) in &objects {
                if ifaces.contains_key("org.bluez.MediaPlayer1") {
                    player_path = Some(path.as_str().to_string());
                    break;
                }
            }

            let mut found_connected_dev = false;
            let mut dev_name = String::new();
            let mut dev_addr = String::new();
            let mut dev_path_found: Option<String> = None;

            for (path, ifaces) in &objects {
                if let Some(dev) = ifaces.get("org.bluez.Device1") {
                    let connected = dev.get("Connected").map(val_to_bool).unwrap_or(false);
                    if connected
                        && is_audio_device_props(path.as_str(), dev, player_path.as_deref())
                    {
                        found_connected_dev = true;
                        dev_path_found = Some(path.as_str().to_string());
                        dev_addr = dev.get("Address").map(val_to_str).unwrap_or_default();
                        dev_name = dev
                            .get("Alias")
                            .or_else(|| dev.get("Name"))
                            .map(val_to_str)
                            .unwrap_or_default();
                        break;
                    }
                }
            }

            let just_connected = found_connected_dev && !was_connected;
            let just_disconnected = !found_connected_dev && was_connected;

            {
                let mut s = state_ref.write().await;
                s.bt_connected = found_connected_dev;
                if found_connected_dev {
                    s.bt_device_name = dev_name.clone();
                } else {
                    s.bt_device_name.clear();
                }
            }

            let adapter_discoverable = objects
                .iter()
                .find(|(p, _)| p.as_str() == "/org/bluez/hci0")
                .and_then(|(_, ifaces)| ifaces.get("org.bluez.Adapter1"))
                .and_then(|ad| ad.get("Discoverable"))
                .map(val_to_bool)
                .unwrap_or(false);

            if found_connected_dev && cur_mode == "music" && adapter_discoverable {
                // Always keep ISCAN off while connected (even if set_mode was called while already connected)
                set_adapter_properties(conn, false, false).await;
            }

            if just_connected && cur_mode == "music" {
                tracing::info!(
                    "[Bluetooth] Device connected: {}. Disabling ISCAN/SNIFF and triggering auto-play...",
                    dev_name
                );
                // Stop inquiry scanning while streaming audio over BCM43438A1 UART
                set_adapter_properties(conn, false, false).await;

                // Disable ACL SNIFF power-save mode on the active link (best-effort)
                if !dev_addr.is_empty() {
                    let addr_clone = dev_addr.clone();
                    tokio::spawn(async move {
                        let _ = tokio::process::Command::new("hcitool")
                            .args(["lp", &addr_clone, "RSWITCH"])
                            .stdout(Stdio::null())
                            .stderr(Stdio::null())
                            .status()
                            .await;
                    });
                }

                // In music-only mode, disconnect HFP after A2DP settles to avoid AT +CIEV/SCO interruptions
                if cur_mode == "music" {
                    if let Some(dp) = dev_path_found.clone() {
                        let sr_hfp = state_ref.clone();
                        let conn_hfp = conn.clone();
                        tokio::spawn(async move {
                            tokio::time::sleep(Duration::from_millis(1500)).await;
                            let still_music = {
                                let s = sr_hfp.read().await;
                                s.bt_mode == "music" && s.bt_connected
                            };
                            if still_music {
                                let _ = dbus_call(
                                    &conn_hfp,
                                    "org.bluez",
                                    &dp,
                                    "org.bluez.Device1",
                                    "DisconnectProfile",
                                    &(HFP_AG_UUID,),
                                )
                                .await;
                            }
                        });
                    }
                }

                trigger_autoplay(state_ref.clone(), autoplay_running.clone());
            } else if just_disconnected && cur_mode != "off" {
                // Restore discoverable/pairable so devices can reconnect or pair when idle
                set_adapter_properties(conn, true, true).await;
            }

            let has_a2dp_transport = dev_path_found
                .as_deref()
                .map(|dp| {
                    objects.iter().any(|(p, ifaces)| {
                        p.as_str().starts_with(dp)
                            && ifaces.contains_key("org.bluez.MediaTransport1")
                    })
                })
                .unwrap_or(false);

            if found_connected_dev && cur_mode == "music" && !has_a2dp_transport {
                let since = connected_without_a2dp_since.get_or_insert_with(Instant::now);
                let heal_ready = last_a2dp_heal
                    .map(|t| t.elapsed() >= Duration::from_secs(15))
                    .unwrap_or(true);
                if since.elapsed() >= Duration::from_secs(5) && heal_ready {
                    if let Some(dp) = dev_path_found.clone() {
                        last_a2dp_heal = Some(Instant::now());
                        tracing::warn!(
                            "[Bluetooth] Conectado sin transporte A2DP; reconectando perfil A2DP..."
                        );
                        let conn_heal = conn.clone();
                        tokio::spawn(async move {
                            if let Err(e) = dbus_call(
                                &conn_heal,
                                "org.bluez",
                                &dp,
                                "org.bluez.Device1",
                                "ConnectProfile",
                                &(AUDIO_SOURCE_UUID,),
                            )
                            .await
                            {
                                tracing::warn!(
                                    "[Bluetooth] Reconexión automática A2DP falló: {}",
                                    e
                                );
                            }
                        });
                    }
                }
            } else {
                connected_without_a2dp_since = None;
            }

            if found_connected_dev && player_path.is_some() && cur_mode == "music" {
                let p_str = player_path.unwrap();
                let props_reply = dbus_call(
                    conn,
                    "org.bluez",
                    &p_str,
                    "org.freedesktop.DBus.Properties",
                    "GetAll",
                    &("org.bluez.MediaPlayer1",),
                )
                .await;

                if let Ok(p_msg) = props_reply {
                    if let Ok(props) = p_msg
                        .body()
                        .deserialize::<HashMap<String, zbus::zvariant::OwnedValue>>()
                    {
                        let status = props
                            .get("Status")
                            .map(val_to_str)
                            .unwrap_or_else(|| "stopped".to_string())
                            .to_lowercase();

                        let raw_pos_ms = props
                            .get("Position")
                            .and_then(|v| value_as_u32(&**v));

                        let mut title = String::new();
                        let mut artist = String::new();
                        let mut album = String::new();
                        let mut dur_ms = 0u32;
                        let mut art_url = String::new();

                        if let Some(track_val) = props.get("Track") {
                            if let Value::Dict(dict) = &**track_val {
                                for (k, v) in dict.iter() {
                                    if let Some(key) = value_as_str(k) {
                                        match key.as_str() {
                                            "Title" => {
                                                if let Some(s) = value_as_str(v) {
                                                    title = s;
                                                }
                                            }
                                            "Artist" => {
                                                if let Some(s) = value_as_str(v) {
                                                    artist = s;
                                                }
                                            }
                                            "Album" => {
                                                if let Some(s) = value_as_str(v) {
                                                    album = s;
                                                }
                                            }
                                            "Duration" => {
                                                if let Some(d) = value_as_u32(v) {
                                                    dur_ms = d;
                                                }
                                            }
                                            "mpris:artUrl" | "ArtUrl" => {
                                                if let Some(s) = value_as_str(v) {
                                                    art_url = s;
                                                }
                                            }
                                            _ => {}
                                        }
                                    }
                                }
                            }
                        }

                        {
                            let now = Instant::now();
                            let dur_s = (dur_ms as f64) / 1000.0;
                            let mut s = state_ref.write().await;
                            s.bt_status = status.clone();
                            s.bt_title = title.clone();
                            s.bt_artist = artist.clone();
                            s.bt_album = album.clone();
                            s.bt_duration = dur_s;
                            s.bt_clock.update(
                                now,
                                (artist.clone(), title.clone(), album.clone()),
                                &status,
                                dur_s,
                                raw_pos_ms,
                            );
                            s.bt_elapsed = s.bt_clock.current_elapsed(now);
                        }

                        if !title.is_empty()
                            && (artist != last_lyrics_track.0 || title != last_lyrics_track.1)
                        {
                            last_lyrics_track = (artist.clone(), title.clone());
                            lyrics
                                .request_for_track(&artist, &title, &album, (dur_ms as f64) / 1000.0)
                                .await;
                        }

                        if !art_url.is_empty() && art_url != last_art_url {
                            last_art_url = art_url.clone();
                            last_cover_track = (artist.clone(), title.clone(), album.clone());
                            process_cover_art(&art_url, state_ref.clone()).await;
                        } else if !title.is_empty()
                            && (artist.clone(), title.clone(), album.clone()) != last_cover_track
                        {
                            let prev_album = last_cover_track.2.clone();
                            last_cover_track = (artist.clone(), title.clone(), album.clone());
                            if art_url.is_empty() {
                                last_art_url.clear();
                                let _ = std::fs::remove_file("/tmp/current_cover.bmp");
                                if album.is_empty() || album != prev_album {
                                    let mut s = state_ref.write().await;
                                    s.bt_cover_url.clear();
                                }
                                let sr = state_ref.clone();
                                let artist_c = artist.clone();
                                let album_c = album.clone();
                                let title_c = title.clone();
                                tokio::spawn(async move {
                                    // Stagger BT cover lookup behind lyrics fetch to avoid USB-Ethernet bursts on Pi 3B
                                    tokio::time::sleep(Duration::from_millis(450)).await;
                                    let resolved =
                                        crate::musicbrainz::resolve_cover_art_url_sized(
                                            &artist_c,
                                            &album_c,
                                            &title_c,
                                            "",
                                            true,
                                        )
                                        .await;
                                    if !resolved.is_empty() {
                                        let mut s = sr.write().await;
                                        if s.bluetooth_active
                                            && s.bt_artist == artist_c
                                            && s.bt_title == title_c
                                        {
                                            s.bt_cover_url = resolved.clone();
                                            tracing::info!(
                                                "[Cover] Portada Bluetooth resuelta: {} - {} -> {}",
                                                artist_c,
                                                title_c,
                                                resolved
                                            );
                                        }
                                    }
                                });
                            }
                        }
                    }
                }
            } else if !found_connected_dev {
                last_art_url.clear();
                last_lyrics_track = (String::new(), String::new());
                last_cover_track = (String::new(), String::new(), String::new());
                let clear_cover = cur_mode != "off" || was_connected;
                if clear_cover {
                    let _ = std::fs::remove_file("/tmp/current_cover.bmp");
                    let _ = std::fs::remove_file("/tmp/current_cover.jpg");
                    lyrics.clear().await;
                }
                let mut s = state_ref.write().await;
                s.bt_status = "stopped".to_string();
                s.bt_title.clear();
                s.bt_artist.clear();
                s.bt_album.clear();
                s.bt_duration = 0.0;
                s.bt_elapsed = 0.0;
                s.bt_clock.reset(Instant::now());
                if clear_cover {
                    s.bt_cover_url.clear();
                }
            } else {
                last_lyrics_track = (String::new(), String::new());
                last_cover_track = (String::new(), String::new(), String::new());
                let mut s = state_ref.write().await;
                s.bt_status = "stopped".to_string();
                s.bt_clock.set_stopped(Instant::now());
            }

            was_connected = found_connected_dev;

            // Ensure bluealsa-aplay stays alive and routed to the best currently available ALSA device
            let cur_mode_now = {
                let s = state_ref.read().await;
                s.bt_mode.clone()
            };
            if cur_mode_now == "music" {
                let (dac_id, vl, vr, ml, mr) = {
                    let mut s = state_ref.write().await;
                    let d = refresh_usb_dac(&mut s);
                    (d, s.vol_l, s.vol_r, s.mute_l, s.mute_r)
                };
                let desired_dev = resolve_alsa_device(&dac_id, Some("bt_vol"));
                let current_dev = aplay_dev.lock().unwrap().clone();
                let dev_changed = !current_dev.is_empty() && desired_dev != current_dev;

                let is_dead = {
                    let mut lock = aplay_proc.lock().unwrap();
                    if let Some(child) = lock.as_mut() {
                        match child.try_wait() {
                            Ok(Some(status)) => {
                                tracing::warn!(
                                    "[Bluetooth] bluealsa-aplay exited unexpectedly ({})",
                                    status
                                );
                                *lock = None;
                                true
                            }
                            Ok(None) => false,
                            Err(_) => true,
                        }
                    } else {
                        true
                    }
                };

                let cur_bluealsa_owner: Option<String> = dbus_call(
                    conn,
                    "org.freedesktop.DBus",
                    "/org/freedesktop/DBus",
                    "org.freedesktop.DBus",
                    "GetNameOwner",
                    &("org.bluealsa",),
                )
                .await
                .ok()
                .and_then(|reply| reply.body().deserialize::<String>().ok());
                let bluealsa_restarted = match (&last_bluealsa_owner, &cur_bluealsa_owner) {
                    (Some(prev), Some(curr)) if prev != curr => {
                        tracing::warn!(
                            "[Bluetooth] org.bluealsa D-Bus owner changed ({} -> {}), restarting bluealsa-aplay",
                            prev,
                            curr
                        );
                        true
                    }
                    _ => false,
                };
                if let Some(curr) = cur_bluealsa_owner {
                    last_bluealsa_owner = Some(curr);
                }

                let cooldown_ok = last_respawn_time
                    .map(|t| t.elapsed() >= Duration::from_secs(2))
                    .unwrap_or(true);

                if dev_changed || bluealsa_restarted || (is_dead && cooldown_ok) {
                    if dev_changed {
                        tracing::info!(
                            "[Bluetooth] Audio device changed ({} -> {}), restarting bluealsa-aplay",
                            current_dev,
                            desired_dev
                        );
                    }
                    let old_child = {
                        let mut lock = aplay_proc.lock().unwrap();
                        lock.take()
                    };
                    if let Some(child) = old_child {
                        kill_children_blocking(vec![child]).await;
                    }
                    spawn_bluealsa_aplay(&desired_dev, &dac_id, &aplay_proc, &aplay_dev).await;
                    sync_external_volume(vl, vr, ml, mr, &dac_id);
                    last_respawn_time = Some(Instant::now());
                }
            }
        }
    }
}

async fn process_cover_art(art_url: &str, state_ref: Arc<RwLock<PlayerState>>) {
    let local_path = if let Some(path) = art_url.strip_prefix("file://") {
        urlencoding_decode(path)
    } else {
        art_url.to_string()
    };

    if Path::new(&local_path).exists() {
        let lp = local_path.clone();
        let _ = tokio::task::spawn_blocking(move || {
            let _ = Command::new("nice")
                .args([
                    "-n",
                    "19",
                    "ffmpeg",
                    "-y",
                    "-i",
                    &lp,
                    "-vf",
                    "scale=240:240",
                    "/tmp/current_cover.bmp",
                ])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status();
        })
        .await;

        let mut s = state_ref.write().await;
        s.bt_cover_url = art_url.to_string();
    }
}

fn urlencoding_decode(s: &str) -> String {
    let mut out = Vec::new();
    let bytes = s.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let Ok(h) =
                u8::from_str_radix(std::str::from_utf8(&bytes[i + 1..i + 3]).unwrap_or(""), 16)
            {
                out.push(h);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).to_string()
}
