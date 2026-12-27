use crate::hardware::{
    kill_children_blocking, refresh_usb_dac, resolve_alsa_device, spawn_stderr_logger,
    sync_external_volume,
};
use crate::playback::stop_playback_unsafe;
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

fn val_to_u32(val: &zbus::zvariant::OwnedValue) -> u32 {
    value_as_u32(&**val).unwrap_or(0)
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

    match Command::new("bluealsa-aplay")
        .args([
            "-D",
            alsa_dev,
            "--volume=none",
            "--profile-a2dp",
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
                "[Bluetooth] bluealsa-aplay started on {} (PID: {})",
                alsa_dev,
                pid
            );
        }
        Err(e) => {
            tracing::error!("[Bluetooth] Error starting bluealsa-aplay on {}: {}", alsa_dev, e);
        }
    }
}

impl BluetoothController {
    pub fn new(state_ref: Arc<RwLock<PlayerState>>) -> Self {
        let aplay_proc = Arc::new(StdMutex::new(None));
        let aplay_dev = Arc::new(StdMutex::new(String::new()));
        let autoplay_running = Arc::new(AtomicBool::new(false));

        let ctl = Self {
            state_ref: state_ref.clone(),
            aplay_proc: aplay_proc.clone(),
            aplay_dev: aplay_dev.clone(),
            autoplay_running: autoplay_running.clone(),
        };

        let sr = state_ref;
        let ap = aplay_proc;
        let ad = aplay_dev;
        let ar = autoplay_running;
        tokio::spawn(async move {
            monitor_loop(sr, ap, ad, ar).await;
        });

        ctl
    }

    pub async fn set_mode(&self, mode: &str) {
        tracing::info!("[Bluetooth] set_mode called with: {}", mode);
        if mode == "off" {
            self.disable().await;
            return;
        }

        if mode == "music" || mode == "both" {
            stop_playback_unsafe(self.state_ref.clone()).await;
            let mut s = self.state_ref.write().await;
            s.pc_audio_active = false;
            s.pc_session_connected = false;
            s.pc_client_label.clear();
            s.bluetooth_active = true;
            s.state = "bluetooth".to_string();
            s.bt_mode = mode.to_string();
            s.error_message.clear();
        } else if mode == "voip" {
            crate::pc_audio::stop_pc_audio_receiver(self.state_ref.clone(), false).await;
            let mut s = self.state_ref.write().await;
            s.bt_mode = "voip".to_string();
            if s.state == "bluetooth" {
                s.bluetooth_active = false;
                s.state = "idle".to_string();
            }
        }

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

        if mode == "music" || mode == "both" {
            self.start_aplay().await;
        } else {
            self.stop_aplay().await;
        }

        let mode_str = mode.to_string();
        let sr = self.state_ref.clone();
        let ar = self.autoplay_running.clone();
        tokio::spawn(async move {
            auto_connect_and_apply(&mode_str, sr, ar).await;
        });
    }

    pub async fn enable(&self, has_voip_capability: bool) {
        let mode = if has_voip_capability { "both" } else { "music" };
        self.set_mode(mode).await;
    }

    pub async fn disable(&self) {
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
            if active {
                s.cover_url.clear();
            }
            if s.state == "bluetooth" {
                s.state = "idle".to_string();
            }
            active
        };

        if !was_active {
            return;
        }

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

    pub async fn toggle(&self, has_voip_capability: bool) {
        let (is_active, cur_mode) = {
            let s = self.state_ref.read().await;
            (s.bluetooth_active, s.bt_mode.clone())
        };

        if cur_mode != "off" || is_active {
            self.disable().await;
        } else {
            let mode = if has_voip_capability { "both" } else { "music" };
            self.set_mode(mode).await;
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
    mode: &str,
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
        "[Bluetooth] Connecting {} ({}) for mode '{}'...",
        candidate_name,
        path,
        mode
    );

    let mut initial_connected_uuid: Option<&str> = None;
    if !is_connected {
        let init_uuid = if mode == "voip" {
            HFP_AG_UUID
        } else {
            AUDIO_SOURCE_UUID
        };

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

    if mode == "voip" {
        if initial_connected_uuid != Some(HFP_AG_UUID) {
            if let Err(e) = dbus_call(
                &conn,
                "org.bluez",
                &path,
                "org.bluez.Device1",
                "ConnectProfile",
                &(HFP_AG_UUID,),
            )
            .await
            {
                tracing::warn!("[Bluetooth] ConnectProfile(HFP) warning: {}", e);
            }
        }
        if let Err(e) = dbus_call(
            &conn,
            "org.bluez",
            &path,
            "org.bluez.Device1",
            "DisconnectProfile",
            &(AUDIO_SOURCE_UUID,),
        )
        .await
        {
            tracing::debug!("[Bluetooth] DisconnectProfile(A2DP) warning: {}", e);
        }
    } else if mode == "music" {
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
    } else if mode == "both" {
        if initial_connected_uuid != Some(HFP_AG_UUID) {
            if let Err(e) = dbus_call(
                &conn,
                "org.bluez",
                &path,
                "org.bluez.Device1",
                "ConnectProfile",
                &(HFP_AG_UUID,),
            )
            .await
            {
                tracing::warn!("[Bluetooth] ConnectProfile(HFP) warning: {}", e);
            }
        }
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
        trigger_autoplay(state_ref, autoplay_running);
    }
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
    aplay_proc: Arc<StdMutex<Option<Child>>>,
    aplay_dev: Arc<StdMutex<String>>,
    autoplay_running: Arc<AtomicBool>,
) {
    let mut was_connected = false;
    let mut last_art_url = String::new();
    let mut dbus_conn: Option<zbus::Connection> = None;
    let mut last_respawn_time: Option<Instant> = None;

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

            // If in VoIP-only mode and an A2DP MediaPlayer appears, disconnect A2DP cleanly
            if found_connected_dev && cur_mode == "voip" {
                if let Some(ref p_str) = player_path {
                    if let Some((dev_path, _)) = p_str.rsplit_once('/') {
                        let _ = dbus_call(
                            conn,
                            "org.bluez",
                            dev_path,
                            "org.bluez.Device1",
                            "DisconnectProfile",
                            &(AUDIO_SOURCE_UUID,),
                        )
                        .await;
                    }
                }
            }

            let adapter_discoverable = objects
                .iter()
                .find(|(p, _)| p.as_str() == "/org/bluez/hci0")
                .and_then(|(_, ifaces)| ifaces.get("org.bluez.Adapter1"))
                .and_then(|ad| ad.get("Discoverable"))
                .map(val_to_bool)
                .unwrap_or(false);

            if found_connected_dev && (cur_mode == "music" || cur_mode == "both") && adapter_discoverable {
                // Always keep ISCAN off while connected (even if set_mode was called while already connected)
                set_adapter_properties(conn, false, false).await;
            }

            if just_connected && (cur_mode == "music" || cur_mode == "both") {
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

            if found_connected_dev
                && player_path.is_some()
                && (cur_mode == "music" || cur_mode == "both")
            {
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

                        let pos_ms = props.get("Position").map(val_to_u32).unwrap_or(0);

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
                            let mut s = state_ref.write().await;
                            s.bt_status = status;
                            s.bt_title = title;
                            s.bt_artist = artist;
                            s.bt_album = album;
                            s.bt_duration = (dur_ms as f64) / 1000.0;
                            s.bt_elapsed = (pos_ms as f64) / 1000.0;
                        }

                        if !art_url.is_empty() && art_url != last_art_url {
                            last_art_url = art_url.clone();
                            process_cover_art(&art_url, state_ref.clone()).await;
                        }
                    }
                }
            } else if !found_connected_dev {
                last_art_url.clear();
                let clear_cover = cur_mode != "off" || was_connected;
                if clear_cover {
                    let _ = std::fs::remove_file("/tmp/current_cover.bmp");
                    let _ = std::fs::remove_file("/tmp/current_cover.jpg");
                }
                let mut s = state_ref.write().await;
                s.bt_status = "stopped".to_string();
                s.bt_title.clear();
                s.bt_artist.clear();
                s.bt_album.clear();
                s.bt_duration = 0.0;
                s.bt_elapsed = 0.0;
                if clear_cover {
                    s.cover_url.clear();
                }
            } else {
                let mut s = state_ref.write().await;
                s.bt_status = "stopped".to_string();
            }

            was_connected = found_connected_dev;

            // Ensure bluealsa-aplay stays alive and routed to the best currently available ALSA device
            let cur_mode_now = {
                let s = state_ref.read().await;
                s.bt_mode.clone()
            };
            if cur_mode_now == "music" || cur_mode_now == "both" {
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

                let cooldown_ok = last_respawn_time
                    .map(|t| t.elapsed() >= Duration::from_secs(2))
                    .unwrap_or(true);

                if dev_changed || (is_dead && cooldown_ok) {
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
            let _ = Command::new("ffmpeg")
                .args(["-y", "-i", &lp, "-vf", "scale=240:240", "/tmp/current_cover.bmp"])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status();
        })
        .await;

        let mut s = state_ref.write().await;
        s.cover_url = art_url.to_string();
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
