use serde::{Deserialize, Serialize};
use std::time::Instant;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TrackInfo {
    pub track: i32,
    pub title: String,
    pub artist: String,
    pub start_lba: i32,
    pub start_sec: f64,
    pub total_sectors: i32,
    pub duration: i32,
    pub formatted_duration: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AudioInterface {
    pub id: String,
    pub name: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PlayerStateSnapshot {
    pub state: String,
    pub current_track: i32,
    pub tracks: Vec<TrackInfo>,
    pub dac_name: String,
    pub elapsed_time: f64,
    pub error_message: String,
    pub pc_audio_active: bool,
    pub buffer_ms: i32,
    pub buffer_fill_pct: i32,
    pub album_title: String,
    pub album_artist: String,
    pub cover_url: String,
    pub bluetooth_active: bool,
    pub bt_mode: String,
    pub bt_connected: bool,
    pub bt_device_name: String,
    pub bt_title: String,
    pub bt_artist: String,
    pub bt_album: String,
    pub bt_status: String,
    pub bt_duration: f64,
    pub bt_elapsed: f64,
    pub vol_l: i32,
    pub vol_r: i32,
    pub mute_l: bool,
    pub mute_r: bool,
    pub bit_perfect: bool,
}

#[allow(dead_code)]
pub struct PlayerState {
    pub state: String,
    pub current_track: i32,
    pub tracks: Vec<TrackInfo>,
    pub dac_name: String,
    pub manual_dac: bool,
    pub error_message: String,
    pub pc_audio_active: bool,
    pub pc_session_connected: bool,
    pub pc_client_label: String,
    pub pc_manual_block_until: Option<Instant>,
    pub saved_cd_artist: Option<String>,
    pub buffer_ms: i32,
    pub buffer_fill_pct: i32,
    pub pause_position: f64,
    pub album_title: String,
    pub album_artist: String,
    pub cover_url: String,
    pub toc_offsets: Vec<(i32, i32)>,
    pub toc_leadout: i32,
    pub recovery_attempts: i32,

    pub bytes_played: u64,
    pub play_start_time: Option<Instant>,
    pub seek_offset_time: f64,
    pub session_id: u64,
    pub last_eject_time: Instant,

    // Bluetooth
    pub bluetooth_active: bool,
    pub bt_mode: String,
    pub bt_connected: bool,
    pub bt_device_name: String,
    pub bt_title: String,
    pub bt_artist: String,
    pub bt_album: String,
    pub bt_status: String,
    pub bt_duration: f64,
    pub bt_elapsed: f64,

    // Volumes and mutes
    pub vol_l: i32,
    pub vol_r: i32,
    pub mute_l: bool,
    pub mute_r: bool,

    // Subprocess handles (if any)
    pub fallback_p_read: Option<std::process::Child>,
    pub fallback_p_play: Option<std::process::Child>,
}

impl PlayerState {
    pub fn new() -> Self {
        Self {
            state: "idle".to_string(),
            current_track: 1,
            tracks: Vec::new(),
            dac_name: "default".to_string(),
            manual_dac: false,
            error_message: String::new(),
            pc_audio_active: false,
            pc_session_connected: false,
            pc_client_label: String::new(),
            pc_manual_block_until: None,
            saved_cd_artist: None,
            buffer_ms: 2500,
            buffer_fill_pct: 0,
            pause_position: 0.0,
            album_title: String::new(),
            album_artist: String::new(),
            cover_url: String::new(),
            toc_offsets: Vec::new(),
            toc_leadout: 0,
            recovery_attempts: 0,

            bytes_played: 0,
            play_start_time: None,
            seek_offset_time: 0.0,
            session_id: 0,
            last_eject_time: Instant::now() - std::time::Duration::from_secs(60),

            bluetooth_active: false,
            bt_mode: "off".to_string(),
            bt_connected: false,
            bt_device_name: String::new(),
            bt_title: String::new(),
            bt_artist: String::new(),
            bt_album: String::new(),
            bt_status: "stopped".to_string(),
            bt_duration: 0.0,
            bt_elapsed: 0.0,

            vol_l: 100,
            vol_r: 100,
            mute_l: false,
            mute_r: false,

            fallback_p_read: None,
            fallback_p_play: None,
        }
    }

    pub fn current_track_lyrics_meta(&self) -> (String, String, String, f64) {
        if let Some(tr) = self.tracks.iter().find(|t| t.track == self.current_track) {
            let artist = if !tr.artist.trim().is_empty() {
                tr.artist.clone()
            } else {
                self.album_artist.clone()
            };
            (artist, tr.title.clone(), self.album_title.clone(), tr.duration as f64)
        } else {
            (String::new(), String::new(), self.album_title.clone(), 0.0)
        }
    }

    pub fn snapshot(&self) -> PlayerStateSnapshot {
        let cur_dur = self
            .tracks
            .iter()
            .find(|t| t.track == self.current_track)
            .map(|t| t.duration as f64)
            .unwrap_or(0.0);

        let mut elapsed = (self.bytes_played as f64) / 176400.0;
        if self.state == "playing" && self.fallback_p_play.is_some() {
            if let Some(start) = self.play_start_time {
                elapsed = (start.elapsed().as_secs_f64() + self.seek_offset_time).max(0.0);
            }
        }
        if cur_dur > 0.0 {
            elapsed = elapsed.min(cur_dur);
        }

        let bit_perfect = self.vol_l >= 100 && self.vol_r >= 100 && !self.mute_l && !self.mute_r;

        PlayerStateSnapshot {
            state: self.state.clone(),
            current_track: self.current_track,
            tracks: self.tracks.clone(),
            dac_name: self.dac_name.clone(),
            elapsed_time: elapsed,
            error_message: self.error_message.clone(),
            pc_audio_active: self.pc_audio_active,
            buffer_ms: self.buffer_ms,
            buffer_fill_pct: self.buffer_fill_pct,
            album_title: self.album_title.clone(),
            album_artist: self.album_artist.clone(),
            cover_url: self.cover_url.clone(),
            bluetooth_active: self.bluetooth_active,
            bt_mode: self.bt_mode.clone(),
            bt_connected: self.bt_connected,
            bt_device_name: self.bt_device_name.clone(),
            bt_title: self.bt_title.clone(),
            bt_artist: self.bt_artist.clone(),
            bt_album: self.bt_album.clone(),
            bt_status: self.bt_status.clone(),
            bt_duration: self.bt_duration,
            bt_elapsed: self.bt_elapsed,
            vol_l: self.vol_l,
            vol_r: self.vol_r,
            mute_l: self.mute_l,
            mute_r: self.mute_r,
            bit_perfect,
        }
    }
}
