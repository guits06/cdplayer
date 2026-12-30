use crate::bluetooth::BluetoothController;
use crate::cdda_ffi;
use crate::lyrics::LyricsManager;
use crate::playback::start_playback_with_rip;
use crate::state::{PlayerState, RipStatus, TrackInfo};
use base64::Engine as _;
use bytes::Bytes;
use futures::StreamExt;
use reqwest::header::HeaderMap;
use serde::Serialize;
use sha2::{Digest, Sha256};
use std::collections::HashSet;
use std::io::{BufWriter, Read, Write};
use std::net::UdpSocket;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::sync::{mpsc, RwLock};

pub const DEFAULT_CDPLAYER_API_URL: &str = "https://cdplayer-api.nasfurui.es";
pub const DEFAULT_RIP_BASE_DIR: &str = "/srv/data500gb/CDRIP";
const RIP_OWNER_UID: u32 = 1000;
const RIP_OWNER_GID: u32 = 1000;
const CDDA_SECTOR_BYTES: usize = 2352;
const BATCH_SECTORS: usize = 16; // 37,632 bytes per read from single-pass rip ring
const UPLOAD_CHUNK_BYTES: usize = 65536;
const TMP_SPOOL_DIR: &str = "/dev/shm";
const MAX_ENCODE_ATTEMPTS: usize = 3;
const ENCODE_RETRY_BACKOFF_SECS: [u64; 2] = [2, 5];

struct TempPcmFile(PathBuf);

impl Drop for TempPcmFile {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.0);
    }
}

fn resolve_spool_dir() -> PathBuf {
    let shm = Path::new(TMP_SPOOL_DIR);
    if shm.is_dir() {
        shm.to_path_buf()
    } else {
        PathBuf::from("/tmp")
    }
}

fn cleanup_stale_spool_files() {
    let dir = resolve_spool_dir();
    if let Ok(entries) = std::fs::read_dir(&dir) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let s = name.to_string_lossy();
            if s.starts_with("cdplayer_rip_") && s.ends_with(".pcm") {
                let _ = std::fs::remove_file(entry.path());
            }
        }
    }
}

fn apply_rip_owner_and_mode(path: &Path, is_dir: bool) {
    let mode = if is_dir { 0o755 } else { 0o644 };
    if let Err(e) = std::fs::set_permissions(path, std::fs::Permissions::from_mode(mode)) {
        tracing::warn!(
            "[Rip] No se pudieron fijar permisos {:o} en '{}': {}",
            mode,
            path.display(),
            e
        );
    }
    if let Err(e) = std::os::unix::fs::chown(path, Some(RIP_OWNER_UID), Some(RIP_OWNER_GID)) {
        tracing::warn!(
            "[Rip] No se pudo fijar propietario {}:{} en '{}': {}",
            RIP_OWNER_UID,
            RIP_OWNER_GID,
            path.display(),
            e
        );
    }
}

fn ensure_rip_dir_owned(base_dir: &Path, dest_dir: &Path) -> std::io::Result<()> {
    std::fs::create_dir_all(dest_dir)?;
    let mut cur = Some(dest_dir);
    while let Some(dir) = cur {
        apply_rip_owner_and_mode(dir, true);
        if dir == base_dir {
            break;
        }
        cur = dir.parent();
        if let Some(next) = cur {
            if !next.starts_with(base_dir) {
                break;
            }
        }
    }
    Ok(())
}

struct SpooledTrack {
    idx: usize,
    trk: TrackInfo,
    file: TempPcmFile,
    expected_pcm_bytes: u64,
    local_sha: String,
    track_sectors: u64,
}

pub fn api_base_url() -> String {
    std::env::var("CDPLAYER_API_URL")
        .ok()
        .map(|v| v.trim().trim_end_matches('/').to_string())
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| DEFAULT_CDPLAYER_API_URL.to_string())
}

pub fn rip_base_dir() -> PathBuf {
    std::env::var("CDPLAYER_RIP_DIR")
        .ok()
        .map(|v| v.trim().to_string())
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(DEFAULT_RIP_BASE_DIR))
}

pub fn detect_local_editor_url() -> String {
    if let Ok(host) = std::env::var("CDPLAYER_PUBLIC_HOST") {
        let h = host.trim();
        if !h.is_empty() {
            return format!("http://{}:8000/rip.html", h);
        }
    }
    let ip = UdpSocket::bind("0.0.0.0:0")
        .and_then(|sock| {
            sock.connect("192.168.0.1:80")?;
            sock.local_addr()
        })
        .map(|addr| addr.ip().to_string())
        .unwrap_or_else(|_| "192.168.0.212".to_string());
    format!("http://{}:8000/rip.html", ip)
}

pub fn sanitize_path_component(raw: &str, fallback: &str) -> String {
    let cleaned: String = raw
        .chars()
        .map(|c| {
            if c.is_control() || matches!(c, '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|') {
                '_'
            } else {
                c
            }
        })
        .collect();
    let trimmed_outer = cleaned.trim().trim_matches('.');
    let collapsed = trimmed_outer.replace("..", "_");
    let trimmed = collapsed.trim().trim_matches('.');
    if trimmed.is_empty() {
        fallback.to_string()
    } else {
        trimmed.chars().take(96).collect()
    }
}

pub fn format_track_filename(track_num: i32, title: &str) -> String {
    let safe_title = sanitize_path_component(title, &format!("Pista {}", track_num));
    format!("{:02} - {}.flac", track_num.max(0), safe_title)
}

fn format_legacy_track_filename(track_num: i32, title: &str) -> String {
    let safe_title = sanitize_path_component(title, &format!("Pista {}", track_num));
    format!("{:02}.{}.flac", track_num.max(0), safe_title)
}

pub fn is_valid_ripped_flac(path: &Path) -> bool {
    let Ok(meta) = std::fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() || meta.len() < 4096 {
        return false;
    }
    let Ok(mut f) = std::fs::File::open(path) else {
        return false;
    };
    let mut magic = [0u8; 4];
    f.read_exact(&mut magic).is_ok() && &magic == b"fLaC"
}

/// Scans `dest_dir` for tracks that already have a valid completed FLAC file
/// (matching either Jellyfin `XX - Title.flac` or legacy `XX.Title.flac`).
pub fn detect_existing_tracks(dest_dir: &Path, tracks: &[TrackInfo]) -> Vec<i32> {
    if !dest_dir.is_dir() {
        return Vec::new();
    }
    let mut found = Vec::new();
    for trk in tracks {
        let p_new = dest_dir.join(format_track_filename(trk.track, &trk.title));
        let p_old = dest_dir.join(format_legacy_track_filename(trk.track, &trk.title));
        if is_valid_ripped_flac(&p_new) || is_valid_ripped_flac(&p_old) {
            found.push(trk.track);
        }
    }
    found
}

pub fn compute_album_root_dir(artist: &str, album: &str) -> PathBuf {
    let safe_artist = sanitize_path_component(artist, "Artista Desconocido");
    let safe_album = sanitize_path_component(album, "Album Desconocido");
    rip_base_dir().join(safe_artist).join(safe_album)
}

/// Jellyfin Music layout:
/// - Single disc: `<base>/<Artist>/<Album>/`
/// - Multi-disc:  `<base>/<Artist>/<Album>/Disc <N>/`
/// Avoids creating `Disc 1` when explicitly marked as a single-disc album (`1/1`).
pub fn compute_dest_dir(artist: &str, album: &str, disc_number: u32, disc_total: u32) -> PathBuf {
    let base = compute_album_root_dir(artist, album);
    if disc_number > 0 && !(disc_number == 1 && disc_total == 1) {
        base.join(format!("Disc {}", disc_number))
    } else {
        base
    }
}

pub fn build_toc_param(toc_offsets: &[(i32, i32)], leadout: i32) -> Option<String> {
    if toc_offsets.is_empty() || leadout <= 0 {
        return None;
    }
    let first = toc_offsets.first()?.0;
    let last = toc_offsets.last()?.0;
    let mut parts: Vec<String> = Vec::with_capacity(toc_offsets.len() + 3);
    parts.push(first.to_string());
    parts.push(last.to_string());
    parts.push((leadout + 150).to_string());
    for (_, lba) in toc_offsets {
        parts.push((lba + 150).to_string());
    }
    Some(parts.join("+"))
}

pub fn nfs_free_gb(path: &Path) -> f64 {
    let target = if path.exists() {
        path
    } else {
        path.parent().unwrap_or_else(|| Path::new("/"))
    };
    match nix::sys::statvfs::statvfs(target) {
        Ok(st) => {
            let free_bytes = (st.blocks_available() as f64) * (st.fragment_size() as f64);
            free_bytes / (1024.0 * 1024.0 * 1024.0)
        }
        Err(_) => 0.0,
    }
}

fn to_hex_lower(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0f) as usize] as char);
    }
    out
}

#[derive(Debug, Clone, Serialize)]
pub struct DiscTocPayload {
    pub first_track: u32,
    pub last_track: u32,
    pub leadout_lba: u32,
    pub track_offsets: Vec<u32>,
}

#[derive(Debug, Clone, Serialize)]
pub struct RipMetadataPayload {
    pub track_number: u32,
    pub track_total: u32,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub album_artist: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub year: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub genre: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub disc_number: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub disc_total: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub cover_id: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub cover_url: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub disc_toc: Option<DiscTocPayload>,
}

pub fn build_rip_metadata_b64(payload: &RipMetadataPayload) -> String {
    let json = serde_json::to_vec(payload).unwrap_or_else(|_| b"{}".to_vec());
    base64::engine::general_purpose::STANDARD.encode(json)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct VerifiedFlacHeaders {
    pub pcm_bytes: u64,
    pub pcm_sha256: String,
    pub flac_md5: String,
    pub ar_v1: String,
    pub ar_v2: String,
    pub ar_match: String,
    pub ar_confidence: u32,
    pub ar_offset_mode: String,
    pub ar_pressing_offset: i32,
}

fn is_retryable_http_status(status: reqwest::StatusCode) -> bool {
    status.is_server_error()
        || status == reqwest::StatusCode::TOO_MANY_REQUESTS
        || status == reqwest::StatusCode::REQUEST_TIMEOUT
}

fn format_accuraterip_offset(drive_offset: i32, pressing_offset: i32) -> String {
    if pressing_offset != 0 {
        format!("off {:+}/{:+}", drive_offset, pressing_offset)
    } else {
        format!("off {:+}", drive_offset)
    }
}

struct RipLogEntry {
    track_num: i32,
    title: String,
    filename: String,
    status: String,
    flac_bytes: u64,
    pcm_sha256: String,
    flac_md5: String,
    ar_v1: String,
    ar_v2: String,
    ar_confidence: u32,
    ar_offset_mode: String,
    ar_pressing_offset: i32,
    error: Option<String>,
}

fn format_rip_log(
    album_artist: &str,
    album_title: &str,
    disc_number: u32,
    disc_total: u32,
    drive_offset: i32,
    total_tracks: usize,
    total_flac_bytes: u64,
    entries: &[RipLogEntry],
) -> String {
    let mut out = String::new();
    out.push_str("CDPlayer Bit-Perfect Rip Log\n");
    out.push_str("============================\n");
    out.push_str(&format!("Álbum: {} - {}\n", album_artist, album_title));
    if disc_number > 0 {
        if disc_total > 0 {
            out.push_str(&format!("Disco: Disc {}/{}\n", disc_number, disc_total));
        } else {
            out.push_str(&format!("Disco: Disc {}\n", disc_number));
        }
    }
    out.push_str(&format!("Formato: FLAC -8 (16-bit / 44.1 kHz)\n"));
    out.push_str(&format!("Offset de lectura del lector: {:+} muestras\n", drive_offset));
    out.push_str(&format!("Pistas totales: {}\n", total_tracks));
    out.push_str(&format!("Tamaño FLAC total: {} bytes\n\n", total_flac_bytes));

    for e in entries {
        out.push_str(&format!("Pista {:02}: {}\n", e.track_num, e.title));
        out.push_str(&format!("  Estado: {}\n", e.status));
        if !e.filename.is_empty() {
            out.push_str(&format!("  Archivo: {} ({} bytes)\n", e.filename, e.flac_bytes));
        }
        if !e.pcm_sha256.is_empty() {
            out.push_str(&format!("  PCM SHA-256: {}\n", e.pcm_sha256));
        }
        if !e.flac_md5.is_empty() {
            out.push_str(&format!("  FLAC MD5:    {}\n", e.flac_md5));
        }
        if !e.ar_v1.is_empty() || !e.ar_v2.is_empty() {
            out.push_str(&format!(
                "  AccurateRip: v1={} v2={} conf={} modo={} {}\n",
                e.ar_v1,
                e.ar_v2,
                e.ar_confidence,
                if e.ar_offset_mode.is_empty() {
                    "direct"
                } else {
                    e.ar_offset_mode.as_str()
                },
                format_accuraterip_offset(drive_offset, e.ar_pressing_offset)
            ));
        }
        if let Some(ref err) = e.error {
            out.push_str(&format!("  Error: {}\n", err));
        }
        out.push('\n');
    }
    out
}

fn write_rip_log_file(dest_dir: &Path, content: &str) {
    let tmp_path = dest_dir.join(".rip.log.tmp");
    let final_path = dest_dir.join("rip.log");
    if let Err(e) = std::fs::write(&tmp_path, content.as_bytes()) {
        tracing::warn!("[Rip] No se pudo escribir {}: {}", tmp_path.display(), e);
        return;
    }
    apply_rip_owner_and_mode(&tmp_path, false);
    if let Err(e) = std::fs::rename(&tmp_path, &final_path) {
        tracing::warn!("[Rip] No se pudo renombrar {}: {}", final_path.display(), e);
        let _ = std::fs::remove_file(&tmp_path);
    }
}

/// Writes Jellyfin external album artwork (`<Artist>/<Album>/cover.jpg`) atomically.
/// Validates JPEG magic bytes so corrupt/HTML error bodies are never saved.
fn write_album_cover_file(album_dir: &Path, jpeg_bytes: &[u8]) -> Result<PathBuf, String> {
    if jpeg_bytes.len() < 3 || jpeg_bytes[0] != 0xFF || jpeg_bytes[1] != 0xD8 || jpeg_bytes[2] != 0xFF {
        return Err("Bytes de portada no son un JPEG válido".to_string());
    }
    let tmp_path = album_dir.join(".cover.jpg.tmp");
    let final_path = album_dir.join("cover.jpg");
    std::fs::write(&tmp_path, jpeg_bytes)
        .map_err(|e| format!("Error escribiendo {}: {}", tmp_path.display(), e))?;
    apply_rip_owner_and_mode(&tmp_path, false);
    if let Err(e) = std::fs::rename(&tmp_path, &final_path) {
        let _ = std::fs::remove_file(&tmp_path);
        return Err(format!("Error renombrando {}: {}", final_path.display(), e));
    }
    Ok(final_path)
}

async fn save_album_cover_if_available(album_dir: PathBuf, cover_id: String, cover_url: String) {
    let cid = cover_id.trim();
    let curl = cover_url.trim();
    if cid.is_empty() && curl.is_empty() {
        return;
    }
    let bytes = match fetch_api_cover_proxy(
        (!cid.is_empty()).then_some(cid),
        (cid.is_empty() && !curl.is_empty()).then_some(curl),
        1000,
    )
    .await
    {
        Ok(b) => b,
        Err(e) => {
            tracing::warn!("[Rip] No se pudo descargar cover.jpg para Jellyfin: {}", e);
            return;
        }
    };
    let dir_clone = album_dir.clone();
    match tokio::task::spawn_blocking(move || write_album_cover_file(&dir_clone, &bytes)).await {
        Ok(Ok(path)) => tracing::info!("[Rip] Portada Jellyfin guardada: {}", path.display()),
        Ok(Err(e)) => tracing::warn!("[Rip] No se pudo guardar cover.jpg: {}", e),
        Err(e) => tracing::warn!("[Rip] Error interno guardando cover.jpg: {}", e),
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TrackOffsetPlan {
    pub discard_before: u64,
    pub prepend_zeros: u64,
    pub read_from_stream: u64,
    pub append_zeros: u64,
}

#[cfg(test)]
pub fn plan_track_offset(
    track_idx: usize,
    total_tracks: usize,
    expected_pcm_bytes: u64,
    offset_samples: i32,
) -> TrackOffsetPlan {
    plan_track_offset_in_stream(track_idx, track_idx, total_tracks, expected_pcm_bytes, offset_samples)
}

/// Offset plan supporting resumed single-pass streams:
/// `stream_idx == 0` is the first track read from the optical drive in this rip session
/// (so positive read offset discards leading samples on the first resumed track, preserving
/// exact AccurateRip sample alignment even when resuming from track K > 1).
pub fn plan_track_offset_in_stream(
    stream_idx: usize,
    track_idx: usize,
    total_tracks: usize,
    expected_pcm_bytes: u64,
    offset_samples: i32,
) -> TrackOffsetPlan {
    let offset_bytes = (offset_samples.unsigned_abs() as u64) * 4;
    if offset_samples > 0 {
        let discard_before = if stream_idx == 0 {
            offset_bytes.min(expected_pcm_bytes)
        } else {
            0
        };
        let append_zeros = if track_idx + 1 == total_tracks {
            offset_bytes.min(expected_pcm_bytes)
        } else {
            0
        };
        TrackOffsetPlan {
            discard_before,
            prepend_zeros: 0,
            read_from_stream: expected_pcm_bytes - append_zeros,
            append_zeros,
        }
    } else if offset_samples < 0 {
        let prepend_zeros = if stream_idx == 0 {
            offset_bytes.min(expected_pcm_bytes)
        } else {
            0
        };
        TrackOffsetPlan {
            discard_before: 0,
            prepend_zeros,
            read_from_stream: expected_pcm_bytes - prepend_zeros,
            append_zeros: 0,
        }
    } else {
        TrackOffsetPlan {
            discard_before: 0,
            prepend_zeros: 0,
            read_from_stream: expected_pcm_bytes,
            append_zeros: 0,
        }
    }
}

pub fn verify_bit_perfect_headers(
    headers: &HeaderMap,
    expected_bytes: u64,
    local_pcm_sha256: &str,
) -> Result<VerifiedFlacHeaders, String> {
    let get_h = |name: &str| -> String {
        headers
            .get(name)
            .and_then(|v| v.to_str().ok())
            .unwrap_or("")
            .trim()
            .to_string()
    };

    let pcm_bytes_str = get_h("x-pcm-bytes");
    let pcm_bytes = pcm_bytes_str
        .parse::<u64>()
        .map_err(|_| format!("Cabecera x-pcm-bytes inválida: '{}'", pcm_bytes_str))?;
    if pcm_bytes != expected_bytes {
        return Err(format!(
            "Discrepancia de bytes PCM: enviados {}, VPS recibió {}",
            expected_bytes, pcm_bytes
        ));
    }

    let remote_sha = get_h("x-pcm-sha256").to_lowercase();
    let local_sha = local_pcm_sha256.trim().to_lowercase();
    if remote_sha.len() != 64 || remote_sha != local_sha {
        return Err(format!(
            "SHA-256 PCM no coincide (local={}, remoto={})",
            local_sha, remote_sha
        ));
    }

    let flac_md5 = get_h("x-flac-md5").to_lowercase();
    if flac_md5.len() != 32 || !flac_md5.chars().all(|c| c.is_ascii_hexdigit()) {
        return Err(format!("Cabecera x-flac-md5 inválida: '{}'", flac_md5));
    }

    let aligned = get_h("x-sector-aligned");
    if aligned != "true" {
        return Err(format!("Stream no alineado a sector CDDA (x-sector-aligned='{}')", aligned));
    }

    let ar_confidence = get_h("x-accuraterip-confidence").parse::<u32>().unwrap_or(0);
    let ar_offset_mode = get_h("x-accuraterip-offset-mode");
    let ar_pressing_offset = get_h("x-accuraterip-pressing-offset")
        .parse::<i32>()
        .unwrap_or(0);

    Ok(VerifiedFlacHeaders {
        pcm_bytes,
        pcm_sha256: remote_sha,
        flac_md5,
        ar_v1: get_h("x-accuraterip-v1"),
        ar_v2: get_h("x-accuraterip-v2"),
        ar_match: get_h("x-accuraterip-match"),
        ar_confidence,
        ar_offset_mode,
        ar_pressing_offset,
    })
}

fn build_http_client(timeout: Duration) -> reqwest::Client {
    reqwest::Client::builder()
        .user_agent("RpiCdPlayer/1.0 (https://github.com/guillewan2/cdplayer)")
        .timeout(timeout)
        .connect_timeout(Duration::from_secs(5))
        .build()
        .unwrap_or_else(|_| reqwest::Client::new())
}

pub async fn search_api_metadata(
    q: &str,
    artist: &str,
    album: &str,
    toc: Option<&str>,
) -> Result<serde_json::Value, String> {
    let client = build_http_client(Duration::from_secs(12));
    let mut url = reqwest::Url::parse(&format!("{}/api/metadata/search", api_base_url()))
        .map_err(|e| format!("URL inválida: {}", e))?;
    {
        let mut qp = url.query_pairs_mut();
        if !q.trim().is_empty() {
            qp.append_pair("q", q.trim());
        }
        if !artist.trim().is_empty() {
            qp.append_pair("artist", artist.trim());
        }
        if !album.trim().is_empty() {
            qp.append_pair("album", album.trim());
        }
        if let Some(t) = toc {
            if !t.trim().is_empty() {
                qp.append_pair("toc", t.trim());
            }
        }
    }

    let resp = client
        .get(url)
        .send()
        .await
        .map_err(|e| format!("Error consultando cdplayer-api: {}", e))?;
    if !resp.status().is_success() {
        return Err(format!("cdplayer-api devolvió HTTP {}", resp.status()));
    }
    resp.json::<serde_json::Value>()
        .await
        .map_err(|e| format!("JSON inválido de cdplayer-api: {}", e))
}

pub async fn normalize_api_cover(
    raw_bytes: Vec<u8>,
    content_type: &str,
) -> Result<serde_json::Value, String> {
    if raw_bytes.is_empty() {
        return Err("Imagen vacía".to_string());
    }
    if raw_bytes.len() > 10 * 1024 * 1024 {
        return Err("La imagen supera el límite de 10 MiB".to_string());
    }
    let client = build_http_client(Duration::from_secs(20));
    let url = format!("{}/api/cover/normalize?size=1000", api_base_url());
    let ct = if content_type.trim().is_empty() {
        "application/octet-stream"
    } else {
        content_type.trim()
    };

    let resp = client
        .post(&url)
        .header(reqwest::header::CONTENT_TYPE, ct)
        .body(raw_bytes)
        .send()
        .await
        .map_err(|e| format!("Error subiendo carátula a cdplayer-api: {}", e))?;
    if !resp.status().is_success() {
        let code = resp.status();
        let msg = resp.text().await.unwrap_or_default();
        return Err(format!("Error normalizando carátula (HTTP {}): {}", code, msg));
    }
    resp.json::<serde_json::Value>()
        .await
        .map_err(|e| format!("Respuesta inválida de cover/normalize: {}", e))
}

pub async fn fetch_api_cover_proxy(
    cover_id: Option<&str>,
    cover_url: Option<&str>,
    size: u32,
) -> Result<Vec<u8>, String> {
    let client = build_http_client(Duration::from_secs(12));
    let sz = size.clamp(128, 1000);
    let url = if let Some(id) = cover_id.map(str::trim).filter(|s| !s.is_empty()) {
        if !id.chars().all(|c| c.is_ascii_hexdigit()) {
            return Err("cover_id inválido".to_string());
        }
        format!("{}/api/cover/id/{}", api_base_url(), id)
    } else if let Some(remote) = cover_url.map(str::trim).filter(|s| !s.is_empty()) {
        let mut u = reqwest::Url::parse(&format!("{}/api/cover", api_base_url()))
            .map_err(|e| format!("URL inválida: {}", e))?;
        u.query_pairs_mut()
            .append_pair("url", remote)
            .append_pair("size", &sz.to_string());
        u.to_string()
    } else {
        return Err("Falta id o url de carátula".to_string());
    };

    let resp = client
        .get(&url)
        .send()
        .await
        .map_err(|e| format!("Error obteniendo carátula: {}", e))?;
    if !resp.status().is_success() {
        return Err(format!("Carátula no disponible (HTTP {})", resp.status()));
    }
    let bytes = resp
        .bytes()
        .await
        .map_err(|e| format!("Error leyendo bytes de carátula: {}", e))?;
    Ok(bytes.to_vec())
}

#[derive(Clone)]
struct RipJobSnapshot {
    tracks: Vec<TrackInfo>,
    album_title: String,
    album_artist: String,
    album_year: String,
    album_genre: String,
    disc_number: u32,
    disc_total: u32,
    cover_id: String,
    cover_url: String,
    disc_toc: Option<DiscTocPayload>,
    album_dir: PathBuf,
    dest_dir: PathBuf,
    total_sectors: u64,
    drive_offset_samples: i32,
    start_idx: usize,
    skip_tracks: HashSet<i32>,
    already_done_sectors: u64,
}

async fn check_api_health_rtt() -> Result<u128, String> {
    let client = build_http_client(Duration::from_secs(4));
    let url = format!("{}/health", api_base_url());
    let start = Instant::now();
    let resp = client
        .get(&url)
        .send()
        .await
        .map_err(|e| format!("cdplayer-api inaccesible ({}): {}", url, e))?;
    if !resp.status().is_success() {
        return Err(format!("cdplayer-api /health devolvió HTTP {}", resp.status()));
    }
    Ok(start.elapsed().as_millis())
}

pub async fn start_rip_job(
    state_ref: Arc<RwLock<PlayerState>>,
    bluetooth: Arc<BluetoothController>,
    lyrics: Arc<LyricsManager>,
    overwrite: bool,
) -> Result<(), String> {
    let base_dir = rip_base_dir();
    let mount_root = base_dir.parent().unwrap_or(&base_dir);
    if !mount_root.exists() {
        return Err(format!(
            "Montaje NFS no disponible ({})",
            mount_root.display()
        ));
    }

    let rtt_ms = check_api_health_rtt().await?;
    let drive_dev = crate::hardware::get_cd_device();
    let drive_offset_samples = crate::hardware::detect_drive_read_offset(&drive_dev);
    tracing::info!(
        "[Rip] Unidad óptica {} -> offset de lectura AccurateRip {:+} muestras",
        drive_dev,
        drive_offset_samples
    );

    // Pre-scan NFS for already-completed tracks off the state lock so cancelled/partial rips
    // automatically resume from the first missing track (unless overwrite == true).
    let pre_scan = {
        let s = state_ref.read().await;
        let album_title = if s.album_title.trim().is_empty() {
            "Album Desconocido".to_string()
        } else {
            s.album_title.clone()
        };
        let album_artist = if s.album_artist.trim().is_empty() {
            "Artista Desconocido".to_string()
        } else {
            s.album_artist.clone()
        };
        let dest = compute_dest_dir(&album_artist, &album_title, s.disc_number, s.disc_total);
        (dest, s.tracks.clone())
    };
    let existing_list: Vec<i32> = if overwrite {
        Vec::new()
    } else {
        let (dest_c, tracks_c) = pre_scan;
        tokio::task::spawn_blocking(move || detect_existing_tracks(&dest_c, &tracks_c))
            .await
            .unwrap_or_default()
    };
    let skip_tracks: HashSet<i32> = existing_list.into_iter().collect();

    let (job, cancel_flag, first_track_num) = {
        let mut s = state_ref.write().await;
        if s.rip.active {
            return Err("Ya hay un ripeo en curso".to_string());
        }
        if s.tracks.is_empty() || s.state == "no_disc" {
            return Err("No hay ningún CD de audio cargado".to_string());
        }
        if s.bluetooth_active || s.pc_audio_active {
            return Err("Detén Bluetooth/PC Audio antes de ripear el CD".to_string());
        }

        let tracks = s.tracks.clone();
        let start_idx = match tracks.iter().position(|t| !skip_tracks.contains(&t.track)) {
            Some(i) => i,
            None => {
                return Err(
                    "Todas las pistas de este disco ya están ripeadas en NFS (activa 'Sobrescribir' en rip.html para volver a copiar)".to_string(),
                );
            }
        };

        let total_sectors: u64 = tracks
            .iter()
            .map(|t| t.total_sectors.max(0) as u64)
            .sum();
        let already_done_sectors: u64 = tracks
            .iter()
            .filter(|t| skip_tracks.contains(&t.track))
            .map(|t| t.total_sectors.max(0) as u64)
            .sum();
        let raw_pcm_bytes = total_sectors * (CDDA_SECTOR_BYTES as u64);
        let est_total_bytes = (raw_pcm_bytes as f64 * 0.62) as u64;
        let album_title = if s.album_title.trim().is_empty() {
            "Album Desconocido".to_string()
        } else {
            s.album_title.clone()
        };
        let album_artist = if s.album_artist.trim().is_empty() {
            "Artista Desconocido".to_string()
        } else {
            s.album_artist.clone()
        };
        let album_dir = compute_album_root_dir(&album_artist, &album_title);
        let dest_dir = compute_dest_dir(&album_artist, &album_title, s.disc_number, s.disc_total);

        let disc_toc = if !s.toc_offsets.is_empty() && s.toc_leadout > 0 {
            Some(DiscTocPayload {
                first_track: s.toc_offsets.first().map(|x| x.0.max(1) as u32).unwrap_or(1),
                last_track: s.toc_offsets.last().map(|x| x.0.max(1) as u32).unwrap_or(tracks.len() as u32),
                leadout_lba: s.toc_leadout.max(0) as u32,
                track_offsets: s.toc_offsets.iter().map(|(_, lba)| (*lba).max(0) as u32).collect(),
            })
        } else {
            None
        };

        // Never forward local proxy URLs to the VPS
        let safe_cover_url = if s.cover_url.starts_with("https://") {
            s.cover_url.clone()
        } else {
            String::new()
        };

        let flag = Arc::new(AtomicBool::new(false));
        s.rip_cancel = Some(flag.clone());

        let free_gb = nfs_free_gb(mount_root);
        let first_t = tracks[start_idx].track;
        let already_count = skip_tracks.len() as i32;
        let track_states: Vec<String> = tracks
            .iter()
            .map(|t| {
                if skip_tracks.contains(&t.track) {
                    "done".to_string()
                } else {
                    "pending".to_string()
                }
            })
            .collect();
        let mut rip = RipStatus::default();
        rip.active = true;
        rip.rip_status = "ripping".to_string();
        rip.rip_stage = if already_count > 0 {
            format!(
                "Reanudando desde pista {:02} ({} ya guardadas)...",
                first_t, already_count
            )
        } else {
            "Iniciando lectura CDDA bit-perfect...".to_string()
        };
        rip.rip_track = first_t;
        rip.rip_track_title = tracks[start_idx].title.clone();
        rip.completed_tracks = already_count;
        rip.total_tracks = tracks.len() as i32;
        rip.disc_pct = if total_sectors > 0 {
            (already_done_sectors as f64 * 100.0 / total_sectors as f64).clamp(0.0, 99.0)
        } else {
            0.0
        };
        rip.est_total_bytes = est_total_bytes;
        rip.nfs_free_gb = free_gb;
        rip.dest_dir = dest_dir.display().to_string();
        rip.server_label = format!("192.168.0.205 · {} ms", rtt_ms);
        rip.format_label = "FLAC -8 · 16b/44.1k".to_string();
        rip.integrity_label = "Verificando...".to_string();
        rip.accuraterip_label = "En curso".to_string();
        rip.track_states = track_states;
        rip.editor_url = detect_local_editor_url();
        rip.album_year = s.album_year.clone();
        rip.album_genre = s.album_genre.clone();
        rip.disc_number = s.disc_number;
        rip.disc_total = s.disc_total;
        s.rip = rip;

        if already_count > 0 {
            tracing::info!(
                "[Rip] Reanudando ripeo en '{}' desde pista {:02} ({}/{} pistas ya presentes en NFS)",
                dest_dir.display(),
                first_t,
                already_count,
                tracks.len()
            );
        }

        let snap = RipJobSnapshot {
            tracks,
            album_title,
            album_artist,
            album_year: s.album_year.clone(),
            album_genre: s.album_genre.clone(),
            disc_number: s.disc_number,
            disc_total: s.disc_total,
            cover_id: s.rip_cover_id.clone(),
            cover_url: safe_cover_url,
            disc_toc,
            album_dir,
            dest_dir,
            total_sectors,
            drive_offset_samples,
            start_idx,
            skip_tracks,
            already_done_sectors,
        };
        (snap, flag, first_t)
    };

    cleanup_stale_spool_files();

    // Start playing from track 1 with single-pass rip tee enabled atomically before reader spawns
    if let Err(err) = start_playback_with_rip(
        state_ref.clone(),
        Some(bluetooth),
        Some(lyrics),
        first_track_num,
    )
    .await
    {
        let mut s = state_ref.write().await;
        s.rip_cancel = None;
        s.rip = RipStatus::default();
        return Err(err);
    }

    tokio::spawn(async move {
        run_rip_pipeline(state_ref, job, cancel_flag).await;
    });

    Ok(())
}

async fn run_rip_pipeline(
    state_ref: Arc<RwLock<PlayerState>>,
    job: RipJobSnapshot,
    cancel_flag: Arc<AtomicBool>,
) {
    let base_dir = rip_base_dir();
    let dest_dir_init = job.dest_dir.clone();
    let dir_res = tokio::task::spawn_blocking(move || ensure_rip_dir_owned(&base_dir, &dest_dir_init))
        .await
        .unwrap_or_else(|e| Err(std::io::Error::new(std::io::ErrorKind::Other, e.to_string())));
    if let Err(e) = dir_res {
        cancel_flag.store(true, Ordering::SeqCst);
        unsafe {
            cdda_ffi::cdda_rip_stop();
        }
        fail_rip(
            &state_ref,
            &cancel_flag,
            None,
            format!("No se pudo crear '{}': {}", job.dest_dir.display(), e),
        )
        .await;
        return;
    }

    // Best-effort: save normalized JPEG `cover.jpg` in the album root dir for Jellyfin
    // (never inside `Disc N/` and never blocking/failing the bit-perfect audio rip).
    tokio::spawn(save_album_cover_if_available(
        job.album_dir.clone(),
        job.cover_id.clone(),
        job.cover_url.clone(),
    ));

    // Bounded to at most 2 spooled tracks in RAM tmpfs (~80–120 MiB out of 453 MiB free)
    let (spool_tx, mut spool_rx) = mpsc::channel::<Result<SpooledTrack, (Option<usize>, String)>>(2);
    let uploading_flag = Arc::new(AtomicBool::new(false));
    let job_started = Instant::now();

    // Stage 1: Single-pass sequential spooler draining cdda_rip_read() into /dev/shm tmpfs
    let spool_tracks = job.tracks.clone();
    let total_tracks = spool_tracks.len();
    let total_disc_sectors = job.total_sectors.max(1);
    let job_offset_samples = job.drive_offset_samples;
    let spool_start_idx = job.start_idx;
    let spool_skip_tracks = job.skip_tracks.clone();
    let spool_initial_bytes = job.already_done_sectors * (CDDA_SECTOR_BYTES as u64);
    let spool_state = state_ref.clone();
    let spool_cancel = cancel_flag.clone();
    let spool_uploading = uploading_flag.clone();
    let spool_dir = resolve_spool_dir();
    let rt_handle = tokio::runtime::Handle::current();
    let pid = std::process::id();

    let spool_handle = tokio::task::spawn_blocking(move || {
        let mut buf = vec![0u8; BATCH_SECTORS * CDDA_SECTOR_BYTES];
        let zero_chunk = [0u8; 4096];
        let mut total_bytes_read: u64 = spool_initial_bytes;

        for (stream_idx, (idx, trk)) in spool_tracks
            .into_iter()
            .enumerate()
            .skip(spool_start_idx)
            .enumerate()
        {
            if spool_cancel.load(Ordering::SeqCst) {
                return;
            }
            let track_sectors = trk.total_sectors.max(0) as u64;
            if track_sectors == 0 {
                continue;
            }
            let expected_pcm_bytes = track_sectors * (CDDA_SECTOR_BYTES as u64);
            let plan = plan_track_offset_in_stream(
                stream_idx,
                idx,
                total_tracks,
                expected_pcm_bytes,
                job_offset_samples,
            );

            // If this mid-disc track already exists on NFS (e.g. retrying a failed earlier track),
            // drain its exact stream bytes sequentially to keep single-pass alignment without re-uploading.
            if spool_skip_tracks.contains(&trk.track) {
                let mut to_drain = plan.discard_before + plan.read_from_stream;
                while to_drain > 0 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let want = to_drain.min(buf.len() as u64) as i32;
                    let got = unsafe { cdda_ffi::cdda_rip_read(buf.as_mut_ptr(), want, 500) };
                    if got == -2 {
                        continue;
                    }
                    if got <= 0 {
                        return;
                    }
                    to_drain -= got as u64;
                }
                continue;
            }

            rt_handle.block_on(async {
                let mut s = spool_state.write().await;
                if idx < s.rip.track_states.len() {
                    s.rip.track_states[idx] = "active".to_string();
                }
                s.rip.rip_status = "ripping".to_string();
                s.rip.rip_track = trk.track;
                s.rip.rip_track_title = trk.title.clone();
                s.rip.track_pct = 0.0;
                if !spool_uploading.load(Ordering::SeqCst) {
                    s.rip.rip_stage = format!("Leyendo pista {:02} en sincronía con CD", trk.track);
                }
            });

            let pcm_path = spool_dir.join(format!("cdplayer_rip_t{:02}_{}.pcm", trk.track, pid));
            let temp_pcm = TempPcmFile(pcm_path);
            let raw_file = match std::fs::File::create(&temp_pcm.0) {
                Ok(f) => f,
                Err(e) => {
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!("No se pudo crear buffer temporal en {}: {}", spool_dir.display(), e),
                    )));
                    return;
                }
            };
            let mut writer = BufWriter::with_capacity(UPLOAD_CHUNK_BYTES, raw_file);
            let mut hasher = Sha256::new();
            let mut track_bytes_read: u64 = 0;
            let mut last_ui_update = Instant::now() - Duration::from_secs(1);

            // Step A: Discard leading samples for positive AccurateRip drive read offset
            let mut discarded: u64 = 0;
            while discarded < plan.discard_before {
                if spool_cancel.load(Ordering::SeqCst) {
                    return;
                }
                let want = (plan.discard_before - discarded).min(buf.len() as u64) as i32;
                let got = unsafe { cdda_ffi::cdda_rip_read(buf.as_mut_ptr(), want, 500) };
                if got == -2 {
                    continue;
                }
                if got == 0 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!(
                            "EOF prematuro descartando offset en pista {:02} ({}/{} B)",
                            trk.track, discarded, plan.discard_before
                        ),
                    )));
                    return;
                }
                if got < 0 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let mut msg_buf = vec![0 as std::ffi::c_char; 256];
                    let err_code = unsafe {
                        cdda_ffi::cdda_rip_get_error(msg_buf.as_mut_ptr(), msg_buf.len() as i32)
                    };
                    let c_msg = cdda_ffi::c_char_to_string(&msg_buf);
                    let err_msg = if !c_msg.is_empty() {
                        c_msg
                    } else {
                        format!("Error de lectura óptica (código {})", err_code)
                    };
                    let _ = spool_tx.blocking_send(Err((Some(idx), err_msg)));
                    return;
                }
                discarded += got as u64;
            }

            // Step B: Prepend silence for negative AccurateRip drive read offset
            let mut prepended: u64 = 0;
            while prepended < plan.prepend_zeros {
                let n = (plan.prepend_zeros - prepended).min(zero_chunk.len() as u64) as usize;
                hasher.update(&zero_chunk[..n]);
                if let Err(e) = writer.write_all(&zero_chunk[..n]) {
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!("Error escribiendo padding inicial PCM: {}", e),
                    )));
                    return;
                }
                prepended += n as u64;
                track_bytes_read += n as u64;
                total_bytes_read += n as u64;
            }

            // Step C: Read exact continuous audio bytes from single-pass rip ring
            let target_after_read = plan.prepend_zeros + plan.read_from_stream;
            while track_bytes_read < target_after_read {
                if spool_cancel.load(Ordering::SeqCst) {
                    return;
                }
                let remaining_bytes = target_after_read - track_bytes_read;
                let want = remaining_bytes.min(buf.len() as u64) as i32;
                let got = unsafe { cdda_ffi::cdda_rip_read(buf.as_mut_ptr(), want, 500) };

                if got == -2 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let rem_sectors =
                        total_disc_sectors.saturating_sub(total_bytes_read / CDDA_SECTOR_BYTES as u64);
                    let uploading = spool_uploading.load(Ordering::SeqCst);
                    rt_handle.block_on(async {
                        let mut s = spool_state.write().await;
                        let is_paused = s.state == "paused";
                        if !uploading {
                            s.rip.rip_stage = if is_paused {
                                "En pausa · reanuda para continuar".to_string()
                            } else {
                                "Lectura silenciosa (buffer CDDA lleno)".to_string()
                            };
                        }
                        s.rip.eta_seconds = if is_paused {
                            -1
                        } else {
                            (rem_sectors as f64 / 75.0).round() as i32
                        };
                    });
                    continue;
                }

                if got == 0 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!(
                            "EOF prematuro en pista {:02} ({}/{} B)",
                            trk.track, track_bytes_read, expected_pcm_bytes
                        ),
                    )));
                    return;
                }

                if got < 0 {
                    if spool_cancel.load(Ordering::SeqCst) {
                        return;
                    }
                    let mut msg_buf = vec![0 as std::ffi::c_char; 256];
                    let err_code = unsafe {
                        cdda_ffi::cdda_rip_get_error(msg_buf.as_mut_ptr(), msg_buf.len() as i32)
                    };
                    let c_msg = cdda_ffi::c_char_to_string(&msg_buf);
                    let err_msg = if !c_msg.is_empty() {
                        c_msg
                    } else {
                        format!("Error de lectura óptica (código {})", err_code)
                    };
                    let _ = spool_tx.blocking_send(Err((Some(idx), err_msg)));
                    return;
                }

                let n = got as usize;
                hasher.update(&buf[..n]);
                if let Err(e) = writer.write_all(&buf[..n]) {
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!("Error escribiendo buffer temporal PCM: {}", e),
                    )));
                    return;
                }

                track_bytes_read += n as u64;
                total_bytes_read += n as u64;

                if last_ui_update.elapsed() >= Duration::from_millis(350)
                    || track_bytes_read >= target_after_read
                {
                    last_ui_update = Instant::now();
                    let tr_pct =
                        (track_bytes_read as f64 * 100.0 / expected_pcm_bytes as f64).clamp(0.0, 100.0);
                    let total_sectors_read = total_bytes_read as f64 / CDDA_SECTOR_BYTES as f64;
                    let disc_pct = (total_sectors_read * 100.0 / total_disc_sectors as f64).clamp(0.0, 100.0);
                    let elapsed_s = job_started.elapsed().as_secs_f64().max(0.2);
                    let speed_x = ((total_sectors_read / elapsed_s) / 75.0).max(0.0);
                    let bitrate_mbps = speed_x * 1.4112;
                    let rem_sectors =
                        total_disc_sectors.saturating_sub(total_bytes_read / CDDA_SECTOR_BYTES as u64);
                    rt_handle.block_on(async {
                        let mut s = spool_state.write().await;
                        let is_paused = s.state == "paused";
                        s.rip.track_pct = tr_pct;
                        s.rip.disc_pct = disc_pct;
                        s.rip.speed_x = speed_x;
                        s.rip.bitrate_mbps = bitrate_mbps;
                        s.rip.eta_seconds = if is_paused {
                            -1
                        } else {
                            (rem_sectors as f64 / 75.0).round() as i32
                        };
                    });
                }
            }

            // Step D: Append trailing silence for positive AccurateRip drive read offset
            let mut appended: u64 = 0;
            while appended < plan.append_zeros {
                let n = (plan.append_zeros - appended).min(zero_chunk.len() as u64) as usize;
                hasher.update(&zero_chunk[..n]);
                if let Err(e) = writer.write_all(&zero_chunk[..n]) {
                    let _ = spool_tx.blocking_send(Err((
                        Some(idx),
                        format!("Error escribiendo padding final PCM: {}", e),
                    )));
                    return;
                }
                appended += n as u64;
                total_bytes_read += n as u64;
            }
            if plan.append_zeros > 0 {
                let total_sectors_read = total_bytes_read as f64 / CDDA_SECTOR_BYTES as f64;
                let disc_pct = (total_sectors_read * 100.0 / total_disc_sectors as f64).clamp(0.0, 100.0);
                rt_handle.block_on(async {
                    let mut s = spool_state.write().await;
                    s.rip.track_pct = 100.0;
                    s.rip.disc_pct = disc_pct;
                });
            }

            if let Err(e) = writer.flush() {
                let _ = spool_tx.blocking_send(Err((
                    Some(idx),
                    format!("Error vaciando buffer temporal PCM: {}", e),
                )));
                return;
            }
            drop(writer);

            let local_sha = to_hex_lower(&hasher.finalize());
            let item = SpooledTrack {
                idx,
                trk,
                file: temp_pcm,
                expected_pcm_bytes,
                local_sha,
                track_sectors,
            };
            if spool_tx.blocking_send(Ok(item)).is_err() {
                return;
            }
        }
    });

    // Stage 2: Burst HTTP upload to VPS FLAC -8 encoder & atomic write to NFS
    let api_url = format!("{}/api/rip/encode", api_base_url());
    let encode_client = build_http_client(Duration::from_secs(1800));
    let mut cumulative_sectors: u64 = 0;
    let mut total_flac_bytes: u64 = 0;
    let mut ar_checked: i32 = 0;
    let mut ar_ok: i32 = 0;
    let mut ar_mismatches: i32 = 0;
    let mut ar_not_found: i32 = 0;
    let mut ar_any_skipped = false;
    let mut ar_min_conf: u32 = 0;
    let mut ar_last_ver = String::new();
    let mut ar_last_pressing_offset: i32 = 0;
    let mut completed_ok_tracks: i32 = job.skip_tracks.len() as i32;
    let mut failed_tracks: Vec<(i32, String)> = Vec::new();
    let mut rip_log_entries: Vec<RipLogEntry> = job
        .tracks
        .iter()
        .filter(|t| job.skip_tracks.contains(&t.track))
        .map(|t| RipLogEntry {
            track_num: t.track,
            title: t.title.clone(),
            filename: format_track_filename(t.track, &t.title),
            status: "existing (skipped on resume)".to_string(),
            flac_bytes: 0,
            pcm_sha256: String::new(),
            flac_md5: String::new(),
            ar_v1: String::new(),
            ar_v2: String::new(),
            ar_confidence: 0,
            ar_offset_mode: String::new(),
            ar_pressing_offset: 0,
            error: None,
        })
        .collect();

    while let Some(msg) = spool_rx.recv().await {
        if cancel_flag.load(Ordering::SeqCst) {
            drop(msg);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            mark_cancelled(&state_ref, &cancel_flag).await;
            return;
        }

        let spooled = match msg {
            Ok(v) => v,
            Err((idx_opt, err_msg)) => {
                cancel_flag.store(true, Ordering::SeqCst);
                drop(spool_rx);
                unsafe {
                    cdda_ffi::cdda_rip_stop();
                }
                let _ = spool_handle.await;
                if err_msg == "cancelled" {
                    mark_cancelled(&state_ref, &cancel_flag).await;
                } else {
                    fail_rip(&state_ref, &cancel_flag, idx_opt, err_msg).await;
                }
                return;
            }
        };

        let idx = spooled.idx;
        let trk = &spooled.trk;
        uploading_flag.store(true, Ordering::SeqCst);

        let track_artist = if !trk.artist.trim().is_empty() {
            trk.artist.clone()
        } else {
            job.album_artist.clone()
        };

        let meta_payload = RipMetadataPayload {
            track_number: trk.track.max(1) as u32,
            track_total: job.tracks.len() as u32,
            title: trk.title.clone(),
            artist: track_artist,
            album: job.album_title.clone(),
            album_artist: job.album_artist.clone(),
            year: (!job.album_year.trim().is_empty()).then(|| job.album_year.trim().to_string()),
            genre: (!job.album_genre.trim().is_empty()).then(|| job.album_genre.trim().to_string()),
            disc_number: (job.disc_number > 0).then_some(job.disc_number),
            disc_total: (job.disc_total > 0).then_some(job.disc_total),
            cover_id: (!job.cover_id.trim().is_empty()).then(|| job.cover_id.trim().to_string()),
            cover_url: (job.cover_id.trim().is_empty() && !job.cover_url.trim().is_empty())
                .then(|| job.cover_url.trim().to_string()),
            disc_toc: job.disc_toc.clone(),
        };
        let meta_b64 = build_rip_metadata_b64(&meta_payload);

        let filename = format_track_filename(trk.track, &trk.title);
        let final_path = job.dest_dir.join(&filename);
        let tmp_path = job.dest_dir.join(format!(".{}.tmp", filename));

        enum AttemptOutcome {
            Ok {
                verified: VerifiedFlacHeaders,
                flac_bytes: u64,
            },
            Cancelled,
            FatalNfs(String),
            TrackApiError {
                msg: String,
                retryable: bool,
            },
        }

        let mut last_api_err = String::new();
        let mut final_success: Option<(VerifiedFlacHeaders, u64)> = None;

        for attempt in 0..MAX_ENCODE_ATTEMPTS {
            if cancel_flag.load(Ordering::SeqCst) {
                uploading_flag.store(false, Ordering::SeqCst);
                drop(spooled);
                drop(spool_rx);
                unsafe {
                    cdda_ffi::cdda_rip_stop();
                }
                let _ = spool_handle.await;
                mark_cancelled(&state_ref, &cancel_flag).await;
                return;
            }

            {
                let mut s = state_ref.write().await;
                s.rip.rip_stage = if attempt == 0 {
                    format!("Codificando pista {:02} en VPS (FLAC -8)...", trk.track)
                } else {
                    format!(
                        "Reintentando pista {:02} en VPS ({}/{})...",
                        trk.track,
                        attempt + 1,
                        MAX_ENCODE_ATTEMPTS
                    )
                };
            }

            let pcm_file = match tokio::fs::File::open(&spooled.file.0).await {
                Ok(f) => f,
                Err(e) => {
                    uploading_flag.store(false, Ordering::SeqCst);
                    cancel_flag.store(true, Ordering::SeqCst);
                    drop(spooled);
                    drop(spool_rx);
                    unsafe {
                        cdda_ffi::cdda_rip_stop();
                    }
                    let _ = spool_handle.await;
                    fail_rip(
                        &state_ref,
                        &cancel_flag,
                        Some(idx),
                        format!("Error abriendo buffer temporal PCM: {}", e),
                    )
                    .await;
                    return;
                }
            };

            let body_stream = futures::stream::try_unfold(pcm_file, |mut file| async move {
                let mut chunk = vec![0u8; UPLOAD_CHUNK_BYTES];
                let n = file.read(&mut chunk).await?;
                if n == 0 {
                    Ok::<_, std::io::Error>(None)
                } else {
                    chunk.truncate(n);
                    Ok(Some((Bytes::from(chunk), file)))
                }
            });

            let attempt_res = async {
                let resp = match encode_client
                    .post(&api_url)
                    .header(reqwest::header::CONTENT_TYPE, "application/octet-stream")
                    .header(reqwest::header::CONTENT_LENGTH, spooled.expected_pcm_bytes)
                    .header("X-Rip-Metadata", &meta_b64)
                    .body(reqwest::Body::wrap_stream(body_stream))
                    .send()
                    .await
                {
                    Ok(r) => r,
                    Err(e) => {
                        return AttemptOutcome::TrackApiError {
                            msg: format!("Error enviando PCM al VPS: {}", e),
                            retryable: true,
                        };
                    }
                };

                if cancel_flag.load(Ordering::SeqCst) {
                    return AttemptOutcome::Cancelled;
                }

                if !resp.status().is_success() {
                    let status = resp.status();
                    let msg = resp.text().await.unwrap_or_default();
                    return AttemptOutcome::TrackApiError {
                        msg: format!("VPS /api/rip/encode HTTP {}: {}", status, msg),
                        retryable: is_retryable_http_status(status),
                    };
                }

                let verified = match verify_bit_perfect_headers(
                    resp.headers(),
                    spooled.expected_pcm_bytes,
                    &spooled.local_sha,
                ) {
                    Ok(v) => v,
                    Err(e) => {
                        return AttemptOutcome::TrackApiError {
                            msg: format!("Verificación fallida: {}", e),
                            retryable: true,
                        };
                    }
                };

                {
                    let mut s = state_ref.write().await;
                    s.rip.rip_stage = format!("Guardando {} en NFS...", filename);
                }

                let mut out_file = match tokio::fs::OpenOptions::new()
                    .create(true)
                    .write(true)
                    .truncate(true)
                    .open(&tmp_path)
                    .await
                {
                    Ok(f) => f,
                    Err(e) => {
                        return AttemptOutcome::FatalNfs(format!(
                            "Error creando archivo NFS: {}",
                            e
                        ));
                    }
                };

                let mut flac_stream = resp.bytes_stream();
                let mut track_flac_bytes: u64 = 0;
                while let Some(chunk_res) = flac_stream.next().await {
                    if cancel_flag.load(Ordering::SeqCst) {
                        drop(out_file);
                        let _ = tokio::fs::remove_file(&tmp_path).await;
                        return AttemptOutcome::Cancelled;
                    }
                    match chunk_res {
                        Ok(chunk) => {
                            if let Err(e) = out_file.write_all(&chunk).await {
                                drop(out_file);
                                let _ = tokio::fs::remove_file(&tmp_path).await;
                                return AttemptOutcome::FatalNfs(format!(
                                    "Error escribiendo en NFS: {}",
                                    e
                                ));
                            }
                            track_flac_bytes += chunk.len() as u64;
                        }
                        Err(e) => {
                            drop(out_file);
                            let _ = tokio::fs::remove_file(&tmp_path).await;
                            return AttemptOutcome::TrackApiError {
                                msg: format!("Error descargando FLAC del VPS: {}", e),
                                retryable: true,
                            };
                        }
                    }
                }

                if let Err(e) = out_file.sync_all().await {
                    drop(out_file);
                    let _ = tokio::fs::remove_file(&tmp_path).await;
                    return AttemptOutcome::FatalNfs(format!("Error fsync en NFS: {}", e));
                }
                drop(out_file);

                let tmp_own = tmp_path.clone();
                let _ =
                    tokio::task::spawn_blocking(move || apply_rip_owner_and_mode(&tmp_own, false))
                        .await;

                if let Err(e) = tokio::fs::rename(&tmp_path, &final_path).await {
                    let _ = tokio::fs::remove_file(&tmp_path).await;
                    return AttemptOutcome::FatalNfs(format!(
                        "Error renombrando FLAC en NFS: {}",
                        e
                    ));
                }

                AttemptOutcome::Ok {
                    verified,
                    flac_bytes: track_flac_bytes,
                }
            }
            .await;

            match attempt_res {
                AttemptOutcome::Ok {
                    verified,
                    flac_bytes,
                } => {
                    final_success = Some((verified, flac_bytes));
                    break;
                }
                AttemptOutcome::Cancelled => {
                    uploading_flag.store(false, Ordering::SeqCst);
                    drop(spooled);
                    drop(spool_rx);
                    unsafe {
                        cdda_ffi::cdda_rip_stop();
                    }
                    let _ = spool_handle.await;
                    mark_cancelled(&state_ref, &cancel_flag).await;
                    return;
                }
                AttemptOutcome::FatalNfs(err) => {
                    uploading_flag.store(false, Ordering::SeqCst);
                    cancel_flag.store(true, Ordering::SeqCst);
                    drop(spooled);
                    drop(spool_rx);
                    unsafe {
                        cdda_ffi::cdda_rip_stop();
                    }
                    let _ = spool_handle.await;
                    fail_rip(&state_ref, &cancel_flag, Some(idx), err).await;
                    return;
                }
                AttemptOutcome::TrackApiError { msg, retryable } => {
                    last_api_err = msg;
                    if retryable && attempt + 1 < MAX_ENCODE_ATTEMPTS {
                        let wait_s = ENCODE_RETRY_BACKOFF_SECS
                            .get(attempt)
                            .copied()
                            .unwrap_or(5);
                        tracing::warn!(
                            "[Rip] Pista {:02} falló (intento {}/{}): {} — reintentando en {} s",
                            trk.track,
                            attempt + 1,
                            MAX_ENCODE_ATTEMPTS,
                            last_api_err,
                            wait_s
                        );
                        tokio::time::sleep(Duration::from_secs(wait_s)).await;
                        continue;
                    }
                    break;
                }
            }
        }

        cumulative_sectors += spooled.track_sectors;
        let track_num = trk.track;
        let track_title = trk.title.clone();
        let local_sha = spooled.local_sha.clone();
        drop(spooled); // immediately release /dev/shm RAM
        uploading_flag.store(false, Ordering::SeqCst);

        let Some((verified, track_flac_bytes)) = final_success else {
            tracing::error!(
                "[Rip] Pista {:02} omitida tras error de API (continúa con las siguientes): {}",
                track_num,
                last_api_err
            );
            failed_tracks.push((track_num, last_api_err.clone()));
            rip_log_entries.push(RipLogEntry {
                track_num,
                title: track_title,
                filename: String::new(),
                status: "error".to_string(),
                flac_bytes: 0,
                pcm_sha256: local_sha,
                flac_md5: String::new(),
                ar_v1: String::new(),
                ar_v2: String::new(),
                ar_confidence: 0,
                ar_offset_mode: String::new(),
                ar_pressing_offset: 0,
                error: Some(last_api_err.clone()),
            });
            let mut s = state_ref.write().await;
            if idx < s.rip.track_states.len() {
                s.rip.track_states[idx] = "error".to_string();
            }
            s.rip.rip_error = format!("Pista {:02}: {}", track_num, last_api_err);
            continue;
        };

        total_flac_bytes += track_flac_bytes;
        completed_ok_tracks += 1;

        let free_gb = nfs_free_gb(&job.dest_dir);

        let track_state = match verified.ar_match.as_str() {
            "v2" | "v1" => {
                ar_checked += 1;
                ar_ok += 1;
                ar_last_ver = verified.ar_match.clone();
                ar_last_pressing_offset = verified.ar_pressing_offset;
                if verified.ar_confidence > 0 {
                    ar_min_conf = if ar_min_conf == 0 {
                        verified.ar_confidence
                    } else {
                        ar_min_conf.min(verified.ar_confidence)
                    };
                }
                "verified"
            }
            "mismatch" => {
                ar_checked += 1;
                ar_mismatches += 1;
                "mismatch"
            }
            "not_found" => {
                ar_not_found += 1;
                "done"
            }
            _ => {
                ar_any_skipped = true;
                "done"
            }
        };

        let off_str = format_accuraterip_offset(job.drive_offset_samples, ar_last_pressing_offset);
        let ar_label = if ar_checked > 0 && ar_mismatches == 0 {
            if ar_min_conf > 0 {
                format!("AR{} · conf. {} · {}", ar_last_ver, ar_min_conf, off_str)
            } else {
                format!("AR{} verificada · {}", ar_last_ver, off_str)
            }
        } else if ar_checked > 0 {
            format!("{} ok · {} dif. · {}", ar_ok, ar_mismatches, off_str)
        } else if ar_not_found > 0 {
            format!("No en BD AccurateRip · {}", off_str)
        } else if ar_any_skipped {
            "CRC ok · sin TOC".to_string()
        } else {
            "Pendiente".to_string()
        };

        tracing::info!(
            "[Rip] Pista {:02} guardada bit-perfect: {} ({} B FLAC, MD5={}, AR={} conf={} modo={} {})",
            track_num,
            final_path.display(),
            track_flac_bytes,
            verified.flac_md5,
            verified.ar_match,
            verified.ar_confidence,
            verified.ar_offset_mode,
            format_accuraterip_offset(job.drive_offset_samples, verified.ar_pressing_offset)
        );

        rip_log_entries.push(RipLogEntry {
            track_num,
            title: track_title,
            filename,
            status: verified.ar_match.clone(),
            flac_bytes: track_flac_bytes,
            pcm_sha256: verified.pcm_sha256,
            flac_md5: verified.flac_md5,
            ar_v1: verified.ar_v1,
            ar_v2: verified.ar_v2,
            ar_confidence: verified.ar_confidence,
            ar_offset_mode: verified.ar_offset_mode,
            ar_pressing_offset: verified.ar_pressing_offset,
            error: None,
        });

        let mut s = state_ref.write().await;
        if idx < s.rip.track_states.len() {
            s.rip.track_states[idx] = track_state.to_string();
        }
        s.rip.completed_tracks = completed_ok_tracks;
        s.rip.bytes_written = total_flac_bytes;
        s.rip.nfs_free_gb = free_gb;
        s.rip.est_total_bytes = s.rip.est_total_bytes.max(total_flac_bytes);
        s.rip.integrity_label = "SHA-256 + MD5 OK".to_string();
        s.rip.accuraterip_checked = ar_checked;
        s.rip.accuraterip_ok = ar_ok;
        s.rip.accuraterip_label = ar_label;
    }

    let _ = spool_handle.await;
    if cancel_flag.load(Ordering::SeqCst) {
        mark_cancelled(&state_ref, &cancel_flag).await;
        return;
    }

    let log_content = format_rip_log(
        &job.album_artist,
        &job.album_title,
        job.disc_number,
        job.disc_total,
        job.drive_offset_samples,
        job.tracks.len(),
        total_flac_bytes,
        &rip_log_entries,
    );
    let dest_for_log = job.dest_dir.clone();
    let _ = tokio::task::spawn_blocking(move || write_rip_log_file(&dest_for_log, &log_content))
        .await;

    let mut s = state_ref.write().await;
    let is_current_job = s
        .rip_cancel
        .as_ref()
        .is_some_and(|f| Arc::ptr_eq(f, &cancel_flag));
    if !is_current_job {
        return;
    }
    s.rip_cancel = None;
    s.rip.active = false;
    s.rip.disc_pct = 100.0;
    s.rip.track_pct = 100.0;
    s.rip.eta_seconds = 0;
    if failed_tracks.is_empty() {
        s.rip.rip_status = "done".to_string();
        s.rip.rip_stage = "Copia FLAC bit-perfect completada".to_string();
        s.rip.rip_error.clear();
        tracing::info!(
            "[Rip] Disco completado: {} ({} bytes FLAC totales, {} sectores)",
            job.dest_dir.display(),
            total_flac_bytes,
            cumulative_sectors
        );
    } else {
        let nums: Vec<String> = failed_tracks
            .iter()
            .map(|(n, _)| format!("{:02}", n))
            .collect();
        let summary = format!(
            "Completado con {} pista(s) con error: {}",
            failed_tracks.len(),
            nums.join(", ")
        );
        s.rip.rip_status = "error".to_string();
        s.rip.rip_stage = summary.clone();
        s.rip.rip_error = summary.clone();
        tracing::warn!(
            "[Rip] {} en {} ({} bytes FLAC guardados, {} sectores)",
            summary,
            job.dest_dir.display(),
            total_flac_bytes,
            cumulative_sectors
        );
    }
}

async fn mark_cancelled(state_ref: &Arc<RwLock<PlayerState>>, cancel_flag: &Arc<AtomicBool>) {
    let mut s = state_ref.write().await;
    let is_current_job = s
        .rip_cancel
        .as_ref()
        .is_some_and(|f| Arc::ptr_eq(f, cancel_flag));
    if !is_current_job {
        return;
    }
    s.rip_cancel = None;
    s.rip.active = false;
    s.rip.rip_status = "cancelled".to_string();
    s.rip.rip_stage = "Ripeo cancelado por el usuario".to_string();
    tracing::info!("[Rip] Ripeo cancelado por el usuario.");
}

async fn fail_rip(
    state_ref: &Arc<RwLock<PlayerState>>,
    cancel_flag: &Arc<AtomicBool>,
    idx: Option<usize>,
    reason: String,
) {
    let mut s = state_ref.write().await;
    let is_current_job = s
        .rip_cancel
        .as_ref()
        .is_some_and(|f| Arc::ptr_eq(f, cancel_flag));
    if !is_current_job {
        return;
    }
    s.rip_cancel = None;
    if let Some(i) = idx {
        if i < s.rip.track_states.len() {
            s.rip.track_states[i] = "error".to_string();
        }
    }
    s.rip.active = false;
    s.rip.rip_status = "error".to_string();
    s.rip.rip_error = reason.clone();
    s.rip.rip_stage = reason.clone();
    tracing::error!("[Rip] Error de ripeo: {}", reason);
}

#[cfg(test)]
mod tests {
    use super::*;
    use reqwest::header::HeaderValue;

    #[test]
    fn sanitize_path_component_strips_traversal_and_illegal_chars() {
        assert_eq!(sanitize_path_component("AC/DC: Live*?", "fb"), "AC_DC_ Live__");
        assert_eq!(sanitize_path_component("..Timely!!..", "fb"), "Timely!!");
        assert_eq!(sanitize_path_component("   ...  ", "Fallback"), "Fallback");
        assert_eq!(format_track_filename(4, "悲しみがとまらない"), "04 - 悲しみがとまらない.flac");
        let single_dir = compute_dest_dir("Anri", "Timely!!", 0, 0);
        assert!(single_dir.ends_with("Anri/Timely!!"));
        let explicit_single = compute_dest_dir("Anri", "Timely!!", 1, 1);
        assert!(explicit_single.ends_with("Anri/Timely!!"));
        let multi_disc1 = compute_dest_dir("Anri", "Timely!!", 1, 2);
        assert!(multi_disc1.ends_with("Anri/Timely!!/Disc 1"));
        let multi_disc2 = compute_dest_dir("Anri", "Timely!!", 2, 0);
        assert!(multi_disc2.ends_with("Anri/Timely!!/Disc 2"));
        let album_root = compute_album_root_dir("Anri", "Timely!!");
        assert_eq!(multi_disc2.parent(), Some(album_root.as_path()));
    }

    #[test]
    fn write_album_cover_file_validates_jpeg_and_writes_atomically() {
        let dir = std::env::temp_dir().join(format!(
            "cdplayer_cover_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("mkdir");
        assert!(write_album_cover_file(&dir, b"<html>not jpeg</html>").is_err());
        assert!(!dir.join("cover.jpg").exists());

        let fake_jpg = [0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10];
        let saved = write_album_cover_file(&dir, &fake_jpg).expect("valid jpeg");
        assert_eq!(saved, dir.join("cover.jpg"));
        assert_eq!(std::fs::read(&saved).expect("read cover"), fake_jpg);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn build_rip_metadata_b64_encodes_expected_json_contract() {
        let payload = RipMetadataPayload {
            track_number: 1,
            track_total: 11,
            title: "CAT'S EYE".to_string(),
            artist: "Anri".to_string(),
            album: "Timely!!".to_string(),
            album_artist: "Anri".to_string(),
            year: Some("1983".to_string()),
            genre: Some("City Pop".to_string()),
            disc_number: Some(2),
            disc_total: Some(3),
            cover_id: Some("abcd".to_string()),
            cover_url: None,
            disc_toc: Some(DiscTocPayload {
                first_track: 1,
                last_track: 11,
                leadout_lba: 183245,
                track_offsets: vec![0, 14520],
            }),
        };
        let b64 = build_rip_metadata_b64(&payload);
        let raw = base64::engine::general_purpose::STANDARD
            .decode(b64)
            .expect("valid base64");
        let val: serde_json::Value = serde_json::from_slice(&raw).expect("valid json");
        assert_eq!(val["track_number"], 1);
        assert_eq!(val["disc_number"], 2);
        assert_eq!(val["disc_total"], 3);
        assert_eq!(val["cover_id"], "abcd");
        assert!(val.get("cover_url").is_none());
        assert_eq!(val["disc_toc"]["leadout_lba"], 183245);
    }

    #[test]
    fn verify_bit_perfect_headers_accepts_match_and_rejects_corruption() {
        let sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        let md5 = "b4f2f124a986029ddaf691636186e277";
        let mut h = HeaderMap::new();
        h.insert("x-pcm-bytes", HeaderValue::from_static("882000"));
        h.insert("x-pcm-sha256", HeaderValue::from_static(sha));
        h.insert("x-flac-md5", HeaderValue::from_static(md5));
        h.insert("x-sector-aligned", HeaderValue::from_static("true"));
        h.insert("x-accuraterip-v1", HeaderValue::from_static("e3bdc60f"));
        h.insert("x-accuraterip-v2", HeaderValue::from_static("a4fe22d7"));
        h.insert("x-accuraterip-match", HeaderValue::from_static("v2"));
        h.insert("x-accuraterip-confidence", HeaderValue::from_static("10"));
        h.insert("x-accuraterip-offset-mode", HeaderValue::from_static("pressing_offset"));
        h.insert("x-accuraterip-pressing-offset", HeaderValue::from_static("6"));

        let ok = verify_bit_perfect_headers(&h, 882000, sha).expect("should match");
        assert_eq!(ok.flac_md5, md5);
        assert_eq!(ok.ar_match, "v2");
        assert_eq!(ok.ar_confidence, 10);
        assert_eq!(ok.ar_offset_mode, "pressing_offset");
        assert_eq!(ok.ar_pressing_offset, 6);

        assert!(verify_bit_perfect_headers(&h, 882004, sha).is_err());
        assert!(verify_bit_perfect_headers(&h, 882000, "ffff").is_err());
        h.insert("x-sector-aligned", HeaderValue::from_static("false"));
        assert!(verify_bit_perfect_headers(&h, 882000, sha).is_err());
    }

    #[test]
    fn retry_status_offset_format_and_rip_log() {
        assert!(is_retryable_http_status(reqwest::StatusCode::INTERNAL_SERVER_ERROR));
        assert!(is_retryable_http_status(reqwest::StatusCode::BAD_GATEWAY));
        assert!(is_retryable_http_status(reqwest::StatusCode::SERVICE_UNAVAILABLE));
        assert!(is_retryable_http_status(reqwest::StatusCode::TOO_MANY_REQUESTS));
        assert!(is_retryable_http_status(reqwest::StatusCode::REQUEST_TIMEOUT));
        assert!(!is_retryable_http_status(reqwest::StatusCode::BAD_REQUEST));
        assert!(!is_retryable_http_status(reqwest::StatusCode::UNAUTHORIZED));

        assert_eq!(format_accuraterip_offset(103, 0), "off +103");
        assert_eq!(format_accuraterip_offset(103, 6), "off +103/+6");
        assert_eq!(format_accuraterip_offset(103, -12), "off +103/-12");

        let log = format_rip_log(
            "Conchita",
            "Incendios",
            2,
            2,
            103,
            2,
            123456,
            &[
                RipLogEntry {
                    track_num: 1,
                    title: "Lo hicimos".into(),
                    filename: "01 - Lo hicimos.flac".into(),
                    status: "v2".into(),
                    flac_bytes: 123456,
                    pcm_sha256: "abc".into(),
                    flac_md5: "def".into(),
                    ar_v1: "11111111".into(),
                    ar_v2: "22222222".into(),
                    ar_confidence: 1,
                    ar_offset_mode: "pressing_offset".into(),
                    ar_pressing_offset: 6,
                    error: None,
                },
                RipLogEntry {
                    track_num: 10,
                    title: "Cómo no te voy a querer".into(),
                    filename: String::new(),
                    status: "error".into(),
                    flac_bytes: 0,
                    pcm_sha256: "xyz".into(),
                    flac_md5: String::new(),
                    ar_v1: String::new(),
                    ar_v2: String::new(),
                    ar_confidence: 0,
                    ar_offset_mode: String::new(),
                    ar_pressing_offset: 0,
                    error: Some("HTTP 500".into()),
                },
            ],
        );
        assert!(log.contains("Disco: Disc 2/2"));
        assert!(log.contains("off +103/+6"));
        assert!(log.contains("Cómo no te voy a querer"));
        assert!(log.contains("Error: HTTP 500"));
    }

    #[test]
    fn plan_track_offset_preserves_total_bytes_for_positive_zero_and_negative_offsets() {
        let track_lens = [2352u64 * 10, 2352u64 * 8, 2352u64 * 12];
        let total_disc_bytes: u64 = track_lens.iter().sum();

        for off in [103i32, 0i32, -103i32] {
            // Single-track disc
            let single = plan_track_offset(0, 1, track_lens[0], off);
            assert_eq!(
                single.prepend_zeros + single.read_from_stream + single.append_zeros,
                track_lens[0]
            );
            if off >= 0 {
                assert_eq!(single.discard_before + single.read_from_stream, track_lens[0]);
            } else {
                let pad = (off.unsigned_abs() as u64) * 4;
                assert_eq!(single.discard_before + single.read_from_stream + pad, track_lens[0]);
            }

            // Multi-track disc
            let mut consumed = 0u64;
            let mut produced = 0u64;
            for (i, &len) in track_lens.iter().enumerate() {
                let p = plan_track_offset(i, track_lens.len(), len, off);
                assert_eq!(p.prepend_zeros + p.read_from_stream + p.append_zeros, len);
                consumed += p.discard_before + p.read_from_stream;
                produced += p.prepend_zeros + p.read_from_stream + p.append_zeros;
            }
            assert_eq!(produced, total_disc_bytes);
            if off >= 0 {
                assert_eq!(consumed, total_disc_bytes);
            } else {
                let pad = (off.unsigned_abs() as u64) * 4;
                assert_eq!(consumed + pad, total_disc_bytes);
            }
        }
    }

    #[test]
    fn temp_pcm_file_removes_file_on_drop() {
        let unique = format!(
            "cdplayer_rip_test_{}_{}.pcm",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .expect("clock")
                .as_nanos()
        );
        let path = resolve_spool_dir().join(unique);
        {
            let _guard = TempPcmFile(path.clone());
            std::fs::write(&path, b"pcm").expect("write temp pcm");
            assert!(path.exists());
        }
        assert!(!path.exists());
    }

    #[test]
    fn resume_detect_existing_tracks_and_resumed_offset_plan() {
        let dir = std::env::temp_dir().join(format!(
            "cdplayer_resume_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("mkdir");

        let tracks = vec![
            TrackInfo { track: 1, title: "Uno".into(), artist: "Art".into(), start_lba: 0, start_sec: 0.0, total_sectors: 100, duration: 180, formatted_duration: "03:00".into() },
            TrackInfo { track: 2, title: "Dos".into(), artist: "Art".into(), start_lba: 100, start_sec: 180.0, total_sectors: 100, duration: 180, formatted_duration: "03:00".into() },
            TrackInfo { track: 3, title: "Tres".into(), artist: "Art".into(), start_lba: 200, start_sec: 360.0, total_sectors: 100, duration: 180, formatted_duration: "03:00".into() },
        ];
        let mut valid_flac = b"fLaC".to_vec();
        valid_flac.resize(5000, 0xAB);
        // Track 1: new Jellyfin naming; Track 2: truncated/invalid; Track 3: legacy naming
        std::fs::write(dir.join("01 - Uno.flac"), &valid_flac).expect("write t1");
        std::fs::write(dir.join("02 - Dos.flac"), b"fLaCshort").expect("write t2");
        std::fs::write(dir.join("03.Tres.flac"), &valid_flac).expect("write t3");

        let existing = detect_existing_tracks(&dir, &tracks);
        assert_eq!(existing, vec![1, 3]);
        let _ = std::fs::remove_dir_all(&dir);

        // Resumed stream starting at track index 2 (stream_idx=0, track_idx=2 of 3) with +103 offset
        let len = 2352u64 * 10;
        let p = plan_track_offset_in_stream(0, 2, 3, len, 103);
        assert_eq!(p.discard_before, 103 * 4);
        assert_eq!(p.append_zeros, 103 * 4);
        assert_eq!(p.read_from_stream + p.append_zeros, len);
    }
}
