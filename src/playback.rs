use crate::bluetooth::BluetoothController;
use crate::cd_monitor::{auto_enrich_musicbrainz, get_track_list};
use crate::cdda_ffi::{self, c_char_to_string, CDStatusC};
use crate::hardware::{
    get_cd_device, kill_children_blocking, refresh_usb_dac, resolve_alsa_device, set_drive_speed,
    spawn_stderr_logger,
};
use crate::lyrics::LyricsManager;
use crate::pc_audio_ffi;
use crate::state::PlayerState;
use std::ffi::CString;
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex as StdMutex, OnceLock};
use std::time::{Duration, Instant};
use tokio::sync::{Mutex as AsyncMutex, RwLock};

pub fn audio_op_lock() -> &'static AsyncMutex<()> {
    static LOCK: OnceLock<AsyncMutex<()>> = OnceLock::new();
    LOCK.get_or_init(|| AsyncMutex::new(()))
}

pub async fn stop_playback_inner(state_ref: Arc<RwLock<PlayerState>>) {
    let children = {
        let mut s = state_ref.write().await;
        s.session_id += 1;
        s.pc_audio_active = false;
        s.pc_session_connected = false;
        s.pc_client_label.clear();
        s.pc_status_label.clear();

        let mut list = Vec::new();
        if let Some(p) = s.fallback_p_read.take() {
            list.push(p);
        }
        if let Some(p) = s.fallback_p_play.take() {
            list.push(p);
        }

        s.bytes_played = 0;
        s.play_start_time = None;
        s.seek_offset_time = 0.0;

        if s.state == "playing"
            || s.state == "paused"
            || s.state == "pc_audio"
            || s.state == "starting"
        {
            s.state = "idle".to_string();
        }
        list
    };

    let _ = tokio::task::spawn_blocking(|| unsafe {
        cdda_ffi::cdda_stop();
        pc_audio_ffi::pc_audio_stop_session();
    })
    .await;

    kill_children_blocking(children).await;
}

pub async fn stop_playback_unsafe(state_ref: Arc<RwLock<PlayerState>>) {
    let _op = audio_op_lock().lock().await;
    stop_playback_inner(state_ref).await;
}

pub async fn start_playback_unsafe(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
    seek_time: f64,
) {
    let _ = start_playback_inner(state_ref, bluetooth, lyrics, track, seek_time, false).await;
}

pub async fn start_playback_with_rip(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
) -> Result<(), String> {
    start_playback_inner(state_ref, bluetooth, lyrics, track, 0.0, true).await
}

async fn start_playback_inner(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
    seek_time: f64,
    enable_rip: bool,
) -> Result<(), String> {
    let op_guard = audio_op_lock().lock().await;
    let (res, post_lyrics, clear_lyrics) =
        start_playback_locked(state_ref, bluetooth, lyrics.clone(), track, seek_time, enable_rip)
            .await;
    drop(op_guard);

    if clear_lyrics {
        if let Some(ref ly) = lyrics {
            ly.clear().await;
        }
    } else if let Some(meta) = post_lyrics {
        if let Some(ref ly) = lyrics {
            ly.request_for_track(&meta.0, &meta.1, &meta.2, meta.3).await;
        }
    }
    res
}

async fn start_playback_locked(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
    seek_time: f64,
    enable_rip: bool,
) -> (Result<(), String>, Option<(String, String, String, f64)>, bool) {
    // Ensure mutually exclusive audio modes (Bluetooth, PC Audio) are cleanly stopped
    let mut stopped_external = false;

    let (bt_active, pc_active) = {
        let s = state_ref.read().await;
        (s.bluetooth_active, s.pc_audio_active)
    };
    if bt_active {
        if let Some(ref bt) = bluetooth {
            bt.disable_inner().await;
            stopped_external = true;
        }
    }
    if pc_active {
        stopped_external = true;
    }

    stop_playback_inner(state_ref.clone()).await;

    let (session, need_tracks, dac_name) = {
        let mut s = state_ref.write().await;
        s.session_id += 1;
        let session = s.session_id;
        s.state = "starting".to_string();
        if pc_active {
            s.pc_manual_block_until = Some(Instant::now() + Duration::from_secs(30));
        }

        let detected = refresh_usb_dac(&mut s);
        if detected == "disconnected" {
            s.state = "idle".to_string();
            s.error_message =
                "DAC SMSL SU-1 no disponible (comprueba entrada USB en el DAC)".to_string();
            tracing::warn!("Intento de reproducción con DAC SMSL SU-1 desconectado.");
            return (Err(s.error_message.clone()), None, false);
        }

        (session, s.tracks.is_empty(), detected)
    };

    if stopped_external {
        tokio::time::sleep(Duration::from_millis(250)).await;
    }

    if need_tracks {
        if let Ok((loaded_tracks, title, artist, leadout, raw_offsets)) =
            tokio::task::spawn_blocking(|| get_track_list(None, None)).await
        {
            if !loaded_tracks.is_empty() {
                let no_title = title.is_empty();
                {
                    let mut s = state_ref.write().await;
                    if s.session_id != session {
                        return (Err("Inicio de reproducción cancelado".to_string()), None, false);
                    }
                    s.tracks = loaded_tracks;
                    if s.album_title.is_empty() {
                        s.album_title = title;
                    }
                    if s.album_artist.is_empty() {
                        s.album_artist = artist;
                    }
                    if !raw_offsets.is_empty() {
                        s.toc_offsets = raw_offsets;
                        s.toc_leadout = leadout;
                    }
                }
                if no_title && leadout > 0 {
                    let sr = state_ref.clone();
                    let ly = lyrics.clone();
                    tokio::spawn(async move {
                        auto_enrich_musicbrainz(leadout, sr, ly).await;
                    });
                }
            }
        }
    }

    let (dev, start_lba, total_sectors, buf_ms) = {
        let mut s = state_ref.write().await;
        if s.session_id != session {
            return (Err("Inicio de reproducción cancelado".to_string()), None, false);
        }

        s.bytes_played = (seek_time * 176400.0) as u64;
        s.seek_offset_time = seek_time;
        s.play_start_time = None;
        s.current_track = track;

        let dev = get_cd_device();
        let track_obj = s.tracks.iter().find(|t| t.track == track);
        let (s_lba, t_sec) = if let Some(t) = track_obj {
            let offset = (seek_time * 75.0) as i32;
            (t.start_lba + offset, (t.total_sectors - offset).max(75))
        } else {
            ((seek_time * 75.0) as i32, 75 * 300)
        };

        (dev, s_lba, t_sec, s.buffer_ms)
    };

    // 1. Native C CDDA Audio Engine (Bit-Perfect, RAM ring buffer ~17.6 MB)
    let dev_for_c = dev.clone();
    let alsa_for_c = resolve_alsa_device(&dac_name, None);
    let (ret, c_err_msg) = tokio::task::spawn_blocking(move || {
        set_drive_speed(2);
        let c_dev = CString::new(dev_for_c).unwrap_or_default();
        let c_alsa = CString::new(alsa_for_c).unwrap_or_default();

        let ret = unsafe {
            cdda_ffi::cdda_set_device(c_dev.as_ptr());
            if enable_rip {
                cdda_ffi::cdda_play_and_rip(track, seek_time, c_alsa.as_ptr())
            } else {
                cdda_ffi::cdda_play(track, seek_time, c_alsa.as_ptr())
            }
        };

        let err_msg = if ret != 0 && ret != -2 && ret != -3 {
            let mut st = CDStatusC::default();
            unsafe {
                cdda_ffi::cdda_get_status(&mut st);
            }
            c_char_to_string(&st.error_msg)
        } else {
            String::new()
        };

        (ret, err_msg)
    })
    .await
    .unwrap_or((-1, "Fallo ejecutando motor C".to_string()));

    {
        let s = state_ref.read().await;
        if s.session_id != session {
            drop(s);
            if ret == 0 {
                let _ = tokio::task::spawn_blocking(|| unsafe {
                    cdda_ffi::cdda_stop();
                })
                .await;
            }
            return (Err("Inicio de reproducción cancelado".to_string()), None, false);
        }
    }

    if ret == 0 {
        let meta = {
            let mut s = state_ref.write().await;
            s.state = "playing".to_string();
            s.current_track = track;
            s.error_message.clear();
            s.current_track_lyrics_meta()
        };
        let sr = state_ref.clone();
        let ly = lyrics.clone();
        tokio::spawn(async move {
            monitor_playback_native(sr, ly, track, session).await;
        });
        return (Ok(()), Some(meta), false);
    } else if ret == -2 {
        {
            let mut s = state_ref.write().await;
            s.clear_disc_state("Disco expulsado");
            s.state = "no_disc".to_string();
            s.error_message.clear();
        }
        tracing::info!("No hay disco insertado en el lector (cdda_play=-2).");
        return (Err("No hay disco insertado en el lector".to_string()), None, true);
    } else if ret == -3 {
        let mut s = state_ref.write().await;
        s.state = "idle".to_string();
        s.dac_name = "disconnected".to_string();
        s.error_message = if !c_err_msg.is_empty() {
            c_err_msg
        } else {
            "DAC SMSL SU-1 no disponible (modo consola)".to_string()
        };
        tracing::warn!("DAC SMSL SU-1 no disponible en ALSA: {}", s.error_message);
        return (Err(s.error_message.clone()), None, false);
    }

    if enable_rip {
        let msg = if !c_err_msg.is_empty() {
            c_err_msg
        } else {
            format!("Motor nativo CDDA devolvió código {}", ret)
        };
        tracing::error!("No se puede iniciar ripeo bit-perfect sin motor nativo: {}", msg);
        return (Err(msg), None, false);
    }

    // 2. Fallback pipe: cd-read -> aplay
    tracing::warn!(
        "Motor nativo retornó código {} ({}). Iniciando fallback cd-read -> aplay...",
        ret,
        c_err_msg
    );
    let alsa_target = resolve_alsa_device(&dac_name, None);
    let buf_usec = buf_ms * 1000;

    let p_play = Command::new("aplay")
        .args([
            "-D",
            &alsa_target,
            "-t",
            "raw",
            "-f",
            "S16_LE",
            "-r",
            "44100",
            "-c",
            "2",
            "-B",
            &buf_usec.to_string(),
            "-F",
            "50000",
            "-q",
        ])
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .spawn();

    match p_play {
        Ok(mut child_play) => {
            if let Some(stdin) = child_play.stdin.take() {
                let p_read = Command::new("cd-read")
                    .args([
                        "-C",
                        &dev,
                        "-m",
                        "audio",
                        "-s",
                        &start_lba.to_string(),
                        "-n",
                        &total_sectors.to_string(),
                        "--no-header",
                        "--no-hexdump",
                    ])
                    .stdout(stdin)
                    .stderr(Stdio::piped())
                    .spawn();

                match p_read {
                    Ok(mut child_read) => {
                        let err_play = spawn_stderr_logger("aplay", child_play.stderr.take());
                        let err_read = spawn_stderr_logger("cd-read", child_read.stderr.take());

                        let meta = {
                            let mut s = state_ref.write().await;
                            if s.session_id != session {
                                drop(s);
                                kill_children_blocking(vec![child_read, child_play]).await;
                                return (Err("Inicio de reproducción cancelado".to_string()), None, false);
                            }
                            s.fallback_p_play = Some(child_play);
                            s.fallback_p_read = Some(child_read);
                            s.state = "playing".to_string();
                            s.current_track = track;
                            s.play_start_time = Some(Instant::now());
                            s.error_message.clear();
                            s.current_track_lyrics_meta()
                        };

                        let sr = state_ref.clone();
                        tokio::spawn(async move {
                            monitor_playback_fallback(
                                sr,
                                bluetooth,
                                lyrics,
                                track,
                                session,
                                err_play,
                                err_read,
                            )
                            .await;
                        });
                        (Ok(()), Some(meta), false)
                    }
                    Err(e) => {
                        kill_children_blocking(vec![child_play]).await;
                        let mut s = state_ref.write().await;
                        s.state = "error".to_string();
                        s.error_message = format!("Error iniciando cd-read: {}", e);
                        tracing::error!("Error iniciando cd-read: {}", e);
                        (Err(s.error_message.clone()), None, false)
                    }
                }
            } else {
                kill_children_blocking(vec![child_play]).await;
                (Err("No se pudo abrir stdin de aplay".to_string()), None, false)
            }
        }
        Err(e) => {
            let mut s = state_ref.write().await;
            s.state = "error".to_string();
            s.error_message = format!("Error iniciando aplay: {}", e);
            tracing::error!("Error iniciando aplay: {}", e);
            (Err(s.error_message.clone()), None, false)
        }
    }
}

fn monitor_playback_fallback(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
    session_id: u64,
    err_play: Arc<StdMutex<String>>,
    err_read: Arc<StdMutex<String>>,
) -> std::pin::Pin<Box<dyn std::future::Future<Output = ()> + Send + 'static>> {
    Box::pin(async move {
        loop {
        tokio::time::sleep(Duration::from_millis(300)).await;

        let mut action: Option<&'static str> = None;
        let mut next_track_num = track + 1;
        let mut err_detail = String::new();

        {
            let mut s = state_ref.write().await;
            if s.session_id != session_id
                || (s.state != "playing" && s.state != "starting" && s.state != "paused")
            {
                break;
            }
            if s.state == "paused" {
                continue;
            }

            let cur_dur = s
                .tracks
                .iter()
                .find(|t| t.track == track)
                .map(|t| t.duration as f64)
                .unwrap_or(0.0);

            let played_secs = if let Some(start) = s.play_start_time {
                (start.elapsed().as_secs_f64() + s.seek_offset_time).max(0.0)
            } else {
                (s.bytes_played as f64) / 176400.0
            };

            let read_exit = s
                .fallback_p_read
                .as_mut()
                .and_then(|c| c.try_wait().ok().flatten());
            let play_exit = s
                .fallback_p_play
                .as_mut()
                .and_then(|c| c.try_wait().ok().flatten());

            if let Some(st_play) = play_exit {
                if !st_play.success() && played_secs < 3.0 {
                    let msg = err_play.lock().map(|g| g.clone()).unwrap_or_default();
                    err_detail = if msg.is_empty() {
                        format!("Fallo de audio DAC ({})", st_play)
                    } else {
                        format!("Fallo de audio DAC: {}", msg)
                    };
                    action = Some("error");
                }
            }

            if action.is_none() {
                if let Some(st_read) = read_exit {
                    if !st_read.success() && cur_dur > 0.0 && played_secs < cur_dur - 4.0 {
                        let msg = err_read.lock().map(|g| g.clone()).unwrap_or_default();
                        err_detail = if msg.is_empty() {
                            format!("Lectura de CD interrumpida ({})", st_read)
                        } else {
                            format!("Error leyendo CD: {}", msg)
                        };
                        action = Some("error");
                    } else if play_exit.is_some()
                        || (cur_dur > 0.0 && played_secs >= cur_dur - 1.0)
                    {
                        next_track_num = track + 1;
                        if s.tracks.iter().any(|t| t.track == next_track_num) {
                            action = Some("next");
                        } else {
                            action = Some("finished");
                        }
                    }
                } else if cur_dur > 0.0 && played_secs >= cur_dur {
                    next_track_num = track + 1;
                    if s.tracks.iter().any(|t| t.track == next_track_num) {
                        action = Some("next");
                    } else {
                        action = Some("finished");
                    }
                }
            }
        }

        match action {
            Some("error") => {
                stop_playback_unsafe(state_ref.clone()).await;
                if let Some(ref ly) = lyrics {
                    ly.clear().await;
                }
                let mut s = state_ref.write().await;
                s.state = "error".to_string();
                s.error_message = err_detail.clone();
                tracing::error!("Fallback playback error: {}", err_detail);
                break;
            }
            Some("next") => {
                tracing::info!(
                    "Pista {} finalizada (fallback). Avanzando a Pista {}...",
                    track,
                    next_track_num
                );
                let sr = state_ref.clone();
                let bt = bluetooth.clone();
                let ly = lyrics.clone();
                tokio::spawn(async move {
                    start_playback_unsafe(sr, bt, ly, next_track_num, 0.0).await;
                });
                break;
            }
            Some("finished") => {
                stop_playback_unsafe(state_ref.clone()).await;
                if let Some(ref ly) = lyrics {
                    ly.clear().await;
                }
                let mut s = state_ref.write().await;
                s.current_track = 1;
                s.state = "idle".to_string();
                s.error_message.clear();
                tracing::info!("Fin del disco alcanzado (fallback). Volviendo a 'idle'...");
                break;
            }
            _ => {}
        }
    }
    })
}

pub async fn monitor_playback_native(
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Option<Arc<LyricsManager>>,
    track: i32,
    session_id: u64,
) {
    let mut st = CDStatusC::default();
    let mut last_track = track;
    loop {
        tokio::time::sleep(Duration::from_millis(250)).await;

        let engine_state;
        let track_changed_meta;
        {
            let mut s = state_ref.write().await;
            if s.session_id != session_id
                || (s.state != "playing" && s.state != "starting" && s.state != "paused")
            {
                break;
            }

            unsafe {
                cdda_ffi::cdda_get_status(&mut st);
            }
            if st.current_track > 0 {
                s.current_track = st.current_track;
            }
            if s.state != "paused" {
                s.bytes_played = (st.elapsed_time * 176400.0) as u64;
            }
            s.buffer_fill_pct = st.buffer_fill_pct;
            engine_state = st.state;
            if engine_state == 1 && st.current_track > 0 && st.current_track != last_track {
                last_track = st.current_track;
                track_changed_meta = Some(s.current_track_lyrics_meta());
            } else {
                track_changed_meta = None;
            }
        }

        if let Some(meta) = track_changed_meta {
            if let Some(ref ly) = lyrics {
                ly.request_for_track(&meta.0, &meta.1, &meta.2, meta.3).await;
            }
        }

        // Disc finished naturally
        if engine_state == 0 {
            stop_playback_unsafe(state_ref.clone()).await;
            if let Some(ref ly) = lyrics {
                ly.clear().await;
            }
            let mut s = state_ref.write().await;
            s.current_track = 1;
            s.state = "idle".to_string();
            s.error_message.clear();
            tracing::info!("Fin del disco alcanzado. Volviendo a modo espera (idle)...");
            break;
        }

        // Disc physically ejected during playback
        if engine_state == -2 {
            stop_playback_unsafe(state_ref.clone()).await;
            if let Some(ref ly) = lyrics {
                ly.clear().await;
            }
            let mut s = state_ref.write().await;
            s.clear_disc_state("Disco expulsado");
            s.state = "no_disc".to_string();
            s.error_message.clear();
            s.last_eject_time = Instant::now();
            tracing::info!("Disco expulsado físicamente del lector. Pasando a 'no_disc'.");
            break;
        }

        // DAC disconnected
        if engine_state == -3 {
            stop_playback_unsafe(state_ref.clone()).await;
            if let Some(ref ly) = lyrics {
                ly.clear().await;
            }
            let mut s = state_ref.write().await;
            s.state = "idle".to_string();
            s.dac_name = "disconnected".to_string();
            let msg = c_char_to_string(&st.error_msg);
            s.error_message = if !msg.is_empty() {
                msg
            } else {
                "DAC SMSL SU-1 no disponible (modo consola)".to_string()
            };
            tracing::warn!("Estado DAC: {}", s.error_message);
            break;
        }

        // Unrecoverable engine error
        if engine_state == -1 {
            stop_playback_unsafe(state_ref.clone()).await;
            if let Some(ref ly) = lyrics {
                ly.clear().await;
            }
            let mut s = state_ref.write().await;
            s.state = "error".to_string();
            let msg = c_char_to_string(&st.error_msg);
            s.error_message = if !msg.is_empty() {
                msg
            } else {
                "Fallo en motor de audio C".to_string()
            };
            tracing::error!("Error en motor nativo: {}", s.error_message);
            break;
        }
    }
}

pub async fn pause_playback(state_ref: Arc<RwLock<PlayerState>>) {
    let _op = audio_op_lock().lock().await;
    let to_kill = {
        let mut s = state_ref.write().await;
        if s.state == "playing" || s.state == "starting" {
            if s.fallback_p_play.is_some() {
                if let Some(start) = s.play_start_time {
                    let raw = start.elapsed().as_secs_f64() + s.seek_offset_time;
                    s.pause_position = (raw - (s.buffer_ms as f64) / 1000.0).max(0.0);
                }
            } else {
                let mut st = CDStatusC::default();
                unsafe {
                    cdda_ffi::cdda_get_status(&mut st);
                }
                s.pause_position = if st.elapsed_time > 0.0 {
                    st.elapsed_time
                } else {
                    ((s.bytes_played as f64) / 176400.0).max(0.0)
                };
                if st.current_track > 0 {
                    s.current_track = st.current_track;
                }
            }
            unsafe {
                cdda_ffi::cdda_pause();
            }
            s.state = "paused".to_string();

            let mut list = Vec::new();
            if let Some(p) = s.fallback_p_play.take() {
                list.push(p);
            }
            if let Some(p) = s.fallback_p_read.take() {
                list.push(p);
            }
            list
        } else {
            Vec::new()
        }
    };

    kill_children_blocking(to_kill).await;
}

pub async fn resume_playback(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Option<Arc<BluetoothController>>,
    lyrics: Option<Arc<LyricsManager>>,
) {
    let op_guard = audio_op_lock().lock().await;
    let (should_restart, cur_track, pos, resumed_meta) = {
        let mut s = state_ref.write().await;
        if s.state == "paused" {
            let mut st = CDStatusC::default();
            unsafe {
                cdda_ffi::cdda_get_status(&mut st);
            }
            if st.state == 2 {
                unsafe {
                    cdda_ffi::cdda_resume();
                }
                s.state = "playing".to_string();
                s.play_start_time = Some(Instant::now());
                (false, s.current_track, 0.0, Some(s.current_track_lyrics_meta()))
            } else {
                (true, s.current_track, s.pause_position, None)
            }
        } else {
            (false, 1, 0.0, None)
        }
    };

    if should_restart {
        let (_, post_lyrics, clear_lyrics) =
            start_playback_locked(state_ref, bluetooth, lyrics.clone(), cur_track, pos, false)
                .await;
        drop(op_guard);
        if clear_lyrics {
            if let Some(ref ly) = lyrics {
                ly.clear().await;
            }
        } else if let Some(meta) = post_lyrics {
            if let Some(ref ly) = lyrics {
                ly.request_for_track(&meta.0, &meta.1, &meta.2, meta.3).await;
            }
        }
        return;
    }

    drop(op_guard);
    if let Some(meta) = resumed_meta {
        if let Some(ref ly) = lyrics {
            ly.request_for_track(&meta.0, &meta.1, &meta.2, meta.3).await;
        }
    }
}
