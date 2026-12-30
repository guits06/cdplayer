use serde::{Deserialize, Serialize};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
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
pub struct RipStatus {
    pub active: bool,
    pub rip_status: String,
    pub rip_stage: String,
    pub rip_track: i32,
    pub rip_track_title: String,
    pub track_pct: f64,
    pub disc_pct: f64,
    pub completed_tracks: i32,
    pub total_tracks: i32,
    pub speed_x: f64,
    pub bitrate_mbps: f64,
    pub eta_seconds: i32,
    pub bytes_written: u64,
    pub est_total_bytes: u64,
    pub nfs_free_gb: f64,
    pub dest_dir: String,
    pub server_label: String,
    pub format_label: String,
    pub integrity_label: String,
    pub accuraterip_ok: i32,
    pub accuraterip_checked: i32,
    pub accuraterip_label: String,
    pub track_states: Vec<String>,
    pub rip_error: String,
    pub editor_url: String,
    pub album_year: String,
    pub album_genre: String,
    pub disc_number: u32,
    pub disc_total: u32,
}

impl Default for RipStatus {
    fn default() -> Self {
        Self {
            active: false,
            rip_status: "idle".to_string(),
            rip_stage: String::new(),
            rip_track: 0,
            rip_track_title: String::new(),
            track_pct: 0.0,
            disc_pct: 0.0,
            completed_tracks: 0,
            total_tracks: 0,
            speed_x: 0.0,
            bitrate_mbps: 0.0,
            eta_seconds: -1,
            bytes_written: 0,
            est_total_bytes: 0,
            nfs_free_gb: 0.0,
            dest_dir: String::new(),
            server_label: String::new(),
            format_label: String::new(),
            integrity_label: String::new(),
            accuraterip_ok: 0,
            accuraterip_checked: 0,
            accuraterip_label: String::new(),
            track_states: Vec::new(),
            rip_error: String::new(),
            editor_url: String::new(),
            album_year: String::new(),
            album_genre: String::new(),
            disc_number: 0,
            disc_total: 0,
        }
    }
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
    pub rip: RipStatus,
}

pub struct BtPlaybackClock {
    anchor_pos: f64,
    anchor_at: Instant,
    running: bool,
    duration: f64,
    track_key: (String, String, String),
    last_raw_pos_ms: Option<u32>,
    neg_drift_streak: u8,
}

impl BtPlaybackClock {
    pub fn new(now: Instant) -> Self {
        Self {
            anchor_pos: 0.0,
            anchor_at: now,
            running: false,
            duration: 0.0,
            track_key: (String::new(), String::new(), String::new()),
            last_raw_pos_ms: None,
            neg_drift_streak: 0,
        }
    }

    pub fn reset(&mut self, now: Instant) {
        self.anchor_pos = 0.0;
        self.anchor_at = now;
        self.running = false;
        self.duration = 0.0;
        self.track_key = (String::new(), String::new(), String::new());
        self.last_raw_pos_ms = None;
        self.neg_drift_streak = 0;
    }

    pub fn set_stopped(&mut self, now: Instant) {
        self.anchor_pos = self.current_elapsed(now);
        self.anchor_at = now;
        self.running = false;
        self.neg_drift_streak = 0;
    }

    pub fn current_elapsed(&self, now: Instant) -> f64 {
        let mut pos = if self.running {
            self.anchor_pos + now.saturating_duration_since(self.anchor_at).as_secs_f64()
        } else {
            self.anchor_pos
        };
        pos = pos.max(0.0);
        if self.duration > 0.0 {
            pos = pos.min(self.duration);
        }
        pos
    }

    pub fn update(
        &mut self,
        now: Instant,
        track_key: (String, String, String),
        status: &str,
        duration_s: f64,
        raw_pos_ms: Option<u32>,
    ) {
        let valid_ms = raw_pos_ms.filter(|&ms| {
            ms != u32::MAX && !(duration_s > 0.0 && (ms as f64 / 1000.0) > duration_s + 5.0)
        });
        let valid_pos_s = valid_ms.map(|ms| (ms as f64) / 1000.0);

        let track_changed = !track_key.1.is_empty() && track_key != self.track_key;
        let is_playing = status == "playing";
        let prev_elapsed = self.current_elapsed(now);

        if track_changed {
            self.track_key = track_key;
            self.duration = duration_s.max(0.0);
            self.neg_drift_streak = 0;

            let stale = if let Some(pos_s) = valid_pos_s {
                prev_elapsed > 5.0
                    && ((pos_s - prev_elapsed).abs() <= 3.5
                        || (duration_s > 15.0 && pos_s > duration_s - 5.0 && pos_s > 10.0))
            } else {
                true
            };

            self.anchor_pos = if stale {
                0.0
            } else {
                valid_pos_s.unwrap_or(0.0)
            };
            self.last_raw_pos_ms = valid_ms;
            self.anchor_at = now;
            self.running = is_playing;
            return;
        }

        self.duration = duration_s.max(0.0);
        let is_fresh_pos = valid_ms.is_some() && valid_ms != self.last_raw_pos_ms;

        if self.running != is_playing {
            self.anchor_pos = prev_elapsed;
            self.anchor_at = now;
            self.running = is_playing;
            self.neg_drift_streak = 0;

            if status == "stopped" {
                if let Some(p) = valid_pos_s {
                    self.anchor_pos = p;
                }
            } else if !is_playing {
                if is_fresh_pos {
                    if let Some(p) = valid_pos_s {
                        if (p - prev_elapsed).abs() > 1.5 {
                            self.anchor_pos = p;
                        }
                    }
                }
            } else if let Some(p) = valid_pos_s {
                if (p - prev_elapsed).abs() > 1.0 {
                    self.anchor_pos = p;
                }
            }

            if valid_ms.is_some() {
                self.last_raw_pos_ms = valid_ms;
            }
            return;
        }

        if !is_playing {
            self.neg_drift_streak = 0;
            if is_fresh_pos {
                if let Some(p) = valid_pos_s {
                    if (p - self.anchor_pos).abs() > 0.5 || p == 0.0 {
                        self.anchor_pos = p;
                        self.anchor_at = now;
                    }
                }
            }
            if valid_ms.is_some() {
                self.last_raw_pos_ms = valid_ms;
            }
            return;
        }

        if !is_fresh_pos {
            return;
        }

        let p = valid_pos_s.unwrap();
        let err = p - prev_elapsed;
        self.last_raw_pos_ms = valid_ms;

        if err.abs() > 2.5 {
            self.anchor_pos = p;
            self.anchor_at = now;
            self.neg_drift_streak = 0;
        } else if err > 0.50 {
            self.anchor_pos = prev_elapsed + err * 0.45;
            self.anchor_at = now;
            self.neg_drift_streak = 0;
        } else if err < -0.50 {
            self.neg_drift_streak = self.neg_drift_streak.saturating_add(1);
            if self.neg_drift_streak >= 2 {
                self.anchor_pos = (prev_elapsed + err * 0.40).max(0.0);
                self.anchor_at = now;
                self.neg_drift_streak = 0;
            }
        } else {
            self.neg_drift_streak = 0;
        }
    }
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
    pub pc_status_label: String,
    pub buffer_ms: i32,
    pub buffer_fill_pct: i32,
    pub pause_position: f64,
    pub album_title: String,
    pub album_artist: String,
    pub cover_url: String,
    pub bt_cover_url: String,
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
    pub bt_clock: BtPlaybackClock,

    // Volumes and mutes
    pub vol_l: i32,
    pub vol_r: i32,
    pub mute_l: bool,
    pub mute_r: bool,

    // Rip status (additive nested object in /api/status)
    pub album_year: String,
    pub album_genre: String,
    pub disc_number: u32,
    pub disc_total: u32,
    pub rip_cover_id: String,
    pub rip_cancel: Option<Arc<AtomicBool>>,
    pub rip: RipStatus,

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
            pc_status_label: String::new(),
            buffer_ms: 2500,
            buffer_fill_pct: 0,
            pause_position: 0.0,
            album_title: String::new(),
            album_artist: String::new(),
            cover_url: String::new(),
            bt_cover_url: String::new(),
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
            bt_clock: BtPlaybackClock::new(Instant::now()),

            vol_l: 100,
            vol_r: 100,
            mute_l: false,
            mute_r: false,

            album_year: String::new(),
            album_genre: String::new(),
            disc_number: 0,
            disc_total: 0,
            rip_cover_id: String::new(),
            rip_cancel: None,
            rip: RipStatus::default(),

            fallback_p_read: None,
            fallback_p_play: None,
        }
    }

    pub fn cancel_active_rip(&mut self, reason: &str) {
        if let Some(flag) = self.rip_cancel.take() {
            flag.store(true, Ordering::SeqCst);
        }
        unsafe {
            crate::cdda_ffi::cdda_rip_stop();
        }
        if self.rip.active {
            self.rip.active = false;
            self.rip.rip_status = "cancelled".to_string();
            self.rip.rip_stage = reason.to_string();
        }
    }

    pub fn reset_rip_for_disc_change(&mut self, _reason: &str) {
        if let Some(flag) = self.rip_cancel.take() {
            flag.store(true, Ordering::SeqCst);
        }
        unsafe {
            crate::cdda_ffi::cdda_rip_stop();
        }
        self.rip = RipStatus::default();
    }

    pub fn clear_disc_state(&mut self, reason: &str) {
        self.reset_rip_for_disc_change(reason);
        self.tracks.clear();
        self.album_title.clear();
        self.album_artist.clear();
        self.album_year.clear();
        self.album_genre.clear();
        self.disc_number = 0;
        self.disc_total = 0;
        self.rip_cover_id.clear();
        self.cover_url.clear();
        self.toc_offsets.clear();
        self.toc_leadout = 0;
        self.current_track = 1;
        self.pause_position = 0.0;
        self.bytes_played = 0;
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
            album_artist: if self.pc_audio_active {
                self.pc_status_label.clone()
            } else {
                self.album_artist.clone()
            },
            cover_url: if self.bluetooth_active {
                self.bt_cover_url.clone()
            } else {
                self.cover_url.clone()
            },
            bluetooth_active: self.bluetooth_active,
            bt_mode: self.bt_mode.clone(),
            bt_connected: self.bt_connected,
            bt_device_name: self.bt_device_name.clone(),
            bt_title: self.bt_title.clone(),
            bt_artist: self.bt_artist.clone(),
            bt_album: self.bt_album.clone(),
            bt_status: self.bt_status.clone(),
            bt_duration: self.bt_duration,
            bt_elapsed: if self.bluetooth_active {
                self.bt_clock.current_elapsed(Instant::now())
            } else {
                0.0
            },
            vol_l: self.vol_l,
            vol_r: self.vol_r,
            mute_l: self.mute_l,
            mute_r: self.mute_r,
            bit_perfect,
            rip: {
                let mut rip = self.rip.clone();
                rip.album_year = self.album_year.clone();
                rip.album_genre = self.album_genre.clone();
                rip.disc_number = self.disc_number;
                rip.disc_total = self.disc_total;
                if rip.editor_url.is_empty() {
                    rip.editor_url = "http://192.168.0.212:8000/rip.html".to_string();
                }
                rip
            },
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;

    fn tk(artist: &str, title: &str, album: &str) -> (String, String, String) {
        (artist.to_string(), title.to_string(), album.to_string())
    }

    #[test]
    fn bt_clock_advances_monotonically_and_filters_invalid_positions() {
        let t0 = Instant::now();
        let mut c = BtPlaybackClock::new(t0);
        c.update(t0, tk("A", "Song 1", "Alb"), "playing", 180.0, Some(10_000));
        assert!((c.current_elapsed(t0) - 10.0).abs() < 1e-6);

        let t1 = t0 + Duration::from_millis(500);
        assert!((c.current_elapsed(t1) - 10.5).abs() < 1e-6);

        // Missing Position (None), u32::MAX, and out-of-range must NOT jump
        c.update(t1, tk("A", "Song 1", "Alb"), "playing", 180.0, None);
        assert!((c.current_elapsed(t1) - 10.5).abs() < 1e-6);
        let t2 = t0 + Duration::from_millis(1000);
        c.update(t2, tk("A", "Song 1", "Alb"), "playing", 180.0, Some(u32::MAX));
        assert!((c.current_elapsed(t2) - 11.0).abs() < 1e-6);
        let t3 = t0 + Duration::from_millis(1500);
        c.update(t3, tk("A", "Song 1", "Alb"), "playing", 180.0, Some(300_000));
        assert!((c.current_elapsed(t3) - 11.5).abs() < 1e-6);
    }

    #[test]
    fn bt_clock_ignores_duplicates_and_small_jitter() {
        let t0 = Instant::now();
        let mut c = BtPlaybackClock::new(t0);
        c.update(t0, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(20_000));

        // Duplicate raw pos_ms while advancing 1.0s
        let t1 = t0 + Duration::from_millis(1000);
        c.update(t1, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(20_000));
        assert!((c.current_elapsed(t1) - 21.0).abs() < 1e-6);

        // Small -0.40s jitter stays inside +-0.50s deadband
        let t2 = t0 + Duration::from_millis(1500);
        c.update(t2, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(21_100));
        assert!((c.current_elapsed(t2) - 21.5).abs() < 1e-6);
    }

    #[test]
    fn bt_clock_rejects_stale_position_on_track_change() {
        let t0 = Instant::now();
        let mut c = BtPlaybackClock::new(t0);
        c.update(t0, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(150_000));

        // New track reported while AVRCP still carries Song 1's 150s position
        let t1 = t0 + Duration::from_millis(500);
        c.update(t1, tk("A", "Song 2", "Alb"), "playing", 180.0, Some(150_500));
        assert!((c.current_elapsed(t1) - 0.0).abs() < 1e-6);

        // Repeated stale reading ignored
        let t2 = t0 + Duration::from_millis(1000);
        c.update(t2, tk("A", "Song 2", "Alb"), "playing", 180.0, Some(150_500));
        assert!((c.current_elapsed(t2) - 0.5).abs() < 1e-6);
    }

    #[test]
    fn bt_clock_filters_one_shot_backward_packet_and_snaps_large_seek() {
        let t0 = Instant::now();
        let mut c = BtPlaybackClock::new(t0);
        c.update(t0, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(50_000));

        // Single delayed packet (-1.0s) must be ignored
        let t1 = t0 + Duration::from_millis(1000);
        c.update(t1, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(50_000)); // duplicate ignored
        let t2 = t0 + Duration::from_millis(2000);
        c.update(t2, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(51_000)); // fresh, err = -1.0s (streak=1)
        assert!((c.current_elapsed(t2) - 52.0).abs() < 1e-6);

        // Second consecutive fresh backward packet (err = -1.0s, streak=2) gently corrects
        let t3 = t0 + Duration::from_millis(2500);
        c.update(t3, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(51_500));
        assert!((c.current_elapsed(t3) - 52.1).abs() < 1e-6);

        // Large forward seek snaps immediately
        let t4 = t0 + Duration::from_millis(3000);
        c.update(t4, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(65_000));
        assert!((c.current_elapsed(t4) - 65.0).abs() < 1e-6);

        // Large backward seek snaps immediately
        let t5 = t0 + Duration::from_millis(3500);
        c.update(t5, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(40_000));
        assert!((c.current_elapsed(t5) - 40.0).abs() < 1e-6);
    }

    #[test]
    fn bt_clock_pause_resume_holds_position() {
        let t0 = Instant::now();
        let mut c = BtPlaybackClock::new(t0);
        c.update(t0, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(30_000));

        let t1 = t0 + Duration::from_millis(1200);
        // Pause with slightly stale position (30.5s vs 31.2s) -> holds 31.2s
        c.update(t1, tk("A", "Song 1", "Alb"), "paused", 200.0, Some(30_500));
        assert!((c.current_elapsed(t1) - 31.2).abs() < 1e-6);

        // Time passes while paused -> stays frozen
        let t2 = t1 + Duration::from_secs(5);
        assert!((c.current_elapsed(t2) - 31.2).abs() < 1e-6);

        // Resume with nearby position -> continues smoothly from 31.2s
        c.update(t2, tk("A", "Song 1", "Alb"), "playing", 200.0, Some(31_000));
        let t3 = t2 + Duration::from_millis(500);
        assert!((c.current_elapsed(t3) - 31.7).abs() < 1e-6);
    }

    #[test]
    fn snapshot_preserves_legacy_fields_and_exposes_rip_object() {
        let snap = PlayerState::new().snapshot();
        let val = serde_json::to_value(&snap).expect("snapshot serializes");
        let obj = val.as_object().expect("snapshot is JSON object");

        for key in [
            "state",
            "current_track",
            "tracks",
            "dac_name",
            "elapsed_time",
            "error_message",
            "pc_audio_active",
            "buffer_ms",
            "buffer_fill_pct",
            "album_title",
            "album_artist",
            "cover_url",
            "bluetooth_active",
            "bt_mode",
            "bt_connected",
            "bt_device_name",
            "bt_title",
            "bt_artist",
            "bt_album",
            "bt_status",
            "bt_duration",
            "bt_elapsed",
            "vol_l",
            "vol_r",
            "mute_l",
            "mute_r",
            "bit_perfect",
            "rip",
        ] {
            assert!(obj.contains_key(key), "missing key: {}", key);
        }

        let rip = obj["rip"].as_object().expect("rip is object");
        assert_eq!(rip["active"], serde_json::json!(false));
        assert_eq!(rip["rip_status"], serde_json::json!("idle"));
        assert_eq!(rip["eta_seconds"], serde_json::json!(-1));
        assert_eq!(rip["disc_number"], serde_json::json!(0));
        assert_eq!(rip["disc_total"], serde_json::json!(0));
    }

    #[test]
    fn reset_rip_and_pc_audio_label_isolation() {
        let mut s = PlayerState::new();
        s.album_artist = "Anri".to_string();
        s.album_title = "Timely!!".to_string();
        s.album_year = "1983".to_string();
        s.album_genre = "City Pop".to_string();
        s.disc_number = 2;
        s.disc_total = 3;
        s.pc_audio_active = true;
        s.pc_status_label = "eruchi • 24-bit/48kHz • 1.7ms".to_string();

        let snap_pc = s.snapshot();
        assert_eq!(snap_pc.album_artist, "eruchi • 24-bit/48kHz • 1.7ms");
        assert_eq!(s.album_artist, "Anri");
        assert_eq!(snap_pc.rip.disc_number, 2);
        assert_eq!(snap_pc.rip.disc_total, 3);

        s.pc_audio_active = false;
        assert_eq!(s.snapshot().album_artist, "Anri");

        s.rip.active = false;
        s.rip.rip_status = "done".to_string();
        s.rip.disc_pct = 100.0;
        s.reset_rip_for_disc_change("Cambio de disco");
        assert_eq!(s.rip.rip_status, "idle");
        assert_eq!(s.rip.disc_pct, 0.0);

        s.rip.rip_status = "error".to_string();
        s.clear_disc_state("Disco expulsado");
        assert_eq!(s.rip.rip_status, "idle");
        assert_eq!(s.disc_number, 0);
        assert_eq!(s.disc_total, 0);
        assert!(s.album_artist.is_empty());
        assert!(s.album_year.is_empty());
        assert!(s.album_genre.is_empty());
    }
}
