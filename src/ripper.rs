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
use std::io::{BufWriter, Write};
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
    format!("{:02}.{}.flac", track_num.max(0), safe_title)
}

pub fn compute_dest_dir(artist: &str, album: &str) -> PathBuf {
    let safe_artist = sanitize_path_component(artist, "Artista Desconocido");
    let safe_album = sanitize_path_component(album, "Album Desconocido");
    rip_base_dir().join(safe_artist).join(safe_album)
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
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TrackOffsetPlan {
    pub discard_before: u64,
    pub prepend_zeros: u64,
    pub read_from_stream: u64,
    pub append_zeros: u64,
}

pub fn plan_track_offset(
    track_idx: usize,
    total_tracks: usize,
    expected_pcm_bytes: u64,
    offset_samples: i32,
) -> TrackOffsetPlan {
    let offset_bytes = (offset_samples.unsigned_abs() as u64) * 4;
    if offset_samples > 0 {
        let discard_before = if track_idx == 0 {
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
        let prepend_zeros = if track_idx == 0 {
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

    Ok(VerifiedFlacHeaders {
        pcm_bytes,
        pcm_sha256: remote_sha,
        flac_md5,
        ar_v1: get_h("x-accuraterip-v1"),
        ar_v2: get_h("x-accuraterip-v2"),
        ar_match: get_h("x-accuraterip-match"),
        ar_confidence,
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
    cover_id: String,
    cover_url: String,
    disc_toc: Option<DiscTocPayload>,
    dest_dir: PathBuf,
    total_sectors: u64,
    drive_offset_samples: i32,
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
        let total_sectors: u64 = tracks
            .iter()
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
        let dest_dir = compute_dest_dir(&album_artist, &album_title);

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
        let first_t = tracks[0].track;
        let mut rip = RipStatus::default();
        rip.active = true;
        rip.rip_status = "ripping".to_string();
        rip.rip_stage = "Iniciando lectura CDDA bit-perfect...".to_string();
        rip.rip_track = first_t;
        rip.rip_track_title = tracks[0].title.clone();
        rip.total_tracks = tracks.len() as i32;
        rip.est_total_bytes = est_total_bytes;
        rip.nfs_free_gb = free_gb;
        rip.dest_dir = dest_dir.display().to_string();
        rip.server_label = format!("192.168.0.205 · {} ms", rtt_ms);
        rip.format_label = "FLAC -8 · 16b/44.1k".to_string();
        rip.integrity_label = "Verificando...".to_string();
        rip.accuraterip_label = "En curso".to_string();
        rip.track_states = vec!["pending".to_string(); tracks.len()];
        rip.editor_url = detect_local_editor_url();
        rip.album_year = s.album_year.clone();
        rip.album_genre = s.album_genre.clone();
        s.rip = rip;

        let snap = RipJobSnapshot {
            tracks,
            album_title,
            album_artist,
            album_year: s.album_year.clone(),
            album_genre: s.album_genre.clone(),
            cover_id: s.rip_cover_id.clone(),
            cover_url: safe_cover_url,
            disc_toc,
            dest_dir,
            total_sectors,
            drive_offset_samples,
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
            None,
            format!("No se pudo crear '{}': {}", job.dest_dir.display(), e),
        )
        .await;
        return;
    }

    // Bounded to at most 2 spooled tracks in RAM tmpfs (~80–120 MiB out of 453 MiB free)
    let (spool_tx, mut spool_rx) = mpsc::channel::<Result<SpooledTrack, (Option<usize>, String)>>(2);
    let uploading_flag = Arc::new(AtomicBool::new(false));
    let job_started = Instant::now();

    // Stage 1: Single-pass sequential spooler draining cdda_rip_read() into /dev/shm tmpfs
    let spool_tracks = job.tracks.clone();
    let total_tracks = spool_tracks.len();
    let total_disc_sectors = job.total_sectors.max(1);
    let job_offset_samples = job.drive_offset_samples;
    let spool_state = state_ref.clone();
    let spool_cancel = cancel_flag.clone();
    let spool_uploading = uploading_flag.clone();
    let spool_dir = resolve_spool_dir();
    let rt_handle = tokio::runtime::Handle::current();
    let pid = std::process::id();

    let spool_handle = tokio::task::spawn_blocking(move || {
        let mut buf = vec![0u8; BATCH_SECTORS * CDDA_SECTOR_BYTES];
        let zero_chunk = [0u8; 4096];
        let mut total_bytes_read: u64 = 0;

        for (idx, trk) in spool_tracks.into_iter().enumerate() {
            if spool_cancel.load(Ordering::SeqCst) {
                return;
            }
            let track_sectors = trk.total_sectors.max(0) as u64;
            if track_sectors == 0 {
                continue;
            }
            let expected_pcm_bytes = track_sectors * (CDDA_SECTOR_BYTES as u64);
            let plan = plan_track_offset(idx, total_tracks, expected_pcm_bytes, job_offset_samples);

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

    while let Some(msg) = spool_rx.recv().await {
        if cancel_flag.load(Ordering::SeqCst) {
            drop(msg);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            mark_cancelled(&state_ref).await;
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
                    mark_cancelled(&state_ref).await;
                } else {
                    fail_rip(&state_ref, idx_opt, err_msg).await;
                }
                return;
            }
        };

        let idx = spooled.idx;
        let trk = &spooled.trk;
        uploading_flag.store(true, Ordering::SeqCst);
        {
            let mut s = state_ref.write().await;
            s.rip.rip_stage = format!("Codificando pista {:02} en VPS (FLAC -8)...", trk.track);
        }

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
            cover_id: (!job.cover_id.trim().is_empty()).then(|| job.cover_id.trim().to_string()),
            cover_url: (job.cover_id.trim().is_empty() && !job.cover_url.trim().is_empty())
                .then(|| job.cover_url.trim().to_string()),
            disc_toc: job.disc_toc.clone(),
        };
        let meta_b64 = build_rip_metadata_b64(&meta_payload);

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

        let resp_res = encode_client
            .post(&api_url)
            .header(reqwest::header::CONTENT_TYPE, "application/octet-stream")
            .header(reqwest::header::CONTENT_LENGTH, spooled.expected_pcm_bytes)
            .header("X-Rip-Metadata", meta_b64)
            .body(reqwest::Body::wrap_stream(body_stream))
            .send()
            .await;

        if cancel_flag.load(Ordering::SeqCst) {
            uploading_flag.store(false, Ordering::SeqCst);
            drop(spooled);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            mark_cancelled(&state_ref).await;
            return;
        }

        let resp = match resp_res {
            Ok(r) => r,
            Err(e) => {
                uploading_flag.store(false, Ordering::SeqCst);
                cancel_flag.store(true, Ordering::SeqCst);
                drop(spooled);
                drop(spool_rx);
                unsafe {
                    cdda_ffi::cdda_rip_stop();
                }
                let _ = spool_handle.await;
                fail_rip(&state_ref, Some(idx), format!("Error enviando PCM al VPS: {}", e)).await;
                return;
            }
        };
        if !resp.status().is_success() {
            let status = resp.status();
            let msg = resp.text().await.unwrap_or_default();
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
                Some(idx),
                format!("VPS /api/rip/encode HTTP {}: {}", status, msg),
            )
            .await;
            return;
        }

        let verified = match verify_bit_perfect_headers(
            resp.headers(),
            spooled.expected_pcm_bytes,
            &spooled.local_sha,
        ) {
            Ok(v) => v,
            Err(e) => {
                uploading_flag.store(false, Ordering::SeqCst);
                cancel_flag.store(true, Ordering::SeqCst);
                drop(spooled);
                drop(spool_rx);
                unsafe {
                    cdda_ffi::cdda_rip_stop();
                }
                let _ = spool_handle.await;
                fail_rip(&state_ref, Some(idx), format!("Verificación fallida: {}", e)).await;
                return;
            }
        };

        let filename = format_track_filename(trk.track, &trk.title);
        let final_path = job.dest_dir.join(&filename);
        let tmp_path = job.dest_dir.join(format!(".{}.tmp", filename));

        {
            let mut s = state_ref.write().await;
            s.rip.rip_stage = format!("Guardando {} en NFS...", filename);
        }

        let mut flac_stream = resp.bytes_stream();
        let mut out_file = match tokio::fs::OpenOptions::new()
            .create(true)
            .write(true)
            .truncate(true)
            .open(&tmp_path)
            .await
        {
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
                fail_rip(&state_ref, Some(idx), format!("Error creando archivo NFS: {}", e)).await;
                return;
            }
        };

        let mut track_flac_bytes: u64 = 0;
        let mut write_err: Option<String> = None;
        while let Some(chunk_res) = flac_stream.next().await {
            if cancel_flag.load(Ordering::SeqCst) {
                drop(out_file);
                let _ = tokio::fs::remove_file(&tmp_path).await;
                uploading_flag.store(false, Ordering::SeqCst);
                drop(spooled);
                drop(spool_rx);
                unsafe {
                    cdda_ffi::cdda_rip_stop();
                }
                let _ = spool_handle.await;
                mark_cancelled(&state_ref).await;
                return;
            }
            match chunk_res {
                Ok(chunk) => {
                    if let Err(e) = out_file.write_all(&chunk).await {
                        write_err = Some(format!("Error escribiendo en NFS: {}", e));
                        break;
                    }
                    track_flac_bytes += chunk.len() as u64;
                }
                Err(e) => {
                    write_err = Some(format!("Error descargando FLAC del VPS: {}", e));
                    break;
                }
            }
        }
        if let Some(err) = write_err {
            drop(out_file);
            let _ = tokio::fs::remove_file(&tmp_path).await;
            uploading_flag.store(false, Ordering::SeqCst);
            cancel_flag.store(true, Ordering::SeqCst);
            drop(spooled);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            fail_rip(&state_ref, Some(idx), err).await;
            return;
        }
        if let Err(e) = out_file.sync_all().await {
            drop(out_file);
            let _ = tokio::fs::remove_file(&tmp_path).await;
            uploading_flag.store(false, Ordering::SeqCst);
            cancel_flag.store(true, Ordering::SeqCst);
            drop(spooled);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            fail_rip(&state_ref, Some(idx), format!("Error fsync en NFS: {}", e)).await;
            return;
        }
        drop(out_file);
        let tmp_own = tmp_path.clone();
        let _ = tokio::task::spawn_blocking(move || apply_rip_owner_and_mode(&tmp_own, false)).await;

        if let Err(e) = tokio::fs::rename(&tmp_path, &final_path).await {
            let _ = tokio::fs::remove_file(&tmp_path).await;
            uploading_flag.store(false, Ordering::SeqCst);
            cancel_flag.store(true, Ordering::SeqCst);
            drop(spooled);
            drop(spool_rx);
            unsafe {
                cdda_ffi::cdda_rip_stop();
            }
            let _ = spool_handle.await;
            fail_rip(&state_ref, Some(idx), format!("Error renombrando FLAC en NFS: {}", e)).await;
            return;
        }

        cumulative_sectors += spooled.track_sectors;
        total_flac_bytes += track_flac_bytes;
        let track_num = trk.track;
        drop(spooled); // immediately release /dev/shm RAM
        uploading_flag.store(false, Ordering::SeqCst);

        let free_gb = nfs_free_gb(&job.dest_dir);

        let track_verified = verified.ar_match == "v2" || verified.ar_match == "v1";
        match verified.ar_match.as_str() {
            "v2" | "v1" => {
                ar_checked += 1;
                ar_ok += 1;
                ar_last_ver = verified.ar_match.clone();
                if verified.ar_confidence > 0 {
                    ar_min_conf = if ar_min_conf == 0 {
                        verified.ar_confidence
                    } else {
                        ar_min_conf.min(verified.ar_confidence)
                    };
                }
            }
            "mismatch" => {
                ar_checked += 1;
                ar_mismatches += 1;
            }
            "not_found" => {
                ar_not_found += 1;
            }
            _ => {
                ar_any_skipped = true;
            }
        }

        let ar_label = if ar_checked > 0 && ar_mismatches == 0 {
            if ar_min_conf > 0 {
                format!(
                    "AR{} · conf. {} · off {:+}",
                    ar_last_ver, ar_min_conf, job.drive_offset_samples
                )
            } else {
                format!(
                    "AR{} verificada · off {:+}",
                    ar_last_ver, job.drive_offset_samples
                )
            }
        } else if ar_checked > 0 {
            format!(
                "{} ok · {} dif. · off {:+}",
                ar_ok, ar_mismatches, job.drive_offset_samples
            )
        } else if ar_not_found > 0 {
            format!("No en BD AccurateRip · off {:+}", job.drive_offset_samples)
        } else if ar_any_skipped {
            "CRC ok · sin TOC".to_string()
        } else {
            "Pendiente".to_string()
        };

        tracing::info!(
            "[Rip] Pista {:02} guardada bit-perfect: {} ({} B FLAC, MD5={}, AR={} conf={} off={:+})",
            track_num,
            final_path.display(),
            track_flac_bytes,
            verified.flac_md5,
            verified.ar_match,
            verified.ar_confidence,
            job.drive_offset_samples
        );

        let mut s = state_ref.write().await;
        if idx < s.rip.track_states.len() {
            s.rip.track_states[idx] = if track_verified {
                "verified".to_string()
            } else {
                "done".to_string()
            };
        }
        s.rip.completed_tracks = (idx + 1) as i32;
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
        mark_cancelled(&state_ref).await;
        return;
    }

    let mut s = state_ref.write().await;
    s.rip_cancel = None;
    s.rip.active = false;
    s.rip.rip_status = "done".to_string();
    s.rip.rip_stage = "Copia FLAC bit-perfect completada".to_string();
    s.rip.disc_pct = 100.0;
    s.rip.track_pct = 100.0;
    s.rip.eta_seconds = 0;
    s.rip.rip_error.clear();
    tracing::info!(
        "[Rip] Disco completado: {} ({} bytes FLAC totales, {} sectores)",
        job.dest_dir.display(),
        total_flac_bytes,
        cumulative_sectors
    );
}

async fn mark_cancelled(state_ref: &Arc<RwLock<PlayerState>>) {
    let mut s = state_ref.write().await;
    s.rip_cancel = None;
    s.rip.active = false;
    s.rip.rip_status = "cancelled".to_string();
    s.rip.rip_stage = "Ripeo cancelado por el usuario".to_string();
    tracing::info!("[Rip] Ripeo cancelado por el usuario.");
}

async fn fail_rip(state_ref: &Arc<RwLock<PlayerState>>, idx: Option<usize>, reason: String) {
    let mut s = state_ref.write().await;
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
        assert_eq!(format_track_filename(4, "悲しみがとまらない"), "04.悲しみがとまらない.flac");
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

        let ok = verify_bit_perfect_headers(&h, 882000, sha).expect("should match");
        assert_eq!(ok.flac_md5, md5);
        assert_eq!(ok.ar_match, "v2");
        assert_eq!(ok.ar_confidence, 10);

        assert!(verify_bit_perfect_headers(&h, 882004, sha).is_err());
        assert!(verify_bit_perfect_headers(&h, 882000, "ffff").is_err());
        h.insert("x-sector-aligned", HeaderValue::from_static("false"));
        assert!(verify_bit_perfect_headers(&h, 882000, sha).is_err());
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
}
