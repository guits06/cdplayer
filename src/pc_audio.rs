use crate::hardware::{refresh_usb_dac, sync_external_volume};
use crate::lyrics::LyricsManager;
use crate::pc_audio_ffi;
use crate::playback::{audio_op_lock, stop_playback_inner};
use crate::state::PlayerState;
use std::ffi::CString;
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream, UdpSocket};
use tokio::sync::RwLock;

pub const PC_CTRL_PORT: u16 = 4010;
pub const PC_LEGACY_RTP_PORT: u16 = 3000;
const PC_DISCOVER_REQ: &[u8] = b"PC_AUDIO_DISCOVER_V1";
const PC_DISCOVER_REPLY: &[u8] = b"PC_AUDIO_HERE_V1 4010";
const MANUAL_BLOCK_COOLDOWN: Duration = Duration::from_secs(30);

fn busy_reason_locked(s: &PlayerState) -> Option<&'static str> {
    if s.pc_session_connected {
        return Some("No disponible: PC Audio ocupado");
    }
    if let Some(until) = s.pc_manual_block_until {
        if Instant::now() < until {
            return Some("No disponible: pausa manual activa");
        }
    }
    if s.bluetooth_active {
        return Some("No disponible: Bluetooth activo");
    }
    if s.rip.active {
        return Some("No disponible: ripeo en curso");
    }
    if s.state == "playing" || s.state == "starting" {
        return Some("No disponible: CD reproduciendo");
    }
    None
}

fn restore_after_pc_locked(s: &mut PlayerState) {
    s.pc_audio_active = false;
    s.pc_session_connected = false;
    s.pc_client_label.clear();
    s.pc_status_label.clear();
    if s.state == "pc_audio" {
        s.state = if s.tracks.is_empty() {
            "no_disc".to_string()
        } else {
            "idle".to_string()
        };
    }
}

pub async fn start_pc_audio_receiver(
    mode: String,
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Arc<LyricsManager>,
) {
    let op_guard = audio_op_lock().lock().await;
    stop_playback_inner(state_ref.clone()).await;

    let (session_id, dac_id, vol_l, vol_r, mute_l, mute_r) = {
        let mut s = state_ref.write().await;
        s.session_id += 1;
        let sid = s.session_id;
        s.pc_manual_block_until = None;
        s.pc_audio_active = true;
        s.pc_session_connected = false;
        s.pc_client_label.clear();
        s.pc_status_label = "Receptor de audio nativo (puerto 3000)".to_string();
        s.state = "pc_audio".to_string();
        s.error_message.clear();
        let detected = refresh_usb_dac(&mut s);
        (sid, detected, s.vol_l, s.vol_r, s.mute_l, s.mute_r)
    };

    sync_external_volume(vol_l, vol_r, mute_l, mute_r, &dac_id);

    let dac_clone = dac_id.clone();
    let bind_res = tokio::task::spawn_blocking(move || {
        let c_dac = CString::new(dac_clone).unwrap_or_else(|_| CString::new("AUDIO").unwrap());
        unsafe { pc_audio_ffi::pc_audio_start_session(c_dac.as_ptr(), PC_LEGACY_RTP_PORT) }
    })
    .await
    .unwrap_or(-1);

    if bind_res <= 0 {
        let err = pc_audio_ffi::get_error_string();
        tracing::error!("Error iniciando motor nativo PC Audio (modo {}): {}", mode, err);
        let mut s = state_ref.write().await;
        if s.session_id == session_id {
            restore_after_pc_locked(&mut s);
            s.state = "error".to_string();
            s.error_message = if err.is_empty() {
                "Error iniciando receptor nativo de audio".to_string()
            } else {
                err
            };
        }
        return;
    }

    drop(op_guard);
    lyrics.clear().await;

    tracing::info!(
        "PC Audio nativo iniciado en puerto UDP {} (DAC: {}, modo solicitado: {})",
        bind_res,
        dac_id,
        mode
    );

    // Keep legacy UDP 3001 PING/PONG responder alive for older Android client compatibility
    let sr_udp = state_ref.clone();
    tokio::spawn(async move {
        let Ok(socket) = UdpSocket::bind("0.0.0.0:3001").await else {
            return;
        };
        let mut buf = [0u8; 1024];
        loop {
            match tokio::time::timeout(Duration::from_millis(250), socket.recv_from(&mut buf)).await {
                Ok(Ok((amt, src))) => {
                    if amt >= 4 && &buf[..4] == b"PING" {
                        let mut reply = Vec::with_capacity(amt);
                        reply.extend_from_slice(b"PONG");
                        reply.extend_from_slice(&buf[4..amt]);
                        let _ = socket.send_to(&reply, src).await;
                    }
                }
                Ok(Err(_)) => break,
                Err(_) => {
                    let s = sr_udp.read().await;
                    if !s.pc_audio_active || s.session_id != session_id {
                        break;
                    }
                }
            }
        }
    });
}

pub async fn stop_pc_audio_receiver(
    state_ref: Arc<RwLock<PlayerState>>,
    set_manual_cooldown: bool,
) {
    let _op = audio_op_lock().lock().await;
    {
        let mut s = state_ref.write().await;
        s.session_id += 1;
        if set_manual_cooldown {
            s.pc_manual_block_until = Some(Instant::now() + MANUAL_BLOCK_COOLDOWN);
        }
        restore_after_pc_locked(&mut s);
    }

    let _ = tokio::task::spawn_blocking(|| unsafe {
        pc_audio_ffi::pc_audio_stop_session();
    })
    .await;
}

pub fn spawn_pc_control_server(
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Arc<LyricsManager>,
) {
    // 1. UDP Discovery Responder on port 4010
    tokio::spawn(async move {
        let socket = match UdpSocket::bind(("0.0.0.0", PC_CTRL_PORT)).await {
            Ok(s) => s,
            Err(e) => {
                tracing::error!("No se pudo enlazar UDP discovery en puerto {}: {}", PC_CTRL_PORT, e);
                return;
            }
        };
        tracing::info!("PC Audio discovery UDP activo en puerto {}", PC_CTRL_PORT);
        let mut buf = [0u8; 256];
        loop {
            match socket.recv_from(&mut buf).await {
                Ok((amt, src)) => {
                    let msg = buf[..amt].trim_ascii();
                    if msg == PC_DISCOVER_REQ {
                        let _ = socket.send_to(PC_DISCOVER_REPLY, src).await;
                    }
                }
                Err(e) => {
                    tracing::warn!("PC Audio discovery UDP error: {}", e);
                    tokio::time::sleep(Duration::from_millis(200)).await;
                }
            }
        }
    });

    // 2. TCP Control Handshake Server on port 4010 (Steps 3.1 - 3.5)
    tokio::spawn(async move {
        let listener = match TcpListener::bind(("0.0.0.0", PC_CTRL_PORT)).await {
            Ok(l) => l,
            Err(e) => {
                tracing::error!("No se pudo enlazar TCP control en puerto {}: {}", PC_CTRL_PORT, e);
                return;
            }
        };
        tracing::info!("PC Audio control TCP activo en puerto {}", PC_CTRL_PORT);

        loop {
            match listener.accept().await {
                Ok((stream, addr)) => {
                    let _ = stream.set_nodelay(true);
                    let sr = state_ref.clone();
                    let ly = lyrics.clone();
                    tokio::spawn(async move {
                        handle_control_client(stream, addr, sr, ly).await;
                    });
                }
                Err(e) => {
                    tracing::warn!("PC Audio TCP accept error: {}", e);
                    tokio::time::sleep(Duration::from_millis(100)).await;
                }
            }
        }
    });
}

async fn handle_control_client(
    stream: TcpStream,
    peer: std::net::SocketAddr,
    state_ref: Arc<RwLock<PlayerState>>,
    lyrics: Arc<LyricsManager>,
) {
    let (rd, mut wr) = stream.into_split();
    let mut reader = BufReader::new(rd);
    let mut line = String::new();
    let mut owned_session: Option<u64> = None;
    let mut client_name = peer.ip().to_string();
    let mut last_tcp_rx = Instant::now();

    loop {
        line.clear();
        let read_fut = tokio::time::timeout(Duration::from_millis(250), reader.read_line(&mut line));

        match read_fut.await {
            Ok(Ok(0)) => break, // EOF
            Ok(Ok(_)) => {
                last_tcp_rx = Instant::now();
                let cmd = line.trim();
                if cmd.is_empty() {
                    continue;
                }

                if cmd == "CHECK_BUSY" {
                    let reason = {
                        let s = state_ref.read().await;
                        busy_reason_locked(&s)
                    };
                    let reply = match reason {
                        Some(msg) => format!("1 {}\n", msg),
                        None => "0\n".to_string(),
                    };
                    if wr.write_all(reply.as_bytes()).await.is_err() {
                        break;
                    }
                    continue;
                }

                if let Some(rest) = cmd.strip_prefix("REQ_PORT") {
                    if owned_session.is_some() {
                        let _ = wr.write_all(b"BUSY No disponible: PC Audio ocupado\n").await;
                        continue;
                    }
                    let mut parts = rest.split_whitespace();
                    if let Some(name) = parts.next() {
                        client_name = name.chars().take(40).collect();
                    }
                    let _capture_rate: u32 = parts.next().and_then(|v| v.parse().ok()).unwrap_or(48000);

                    // Atomically check availability, stop any prior CD/fallback playback, and reserve PC session
                    let op_guard = audio_op_lock().lock().await;
                    let pre_check = {
                        let s = state_ref.read().await;
                        busy_reason_locked(&s)
                    };
                    if let Some(reason) = pre_check {
                        drop(op_guard);
                        let reply = format!("BUSY {}\n", reason);
                        let _ = wr.write_all(reply.as_bytes()).await;
                        tracing::info!(
                            "PC Audio REQ_PORT rechazado para {} ({}): {}",
                            client_name,
                            peer,
                            reason
                        );
                        continue;
                    }

                    stop_playback_inner(state_ref.clone()).await;

                    let reserved = {
                        let mut s = state_ref.write().await;
                        if let Some(reason) = busy_reason_locked(&s) {
                            Err(reason)
                        } else {
                            s.session_id += 1;
                            let sid = s.session_id;
                            s.pc_session_connected = true;
                            s.pc_audio_active = true;
                            s.pc_client_label = client_name.clone();
                            s.pc_status_label = format!("{} • midiendo enlace...", client_name);
                            s.state = "pc_audio".to_string();
                            s.error_message.clear();
                            let dac_id = refresh_usb_dac(&mut s);
                            Ok((sid, dac_id, s.vol_l, s.vol_r, s.mute_l, s.mute_r))
                        }
                    };

                    let (sid, dac_id, vl, vr, ml, mr) = match reserved {
                        Ok(tuple) => tuple,
                        Err(reason) => {
                            drop(op_guard);
                            let reply = format!("BUSY {}\n", reason);
                            let _ = wr.write_all(reply.as_bytes()).await;
                            tracing::info!(
                                "PC Audio REQ_PORT rechazado para {} ({}): {}",
                                client_name,
                                peer,
                                reason
                            );
                            continue;
                        }
                    };

                    sync_external_volume(vl, vr, ml, mr, &dac_id);

                    let dac_clone = dac_id.clone();
                    let bound_port = tokio::task::spawn_blocking(move || unsafe {
                        let c_dac = CString::new(dac_clone).unwrap_or_else(|_| CString::new("AUDIO").unwrap());
                        pc_audio_ffi::pc_audio_start_session(c_dac.as_ptr(), 0)
                    })
                    .await
                    .unwrap_or(-1);

                    if bound_port <= 0 {
                        let err = pc_audio_ffi::get_error_string();
                        tracing::error!("PC Audio REQ_PORT fallo para {}: {}", client_name, err);
                        let mut s = state_ref.write().await;
                        if s.session_id == sid {
                            restore_after_pc_locked(&mut s);
                        }
                        drop(s);
                        drop(op_guard);
                        let _ = wr.write_all(b"ERR\n").await;
                        break;
                    }

                    drop(op_guard);
                    lyrics.clear().await;

                    owned_session = Some(sid);
                    let reply = format!("PORT {}\n", bound_port);
                    if wr.write_all(reply.as_bytes()).await.is_err() {
                        break;
                    }
                    tracing::info!(
                        "PC Audio sesión concedida a {} ({}) -> UDP {} (DAC: {})",
                        client_name,
                        peer,
                        bound_port,
                        dac_id
                    );
                    continue;
                }

                if let Some(rest) = cmd.strip_prefix("STREAM") {
                    if let Some(sid) = owned_session {
                        let parts: Vec<&str> = rest.split_whitespace().collect();
                        let codec_label = parts.get(1).copied().unwrap_or("24-bit/48kHz");
                        let kbps = parts.get(2).copied().unwrap_or("2304");
                        let rtt = parts.get(3).copied().unwrap_or("0");
                        let mut s = state_ref.write().await;
                        if s.session_id == sid && s.pc_session_connected {
                            s.pc_status_label = format!("{} • {} • {}ms", client_name, codec_label, rtt);
                        }
                        tracing::info!(
                            "PC Audio stream activo [{}]: {} ({} kbps, RTT {} ms)",
                            client_name,
                            codec_label,
                            kbps,
                            rtt
                        );
                    }
                    let _ = wr.write_all(b"OK\n").await;
                    continue;
                }

                if cmd == "PING" {
                    if wr.write_all(b"PONG\n").await.is_err() {
                        break;
                    }
                    continue;
                }

                if cmd == "BYE" {
                    tracing::info!("PC Audio desconexión limpia (BYE) de {}", client_name);
                    break;
                }
            }
            Ok(Err(_)) => break,
            Err(_) => {
                // Periodic check for preemption or UDP BYE when owning an active session
                if let Some(sid) = owned_session {
                    let (still_ours, preempt_reason) = {
                        let s = state_ref.read().await;
                        let ours = s.session_id == sid && s.pc_session_connected && s.pc_audio_active;
                        let reason = if ours {
                            None
                        } else if s.bluetooth_active {
                            Some("No disponible: Bluetooth activo")
                        } else if s.state == "playing" || s.state == "starting" {
                            Some("No disponible: CD reproduciendo")
                        } else {
                            Some("No disponible: sesion cerrada en la Pi")
                        };
                        (ours, reason)
                    };
                    let engine_alive = unsafe { pc_audio_ffi::pc_audio_is_running() != 0 };
                    if !still_ours || !engine_alive || last_tcp_rx.elapsed() > Duration::from_secs(8) {
                        if let Some(reason) = preempt_reason {
                            let msg = format!("UNAVAILABLE {}\n", reason);
                            let _ = wr.write_all(msg.as_bytes()).await;
                        }
                        tracing::info!(
                            "PC Audio sesión terminada para {} (ours={}, engine={}, tcp_idle={}s)",
                            client_name,
                            still_ours,
                            engine_alive,
                            last_tcp_rx.elapsed().as_secs()
                        );
                        break;
                    }
                } else if last_tcp_rx.elapsed() > Duration::from_secs(10) {
                    break;
                }
                continue;
            }
        }
    }

    if let Some(sid) = owned_session {
        let _op = audio_op_lock().lock().await;
        let should_stop = {
            let mut s = state_ref.write().await;
            if s.session_id == sid {
                restore_after_pc_locked(&mut s);
                true
            } else {
                false
            }
        };
        if should_stop {
            let _ = tokio::task::spawn_blocking(|| unsafe {
                pc_audio_ffi::pc_audio_stop_session();
            })
            .await;
            tracing::info!("PC Audio liberado (disponible de nuevo) tras sesión de {}", client_name);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn busy_reason_blocks_pc_audio_when_bluetooth_active_even_disconnected() {
        let mut s = PlayerState::new();
        assert_eq!(busy_reason_locked(&s), None);

        s.bluetooth_active = true;
        s.bt_connected = false;
        assert_eq!(busy_reason_locked(&s), Some("No disponible: Bluetooth activo"));

        s.bt_connected = true;
        assert_eq!(busy_reason_locked(&s), Some("No disponible: Bluetooth activo"));
    }

    #[test]
    fn busy_reason_blocks_pc_audio_when_rip_active_even_if_paused() {
        let mut s = PlayerState::new();
        s.state = "paused".to_string();
        s.rip.active = true;
        assert_eq!(busy_reason_locked(&s), Some("No disponible: ripeo en curso"));
    }
}
