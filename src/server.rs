use crate::bluetooth::BluetoothController;
use crate::cd_monitor::get_track_list;
use crate::hardware::{
    eject_cd_tray, get_audio_interfaces, get_cd_device, refresh_usb_dac, sync_external_volume,
};
use crate::lyrics::LyricsManager;
use crate::musicbrainz::{query_musicbrainz, resolve_album_enrichment};
use crate::pc_audio::{start_pc_audio_receiver, stop_pc_audio_receiver};
use crate::playback::{pause_playback, resume_playback, start_playback_unsafe, stop_playback_unsafe};
use crate::ripper;
use crate::state::{PlayerState, RipStatus};
use axum::{
    extract::{Request, State},
    http::{header, HeaderValue, StatusCode},
    response::{IntoResponse, Response},
    routing::{get, post},
    Router,
};
use futures::StreamExt;
use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::process::Command;
use std::sync::Arc;
use tokio::sync::RwLock;

#[derive(Clone)]
pub struct AppContext {
    pub state: Arc<RwLock<PlayerState>>,
    pub lyrics: Arc<LyricsManager>,
    pub bluetooth: Arc<BluetoothController>,
    pub default_file: &'static str,
}

pub fn create_router(ctx: AppContext) -> Router {
    Router::new()
        // API GET
        .route("/api/status", get(handle_get_status))
        .route("/api/interfaces", get(handle_get_interfaces))
        .route("/api/volume", get(handle_get_volume))
        .route("/api/lyrics", get(handle_get_lyrics))
        .route("/api/lyrics/edit", get(handle_get_lyrics_edit))
        .route("/api/lyrics/edit/prepare", post(handle_post_lyrics_edit_prepare))
        .route("/api/lyrics/override", post(handle_post_lyrics_override))
        .route(
            "/api/lyrics/retranslate_line",
            post(handle_post_lyrics_retranslate_line),
        )
        .route("/api/lyrics/translate", post(handle_post_lyrics_translate))
        .route("/api/tracks", get(handle_get_tracks))
        .route("/api/play", get(handle_get_play))
        .route("/api/pause", get(handle_get_pause))
        .route("/api/resume", get(handle_get_resume))
        .route("/api/stop", get(handle_get_stop))
        .route("/api/lookup", get(handle_get_lookup))
        // API POST
        .route("/api/speedtest", post(handle_post_speedtest))
        .route("/api/volume/reset", post(handle_post_volume_reset))
        .route("/api/volume/mute", post(handle_post_volume_mute))
        .route("/api/volume", post(handle_post_volume))
        .route("/api/play", post(handle_post_play))
        .route("/api/pause", post(handle_post_pause))
        .route("/api/resume", post(handle_post_resume))
        .route("/api/stop", post(handle_post_stop))
        .route("/api/prev", post(handle_post_prev))
        .route("/api/next", post(handle_post_next))
        .route("/api/seek", post(handle_post_seek))
        .route("/api/select_interface", post(handle_post_select_interface))
        .route("/api/pc_audio/enable", post(handle_post_pc_audio_enable))
        .route("/api/pc_audio/disable", post(handle_post_pc_audio_disable))
        .route("/api/bluetooth/mode", post(handle_post_bluetooth_mode))
        .route("/api/bluetooth/enable", post(handle_post_bluetooth_enable))
        .route("/api/bluetooth/disable", post(handle_post_bluetooth_disable))
        .route("/api/bluetooth/toggle", post(handle_post_bluetooth_toggle))
        .route("/api/bluetooth/play_pause", post(handle_post_bluetooth_play_pause))
        .route("/api/bluetooth/play", post(handle_post_bluetooth_play))
        .route("/api/bluetooth/pause", post(handle_post_bluetooth_pause))
        .route("/api/bluetooth/next", post(handle_post_bluetooth_next))
        .route("/api/bluetooth/prev", post(handle_post_bluetooth_prev))
        .route("/api/eject", post(handle_post_eject))
        .route("/api/load", post(handle_post_load))
        .route("/api/refresh", post(handle_post_refresh))
        .route("/api/set_buffer", post(handle_post_set_buffer))
        .route("/api/set_release", post(handle_post_set_release))
        .route("/api/rip/draft", get(handle_get_rip_draft))
        .route("/api/rip/search", get(handle_get_rip_search))
        .route("/api/rip/cover_proxy", get(handle_get_rip_cover_proxy))
        .route("/api/rip/cover", post(handle_post_rip_cover))
        .route("/api/rip/prepare", post(handle_post_rip_prepare))
        .route("/api/rip/metadata", post(handle_post_rip_metadata))
        .route("/api/rip/start", post(handle_post_rip_start))
        .route("/api/rip/cancel", post(handle_post_rip_cancel))
        .route("/api/rip/dismiss", post(handle_post_rip_dismiss))
        // Static files + OPTIONS fallback for CORS
        .route("/*path", get(handle_static_fallback).options(handle_options))
        // Fallback for root "/"
        .fallback(handle_static_fallback)
        .with_state(ctx)
}

fn json_response<T: serde::Serialize>(data: &T, status: StatusCode) -> Response {
    match serde_json::to_vec(data) {
        Ok(bytes) => {
            let mut res = (status, bytes).into_response();
            let headers = res.headers_mut();
            headers.insert(header::CONTENT_TYPE, HeaderValue::from_static("application/json"));
            headers.insert(header::ACCESS_CONTROL_ALLOW_ORIGIN, HeaderValue::from_static("*"));
            headers.insert(
                header::CACHE_CONTROL,
                HeaderValue::from_static("no-cache, no-store, must-revalidate"),
            );
            headers.insert(header::PRAGMA, HeaderValue::from_static("no-cache"));
            headers.insert(header::EXPIRES, HeaderValue::from_static("0"));
            res
        }
        Err(e) => (StatusCode::INTERNAL_SERVER_ERROR, e.to_string()).into_response(),
    }
}

async fn get_snapshot(ctx: &AppContext) -> Response {
    let snap = {
        let mut s = ctx.state.write().await;
        if s.state == "idle" || s.state == "no_disc" || s.state == "error" {
            let _ = refresh_usb_dac(&mut s);
        }
        s.snapshot()
    };

    json_response(&snap, StatusCode::OK)
}

async fn handle_options() -> Response {
    let mut res = StatusCode::OK.into_response();
    let headers = res.headers_mut();
    headers.insert(header::ACCESS_CONTROL_ALLOW_ORIGIN, HeaderValue::from_static("*"));
    headers.insert(
        header::ACCESS_CONTROL_ALLOW_METHODS,
        HeaderValue::from_static("GET, POST, OPTIONS"),
    );
    headers.insert(
        header::ACCESS_CONTROL_ALLOW_HEADERS,
        HeaderValue::from_static("Content-Type"),
    );
    res
}

async fn parse_params(req: Request) -> HashMap<String, serde_json::Value> {
    let mut map = HashMap::new();
    if let Some(query) = req.uri().query() {
        for (k, v) in url::form_urlencoded::parse(query.as_bytes()) {
            map.insert(k.into_owned(), serde_json::Value::String(v.into_owned()));
        }
    }

    let bytes = axum::body::to_bytes(req.into_body(), 10 * 1024 * 1024)
        .await
        .unwrap_or_default();
    if !bytes.is_empty() {
        if let Ok(serde_json::Value::Object(obj)) = serde_json::from_slice(&bytes) {
            for (k, v) in obj {
                map.insert(k, v);
            }
        }
    }
    map
}

// --- GET Handlers ---

async fn handle_get_status(State(ctx): State<AppContext>) -> Response {
    get_snapshot(&ctx).await
}

async fn handle_get_interfaces() -> Response {
    let ifaces = get_audio_interfaces();
    json_response(&ifaces, StatusCode::OK)
}

async fn handle_get_volume(State(ctx): State<AppContext>) -> Response {
    let s = ctx.state.read().await;
    let bp = s.vol_l >= 100 && s.vol_r >= 100 && !s.mute_l && !s.mute_r;
    let res = serde_json::json!({
        "vol_l": s.vol_l,
        "vol_r": s.vol_r,
        "mute_l": s.mute_l,
        "mute_r": s.mute_r,
        "bit_perfect": bp
    });
    json_response(&res, StatusCode::OK)
}

async fn handle_get_lyrics(State(ctx): State<AppContext>) -> Response {
    let snap = ctx.lyrics.snapshot().await;
    json_response(&snap, StatusCode::OK)
}

async fn handle_post_lyrics_translate(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let start_time = params
        .get("start_time")
        .and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok())));
    let status = ctx.lyrics.request_translation(start_time).await;
    json_response(&serde_json::json!({ "status": status }), StatusCode::OK)
}

async fn handle_get_lyrics_edit(State(ctx): State<AppContext>) -> Response {
    let state = ctx.lyrics.get_edit_state().await;
    json_response(&state, StatusCode::OK)
}

async fn handle_post_lyrics_edit_prepare(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let line_text = params
        .get("line_text")
        .or_else(|| params.get("text"))
        .and_then(|v| v.as_str())
        .map(ToString::to_string);
    let line_index = params
        .get("line_index")
        .or_else(|| params.get("index"))
        .and_then(|v| {
            v.as_u64()
                .or_else(|| v.as_str().and_then(|s| s.parse().ok()))
        })
        .map(|n| n as usize);
    let state = ctx
        .lyrics
        .prepare_edit_line(line_text.as_deref(), line_index)
        .await;
    json_response(&state, StatusCode::OK)
}

async fn handle_post_lyrics_override(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let line_text = params
        .get("line_text")
        .or_else(|| params.get("line"))
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    let translation = params
        .get("translation")
        .or_else(|| params.get("tr"))
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    match ctx
        .lyrics
        .set_line_translation_override(&line_text, &translation)
        .await
    {
        Ok(state) => json_response(&state, StatusCode::OK),
        Err(msg) => json_response(
            &serde_json::json!({ "status": "error", "error": msg }),
            StatusCode::BAD_REQUEST,
        ),
    }
}

async fn handle_post_lyrics_retranslate_line(
    State(ctx): State<AppContext>,
    req: Request,
) -> Response {
    let params = parse_params(req).await;
    let line_text = params
        .get("line_text")
        .or_else(|| params.get("line"))
        .and_then(|v| v.as_str())
        .map(ToString::to_string);
    let line_index = params
        .get("line_index")
        .or_else(|| params.get("index"))
        .and_then(|v| {
            v.as_u64()
                .or_else(|| v.as_str().and_then(|s| s.parse().ok()))
        })
        .map(|n| n as usize);
    let status = ctx
        .lyrics
        .retranslate_single_line(line_text.as_deref(), line_index)
        .await;
    json_response(&serde_json::json!({ "status": status }), StatusCode::OK)
}

async fn handle_get_tracks(State(ctx): State<AppContext>) -> Response {
    let (has_tracks, cur_state) = {
        let s = ctx.state.read().await;
        (!s.tracks.is_empty(), s.state.clone())
    };

    if !has_tracks && cur_state != "no_disc" {
        let sr1 = ctx.state.clone();
        let sr2 = ctx.state.clone();
        let ly = ctx.lyrics.clone();
        tokio::spawn(async move {
            let res = tokio::task::spawn_blocking(move || get_track_list(Some(sr1), Some(ly))).await;
            if let Ok((t, _, _, _, _)) = res {
                if !t.is_empty() {
                    let mut s = sr2.write().await;
                    s.tracks = t;
                    s.state = "idle".to_string();
                }
            }
        });
    }

    get_snapshot(&ctx).await
}

fn rip_locked_response() -> Response {
    json_response(
        &serde_json::json!({
            "error": "Ripeo en curso: no se puede cambiar de pista hasta terminar o cancelar el ripeo"
        }),
        StatusCode::CONFLICT,
    )
}

async fn handle_get_play(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let target_track = params
        .get("track")
        .and_then(|v| v.as_i64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .map(|v| v as i32);
    let seek_time = params
        .get("seek")
        .or_else(|| params.get("position"))
        .and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .unwrap_or(0.0);

    let (rip_active, cur_state, cur_track) = {
        let s = ctx.state.read().await;
        (s.rip.active, s.state.clone(), s.current_track)
    };
    if rip_active {
        if target_track.is_none() && seek_time == 0.0 {
            if cur_state == "paused" {
                resume_playback(
                    ctx.state.clone(),
                    Some(ctx.bluetooth.clone()),
                    Some(ctx.lyrics.clone()),
                )
                .await;
                return get_snapshot(&ctx).await;
            }
            if cur_state == "playing" {
                return get_snapshot(&ctx).await;
            }
        }
        return rip_locked_response();
    }

    let tr = target_track.unwrap_or(cur_track);

    start_playback_unsafe(
        ctx.state.clone(),
        Some(ctx.bluetooth.clone()),
        Some(ctx.lyrics.clone()),
        tr,
        seek_time,
    )
    .await;
    get_snapshot(&ctx).await
}

async fn handle_get_pause(State(ctx): State<AppContext>) -> Response {
    pause_playback(ctx.state.clone()).await;
    get_snapshot(&ctx).await
}

async fn handle_get_resume(State(ctx): State<AppContext>) -> Response {
    resume_playback(
        ctx.state.clone(),
        Some(ctx.bluetooth.clone()),
        Some(ctx.lyrics.clone()),
    )
    .await;
    get_snapshot(&ctx).await
}

async fn handle_get_stop(State(ctx): State<AppContext>) -> Response {
    {
        let mut s = ctx.state.write().await;
        if s.rip.active {
            s.cancel_active_rip("Reproducción detenida");
        }
    }
    stop_playback_unsafe(ctx.state.clone()).await;
    ctx.lyrics.clear().await;
    get_snapshot(&ctx).await
}

async fn handle_get_lookup(State(ctx): State<AppContext>) -> Response {
    let (offsets, leadout, actual_durations) = {
        let s = ctx.state.read().await;
        let mut actual = HashMap::new();
        for t in &s.tracks {
            actual.insert(t.track, t.duration);
        }
        (s.toc_offsets.clone(), s.toc_leadout, actual)
    };

    let res = query_musicbrainz(&offsets, leadout, &actual_durations).await;
    json_response(&res, StatusCode::OK)
}

// --- POST Handlers ---

async fn handle_post_speedtest(req: Request) -> Response {
    let mut body = req.into_body().into_data_stream();
    let mut bytes_received = 0usize;
    while let Some(chunk_res) = body.next().await {
        if let Ok(chunk) = chunk_res {
            bytes_received += chunk.len();
        }
    }
    let res = serde_json::json!({
        "speed_test": "ok",
        "bytes_received": bytes_received
    });
    json_response(&res, StatusCode::OK)
}

async fn handle_post_volume_reset(State(ctx): State<AppContext>) -> Response {
    let dac = {
        let mut s = ctx.state.write().await;
        s.vol_l = 100;
        s.vol_r = 100;
        s.mute_l = false;
        s.mute_r = false;
        s.dac_name.clone()
    };
    sync_external_volume(100, 100, false, false, &dac);
    get_snapshot(&ctx).await
}

async fn handle_post_volume_mute(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let ch = params
        .get("channel")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_uppercase();

    let (vl, vr, ml, mr, dac) = {
        let mut s = ctx.state.write().await;
        if ch == "L" {
            s.mute_l = !s.mute_l;
        } else if ch == "R" {
            s.mute_r = !s.mute_r;
        } else if ch == "BOTH" || ch == "ALL" {
            let new_m = !(s.mute_l && s.mute_r);
            s.mute_l = new_m;
            s.mute_r = new_m;
        }
        if let Some(m_l) = params.get("mute_l").and_then(|v| v.as_bool()) {
            s.mute_l = m_l;
        }
        if let Some(m_r) = params.get("mute_r").and_then(|v| v.as_bool()) {
            s.mute_r = m_r;
        }
        (s.vol_l, s.vol_r, s.mute_l, s.mute_r, s.dac_name.clone())
    };

    sync_external_volume(vl, vr, ml, mr, &dac);
    get_snapshot(&ctx).await
}

async fn handle_post_volume(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;

    let (vl, vr, ml, mr, dac) = {
        let mut s = ctx.state.write().await;
        if params.get("reset").and_then(|v| v.as_bool()).unwrap_or(false) {
            s.vol_l = 100;
            s.vol_r = 100;
            s.mute_l = false;
            s.mute_r = false;
        } else {
            if let Some(v_l) = params
                .get("vol_l")
                .and_then(|v| v.as_i64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
            {
                s.vol_l = (v_l as i32).clamp(0, 100);
            }
            if let Some(v_r) = params
                .get("vol_r")
                .and_then(|v| v.as_i64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
            {
                s.vol_r = (v_r as i32).clamp(0, 100);
            }
            if let Some(m_l) = params.get("mute_l").and_then(|v| v.as_bool()) {
                s.mute_l = m_l;
            }
            if let Some(m_r) = params.get("mute_r").and_then(|v| v.as_bool()) {
                s.mute_r = m_r;
            }
        }
        (s.vol_l, s.vol_r, s.mute_l, s.mute_r, s.dac_name.clone())
    };

    sync_external_volume(vl, vr, ml, mr, &dac);
    get_snapshot(&ctx).await
}

async fn handle_post_play(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let target_track = params
        .get("track")
        .and_then(|v| v.as_i64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .map(|v| v as i32);
    let seek_time = params
        .get("seek")
        .or_else(|| params.get("position"))
        .and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .unwrap_or(0.0);

    let mut should_start = false;
    let mut should_resume = false;
    let mut track_to_play = 1;
    let actual_seek = seek_time;

    {
        let s = ctx.state.read().await;
        if s.rip.active && (target_track.is_some() || seek_time > 0.0) {
            return rip_locked_response();
        }
        if s.state == "paused" && target_track.is_none() && seek_time == 0.0 {
            should_resume = true;
        } else if (s.state == "playing" || s.state == "starting")
            && target_track.is_none()
            && seek_time == 0.0
        {
            // Already playing or starting
        } else if s.rip.active {
            return rip_locked_response();
        } else {
            should_start = true;
            track_to_play = target_track.unwrap_or(s.current_track);
        }
    }

    if should_resume {
        resume_playback(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
        )
        .await;
    } else if should_start {
        start_playback_unsafe(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
            track_to_play,
            actual_seek,
        )
        .await;
    }

    get_snapshot(&ctx).await
}

async fn handle_post_pause(State(ctx): State<AppContext>) -> Response {
    let is_bt = { ctx.state.read().await.bluetooth_active };
    if is_bt {
        ctx.bluetooth.pause().await;
    } else {
        pause_playback(ctx.state.clone()).await;
    }
    get_snapshot(&ctx).await
}

async fn handle_post_resume(State(ctx): State<AppContext>) -> Response {
    let is_bt = { ctx.state.read().await.bluetooth_active };
    if is_bt {
        ctx.bluetooth.play().await;
    } else {
        resume_playback(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
        )
        .await;
    }
    get_snapshot(&ctx).await
}

async fn handle_post_stop(State(ctx): State<AppContext>) -> Response {
    let is_bt = {
        let mut s = ctx.state.write().await;
        if !s.bluetooth_active && s.rip.active {
            s.cancel_active_rip("Reproducción detenida");
        }
        s.bluetooth_active
    };
    if is_bt {
        ctx.bluetooth.disable().await;
    } else {
        stop_playback_unsafe(ctx.state.clone()).await;
        ctx.lyrics.clear().await;
    }
    get_snapshot(&ctx).await
}

async fn handle_post_prev(State(ctx): State<AppContext>) -> Response {
    let (is_bt, rip_active) = {
        let s = ctx.state.read().await;
        (s.bluetooth_active, s.rip.active)
    };
    if is_bt {
        ctx.bluetooth.prev().await;
    } else if rip_active {
        return rip_locked_response();
    } else {
        let (target, _elapsed) = {
            let s = ctx.state.read().await;
            let elapsed = if s.fallback_p_play.is_some() {
                if let Some(start) = s.play_start_time {
                    start.elapsed().as_secs_f64() + s.seek_offset_time
                } else {
                    (s.bytes_played as f64) / 176400.0
                }
            } else {
                (s.bytes_played as f64) / 176400.0
            };
            let cur = s.current_track;
            let target = if elapsed > 3.0 || cur <= 1 {
                cur
            } else {
                let pt = cur - 1;
                if s.tracks.iter().any(|t| t.track == pt) {
                    pt
                } else {
                    cur
                }
            };
            (target, elapsed)
        };
        start_playback_unsafe(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
            target,
            0.0,
        )
        .await;
    }
    get_snapshot(&ctx).await
}

async fn handle_post_next(State(ctx): State<AppContext>) -> Response {
    let (is_bt, rip_active) = {
        let s = ctx.state.read().await;
        (s.bluetooth_active, s.rip.active)
    };
    if is_bt {
        ctx.bluetooth.next().await;
    } else if rip_active {
        return rip_locked_response();
    } else {
        let target = {
            let s = ctx.state.read().await;
            let nt = s.current_track + 1;
            if s.tracks.iter().any(|t| t.track == nt) {
                Some(nt)
            } else {
                None
            }
        };
        if let Some(nt) = target {
            start_playback_unsafe(
                ctx.state.clone(),
                Some(ctx.bluetooth.clone()),
                Some(ctx.lyrics.clone()),
                nt,
                0.0,
            )
            .await;
        }
    }
    get_snapshot(&ctx).await
}

async fn handle_post_seek(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let pos = params
        .get("position")
        .or_else(|| params.get("seconds"))
        .and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .unwrap_or(0.0);

    let (rip_active, cur_track) = {
        let s = ctx.state.read().await;
        (s.rip.active, s.current_track)
    };
    if rip_active {
        return rip_locked_response();
    }
    start_playback_unsafe(
        ctx.state.clone(),
        Some(ctx.bluetooth.clone()),
        Some(ctx.lyrics.clone()),
        cur_track,
        pos,
    )
    .await;
    get_snapshot(&ctx).await
}

async fn handle_post_select_interface(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let dac_id = params
        .get("dac_id")
        .and_then(|v| v.as_str())
        .unwrap_or("default")
        .to_string();

    let (was_playing, cur_track, curr_pos, is_pc) = {
        let mut s = ctx.state.write().await;
        if s.rip.active {
            return rip_locked_response();
        }
        s.dac_name = dac_id.clone();
        s.manual_dac = dac_id != "default";
        let is_p = s.state == "playing";
        let pos = (s.bytes_played as f64) / 176400.0;
        (is_p, s.current_track, pos, s.pc_audio_active)
    };

    if was_playing {
        start_playback_unsafe(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
            cur_track,
            curr_pos,
        )
        .await;
    } else if is_pc {
        start_pc_audio_receiver("low".to_string(), ctx.state.clone(), ctx.lyrics.clone()).await;
    }

    get_snapshot(&ctx).await
}

async fn handle_post_pc_audio_enable(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let mode = params
        .get("mode")
        .and_then(|v| v.as_str())
        .unwrap_or("low")
        .to_string();

    if ctx.state.read().await.rip.active {
        return rip_locked_response();
    }
    ctx.bluetooth.disable().await;
    start_pc_audio_receiver(mode, ctx.state.clone(), ctx.lyrics.clone()).await;
    get_snapshot(&ctx).await
}

async fn handle_post_pc_audio_disable(State(ctx): State<AppContext>) -> Response {
    stop_pc_audio_receiver(ctx.state.clone(), true).await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_mode(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let raw_mode = params
        .get("mode")
        .and_then(|v| v.as_str())
        .unwrap_or("music");
    let mode = if raw_mode == "off" { "off" } else { "music" };
    if mode != "off" && ctx.state.read().await.rip.active {
        return rip_locked_response();
    }
    ctx.bluetooth.set_mode(mode).await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_enable(State(ctx): State<AppContext>) -> Response {
    if ctx.state.read().await.rip.active {
        return rip_locked_response();
    }
    ctx.bluetooth.enable().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_disable(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.disable().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_toggle(State(ctx): State<AppContext>) -> Response {
    let (bt_active, rip_active) = {
        let s = ctx.state.read().await;
        (s.bluetooth_active, s.rip.active)
    };
    if !bt_active && rip_active {
        return rip_locked_response();
    }
    ctx.bluetooth.toggle().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_play_pause(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.play_pause().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_play(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.play().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_pause(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.pause().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_next(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.next().await;
    get_snapshot(&ctx).await
}

async fn handle_post_bluetooth_prev(State(ctx): State<AppContext>) -> Response {
    ctx.bluetooth.prev().await;
    get_snapshot(&ctx).await
}

async fn handle_post_eject(State(ctx): State<AppContext>) -> Response {
    let was_playing = {
        let s = ctx.state.read().await;
        matches!(s.state.as_str(), "playing" | "paused" | "starting")
    };

    stop_playback_unsafe(ctx.state.clone()).await;
    ctx.lyrics.clear().await;
    {
        let mut s = ctx.state.write().await;
        s.clear_disc_state("Disco expulsado");
        s.state = "no_disc".to_string();
        s.error_message.clear();
        s.last_eject_time = std::time::Instant::now();
    }

    let eject_res = tokio::task::spawn_blocking(move || eject_cd_tray(was_playing))
        .await
        .unwrap_or_else(|e| Err(format!("Task join error en eject: {}", e)));

    {
        let mut s = ctx.state.write().await;
        s.last_eject_time = std::time::Instant::now();
        if let Err(ref err) = eject_res {
            tracing::error!("[Optical] Error al expulsar bandeja: {}", err);
            s.error_message = err.clone();
        }
    }

    get_snapshot(&ctx).await
}

async fn handle_post_load(State(ctx): State<AppContext>) -> Response {
    stop_playback_unsafe(ctx.state.clone()).await;
    {
        let mut s = ctx.state.write().await;
        s.state = "idle".to_string();
    }

    tokio::task::spawn_blocking(|| {
        let dev = get_cd_device();
        let _ = Command::new("eject").args(["-t", &dev]).output();
    });

    get_snapshot(&ctx).await
}

async fn handle_post_refresh(State(ctx): State<AppContext>) -> Response {
    let sr1 = ctx.state.clone();
    let sr2 = ctx.state.clone();
    let ly = ctx.lyrics.clone();
    tokio::spawn(async move {
        let res = tokio::task::spawn_blocking(move || get_track_list(Some(sr1), Some(ly))).await;
        if let Ok((t, _, _, _, _)) = res {
            let mut s = sr2.write().await;
            s.tracks = t;
            if !s.tracks.is_empty() {
                if s.state == "no_disc" {
                    s.state = "idle".to_string();
                }
            } else {
                s.state = "no_disc".to_string();
            }
        }
    });

    get_snapshot(&ctx).await
}

async fn handle_post_set_buffer(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let ms = params
        .get("buffer_ms")
        .and_then(|v| v.as_i64().or_else(|| v.as_str().and_then(|s| s.parse().ok())))
        .unwrap_or(2500) as i32;

    let ms = ms.clamp(50, 10000);

    let (should_restart, cur_track, curr_pos) = {
        let mut s = ctx.state.write().await;
        if s.rip.active {
            return rip_locked_response();
        }
        s.buffer_ms = ms;
        let is_p = s.state == "playing";
        let pos = (s.bytes_played as f64) / 176400.0;
        (is_p, s.current_track, pos)
    };

    if should_restart {
        start_playback_unsafe(
            ctx.state.clone(),
            Some(ctx.bluetooth.clone()),
            Some(ctx.lyrics.clone()),
            cur_track,
            curr_pos,
        )
        .await;
    }

    get_snapshot(&ctx).await
}

async fn handle_post_set_release(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    let new_title = params
        .get("title")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_string();
    let new_artist = params
        .get("artist")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_string();
    let new_cover = params
        .get("cover_url")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_string();
    let new_year = params
        .get("year")
        .or_else(|| params.get("album_year"))
        .and_then(|v| v.as_str())
        .map(|s| s.trim().to_string());
    let new_genre = params
        .get("genre")
        .or_else(|| params.get("album_genre"))
        .and_then(|v| v.as_str())
        .map(|s| s.trim().to_string());
    let new_disc_num = params.get("disc_number").and_then(|v| {
        v.as_u64()
            .or_else(|| v.as_str().and_then(|s| s.trim().parse::<u64>().ok()))
    });
    let new_disc_total = params.get("disc_total").and_then(|v| {
        v.as_u64()
            .or_else(|| v.as_str().and_then(|s| s.trim().parse::<u64>().ok()))
    });

    let (meta_opt, cover_resolve_opt) = {
        let mut s = ctx.state.write().await;
        if !new_title.is_empty() {
            s.album_title = new_title;
        }
        if !new_artist.is_empty() {
            s.album_artist = new_artist;
        }
        if !new_cover.is_empty() {
            s.cover_url = new_cover.clone();
        }
        if let Some(y) = new_year.filter(|y| !y.is_empty()) {
            s.album_year = y.clone();
            s.rip.album_year = y;
        }
        if let Some(g) = new_genre.filter(|g| !g.is_empty()) {
            s.album_genre = g.clone();
            s.rip.album_genre = g;
        }
        if let Some(dn) = new_disc_num {
            let v = (dn as u32).min(99);
            s.disc_number = v;
            s.rip.disc_number = v;
        }
        if let Some(dt) = new_disc_total {
            let v = (dt as u32).min(99);
            s.disc_total = v;
            s.rip.disc_total = v;
        }

        if let Some(serde_json::Value::Array(tracks_arr)) = params.get("tracks") {
            let mut map: HashMap<i32, (String, String)> = HashMap::new();
            for tr_val in tracks_arr {
                if let Some(obj) = tr_val.as_object() {
                    let tn = obj.get("track").and_then(|v| v.as_i64()).map(|v| v as i32);
                    let title = obj
                        .get("title")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default()
                        .to_string();
                    let artist = obj
                        .get("artist")
                        .and_then(|v| v.as_str())
                        .unwrap_or_default()
                        .to_string();
                    if let Some(num) = tn {
                        map.insert(num, (title, artist));
                    }
                }
            }

            for tr in &mut s.tracks {
                if let Some((title, artist)) = map.get(&tr.track) {
                    if !title.is_empty() {
                        tr.title = title.clone();
                        if let Ok(c_title) = std::ffi::CString::new(title.clone()) {
                            unsafe {
                                crate::cdda_ffi::cdda_set_track_title(tr.track, c_title.as_ptr());
                            }
                        }
                    }
                    if !artist.is_empty() {
                        tr.artist = artist.clone();
                    }
                }
            }
        }

        let cover_resolve = if !s.album_title.is_empty()
            && (new_cover.is_empty()
                || new_cover.contains("coverartarchive.org")
                || s.album_year.is_empty()
                || s.album_genre.is_empty())
        {
            Some((
                s.toc_leadout,
                s.album_artist.clone(),
                s.album_title.clone(),
                new_cover.clone(),
            ))
        } else {
            None
        };

        let lyrics_meta = if !s.tracks.is_empty()
            && matches!(s.state.as_str(), "playing" | "paused" | "starting" | "idle")
        {
            Some(s.current_track_lyrics_meta())
        } else {
            None
        };
        (lyrics_meta, cover_resolve)
    };

    if let Some(meta) = meta_opt {
        ctx.lyrics
            .request_for_track(&meta.0, &meta.1, &meta.2, meta.3)
            .await;
    }

    if let Some((expected_leadout, album_artist, album_title, fallback_cover)) = cover_resolve_opt {
        let state_ref = ctx.state.clone();
        tokio::spawn(async move {
            let enriched =
                resolve_album_enrichment(&album_artist, &album_title, "", &fallback_cover).await;
            if !enriched.cover_url.is_empty()
                || !enriched.year.is_empty()
                || !enriched.genre.is_empty()
            {
                let mut s = state_ref.write().await;
                if s.toc_leadout == expected_leadout {
                    if (s.cover_url.is_empty() || s.cover_url.contains("coverartarchive.org"))
                        && !enriched.cover_url.is_empty()
                    {
                        s.cover_url = enriched.cover_url.clone();
                        tracing::info!(
                            "[Cover] Portada CD (set_release) resuelta: {} - {} -> {}",
                            album_artist,
                            album_title,
                            enriched.cover_url
                        );
                    }
                    if s.album_year.is_empty() && !enriched.year.is_empty() {
                        s.album_year = enriched.year.clone();
                    }
                    if s.album_genre.is_empty() && !enriched.genre.is_empty() {
                        s.album_genre = enriched.genre.clone();
                    }
                }
            }
        });
    }

    get_snapshot(&ctx).await
}

fn extract_multipart_part(body: &[u8], content_type: &str) -> Option<(Vec<u8>, String)> {
    let b_pos = content_type.find("boundary=")?;
    let raw_b = content_type[b_pos + 9..].split(';').next()?.trim().trim_matches('"');
    if raw_b.is_empty() {
        return None;
    }
    let delim = format!("--{}", raw_b).into_bytes();
    let sep = b"\r\n\r\n";

    let mut pos = 0usize;
    while let Some(rel_start) = body[pos..].windows(delim.len()).position(|w| w == delim.as_slice()) {
        let start = pos + rel_start + delim.len();
        if start + 2 <= body.len() && &body[start..start + 2] == b"--" {
            break;
        }
        let header_start = if start + 2 <= body.len() && &body[start..start + 2] == b"\r\n" {
            start + 2
        } else {
            start
        };
        let Some(rel_hdr_end) = body[header_start..].windows(sep.len()).position(|w| w == sep.as_slice()) else {
            break;
        };
        let hdr_bytes = &body[header_start..header_start + rel_hdr_end];
        let hdr_str = String::from_utf8_lossy(hdr_bytes);
        let data_start = header_start + rel_hdr_end + sep.len();
        let next_delim_rel = body[data_start..].windows(delim.len()).position(|w| w == delim.as_slice())?;
        let mut data_end = data_start + next_delim_rel;
        if data_end >= 2 && &body[data_end - 2..data_end] == b"\r\n" {
            data_end -= 2;
        }
        if hdr_str.to_lowercase().contains("filename=") && data_end > data_start {
            let part_ct = hdr_str
                .lines()
                .find(|l| l.to_lowercase().starts_with("content-type:"))
                .map(|l| l[13..].trim().to_string())
                .unwrap_or_else(|| "application/octet-stream".to_string());
            return Some((body[data_start..data_end].to_vec(), part_ct));
        }
        pos = data_start + next_delim_rel;
    }
    None
}

async fn apply_rip_metadata_params(
    ctx: &AppContext,
    params: &HashMap<String, serde_json::Value>,
) {
    let lyrics_meta_opt = {
        let mut s = ctx.state.write().await;
        let mut current_title_changed = false;

        if let Some(v) = params.get("album_title").and_then(|v| v.as_str()) {
            s.album_title = v.trim().to_string();
        }
        if let Some(v) = params.get("album_artist").and_then(|v| v.as_str()) {
            s.album_artist = v.trim().to_string();
        }
        if let Some(v) = params.get("album_year").and_then(|v| v.as_str()) {
            s.album_year = v.trim().to_string();
            s.rip.album_year = s.album_year.clone();
        }
        if let Some(v) = params.get("album_genre").and_then(|v| v.as_str()) {
            s.album_genre = v.trim().to_string();
            s.rip.album_genre = s.album_genre.clone();
        }
        if let Some(val) = params.get("disc_number") {
            let parsed = val
                .as_u64()
                .or_else(|| val.as_str().and_then(|st| st.trim().parse::<u64>().ok()))
                .unwrap_or(0);
            let clamped = (parsed as u32).min(99);
            s.disc_number = clamped;
            s.rip.disc_number = clamped;
        }
        if let Some(val) = params.get("disc_total") {
            let parsed = val
                .as_u64()
                .or_else(|| val.as_str().and_then(|st| st.trim().parse::<u64>().ok()))
                .unwrap_or(0);
            let clamped = (parsed as u32).min(99);
            s.disc_total = clamped;
            s.rip.disc_total = clamped;
        }
        if let Some(v) = params.get("cover_id").and_then(|v| v.as_str()) {
            let cid = v.trim().to_string();
            if cid.is_empty() {
                s.rip_cover_id.clear();
            } else if cid.chars().all(|c| c.is_ascii_hexdigit()) {
                s.rip_cover_id = cid.clone();
                s.cover_url = format!("/api/rip/cover_proxy?id={}", cid);
            }
        }
        if let Some(v) = params.get("cover_url").and_then(|v| v.as_str()) {
            let cu = v.trim().to_string();
            if cu.is_empty() {
                if s.rip_cover_id.is_empty() {
                    s.cover_url.clear();
                }
            } else {
                s.cover_url = cu;
                if !s.cover_url.starts_with("/api/rip/cover_proxy?id=") {
                    s.rip_cover_id.clear();
                }
            }
        }
        if let Some(arr) = params.get("tracks").and_then(|v| v.as_array()) {
            let cur_trk = s.current_track;
            for item in arr {
                let trk_num = item
                    .get("track")
                    .or_else(|| item.get("number"))
                    .and_then(|v| {
                        v.as_i64()
                            .or_else(|| v.as_str().and_then(|s| s.parse::<i64>().ok()))
                    })
                    .map(|n| n as i32);
                let Some(num) = trk_num else { continue };
                if let Some(tr) = s.tracks.iter_mut().find(|t| t.track == num) {
                    if let Some(title) = item.get("title").and_then(|v| v.as_str()) {
                        let t = title.trim();
                        if !t.is_empty() {
                            if num == cur_trk && tr.title != t {
                                current_title_changed = true;
                            }
                            tr.title = t.to_string();
                            if let Ok(c_title) = std::ffi::CString::new(tr.title.clone()) {
                                unsafe {
                                    crate::cdda_ffi::cdda_set_track_title(num, c_title.as_ptr());
                                }
                            }
                        }
                    }
                    if let Some(artist) = item.get("artist").and_then(|v| v.as_str()) {
                        tr.artist = artist.trim().to_string();
                    }
                }
            }
        }
        if current_title_changed
            && !s.tracks.is_empty()
            && matches!(s.state.as_str(), "playing" | "paused" | "starting" | "idle")
        {
            Some(s.current_track_lyrics_meta())
        } else {
            None
        }
    };

    if let Some(meta) = lyrics_meta_opt {
        ctx.lyrics
            .request_for_track(&meta.0, &meta.1, &meta.2, meta.3)
            .await;
    }
}

async fn handle_get_rip_draft(State(ctx): State<AppContext>) -> Response {
    let editor_url = ripper::detect_local_editor_url();
    let (dest, tracks_for_scan) = {
        let s = ctx.state.read().await;
        let dest = ripper::compute_dest_dir(&s.album_artist, &s.album_title, s.disc_number, s.disc_total);
        (dest, s.tracks.clone())
    };
    let dest_scan = dest.clone();
    let tracks_scan = tracks_for_scan.clone();
    let existing_tracks = tokio::task::spawn_blocking(move || {
        ripper::detect_existing_tracks(&dest_scan, &tracks_scan)
    })
    .await
    .unwrap_or_default();
    let existing_set: std::collections::HashSet<i32> = existing_tracks.iter().copied().collect();
    let resume_from_track = tracks_for_scan
        .iter()
        .find(|t| !existing_set.contains(&t.track))
        .map(|t| t.track)
        .unwrap_or(0);

    let payload = {
        let s = ctx.state.read().await;
        let toc = ripper::build_toc_param(&s.toc_offsets, s.toc_leadout);
        let mut rip = s.rip.clone();
        rip.editor_url = editor_url.clone();
        rip.album_year = s.album_year.clone();
        rip.album_genre = s.album_genre.clone();
        rip.disc_number = s.disc_number;
        rip.disc_total = s.disc_total;
        serde_json::json!({
            "album_title": s.album_title,
            "album_artist": s.album_artist,
            "album_year": s.album_year,
            "album_genre": s.album_genre,
            "disc_number": s.disc_number,
            "disc_total": s.disc_total,
            "cover_url": s.cover_url,
            "cover_id": s.rip_cover_id,
            "tracks": s.tracks,
            "toc": toc,
            "editor_url": editor_url,
            "dest_preview": dest.display().to_string(),
            "existing_tracks": existing_tracks,
            "resume_from_track": resume_from_track,
            "rip": rip,
        })
    };
    json_response(&payload, StatusCode::OK)
}

async fn handle_get_rip_search(State(ctx): State<AppContext>, req: Request) -> Response {
    let mut q = String::new();
    let mut artist = String::new();
    let mut album = String::new();
    let mut toc: Option<String> = None;
    let mut use_disc_toc = false;

    if let Some(query) = req.uri().query() {
        for (k, v) in url::form_urlencoded::parse(query.as_bytes()) {
            match k.as_ref() {
                "q" => q = v.into_owned(),
                "artist" => artist = v.into_owned(),
                "album" => album = v.into_owned(),
                "toc" => {
                    let s = v.into_owned();
                    if s == "current" {
                        use_disc_toc = true;
                    } else if !s.trim().is_empty() {
                        toc = Some(s);
                    }
                }
                _ => {}
            }
        }
    }

    if use_disc_toc {
        let s = ctx.state.read().await;
        toc = ripper::build_toc_param(&s.toc_offsets, s.toc_leadout);
        if toc.is_none() && q.trim().is_empty() && artist.trim().is_empty() && album.trim().is_empty() {
            artist = s.album_artist.clone();
            album = s.album_title.clone();
        }
    }

    match ripper::search_api_metadata(&q, &artist, &album, toc.as_deref()).await {
        Ok(val) => json_response(&val, StatusCode::OK),
        Err(err) => json_response(&serde_json::json!({ "error": err }), StatusCode::BAD_GATEWAY),
    }
}

async fn handle_get_rip_cover_proxy(req: Request) -> Response {
    let mut id = String::new();
    let mut remote_url = String::new();
    let mut size: u32 = 500;
    if let Some(query) = req.uri().query() {
        for (k, v) in url::form_urlencoded::parse(query.as_bytes()) {
            match k.as_ref() {
                "id" => id = v.into_owned(),
                "url" => remote_url = v.into_owned(),
                "size" => {
                    if let Ok(n) = v.parse::<u32>() {
                        size = n;
                    }
                }
                _ => {}
            }
        }
    }

    match ripper::fetch_api_cover_proxy(
        (!id.is_empty()).then_some(id.as_str()),
        (!remote_url.is_empty()).then_some(remote_url.as_str()),
        size,
    )
    .await
    {
        Ok(bytes) => {
            let mut res = (StatusCode::OK, bytes).into_response();
            let headers = res.headers_mut();
            headers.insert(header::CONTENT_TYPE, HeaderValue::from_static("image/jpeg"));
            headers.insert(header::ACCESS_CONTROL_ALLOW_ORIGIN, HeaderValue::from_static("*"));
            headers.insert(
                header::CACHE_CONTROL,
                HeaderValue::from_static("public, max-age=3600"),
            );
            res
        }
        Err(err) => json_response(&serde_json::json!({ "error": err }), StatusCode::BAD_GATEWAY),
    }
}

async fn handle_post_rip_cover(State(ctx): State<AppContext>, req: Request) -> Response {
    let content_type = req
        .headers()
        .get(header::CONTENT_TYPE)
        .and_then(|v| v.to_str().ok())
        .unwrap_or("")
        .to_string();

    let body = match axum::body::to_bytes(req.into_body(), 10 * 1024 * 1024).await {
        Ok(b) => b,
        Err(_) => {
            return json_response(
                &serde_json::json!({ "error": "La imagen supera el límite de 10 MiB" }),
                StatusCode::PAYLOAD_TOO_LARGE,
            );
        }
    };

    let (raw_bytes, img_ct) = if content_type.to_lowercase().starts_with("multipart/form-data") {
        match extract_multipart_part(&body, &content_type) {
            Some(pair) => pair,
            None => {
                return json_response(
                    &serde_json::json!({ "error": "No se encontró archivo de imagen en multipart" }),
                    StatusCode::BAD_REQUEST,
                );
            }
        }
    } else {
        (body.to_vec(), content_type)
    };

    match ripper::normalize_api_cover(raw_bytes, &img_ct).await {
        Ok(val) => {
            let cover_id = val
                .get("cover_id")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            let bytes = val.get("bytes").and_then(|v| v.as_u64()).unwrap_or(0);
            if cover_id.is_empty() {
                return json_response(
                    &serde_json::json!({ "error": "Respuesta sin cover_id desde cdplayer-api" }),
                    StatusCode::BAD_GATEWAY,
                );
            }
            let proxy_url = format!("/api/rip/cover_proxy?id={}", cover_id);
            {
                let mut s = ctx.state.write().await;
                s.rip_cover_id = cover_id.clone();
                s.cover_url = proxy_url.clone();
            }
            json_response(
                &serde_json::json!({
                    "cover_id": cover_id,
                    "cover_url": proxy_url,
                    "bytes": bytes
                }),
                StatusCode::OK,
            )
        }
        Err(err) => json_response(&serde_json::json!({ "error": err }), StatusCode::BAD_GATEWAY),
    }
}

async fn handle_post_rip_prepare(State(ctx): State<AppContext>) -> Response {
    let url = ripper::detect_local_editor_url();
    {
        let mut s = ctx.state.write().await;
        s.rip.editor_url = url;
        s.rip.album_year = s.album_year.clone();
        s.rip.album_genre = s.album_genre.clone();
        s.rip.disc_number = s.disc_number;
        s.rip.disc_total = s.disc_total;
    }
    get_snapshot(&ctx).await
}

async fn handle_post_rip_metadata(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    apply_rip_metadata_params(&ctx, &params).await;
    get_snapshot(&ctx).await
}

async fn handle_post_rip_start(State(ctx): State<AppContext>, req: Request) -> Response {
    let params = parse_params(req).await;
    if !params.is_empty() {
        apply_rip_metadata_params(&ctx, &params).await;
    }
    let overwrite = params
        .get("overwrite")
        .and_then(|v| {
            v.as_bool()
                .or_else(|| v.as_str().map(|s| matches!(s, "1" | "true" | "yes")))
        })
        .unwrap_or(false);

    match ripper::start_rip_job(
        ctx.state.clone(),
        ctx.bluetooth.clone(),
        ctx.lyrics.clone(),
        overwrite,
    )
    .await
    {
        Ok(()) => get_snapshot(&ctx).await,
        Err(err) => {
            let status = if err.contains("inaccesible") || err.contains("HTTP") {
                StatusCode::BAD_GATEWAY
            } else {
                StatusCode::BAD_REQUEST
            };
            json_response(&serde_json::json!({ "error": err }), status)
        }
    }
}

async fn handle_post_rip_cancel(State(ctx): State<AppContext>) -> Response {
    {
        let mut s = ctx.state.write().await;
        s.cancel_active_rip("Ripeo cancelado por el usuario");
    }
    get_snapshot(&ctx).await
}

async fn handle_post_rip_dismiss(State(ctx): State<AppContext>) -> Response {
    {
        let mut s = ctx.state.write().await;
        if !s.rip.active {
            s.rip = RipStatus::default();
        }
    }
    get_snapshot(&ctx).await
}

// --- Static File Fallback ---

async fn handle_static_fallback(State(ctx): State<AppContext>, req: Request) -> Response {
    let path = req.uri().path().trim_start_matches('/');
    let filename = if path.is_empty() {
        ctx.default_file
    } else {
        path
    };

    if filename.contains("..") || filename.starts_with('/') {
        return (StatusCode::FORBIDDEN, "Forbidden").into_response();
    }

    let file_path = PathBuf::from(filename);
    if file_path.is_file() {
        if let Ok(bytes) = fs::read(&file_path) {
            let mime = if filename.ends_with(".css") {
                "text/css"
            } else if filename.ends_with(".js") {
                "application/javascript"
            } else if filename.ends_with(".html") {
                "text/html"
            } else if filename.ends_with(".json") {
                "application/json"
            } else if filename.ends_with(".png") {
                "image/png"
            } else if filename.ends_with(".jpg") || filename.ends_with(".jpeg") {
                "image/jpeg"
            } else if filename.ends_with(".svg") {
                "image/svg+xml"
            } else {
                "application/octet-stream"
            };

            let mut res = (StatusCode::OK, bytes).into_response();
            let headers = res.headers_mut();
            if let Ok(val) = HeaderValue::from_str(mime) {
                headers.insert(header::CONTENT_TYPE, val);
            }
            headers.insert(header::ACCESS_CONTROL_ALLOW_ORIGIN, HeaderValue::from_static("*"));
            return res;
        }
    }

    (StatusCode::NOT_FOUND, "Not Found").into_response()
}
