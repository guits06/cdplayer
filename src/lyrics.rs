use regex::Regex;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant};
use tokio::sync::RwLock;

pub const LYRICS_LRC_PATH: &str = "/tmp/current_lyrics.lrc";
const LYRICS_LRC_TMP_PATH: &str = "/tmp/current_lyrics.lrc.tmp";
const DEFAULT_TR_OVERRIDES_PATH: &str = "lyrics_tr_overrides.json";
const MAX_CACHE_ENTRIES: usize = 128;
const NEGATIVE_CACHE_TTL: Duration = Duration::from_secs(10 * 60);
const DEFAULT_CDPLAYER_API_URL: &str = "https://cdplayer-api.nasfurui.es";
const ROMANIZE_TIMEOUT: Duration = Duration::from_millis(3500);
const TRANSLATE_TIMEOUT: Duration = Duration::from_secs(150);
const TRANSLATE_CHUNK_SIZE: usize = 5;
const TRANSLATE_CONTEXT_RADIUS: usize = 2;
const OVERRIDE_OWNER_UID: u32 = 1000;
const OVERRIDE_OWNER_GID: u32 = 1000;

fn cdplayer_api_base_url() -> String {
    std::env::var("CDPLAYER_API_URL")
        .ok()
        .map(|v| v.trim().trim_end_matches('/').to_string())
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| DEFAULT_CDPLAYER_API_URL.to_string())
}

fn tr_overrides_path() -> PathBuf {
    std::env::var("CDPLAYER_TR_OVERRIDES_PATH")
        .ok()
        .map(|v| v.trim().to_string())
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(DEFAULT_TR_OVERRIDES_PATH))
}

fn tr_override_key(song_key: &str, orig_line: &str) -> String {
    format!("{}||{}", song_key, orig_line.trim())
}

fn load_tr_overrides(path: &PathBuf) -> HashMap<String, String> {
    match fs::read_to_string(path) {
        Ok(raw) => serde_json::from_str::<HashMap<String, String>>(&raw).unwrap_or_default(),
        Err(_) => HashMap::new(),
    }
}

fn save_tr_overrides(path: &PathBuf, map: &HashMap<String, String>) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        if !parent.as_os_str().is_empty() {
            let _ = fs::create_dir_all(parent);
        }
    }
    let tmp = PathBuf::from(format!("{}.tmp", path.display()));
    let bytes = serde_json::to_vec_pretty(map)
        .map_err(|e| format!("No se pudo serializar overrides: {e}"))?;
    fs::write(&tmp, &bytes).map_err(|e| format!("No se pudo escribir {}: {e}", tmp.display()))?;
    let _ = fs::set_permissions(&tmp, fs::Permissions::from_mode(0o644));
    let _ = std::os::unix::fs::chown(&tmp, Some(OVERRIDE_OWNER_UID), Some(OVERRIDE_OWNER_GID));
    fs::rename(&tmp, path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("No se pudo guardar {}: {e}", path.display())
    })
}

fn detect_tr_editor_url() -> String {
    crate::ripper::detect_local_editor_url().replace("/rip.html", "/tr.html")
}

#[derive(Serialize)]
struct RomanizeRequest {
    lines: Vec<String>,
}

#[derive(Deserialize)]
struct RomanizeResponse {
    #[serde(default)]
    results: Vec<RomanizeItem>,
}

#[derive(Deserialize)]
struct RomanizeItem {
    text: String,
    #[serde(default)]
    has_japanese: bool,
    #[serde(default)]
    romaji: String,
}

#[derive(Serialize)]
struct TranslateRequest {
    lines: Vec<String>,
    source: &'static str,
    target: &'static str,
    #[serde(skip_serializing_if = "Option::is_none")]
    artist: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    title: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    context_lines: Option<Vec<String>>,
    #[serde(skip_serializing_if = "Option::is_none")]
    force_refresh: Option<bool>,
}

#[derive(Serialize)]
struct TranslateOverrideRequest {
    line: String,
    translation: String,
    source: &'static str,
    target: &'static str,
    #[serde(skip_serializing_if = "Option::is_none")]
    artist: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    title: Option<String>,
}

#[derive(Debug, Clone, Serialize)]
pub struct LrcVerseEntry {
    pub index: usize,
    pub time: f64,
    pub text: String,
    pub romaji: String,
    pub translation: String,
}

#[derive(Debug, Clone)]
pub struct LyricsEditDraft {
    pub song_key: String,
    pub line_index: usize,
    pub line_text: String,
    pub status: String,
}

#[derive(Deserialize)]
struct TranslateResponse {
    #[serde(default)]
    translations: Vec<String>,
}

#[derive(Debug, Clone, Serialize)]
pub struct LyricsSnapshot {
    pub status: String, // "idle" | "loading" | "ready" | "not_found"
    pub source: String, // "" | "Better Lyrics (Unison)" | "LRCLib" | "LRCLib (Word-Sync)"
    pub synced: bool,
    pub word_synced: bool,
    pub tr_status: String, // "" | "loading" | "ready"
    pub artist: String,
    pub title: String,
    pub album: String,
    pub line_count: usize,
    pub lrc: String,
}

impl Default for LyricsSnapshot {
    fn default() -> Self {
        Self {
            status: "idle".to_string(),
            source: String::new(),
            synced: false,
            word_synced: false,
            tr_status: String::new(),
            artist: String::new(),
            title: String::new(),
            album: String::new(),
            line_count: 0,
            lrc: String::new(),
        }
    }
}

#[derive(Debug, Clone)]
struct FetchedLyrics {
    source: String,
    synced: bool,
    word_synced: bool,
    tr_status: String,
    line_count: usize,
    lrc: String,
}

struct CachedLyrics {
    data: Option<FetchedLyrics>,
    cached_at: Instant,
}

pub struct LyricsManager {
    client: reqwest::Client,
    generation: AtomicU64,
    current_key: RwLock<String>,
    current: RwLock<LyricsSnapshot>,
    cache: RwLock<HashMap<String, CachedLyrics>>,
    overrides_path: PathBuf,
    tr_overrides: RwLock<HashMap<String, String>>,
    edit_draft: RwLock<Option<LyricsEditDraft>>,
}

#[derive(Deserialize)]
struct UnisonEnvelope {
    success: bool,
    data: Option<UnisonData>,
}

#[derive(Deserialize)]
struct UnisonData {
    lyrics: Option<String>,
    format: Option<String>,
    #[serde(rename = "syncType")]
    _sync_type: Option<String>,
}

#[derive(Deserialize)]
struct LrclibEntry {
    #[serde(rename = "syncedLyrics")]
    synced_lyrics: Option<String>,
    #[serde(rename = "plainLyrics")]
    plain_lyrics: Option<String>,
    #[serde(rename = "hasWordSync")]
    has_word_sync: Option<bool>,
    lyricsfile: Option<String>,
    instrumental: Option<bool>,
    duration: Option<f64>,
}

fn is_placeholder_title(title: &str) -> bool {
    let t = title.trim();
    if t.is_empty() {
        return true;
    }
    let lower = t.to_lowercase();
    if matches!(
        lower.as_str(),
        "sin disco"
            | "no disc"
            | "esperando audio..."
            | "esperando audio del móvil..."
            | "conecta tu móvil"
            | "conecta tu móvil por bluetooth"
            | "audio bluetooth"
            | "cd de audio"
            | "cd cargado"
            | "detenido"
            | "unknown"
            | "desconocido"
    ) {
        return true;
    }
    static RE_GENERIC_TRACK: OnceLock<Regex> = OnceLock::new();
    let re = RE_GENERIC_TRACK
        .get_or_init(|| Regex::new(r"(?i)^(pista|track)\s*\d+$").expect("valid regex"));
    re.is_match(t)
}

fn normalize_key(artist: &str, title: &str) -> String {
    format!(
        "{}|{}",
        artist.trim().to_lowercase(),
        title.trim().to_lowercase()
    )
}

fn write_lrc_atomic(content: &str) {
    if fs::write(LYRICS_LRC_TMP_PATH, content.as_bytes()).is_ok() {
        let _ = fs::rename(LYRICS_LRC_TMP_PATH, LYRICS_LRC_PATH);
    }
}

fn remove_lrc_file() {
    let _ = fs::remove_file(LYRICS_LRC_TMP_PATH);
    let _ = fs::remove_file(LYRICS_LRC_PATH);
}

fn format_lrc_file(fetched: &FetchedLyrics) -> String {
    let mut header = format!("# source: {}\n", fetched.source);
    if fetched.word_synced {
        header.push_str("# wordsync: 1\n");
    }
    if !fetched.synced {
        header.push_str("# status: plain\n");
    }
    if !fetched.tr_status.is_empty() {
        header.push_str(&format!("# tr_status: {}\n", fetched.tr_status));
    }
    format!("{}{}", header, fetched.lrc)
}

impl LyricsManager {
    pub fn new() -> Self {
        let client = reqwest::Client::builder()
            .user_agent("RpiCdPlayer/1.0 (https://github.com/guillewan2/cdplayer)")
            .timeout(Duration::from_secs(6))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new());

        let overrides_path = tr_overrides_path();
        let initial_overrides = load_tr_overrides(&overrides_path);

        Self {
            client,
            generation: AtomicU64::new(0),
            current_key: RwLock::new(String::new()),
            current: RwLock::new(LyricsSnapshot::default()),
            cache: RwLock::new(HashMap::new()),
            overrides_path,
            tr_overrides: RwLock::new(initial_overrides),
            edit_draft: RwLock::new(None),
        }
    }

    pub async fn snapshot(&self) -> LyricsSnapshot {
        self.current.read().await.clone()
    }

    pub async fn clear(&self) {
        self.generation.fetch_add(1, Ordering::SeqCst);
        {
            let mut k = self.current_key.write().await;
            k.clear();
        }
        {
            let mut cur = self.current.write().await;
            *cur = LyricsSnapshot::default();
        }
        {
            let mut draft = self.edit_draft.write().await;
            *draft = None;
        }
        remove_lrc_file();
    }

    pub async fn request_for_track(
        self: &Arc<Self>,
        artist: &str,
        title: &str,
        album: &str,
        duration_sec: f64,
    ) {
        let title_trimmed = title.trim();
        let artist_trimmed = artist.trim();
        let album_trimmed = album.trim();

        if is_placeholder_title(title_trimmed) {
            self.clear().await;
            return;
        }

        let key = normalize_key(artist_trimmed, title_trimmed);
        {
            let cur_key = self.current_key.read().await;
            if *cur_key == key {
                let cur = self.current.read().await;
                if cur.status == "ready" && !std::path::Path::new(LYRICS_LRC_PATH).exists() {
                    let fetched = FetchedLyrics {
                        source: cur.source.clone(),
                        synced: cur.synced,
                        word_synced: cur.word_synced,
                        tr_status: cur.tr_status.clone(),
                        line_count: cur.line_count,
                        lrc: cur.lrc.clone(),
                    };
                    write_lrc_atomic(&format_lrc_file(&fetched));
                }
                return;
            }
        }

        let my_gen = self.generation.fetch_add(1, Ordering::SeqCst) + 1;
        {
            let mut cur_key = self.current_key.write().await;
            *cur_key = key.clone();
        }
        {
            let mut draft = self.edit_draft.write().await;
            *draft = None;
        }

        // Check in-memory cache first
        {
            let cache = self.cache.read().await;
            if let Some(entry) = cache.get(&key) {
                let expired = entry.data.is_none() && entry.cached_at.elapsed() >= NEGATIVE_CACHE_TTL;
                if !expired {
                    let snap = if let Some(ref fetched) = entry.data {
                        write_lrc_atomic(&format_lrc_file(fetched));
                        LyricsSnapshot {
                            status: "ready".to_string(),
                            source: fetched.source.clone(),
                            synced: fetched.synced,
                            word_synced: fetched.word_synced,
                            tr_status: fetched.tr_status.clone(),
                            artist: artist_trimmed.to_string(),
                            title: title_trimmed.to_string(),
                            album: album_trimmed.to_string(),
                            line_count: fetched.line_count,
                            lrc: fetched.lrc.clone(),
                        }
                    } else {
                        remove_lrc_file();
                        LyricsSnapshot {
                            status: "not_found".to_string(),
                            source: String::new(),
                            synced: false,
                            word_synced: false,
                            tr_status: String::new(),
                            artist: artist_trimmed.to_string(),
                            title: title_trimmed.to_string(),
                            album: album_trimmed.to_string(),
                            line_count: 0,
                            lrc: String::new(),
                        }
                    };
                    let mut cur = self.current.write().await;
                    *cur = snap;
                    return;
                }
            }
        }

        // Mark loading and write loading marker atomically
        write_lrc_atomic("# status: loading\n");
        {
            let mut cur = self.current.write().await;
            *cur = LyricsSnapshot {
                status: "loading".to_string(),
                source: String::new(),
                synced: false,
                word_synced: false,
                tr_status: String::new(),
                artist: artist_trimmed.to_string(),
                title: title_trimmed.to_string(),
                album: album_trimmed.to_string(),
                line_count: 0,
                lrc: String::new(),
            };
        }

        let mgr = Arc::clone(self);
        let artist_s = artist_trimmed.to_string();
        let title_s = title_trimmed.to_string();
        let album_s = album_trimmed.to_string();

        tokio::spawn(async move {
            let mut fetched = mgr
                .fetch_best_lyrics(&artist_s, &title_s, &album_s, duration_sec)
                .await;

            if let Some(ref mut data) = fetched {
                data.lrc = mgr.enrich_lrc_with_romaji(&data.lrc).await;
            }

            // Update bounded cache
            {
                let mut cache = mgr.cache.write().await;
                if cache.len() >= MAX_CACHE_ENTRIES && !cache.contains_key(&key) {
                    let keys_to_drop: Vec<String> = cache
                        .keys()
                        .take(MAX_CACHE_ENTRIES / 2)
                        .cloned()
                        .collect();
                    for k in keys_to_drop {
                        cache.remove(&k);
                    }
                }
                cache.insert(
                    key,
                    CachedLyrics {
                        data: fetched.clone(),
                        cached_at: Instant::now(),
                    },
                );
            }

            if mgr.generation.load(Ordering::SeqCst) != my_gen {
                return;
            }

            match fetched {
                Some(data) => {
                    tracing::info!(
                        "[Lyrics] Encontrado via {} ({}, {} líneas): {} - {}",
                        data.source,
                        if data.word_synced {
                            "word-sync"
                        } else if data.synced {
                            "synced"
                        } else {
                            "plain"
                        },
                        data.line_count,
                        artist_s,
                        title_s
                    );
                    write_lrc_atomic(&format_lrc_file(&data));
                    let mut cur = mgr.current.write().await;
                    *cur = LyricsSnapshot {
                        status: "ready".to_string(),
                        source: data.source,
                        synced: data.synced,
                        word_synced: data.word_synced,
                        tr_status: data.tr_status,
                        artist: artist_s,
                        title: title_s,
                        album: album_s,
                        line_count: data.line_count,
                        lrc: data.lrc,
                    };
                }
                None => {
                    tracing::info!("[Lyrics] Sin letra para: {} - {}", artist_s, title_s);
                    remove_lrc_file();
                    let mut cur = mgr.current.write().await;
                    *cur = LyricsSnapshot {
                        status: "not_found".to_string(),
                        source: String::new(),
                        synced: false,
                        word_synced: false,
                        tr_status: String::new(),
                        artist: artist_s,
                        title: title_s,
                        album: album_s,
                        line_count: 0,
                        lrc: String::new(),
                    };
                }
            }
        });
    }

    pub async fn request_translation(self: &Arc<Self>, start_time: Option<f64>) -> &'static str {
        let (my_gen, key, base_fetched, artist_ctx, title_ctx) = {
            let mut cur = self.current.write().await;
            if cur.status != "ready" || cur.lrc.trim().is_empty() {
                return "no_lyrics";
            }
            if cur.tr_status == "ready" {
                return "ready";
            }
            if cur.tr_status == "loading" {
                return "translating";
            }
            cur.tr_status = "loading".to_string();
            let fetched = FetchedLyrics {
                source: cur.source.clone(),
                synced: cur.synced,
                word_synced: cur.word_synced,
                tr_status: "loading".to_string(),
                line_count: cur.line_count,
                lrc: cur.lrc.clone(),
            };
            let artist_ctx = Some(cur.artist.trim().to_string()).filter(|s| !s.is_empty());
            let title_ctx = Some(cur.title.trim().to_string()).filter(|s| !s.is_empty());
            let gen = self.generation.load(Ordering::SeqCst);
            let k = self.current_key.read().await.clone();
            (gen, k, fetched, artist_ctx, title_ctx)
        };

        {
            let mut cache = self.cache.write().await;
            if let Some(entry) = cache.get_mut(&key) {
                if let Some(ref mut data) = entry.data {
                    data.tr_status = "loading".to_string();
                }
            }
        }
        write_lrc_atomic(&format_lrc_file(&base_fetched));

        let mgr = Arc::clone(self);
        tokio::spawn(async move {
            let base_lrc = base_fetched.lrc.clone();
            let prefix = format!("{}||", key);
            let saved_for_song: HashMap<String, String> = {
                let ov = mgr.tr_overrides.read().await;
                ov.iter()
                    .filter_map(|(k, v)| k.strip_prefix(&prefix).map(|line| (line.to_string(), v.clone())))
                    .collect()
            };

            let mut tr_map: HashMap<String, String> = HashMap::new();
            for (orig, val) in &saved_for_song {
                let clean = sanitize_single_line_translation(val);
                if !clean.is_empty() && !clean.eq_ignore_ascii_case(orig.trim()) {
                    tr_map.insert(orig.clone(), clean);
                }
            }

            let mut unique_entries: Vec<(f64, String)> = Vec::new();
            let mut seen: std::collections::HashSet<String> = std::collections::HashSet::new();

            for raw_line in base_lrc.lines() {
                let Some(plain) = extract_lrc_plain_text(raw_line) else {
                    continue;
                };
                if saved_for_song.contains_key(plain.trim()) {
                    continue;
                }
                if seen.insert(plain.clone()) {
                    let ts = extract_lrc_timestamp(raw_line).unwrap_or(0.0);
                    unique_entries.push((ts, plain));
                }
            }

            if unique_entries.is_empty() {
                if mgr.generation.load(Ordering::SeqCst) == my_gen {
                    let merged = if tr_map.is_empty() {
                        base_lrc
                    } else {
                        apply_translation_map_to_lrc(&base_lrc, &tr_map)
                    };
                    let mut final_f = base_fetched;
                    final_f.lrc = merged.clone();
                    final_f.tr_status = "ready".to_string();
                    {
                        let mut cur = mgr.current.write().await;
                        cur.lrc = merged.clone();
                        cur.tr_status = "ready".to_string();
                    }
                    {
                        let mut cache = mgr.cache.write().await;
                        if let Some(entry) = cache.get_mut(&key) {
                            if let Some(ref mut data) = entry.data {
                                data.lrc = merged;
                                data.tr_status = "ready".to_string();
                            }
                        }
                    }
                    write_lrc_atomic(&format_lrc_file(&final_f));
                }
                return;
            }

            let ordered: Vec<String> = if let Some(st) = start_time {
                let mut after = Vec::new();
                let mut before = Vec::new();
                for (ts, text) in unique_entries {
                    if ts >= st - 3.0 {
                        after.push(text);
                    } else {
                        before.push(text);
                    }
                }
                after.into_iter().chain(before).collect()
            } else {
                unique_entries.into_iter().map(|(_, text)| text).collect()
            };

            let batches =
                build_translation_batches(&ordered, TRANSLATE_CHUNK_SIZE, TRANSLATE_CONTEXT_RADIUS);

            let url = format!("{}/api/translate", cdplayer_api_base_url());
            let mut chunks_ok: usize = 0;
            let total_batches = batches.len();

            for (bi, (lines, ctx_lines)) in batches.into_iter().enumerate() {
                if mgr.generation.load(Ordering::SeqCst) != my_gen {
                    return;
                }
                let is_last = bi + 1 == total_batches;
                let context_lines = if ctx_lines.is_empty() {
                    None
                } else {
                    Some(ctx_lines)
                };
                let mut parsed_opt: Option<TranslateResponse> = None;
                for attempt in 0..2 {
                    if mgr.generation.load(Ordering::SeqCst) != my_gen {
                        return;
                    }
                    let resp = match mgr
                        .client
                        .post(&url)
                        .timeout(TRANSLATE_TIMEOUT)
                        .json(&TranslateRequest {
                            lines: lines.clone(),
                            source: "auto",
                            target: "es",
                            artist: artist_ctx.clone(),
                            title: title_ctx.clone(),
                            context_lines: context_lines.clone(),
                            force_refresh: None,
                        })
                        .send()
                        .await
                    {
                        Ok(r) => r,
                        Err(e) => {
                            tracing::warn!(
                                "[Lyrics] Translate API error (intento {}/2, {}): {}",
                                attempt + 1,
                                url,
                                e
                            );
                            if attempt == 0 {
                                tokio::time::sleep(Duration::from_secs(2)).await;
                                continue;
                            }
                            break;
                        }
                    };
                    if !resp.status().is_success() {
                        let status = resp.status();
                        let retryable = status.is_server_error()
                            || status == reqwest::StatusCode::TOO_MANY_REQUESTS
                            || status == reqwest::StatusCode::REQUEST_TIMEOUT;
                        tracing::warn!(
                            "[Lyrics] Translate API devolvió HTTP {} (intento {}/2)",
                            status,
                            attempt + 1
                        );
                        if retryable && attempt == 0 {
                            tokio::time::sleep(Duration::from_secs(2)).await;
                            continue;
                        }
                        break;
                    }
                    match resp.json::<TranslateResponse>().await {
                        Ok(p) => {
                            parsed_opt = Some(p);
                            break;
                        }
                        Err(e) => {
                            tracing::warn!(
                                "[Lyrics] Respuesta inválida de Translate API (intento {}/2): {}",
                                attempt + 1,
                                e
                            );
                            if attempt == 0 {
                                tokio::time::sleep(Duration::from_secs(2)).await;
                                continue;
                            }
                            break;
                        }
                    }
                }
                let Some(parsed) = parsed_opt else {
                    continue;
                };

                let normalized_trs = normalize_llm_batch_translations(&lines, parsed.translations);
                for (orig, tr) in lines.into_iter().zip(normalized_trs.into_iter()) {
                    if saved_for_song.contains_key(orig.trim()) {
                        continue;
                    }
                    let t = tr.trim();
                    if !t.is_empty() && !t.eq_ignore_ascii_case(orig.trim()) {
                        tr_map.insert(orig, t.to_string());
                    }
                }
                chunks_ok += 1;

                if mgr.generation.load(Ordering::SeqCst) != my_gen {
                    return;
                }

                let merged = apply_translation_map_to_lrc(&base_lrc, &tr_map);
                let next_status = if is_last { "ready" } else { "loading" };
                let updated = FetchedLyrics {
                    source: base_fetched.source.clone(),
                    synced: base_fetched.synced,
                    word_synced: base_fetched.word_synced,
                    tr_status: next_status.to_string(),
                    line_count: base_fetched.line_count,
                    lrc: merged.clone(),
                };
                {
                    let mut cur = mgr.current.write().await;
                    cur.lrc = merged.clone();
                    cur.tr_status = next_status.to_string();
                }
                {
                    let mut cache = mgr.cache.write().await;
                    if let Some(entry) = cache.get_mut(&key) {
                        if let Some(ref mut data) = entry.data {
                            data.lrc = merged;
                            data.tr_status = next_status.to_string();
                        }
                    }
                }
                write_lrc_atomic(&format_lrc_file(&updated));
            }

            if mgr.generation.load(Ordering::SeqCst) != my_gen {
                return;
            }

            let final_status = if chunks_ok > 0 { "ready" } else { "" };
            let final_lrc = if chunks_ok > 0 || !tr_map.is_empty() {
                apply_translation_map_to_lrc(&base_lrc, &tr_map)
            } else {
                base_lrc
            };
            let final_fetched = FetchedLyrics {
                source: base_fetched.source,
                synced: base_fetched.synced,
                word_synced: base_fetched.word_synced,
                tr_status: final_status.to_string(),
                line_count: base_fetched.line_count,
                lrc: final_lrc.clone(),
            };
            {
                let mut cur = mgr.current.write().await;
                cur.lrc = final_lrc.clone();
                cur.tr_status = final_status.to_string();
            }
            {
                let mut cache = mgr.cache.write().await;
                if let Some(entry) = cache.get_mut(&key) {
                    if let Some(ref mut data) = entry.data {
                        data.lrc = final_lrc;
                        data.tr_status = final_status.to_string();
                    }
                }
            }
            write_lrc_atomic(&format_lrc_file(&final_fetched));
            if chunks_ok > 0 {
                tracing::info!(
                    "[Lyrics] Traducción ES completada ({} líneas traducidas, {} lotes).",
                    tr_map.len(),
                    chunks_ok
                );
            }
        });

        "translating"
    }

    pub async fn prepare_edit_line(
        &self,
        line_text: Option<&str>,
        line_index: Option<usize>,
    ) -> serde_json::Value {
        let key = self.current_key.read().await.clone();
        let snap = self.current.read().await.clone();
        let entries = extract_lrc_entries(&snap.lrc);
        let editor_url = detect_tr_editor_url();

        if snap.status != "ready" || entries.is_empty() {
            return serde_json::json!({
                "status": "no_lyrics",
                "song_key": key,
                "artist": snap.artist,
                "title": snap.title,
                "line_index": 0,
                "line_text": "",
                "romaji": "",
                "current_translation": "",
                "has_override": false,
                "editor_url": editor_url,
                "lines": entries,
            });
        }

        let target_idx = if let Some(idx) = line_index {
            if idx < entries.len() {
                idx
            } else if let Some(txt) = line_text.map(str::trim).filter(|s| !s.is_empty()) {
                entries
                    .iter()
                    .position(|e| e.text.trim() == txt)
                    .unwrap_or(0)
            } else {
                0
            }
        } else if let Some(txt) = line_text.map(str::trim).filter(|s| !s.is_empty()) {
            entries
                .iter()
                .position(|e| e.text.trim() == txt)
                .unwrap_or(0)
        } else {
            0
        };

        let chosen = &entries[target_idx];
        let ov_key = tr_override_key(&key, &chosen.text);
        let has_override = self.tr_overrides.read().await.contains_key(&ov_key);

        {
            let mut draft = self.edit_draft.write().await;
            *draft = Some(LyricsEditDraft {
                song_key: key.clone(),
                line_index: chosen.index,
                line_text: chosen.text.clone(),
                status: "editing".to_string(),
            });
        }

        serde_json::json!({
            "status": "editing",
            "song_key": key,
            "artist": snap.artist,
            "title": snap.title,
            "line_index": chosen.index,
            "line_text": chosen.text,
            "romaji": chosen.romaji,
            "current_translation": chosen.translation,
            "has_override": has_override,
            "editor_url": editor_url,
            "lines": entries,
        })
    }

    pub async fn get_edit_state(&self) -> serde_json::Value {
        let key = self.current_key.read().await.clone();
        let snap = self.current.read().await.clone();
        let entries = extract_lrc_entries(&snap.lrc);
        let editor_url = detect_tr_editor_url();
        let draft_opt = self.edit_draft.read().await.clone();

        let (status, chosen_idx) = match draft_opt {
            Some(ref d) if d.song_key == key && !entries.is_empty() => {
                let idx = if d.line_index < entries.len()
                    && entries[d.line_index].text.trim() == d.line_text.trim()
                {
                    d.line_index
                } else {
                    entries
                        .iter()
                        .position(|e| e.text.trim() == d.line_text.trim())
                        .unwrap_or(d.line_index.min(entries.len() - 1))
                };
                (d.status.clone(), Some(idx))
            }
            _ => ("idle".to_string(), if entries.is_empty() { None } else { Some(0) }),
        };

        if let Some(idx) = chosen_idx {
            let chosen = &entries[idx];
            let ov_key = tr_override_key(&key, &chosen.text);
            let has_override = self.tr_overrides.read().await.contains_key(&ov_key);
            serde_json::json!({
                "status": status,
                "song_key": key,
                "artist": snap.artist,
                "title": snap.title,
                "line_index": chosen.index,
                "line_text": chosen.text,
                "romaji": chosen.romaji,
                "current_translation": chosen.translation,
                "has_override": has_override,
                "editor_url": editor_url,
                "lines": entries,
            })
        } else {
            serde_json::json!({
                "status": if snap.status == "ready" { "idle" } else { "no_lyrics" },
                "song_key": key,
                "artist": snap.artist,
                "title": snap.title,
                "line_index": 0,
                "line_text": "",
                "romaji": "",
                "current_translation": "",
                "has_override": false,
                "editor_url": editor_url,
                "lines": entries,
            })
        }
    }

    pub async fn set_line_translation_override(
        &self,
        line_text: &str,
        new_translation: &str,
    ) -> Result<serde_json::Value, String> {
        let trimmed_line = line_text.trim();
        if trimmed_line.is_empty() {
            return Err("Falta el texto del verso original".to_string());
        }
        let clean_tr = sanitize_single_line_translation(new_translation);

        let key = self.current_key.read().await.clone();
        if key.is_empty() {
            return Err("No hay canción activa".to_string());
        }

        let (updated_lrc, updated_fetched, artist_ctx, title_ctx, line_idx) = {
            let mut cur = self.current.write().await;
            if cur.status != "ready" || cur.lrc.trim().is_empty() {
                return Err("No hay letra cargada para editar".to_string());
            }
            let entries = extract_lrc_entries(&cur.lrc);
            let mut tr_map: HashMap<String, String> = HashMap::new();
            for e in &entries {
                if !e.translation.trim().is_empty() {
                    tr_map.insert(e.text.clone(), sanitize_single_line_translation(&e.translation));
                }
            }
            if clean_tr.is_empty() {
                tr_map.remove(trimmed_line);
            } else {
                tr_map.insert(trimmed_line.to_string(), clean_tr.clone());
            }
            let merged = apply_translation_map_to_lrc(&cur.lrc, &tr_map);
            cur.lrc = merged.clone();
            let fetched = FetchedLyrics {
                source: cur.source.clone(),
                synced: cur.synced,
                word_synced: cur.word_synced,
                tr_status: cur.tr_status.clone(),
                line_count: cur.line_count,
                lrc: merged.clone(),
            };
            let line_idx = entries
                .iter()
                .position(|e| e.text.trim() == trimmed_line)
                .unwrap_or(0);
            let artist_ctx = Some(cur.artist.trim().to_string()).filter(|s| !s.is_empty());
            let title_ctx = Some(cur.title.trim().to_string()).filter(|s| !s.is_empty());
            (merged, fetched, artist_ctx, title_ctx, line_idx)
        };

        {
            let mut ov = self.tr_overrides.write().await;
            ov.insert(tr_override_key(&key, trimmed_line), clean_tr.clone());
            save_tr_overrides(&self.overrides_path, &ov)?;
        }

        {
            let mut cache = self.cache.write().await;
            if let Some(entry) = cache.get_mut(&key) {
                if let Some(ref mut data) = entry.data {
                    data.lrc = updated_lrc;
                }
            }
        }
        write_lrc_atomic(&format_lrc_file(&updated_fetched));

        {
            let mut draft = self.edit_draft.write().await;
            *draft = Some(LyricsEditDraft {
                song_key: key.clone(),
                line_index: line_idx,
                line_text: trimmed_line.to_string(),
                status: if clean_tr.is_empty() {
                    "cleared".to_string()
                } else {
                    "saved".to_string()
                },
            });
        }

        // Best-effort sync to VPS (ignored silently if endpoint does not exist yet or network is down)
        let client = self.client.clone();
        let url = format!("{}/api/translate/override", cdplayer_api_base_url());
        let line_owned = trimmed_line.to_string();
        let tr_owned = clean_tr.clone();
        tokio::spawn(async move {
            let _ = client
                .post(&url)
                .timeout(Duration::from_secs(5))
                .json(&TranslateOverrideRequest {
                    line: line_owned,
                    translation: tr_owned,
                    source: "auto",
                    target: "es",
                    artist: artist_ctx,
                    title: title_ctx,
                })
                .send()
                .await;
        });

        Ok(self.get_edit_state().await)
    }

    pub async fn retranslate_single_line(
        self: &Arc<Self>,
        line_text: Option<&str>,
        line_index: Option<usize>,
    ) -> &'static str {
        let (my_gen, key, target_text, target_idx, context_lines, prev_tr_status, artist_ctx, title_ctx, loading_fetched) = {
            let mut cur = self.current.write().await;
            if cur.status != "ready" || cur.lrc.trim().is_empty() {
                return "no_lyrics";
            }
            let entries = extract_lrc_entries(&cur.lrc);
            if entries.is_empty() {
                return "no_lyrics";
            }

            let idx = if let Some(i) = line_index.filter(|&i| i < entries.len()) {
                i
            } else if let Some(txt) = line_text.map(str::trim).filter(|s| !s.is_empty()) {
                match entries.iter().position(|e| e.text.trim() == txt) {
                    Some(i) => i,
                    None => 0,
                }
            } else {
                0
            };

            let target_text = line_text
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(ToString::to_string)
                .unwrap_or_else(|| entries[idx].text.clone());

            let mut ctx_lines: Vec<String> = Vec::new();
            let start = idx.saturating_sub(TRANSLATE_CONTEXT_RADIUS);
            let end = (idx + TRANSLATE_CONTEXT_RADIUS + 1).min(entries.len());
            for (i, e) in entries[start..end].iter().enumerate() {
                let real_i = start + i;
                if real_i == idx {
                    continue;
                }
                let t = e.text.trim();
                if !t.is_empty() && t != target_text.trim() && !ctx_lines.iter().any(|c| c == t) {
                    ctx_lines.push(t.to_string());
                }
            }

            let prev_tr_status = cur.tr_status.clone();
            cur.tr_status = "loading".to_string();
            let fetched = FetchedLyrics {
                source: cur.source.clone(),
                synced: cur.synced,
                word_synced: cur.word_synced,
                tr_status: "loading".to_string(),
                line_count: cur.line_count,
                lrc: cur.lrc.clone(),
            };
            let artist_ctx = Some(cur.artist.trim().to_string()).filter(|s| !s.is_empty());
            let title_ctx = Some(cur.title.trim().to_string()).filter(|s| !s.is_empty());
            let gen = self.generation.load(Ordering::SeqCst);
            let k = self.current_key.read().await.clone();
            (
                gen,
                k,
                target_text,
                idx,
                ctx_lines,
                prev_tr_status,
                artist_ctx,
                title_ctx,
                fetched,
            )
        };

        // Remove any manual override for this line so retranslation takes precedence
        {
            let mut ov = self.tr_overrides.write().await;
            if ov.remove(&tr_override_key(&key, &target_text)).is_some() {
                let _ = save_tr_overrides(&self.overrides_path, &ov);
            }
        }
        {
            let mut draft = self.edit_draft.write().await;
            *draft = Some(LyricsEditDraft {
                song_key: key.clone(),
                line_index: target_idx,
                line_text: target_text.clone(),
                status: "retranslating".to_string(),
            });
        }
        write_lrc_atomic(&format_lrc_file(&loading_fetched));

        let mgr = Arc::clone(self);
        tokio::spawn(async move {
            let url = format!("{}/api/translate", cdplayer_api_base_url());
            let ctx_opt = if context_lines.is_empty() {
                None
            } else {
                Some(context_lines)
            };
            let mut parsed_opt: Option<TranslateResponse> = None;
            for attempt in 0..2 {
                if mgr.generation.load(Ordering::SeqCst) != my_gen {
                    return;
                }
                let resp = match mgr
                    .client
                    .post(&url)
                    .timeout(TRANSLATE_TIMEOUT)
                    .json(&TranslateRequest {
                        lines: vec![target_text.clone()],
                        source: "auto",
                        target: "es",
                        artist: artist_ctx.clone(),
                        title: title_ctx.clone(),
                        context_lines: ctx_opt.clone(),
                        force_refresh: Some(true),
                    })
                    .send()
                    .await
                {
                    Ok(r) => r,
                    Err(e) => {
                        tracing::warn!(
                            "[Lyrics] Retranslate line error (intento {}/2): {}",
                            attempt + 1,
                            e
                        );
                        if attempt == 0 {
                            tokio::time::sleep(Duration::from_secs(2)).await;
                            continue;
                        }
                        break;
                    }
                };
                if !resp.status().is_success() {
                    let status = resp.status();
                    let retryable = status.is_server_error()
                        || status == reqwest::StatusCode::TOO_MANY_REQUESTS
                        || status == reqwest::StatusCode::REQUEST_TIMEOUT;
                    tracing::warn!(
                        "[Lyrics] Retranslate line devolvió HTTP {} (intento {}/2)",
                        status,
                        attempt + 1
                    );
                    if retryable && attempt == 0 {
                        tokio::time::sleep(Duration::from_secs(2)).await;
                        continue;
                    }
                    break;
                }
                match resp.json::<TranslateResponse>().await {
                    Ok(p) => {
                        parsed_opt = Some(p);
                        break;
                    }
                    Err(e) => {
                        tracing::warn!(
                            "[Lyrics] Respuesta inválida en retranslate line (intento {}/2): {}",
                            attempt + 1,
                            e
                        );
                        if attempt == 0 {
                            tokio::time::sleep(Duration::from_secs(2)).await;
                            continue;
                        }
                        break;
                    }
                }
            }

            if mgr.generation.load(Ordering::SeqCst) != my_gen {
                return;
            }

            let fresh_tr = parsed_opt.and_then(|p| {
                let first = p.translations.into_iter().next()?;
                let clean = sanitize_single_line_translation(&first);
                if !clean.is_empty() && !clean.eq_ignore_ascii_case(target_text.trim()) {
                    Some(clean)
                } else {
                    None
                }
            });

            let restore_status = if prev_tr_status == "loading" {
                String::new()
            } else {
                prev_tr_status
            };

            let (final_fetched, ok) = {
                let mut cur = mgr.current.write().await;
                let ok = fresh_tr.is_some();
                if let Some(ref tr_val) = fresh_tr {
                    let entries = extract_lrc_entries(&cur.lrc);
                    let mut tr_map: HashMap<String, String> = HashMap::new();
                    for e in &entries {
                        if !e.translation.trim().is_empty() {
                            tr_map.insert(
                                e.text.clone(),
                                sanitize_single_line_translation(&e.translation),
                            );
                        }
                    }
                    tr_map.insert(target_text.clone(), tr_val.clone());
                    cur.lrc = apply_translation_map_to_lrc(&cur.lrc, &tr_map);
                }
                cur.tr_status = restore_status.clone();
                let f = FetchedLyrics {
                    source: cur.source.clone(),
                    synced: cur.synced,
                    word_synced: cur.word_synced,
                    tr_status: cur.tr_status.clone(),
                    line_count: cur.line_count,
                    lrc: cur.lrc.clone(),
                };
                (f, ok)
            };

            {
                let mut cache = mgr.cache.write().await;
                if let Some(entry) = cache.get_mut(&key) {
                    if let Some(ref mut data) = entry.data {
                        data.lrc = final_fetched.lrc.clone();
                        data.tr_status = final_fetched.tr_status.clone();
                    }
                }
            }
            write_lrc_atomic(&format_lrc_file(&final_fetched));

            {
                let mut draft = mgr.edit_draft.write().await;
                if let Some(ref mut d) = *draft {
                    if d.song_key == key && d.line_text.trim() == target_text.trim() {
                        d.status = if ok { "saved" } else { "error" }.to_string();
                    }
                }
            }
            if ok {
                tracing::info!("[Lyrics] Línea retraducida: {}", target_text);
            } else {
                tracing::warn!("[Lyrics] No se pudo retraducir la línea: {}", target_text);
            }
        });

        "retranslating"
    }

    async fn enrich_lrc_with_romaji(&self, lrc: &str) -> String {
        let mut unique_lines: Vec<String> = Vec::new();
        let mut seen: std::collections::HashSet<String> = std::collections::HashSet::new();

        for raw_line in lrc.lines() {
            let Some(plain) = extract_lrc_plain_text(raw_line) else {
                continue;
            };
            if contains_japanese(&plain) && seen.insert(plain.clone()) {
                unique_lines.push(plain);
            }
        }

        if unique_lines.is_empty() {
            return lrc.to_string();
        }

        let url = format!("{}/api/romanize", cdplayer_api_base_url());

        let resp = match self
            .client
            .post(&url)
            .timeout(ROMANIZE_TIMEOUT)
            .json(&RomanizeRequest {
                lines: unique_lines,
            })
            .send()
            .await
        {
            Ok(r) => r,
            Err(e) => {
                tracing::warn!("[Lyrics] Romaji API no disponible ({}): {}", url, e);
                return lrc.to_string();
            }
        };

        if !resp.status().is_success() {
            tracing::warn!("[Lyrics] Romaji API devolvió HTTP {}", resp.status());
            return lrc.to_string();
        }

        let parsed: RomanizeResponse = match resp.json().await {
            Ok(p) => p,
            Err(e) => {
                tracing::warn!("[Lyrics] Respuesta inválida de Romaji API: {}", e);
                return lrc.to_string();
            }
        };

        let mut map: HashMap<String, String> = HashMap::new();
        for item in parsed.results {
            let rom = item.romaji.trim();
            if item.has_japanese && !rom.is_empty() {
                map.insert(item.text.trim().to_string(), rom.to_string());
            }
        }

        if map.is_empty() {
            return lrc.to_string();
        }

        apply_romaji_map_to_lrc(lrc, &map)
    }

    async fn fetch_best_lyrics(
        &self,
        artist: &str,
        title: &str,
        album: &str,
        duration_sec: f64,
    ) -> Option<FetchedLyrics> {
        let mut best_line_synced: Option<FetchedLyrics> = None;
        let mut plain_unison: Option<FetchedLyrics> = None;
        let mut plain_lrclib: Option<FetchedLyrics> = None;
        let mut instrumental: Option<FetchedLyrics> = None;

        // 1. Better Lyrics Unison (exact) — return immediately if word-synced
        if let Some(u) = self.fetch_unison(artist, title, duration_sec).await {
            if u.word_synced {
                return Some(u);
            }
            if u.synced {
                best_line_synced = Some(u);
            } else {
                plain_unison = Some(u);
            }
        }

        // 2. LRCLIB (exact: /api/get with album+duration -> /api/get bare -> /api/search)
        if let Some(l) = self
            .fetch_lrclib(artist, title, album, duration_sec, &mut instrumental)
            .await
        {
            if l.word_synced {
                return Some(l);
            }
            if l.synced && best_line_synced.is_none() {
                best_line_synced = Some(l);
            } else if !l.synced {
                plain_lrclib = Some(l);
            }
        }

        if best_line_synced.is_some() {
            return best_line_synced;
        }

        // 3. Retry with cleaned title/artist if tags like "(Remastered 2011)" were present
        let c_title = clean_title(title);
        let c_artist = clean_artist(artist);
        if !c_title.is_empty()
            && (c_title != title || (!c_artist.is_empty() && c_artist != artist))
        {
            let art_q = if c_artist.is_empty() {
                artist
            } else {
                &c_artist
            };
            if let Some(u) = self.fetch_unison(art_q, &c_title, duration_sec).await {
                if u.word_synced {
                    return Some(u);
                }
                if u.synced {
                    best_line_synced = Some(u);
                } else if plain_unison.is_none() {
                    plain_unison = Some(u);
                }
            }
            if let Some(l) = self
                .fetch_lrclib(art_q, &c_title, "", duration_sec, &mut instrumental)
                .await
            {
                if l.word_synced {
                    return Some(l);
                }
                if l.synced && best_line_synced.is_none() {
                    best_line_synced = Some(l);
                } else if !l.synced && plain_lrclib.is_none() {
                    plain_lrclib = Some(l);
                }
            }
        }

        best_line_synced
            .or(instrumental)
            .or(plain_unison)
            .or(plain_lrclib)
    }

    async fn fetch_unison(
        &self,
        artist: &str,
        title: &str,
        duration_sec: f64,
    ) -> Option<FetchedLyrics> {
        let resp = self
            .client
            .get("https://unison.betterlyrics.org/lyrics")
            .query(&[("song", title), ("artist", artist)])
            .send()
            .await
            .ok()?;

        if !resp.status().is_success() {
            return None;
        }

        let env: UnisonEnvelope = resp.json().await.ok()?;
        if !env.success {
            return None;
        }
        let data = env.data?;
        let raw = data.lyrics?;
        let fmt = data.format.unwrap_or_default().to_lowercase();

        match fmt.as_str() {
            "ttml" => {
                let (lrc, count, word_synced) = parse_ttml_to_lrc(&raw);
                if count > 0 {
                    Some(FetchedLyrics {
                        source: "Better Lyrics (Unison)".to_string(),
                        synced: true,
                        word_synced,
                        tr_status: String::new(),
                        line_count: count,
                        lrc,
                    })
                } else {
                    None
                }
            }
            "lrc" => {
                let (lrc, count, word_synced) = normalize_lrc(&raw);
                if count > 0 {
                    Some(FetchedLyrics {
                        source: "Better Lyrics (Unison)".to_string(),
                        synced: true,
                        word_synced,
                        tr_status: String::new(),
                        line_count: count,
                        lrc,
                    })
                } else {
                    None
                }
            }
            "plain" => {
                let (lrc, count) = plain_to_estimated_lrc(&raw, duration_sec);
                if count > 0 {
                    Some(FetchedLyrics {
                        source: "Better Lyrics (Unison)".to_string(),
                        synced: false,
                        word_synced: false,
                        tr_status: String::new(),
                        line_count: count,
                        lrc,
                    })
                } else {
                    None
                }
            }
            _ => None,
        }
    }

    async fn fetch_lrclib(
        &self,
        artist: &str,
        title: &str,
        album: &str,
        duration_sec: f64,
        instrumental_out: &mut Option<FetchedLyrics>,
    ) -> Option<FetchedLyrics> {
        let mut best_line_synced: Option<FetchedLyrics> = None;
        let mut best_plain: Option<FetchedLyrics> = None;

        // 2a. /api/get with optional album & duration
        if !album.is_empty() || duration_sec > 0.0 {
            let mut params: Vec<(&str, String)> = vec![
                ("track_name", title.to_string()),
                ("artist_name", artist.to_string()),
            ];
            if !album.is_empty() {
                params.push(("album_name", album.to_string()));
            }
            if duration_sec > 0.0 {
                params.push(("duration", duration_sec.round().to_string()));
            }
            if let Some(entry) = self.lrclib_get(&params).await {
                if let Some(res) = lrclib_entry_to_fetched(
                    &entry,
                    duration_sec,
                    instrumental_out,
                    &mut best_plain,
                ) {
                    if res.word_synced {
                        return Some(res);
                    }
                    if best_line_synced.is_none() {
                        best_line_synced = Some(res);
                    }
                }
            }
        }

        // 2b. /api/get bare (track_name + artist_name)
        let bare = vec![
            ("track_name", title.to_string()),
            ("artist_name", artist.to_string()),
        ];
        if let Some(entry) = self.lrclib_get(&bare).await {
            if let Some(res) =
                lrclib_entry_to_fetched(&entry, duration_sec, instrumental_out, &mut best_plain)
            {
                if res.word_synced {
                    return Some(res);
                }
                if best_line_synced.is_none() {
                    best_line_synced = Some(res);
                }
            }
        }

        // 2c. /api/search preferring hasWordSync == true within ±15s, else closest syncedLyrics
        if let Some(resp) = self
            .client
            .get("https://lrclib.net/api/search")
            .query(&[("track_name", title), ("artist_name", artist)])
            .send()
            .await
            .ok()
        {
            if resp.status().is_success() {
                if let Ok(entries) = resp.json::<Vec<LrclibEntry>>().await {
                    let mut word_candidates: Vec<(&LrclibEntry, f64)> = Vec::new();
                    let mut synced_candidates: Vec<(&LrclibEntry, f64)> = Vec::new();

                    for entry in &entries {
                        let diff = if duration_sec > 0.0 {
                            (entry.duration.unwrap_or(duration_sec) - duration_sec).abs()
                        } else {
                            0.0
                        };
                        if entry.has_word_sync.unwrap_or(false)
                            && entry
                                .lyricsfile
                                .as_ref()
                                .map(|s| !s.trim().is_empty())
                                .unwrap_or(false)
                        {
                            word_candidates.push((entry, diff));
                        }
                        if entry
                            .synced_lyrics
                            .as_ref()
                            .map(|s| !s.trim().is_empty())
                            .unwrap_or(false)
                        {
                            synced_candidates.push((entry, diff));
                        }
                        if best_plain.is_none() {
                            if let Some(ref p) = entry.plain_lyrics {
                                if !p.trim().is_empty() {
                                    let (lrc, count) = plain_to_estimated_lrc(p, duration_sec);
                                    if count > 0 {
                                        best_plain = Some(FetchedLyrics {
                                            source: "LRCLib".to_string(),
                                            synced: false,
                                            word_synced: false,
                                            tr_status: String::new(),
                                            line_count: count,
                                            lrc,
                                        });
                                    }
                                }
                            }
                        }
                    }

                    word_candidates.sort_by(|a, b| {
                        a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal)
                    });
                    if let Some((entry, _)) = word_candidates
                        .iter()
                        .find(|(_, diff)| duration_sec <= 0.0 || *diff <= 15.0)
                    {
                        if let Some(ref yaml) = entry.lyricsfile {
                            let (lrc, count) = parse_lrclib_lyricsfile(yaml);
                            if count > 0 {
                                return Some(FetchedLyrics {
                                    source: "LRCLib (Word-Sync)".to_string(),
                                    synced: true,
                                    word_synced: true,
                                    tr_status: String::new(),
                                    line_count: count,
                                    lrc,
                                });
                            }
                        }
                    }

                    if best_line_synced.is_none() {
                        synced_candidates.sort_by(|a, b| {
                            a.1.partial_cmp(&b.1).unwrap_or(std::cmp::Ordering::Equal)
                        });
                        let pick = synced_candidates
                            .iter()
                            .find(|(_, diff)| duration_sec <= 0.0 || *diff <= 15.0)
                            .or_else(|| synced_candidates.first());
                        if let Some((entry, _)) = pick {
                            if let Some(ref raw) = entry.synced_lyrics {
                                let (lrc, count, word_synced) = normalize_lrc(raw);
                                if count > 0 {
                                    return Some(FetchedLyrics {
                                        source: if word_synced {
                                            "LRCLib (Word-Sync)".to_string()
                                        } else {
                                            "LRCLib".to_string()
                                        },
                                        synced: true,
                                        word_synced,
                                        tr_status: String::new(),
                                        line_count: count,
                                        lrc,
                                    });
                                }
                            }
                        }
                    }
                }
            }
        }

        best_line_synced.or(best_plain)
    }

    async fn lrclib_get(&self, params: &[(&str, String)]) -> Option<LrclibEntry> {
        let resp = self
            .client
            .get("https://lrclib.net/api/get")
            .query(params)
            .send()
            .await
            .ok()?;
        if !resp.status().is_success() {
            return None;
        }
        resp.json::<LrclibEntry>().await.ok()
    }
}

fn lrclib_entry_to_fetched(
    entry: &LrclibEntry,
    duration_sec: f64,
    instrumental_out: &mut Option<FetchedLyrics>,
    best_plain: &mut Option<FetchedLyrics>,
) -> Option<FetchedLyrics> {
    if entry.has_word_sync.unwrap_or(false) {
        if let Some(ref yaml) = entry.lyricsfile {
            if !yaml.trim().is_empty() {
                let (lrc, count) = parse_lrclib_lyricsfile(yaml);
                if count > 0 {
                    return Some(FetchedLyrics {
                        source: "LRCLib (Word-Sync)".to_string(),
                        synced: true,
                        word_synced: true,
                        tr_status: String::new(),
                        line_count: count,
                        lrc,
                    });
                }
            }
        }
    }
    if let Some(ref raw) = entry.synced_lyrics {
        if !raw.trim().is_empty() {
            let (lrc, count, word_synced) = normalize_lrc(raw);
            if count > 0 {
                return Some(FetchedLyrics {
                    source: if word_synced {
                        "LRCLib (Word-Sync)".to_string()
                    } else {
                        "LRCLib".to_string()
                    },
                    synced: true,
                    word_synced,
                    tr_status: String::new(),
                    line_count: count,
                    lrc,
                });
            }
        }
    }
    if entry.instrumental.unwrap_or(false) && instrumental_out.is_none() {
        *instrumental_out = Some(FetchedLyrics {
            source: "LRCLib".to_string(),
            synced: true,
            word_synced: false,
            tr_status: String::new(),
            line_count: 1,
            lrc: "[00:00.00]♪ Instrumental ♪\n".to_string(),
        });
    }
    if best_plain.is_none() {
        if let Some(ref p) = entry.plain_lyrics {
            if !p.trim().is_empty() {
                let (lrc, count) = plain_to_estimated_lrc(p, duration_sec);
                if count > 0 {
                    *best_plain = Some(FetchedLyrics {
                        source: "LRCLib".to_string(),
                        synced: false,
                        word_synced: false,
                        tr_status: String::new(),
                        line_count: count,
                        lrc,
                    });
                }
            }
        }
    }
    None
}

fn format_timestamp(sec: f64) -> String {
    let clamped = sec.max(0.0);
    let total_cs = (clamped * 100.0).round() as u64;
    let mins = total_cs / 6000;
    let secs = (total_cs / 100) % 60;
    let cs = total_cs % 100;
    format!("[{:02}:{:02}.{:02}]", mins, secs, cs)
}

fn format_word_tag(sec: f64) -> String {
    let clamped = sec.max(0.0);
    let total_cs = (clamped * 100.0).round() as u64;
    let mins = total_cs / 6000;
    let secs = (total_cs / 100) % 60;
    let cs = total_cs % 100;
    format!("<{:02}:{:02}.{:02}>", mins, secs, cs)
}

fn parse_ttml_time(raw: &str) -> Option<f64> {
    let s = raw.trim();
    if s.is_empty() {
        return None;
    }
    if let Some(num) = s.strip_suffix("ms") {
        return num.trim().parse::<f64>().ok().map(|v| v / 1000.0);
    }
    if let Some(num) = s.strip_suffix('s') {
        return num.trim().parse::<f64>().ok();
    }
    let parts: Vec<&str> = s.split(':').collect();
    match parts.len() {
        1 => parts[0].parse::<f64>().ok(),
        2 => {
            let m = parts[0].parse::<f64>().ok()?;
            let sec = parts[1].parse::<f64>().ok()?;
            Some(m * 60.0 + sec)
        }
        3 => {
            let h = parts[0].parse::<f64>().ok()?;
            let m = parts[1].parse::<f64>().ok()?;
            let sec = parts[2].parse::<f64>().ok()?;
            Some(h * 3600.0 + m * 60.0 + sec)
        }
        _ => None,
    }
}

fn decode_xml_entities(input: &str) -> String {
    if !input.contains('&') {
        return input.to_string();
    }
    let mut out = String::with_capacity(input.len());
    let mut chars = input.char_indices().peekable();
    while let Some((i, ch)) = chars.next() {
        if ch == '&' {
            if let Some(rel_semi) = input[i..].find(';') {
                let entity = &input[i + 1..i + rel_semi];
                let decoded = match entity {
                    "amp" => Some("&".to_string()),
                    "apos" => Some("'".to_string()),
                    "quot" => Some("\"".to_string()),
                    "lt" => Some("<".to_string()),
                    "gt" => Some(">".to_string()),
                    _ if entity.starts_with("#x") || entity.starts_with("#X") => {
                        u32::from_str_radix(&entity[2..], 16)
                            .ok()
                            .and_then(char::from_u32)
                            .map(|c| c.to_string())
                    }
                    _ if entity.starts_with('#') => entity[1..]
                        .parse::<u32>()
                        .ok()
                        .and_then(char::from_u32)
                        .map(|c| c.to_string()),
                    _ => None,
                };
                if let Some(rep) = decoded {
                    out.push_str(&rep);
                    while let Some((idx, _)) = chars.peek() {
                        if *idx <= i + rel_semi {
                            chars.next();
                        } else {
                            break;
                        }
                    }
                    continue;
                }
            }
        }
        out.push(ch);
    }
    out
}

const KANGXI_TO_CJK: [char; 214] = [
    '\u{4E00}', '\u{4E28}', '\u{4E36}', '\u{4E3F}', '\u{4E59}', '\u{4E85}', '\u{4E8C}', '\u{4EA0}', '\u{4EBA}', '\u{513F}',
    '\u{5165}', '\u{516B}', '\u{5182}', '\u{5196}', '\u{51AB}', '\u{51E0}', '\u{51F5}', '\u{5200}', '\u{529B}', '\u{52F9}',
    '\u{5315}', '\u{531A}', '\u{5338}', '\u{5341}', '\u{535C}', '\u{5369}', '\u{5382}', '\u{53B6}', '\u{53C8}', '\u{53E3}',
    '\u{56D7}', '\u{571F}', '\u{58EB}', '\u{5902}', '\u{590A}', '\u{5915}', '\u{5927}', '\u{5973}', '\u{5B50}', '\u{5B80}',
    '\u{5BF8}', '\u{5C0F}', '\u{5C22}', '\u{5C38}', '\u{5C6E}', '\u{5C71}', '\u{5DDB}', '\u{5DE5}', '\u{5DF1}', '\u{5DFE}',
    '\u{5E72}', '\u{5E7A}', '\u{5E7F}', '\u{5EF4}', '\u{5EFE}', '\u{5F0B}', '\u{5F13}', '\u{5F50}', '\u{5F61}', '\u{5F73}',
    '\u{5FC3}', '\u{6208}', '\u{6236}', '\u{624B}', '\u{652F}', '\u{6534}', '\u{6587}', '\u{6597}', '\u{65A4}', '\u{65B9}',
    '\u{65E0}', '\u{65E5}', '\u{66F0}', '\u{6708}', '\u{6728}', '\u{6B20}', '\u{6B62}', '\u{6B79}', '\u{6BB3}', '\u{6BCB}',
    '\u{6BD4}', '\u{6BDB}', '\u{6C0F}', '\u{6C14}', '\u{6C34}', '\u{706B}', '\u{722A}', '\u{7236}', '\u{723B}', '\u{723F}',
    '\u{7247}', '\u{7259}', '\u{725B}', '\u{72AC}', '\u{7384}', '\u{7389}', '\u{74DC}', '\u{74E6}', '\u{7518}', '\u{751F}',
    '\u{7528}', '\u{7530}', '\u{758B}', '\u{7592}', '\u{7676}', '\u{767D}', '\u{76AE}', '\u{76BF}', '\u{76EE}', '\u{77DB}',
    '\u{77E2}', '\u{77F3}', '\u{793A}', '\u{79B8}', '\u{79BE}', '\u{7A74}', '\u{7ACB}', '\u{7AF9}', '\u{7C73}', '\u{7CF8}',
    '\u{7F36}', '\u{7F51}', '\u{7F8A}', '\u{7FBD}', '\u{8001}', '\u{800C}', '\u{8012}', '\u{8033}', '\u{807F}', '\u{8089}',
    '\u{81E3}', '\u{81EA}', '\u{81F3}', '\u{81FC}', '\u{820C}', '\u{821B}', '\u{821F}', '\u{826E}', '\u{8272}', '\u{8278}',
    '\u{864D}', '\u{866B}', '\u{8840}', '\u{884C}', '\u{8863}', '\u{897E}', '\u{898B}', '\u{89D2}', '\u{8A00}', '\u{8C37}',
    '\u{8C46}', '\u{8C55}', '\u{8C78}', '\u{8C9D}', '\u{8D64}', '\u{8D70}', '\u{8DB3}', '\u{8EAB}', '\u{8ECA}', '\u{8F9B}',
    '\u{8FB0}', '\u{8FB5}', '\u{9091}', '\u{9149}', '\u{91C6}', '\u{91CC}', '\u{91D1}', '\u{9577}', '\u{9580}', '\u{961C}',
    '\u{96B6}', '\u{96B9}', '\u{96E8}', '\u{9751}', '\u{975E}', '\u{9762}', '\u{9769}', '\u{97CB}', '\u{97ED}', '\u{97F3}',
    '\u{9801}', '\u{98A8}', '\u{98DB}', '\u{98DF}', '\u{9996}', '\u{9999}', '\u{99AC}', '\u{9AA8}', '\u{9AD8}', '\u{9ADF}',
    '\u{9B25}', '\u{9B2F}', '\u{9B32}', '\u{9B3C}', '\u{9B5A}', '\u{9CE5}', '\u{9E75}', '\u{9E7F}', '\u{9EA5}', '\u{9EBB}',
    '\u{9EC3}', '\u{9ECD}', '\u{9ED1}', '\u{9EF9}', '\u{9EFD}', '\u{9F0E}', '\u{9F13}', '\u{9F20}', '\u{9F3B}', '\u{9F4A}',
    '\u{9F52}', '\u{9F8D}', '\u{9F9C}', '\u{9FA0}',
];

fn is_cjk_char(c: char) -> bool {
    let cp = c as u32;
    matches!(
        cp,
        0x3000..=0x303F
            | 0x3040..=0x309F
            | 0x30A0..=0x30FF
            | 0x3400..=0x4DBF
            | 0x4E00..=0x9FFF
            | 0xAC00..=0xD7AF
            | 0xF900..=0xFAFF
            | 0xFF00..=0xFF9F
            | 0xFFA0..=0xFFEF
    )
}

fn normalize_cjk_compat(input: &str) -> String {
    if !input.chars().any(|c| ('\u{2F00}'..='\u{2FD5}').contains(&c)) {
        return input.to_string();
    }
    input
        .chars()
        .map(|c| {
            let cp = c as u32;
            if (0x2F00..=0x2FD5).contains(&cp) {
                KANGXI_TO_CJK[(cp - 0x2F00) as usize]
            } else {
                c
            }
        })
        .collect()
}

pub fn parse_ttml_to_lrc(ttml: &str) -> (String, usize, bool) {
    static RE_BODY: OnceLock<Regex> = OnceLock::new();
    static RE_P: OnceLock<Regex> = OnceLock::new();
    static RE_BEGIN: OnceLock<Regex> = OnceLock::new();
    static RE_END: OnceLock<Regex> = OnceLock::new();
    static RE_BG_SPAN: OnceLock<Regex> = OnceLock::new();
    static RE_SPAN: OnceLock<Regex> = OnceLock::new();
    static RE_TAGS: OnceLock<Regex> = OnceLock::new();
    static RE_WS: OnceLock<Regex> = OnceLock::new();

    let re_body = RE_BODY
        .get_or_init(|| Regex::new(r"(?is)<body\b[^>]*>(.*?)</body>").expect("valid regex"));
    let re_p = RE_P
        .get_or_init(|| Regex::new(r"(?is)<p\b([^>]*)>(.*?)</p>").expect("valid regex"));
    let re_begin = RE_BEGIN
        .get_or_init(|| Regex::new(r#"(?i)\bbegin\s*=\s*["']([^"']+)["']"#).expect("valid regex"));
    let re_end = RE_END
        .get_or_init(|| Regex::new(r#"(?i)\bend\s*=\s*["']([^"']+)["']"#).expect("valid regex"));
    let re_bg_span = RE_BG_SPAN.get_or_init(|| {
        Regex::new(r#"(?is)<span\b[^>]*\bttm:role\s*=\s*["']x-bg["'][^>]*>.*?</span>"#)
            .expect("valid regex")
    });
    let re_span = RE_SPAN
        .get_or_init(|| Regex::new(r"(?is)<span\b([^>]*)>(.*?)</span>").expect("valid regex"));
    let re_tags = RE_TAGS.get_or_init(|| Regex::new(r"(?s)<[^>]+>").expect("valid regex"));
    let re_ws = RE_WS.get_or_init(|| Regex::new(r"\s+").expect("valid regex"));

    let body = re_body
        .captures(ttml)
        .and_then(|c| c.get(1))
        .map(|m| m.as_str())
        .unwrap_or(ttml);

    let mut lines: Vec<(f64, String)> = Vec::new();
    let mut any_word_sync = false;

    for cap in re_p.captures_iter(body) {
        let attrs = cap.get(1).map(|m| m.as_str()).unwrap_or("");
        let inner = cap.get(2).map(|m| m.as_str()).unwrap_or("");
        let Some(begin_str) = re_begin
            .captures(attrs)
            .and_then(|c| c.get(1))
            .map(|m| m.as_str())
        else {
            continue;
        };
        let Some(p_begin) = parse_ttml_time(begin_str) else {
            continue;
        };
        let p_end = re_end
            .captures(attrs)
            .and_then(|c| c.get(1))
            .and_then(|m| parse_ttml_time(m.as_str()));

        let no_bg = re_bg_span.replace_all(inner, "");

        // Collect timed <span> elements preserving inter-span spaces verbatim
        let mut timed_spans: Vec<(usize, usize, f64, Option<f64>, String)> = Vec::new();
        for sp in re_span.captures_iter(&no_bg) {
            let full = sp.get(0).unwrap();
            let sp_attrs = sp.get(1).map(|m| m.as_str()).unwrap_or("");
            let sp_inner = sp.get(2).map(|m| m.as_str()).unwrap_or("");
            let Some(sp_begin) = re_begin
                .captures(sp_attrs)
                .and_then(|c| c.get(1))
                .and_then(|m| parse_ttml_time(m.as_str()))
            else {
                continue;
            };
            let sp_end = re_end
                .captures(sp_attrs)
                .and_then(|c| c.get(1))
                .and_then(|m| parse_ttml_time(m.as_str()));
            let clean_inner = re_tags.replace_all(sp_inner, "");
            let decoded = normalize_cjk_compat(&decode_xml_entities(&clean_inner));
            if !decoded.is_empty() {
                timed_spans.push((full.start(), full.end(), sp_begin, sp_end, decoded));
            }
        }

        if !timed_spans.is_empty() {
            any_word_sync = true;
            let mut enhanced = String::new();
            let mut last_end_ts = p_end;
            let mut has_visible_text = false;

            for i in 0..timed_spans.len() {
                let (_st, en, sp_begin, sp_end, ref txt) = timed_spans[i];
                let trailing_ws = if i + 1 < timed_spans.len() {
                    let gap = &no_bg[en..timed_spans[i + 1].0];
                    let gap_plain = re_tags.replace_all(gap, "");
                    if gap_plain.chars().any(char::is_whitespace) {
                        " "
                    } else {
                        ""
                    }
                } else {
                    ""
                };

                let seg_text = format!("{}{}", txt, trailing_ws);
                if seg_text.trim().is_empty() && !has_visible_text {
                    continue;
                }
                if !txt.trim().is_empty() {
                    has_visible_text = true;
                }
                enhanced.push_str(&format_word_tag(sp_begin));
                enhanced.push_str(&seg_text);
                if let Some(se) = sp_end {
                    last_end_ts = Some(se);
                }
            }

            if has_visible_text {
                if let Some(end_ts) = last_end_ts.or(p_end) {
                    if end_ts >= p_begin {
                        enhanced.push_str(&format_word_tag(end_ts));
                    }
                }
                lines.push((p_begin, enhanced));
                continue;
            }
        }

        // Fallback: line-synced <p>
        let no_tags = re_tags.replace_all(&no_bg, "");
        let decoded = normalize_cjk_compat(&decode_xml_entities(&no_tags));
        let collapsed = re_ws.replace_all(&decoded, " ").trim().to_string();
        if !collapsed.is_empty() {
            let mut line_str = collapsed;
            if let Some(end_ts) = p_end {
                if end_ts > p_begin {
                    line_str.push_str(&format_word_tag(end_ts));
                }
            }
            lines.push((p_begin, line_str));
        }
    }

    lines.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
    let count = lines.len();
    let mut out = String::new();
    for (ts, text) in lines {
        out.push_str(&format_timestamp(ts));
        out.push_str(&text);
        out.push('\n');
    }
    (out, count, any_word_sync)
}

fn unquote_yaml_scalar(raw: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.len() >= 2 && trimmed.starts_with('\'') && trimmed.ends_with('\'') {
        return trimmed[1..trimmed.len() - 1].replace("''", "'");
    }
    if trimmed.len() >= 2 && trimmed.starts_with('"') && trimmed.ends_with('"') {
        let inner = &trimmed[1..trimmed.len() - 1];
        let mut out = String::with_capacity(inner.len());
        let mut chars = inner.chars();
        while let Some(ch) = chars.next() {
            if ch == '\\' {
                if let Some(next) = chars.next() {
                    match next {
                        '"' => out.push('"'),
                        '\\' => out.push('\\'),
                        'n' => out.push(' '),
                        't' => out.push(' '),
                        _ => out.push(next),
                    }
                    continue;
                }
            }
            out.push(ch);
        }
        return out;
    }
    trimmed.to_string()
}

struct YamlWord {
    text: String,
    start_ms: Option<f64>,
    end_ms: Option<f64>,
}

struct YamlLine {
    text: String,
    start_ms: Option<f64>,
    end_ms: Option<f64>,
    words: Vec<YamlWord>,
}

pub fn parse_lrclib_lyricsfile(yaml: &str) -> (String, usize) {
    let mut in_lines = false;
    let mut in_words = false;
    let mut line_item_indent: Option<usize> = None;
    let mut parsed_lines: Vec<YamlLine> = Vec::new();
    let mut cur_line: Option<YamlLine> = None;

    let flush_line = |cur: &mut Option<YamlLine>, out: &mut Vec<YamlLine>| {
        if let Some(l) = cur.take() {
            if l.start_ms.is_some() && (!l.text.trim().is_empty() || !l.words.is_empty()) {
                out.push(l);
            }
        }
    };

    for raw_line in yaml.lines() {
        let line = raw_line.trim_end_matches('\r');
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let indent = line.bytes().take_while(|b| *b == b' ').count();

        if indent == 0 {
            if trimmed == "lines:" {
                flush_line(&mut cur_line, &mut parsed_lines);
                in_lines = true;
                in_words = false;
                line_item_indent = None;
                continue;
            }
            if !(in_lines && trimmed.starts_with("- ")) {
                if in_lines {
                    flush_line(&mut cur_line, &mut parsed_lines);
                    in_lines = false;
                    in_words = false;
                    line_item_indent = None;
                }
                continue;
            }
        }

        if !in_lines {
            continue;
        }

        // Top-level item under lines: (indent 0 in real LRCLIB YAML, or indent 2 in indented YAML)
        let is_line_item = trimmed.starts_with("- ")
            && match line_item_indent {
                None => !in_words,
                Some(li) => indent == li,
            };
        if is_line_item {
            if line_item_indent.is_none() {
                line_item_indent = Some(indent);
            }
            flush_line(&mut cur_line, &mut parsed_lines);
            in_words = false;
            let mut nl = YamlLine {
                text: String::new(),
                start_ms: None,
                end_ms: None,
                words: Vec::new(),
            };
            let rest = trimmed[2..].trim();
            if let Some(v) = rest.strip_prefix("text:") {
                nl.text = unquote_yaml_scalar(v);
            } else if let Some(v) = rest.strip_prefix("start_ms:") {
                nl.start_ms = v.trim().parse::<f64>().ok();
            } else if let Some(v) = rest.strip_prefix("end_ms:") {
                nl.end_ms = v.trim().parse::<f64>().ok();
            }
            cur_line = Some(nl);
            continue;
        }

        let Some(ref mut cl) = cur_line else {
            continue;
        };

        if trimmed == "words:" {
            in_words = true;
            continue;
        }

        if in_words {
            if trimmed.starts_with("- ") {
                let rest = trimmed[2..].trim();
                let mut nw = YamlWord {
                    text: String::new(),
                    start_ms: None,
                    end_ms: None,
                };
                if let Some(v) = rest.strip_prefix("text:") {
                    nw.text = unquote_yaml_scalar(v);
                } else if let Some(v) = rest.strip_prefix("start_ms:") {
                    nw.start_ms = v.trim().parse::<f64>().ok();
                } else if let Some(v) = rest.strip_prefix("end_ms:") {
                    nw.end_ms = v.trim().parse::<f64>().ok();
                }
                cl.words.push(nw);
            } else if let Some(last_w) = cl.words.last_mut() {
                if let Some(v) = trimmed.strip_prefix("text:") {
                    last_w.text = unquote_yaml_scalar(v);
                } else if let Some(v) = trimmed.strip_prefix("start_ms:") {
                    last_w.start_ms = v.trim().parse::<f64>().ok();
                } else if let Some(v) = trimmed.strip_prefix("end_ms:") {
                    last_w.end_ms = v.trim().parse::<f64>().ok();
                }
            }
        } else if let Some(v) = trimmed.strip_prefix("text:") {
            cl.text = unquote_yaml_scalar(v);
        } else if let Some(v) = trimmed.strip_prefix("start_ms:") {
            cl.start_ms = v.trim().parse::<f64>().ok();
        } else if let Some(v) = trimmed.strip_prefix("end_ms:") {
            cl.end_ms = v.trim().parse::<f64>().ok();
        }
    }
    flush_line(&mut cur_line, &mut parsed_lines);

    parsed_lines.sort_by(|a, b| {
        a.start_ms
            .unwrap_or(0.0)
            .partial_cmp(&b.start_ms.unwrap_or(0.0))
            .unwrap_or(std::cmp::Ordering::Equal)
    });

    let mut out = String::new();
    let mut count = 0usize;

    for l in &parsed_lines {
        let line_start_sec = l.start_ms.unwrap_or(0.0) / 1000.0;
        let valid_words: Vec<&YamlWord> = l
            .words
            .iter()
            .filter(|w| w.start_ms.is_some() && !w.text.is_empty())
            .collect();

        if !valid_words.is_empty() {
            let mut body = String::new();
            let mut last_end_sec = l.end_ms.map(|ms| ms / 1000.0);
            for i in 0..valid_words.len() {
                let w = valid_words[i];
                let ws = w.start_ms.unwrap() / 1000.0;
                let w_norm = normalize_cjk_compat(&w.text);
                body.push_str(&format_word_tag(ws));
                body.push_str(&w_norm);
                if i + 1 < valid_words.len() {
                    let next_norm = normalize_cjk_compat(&valid_words[i + 1].text);
                    let cur_ends_ws = w_norm.ends_with(char::is_whitespace);
                    let next_starts_ws = next_norm.starts_with(char::is_whitespace);
                    let cur_ends_cjk = w_norm.chars().last().map(is_cjk_char).unwrap_or(false);
                    let next_starts_cjk = next_norm.chars().next().map(is_cjk_char).unwrap_or(false);
                    let next_punct = next_norm
                        .chars()
                        .next()
                        .map(|c| matches!(c, ',' | '.' | '!' | '?' | ';' | ':' | ')'))
                        .unwrap_or(false);
                    if !cur_ends_ws && !next_starts_ws && !next_punct && !cur_ends_cjk && !next_starts_cjk {
                        body.push(' ');
                    }
                }
                if let Some(we) = w.end_ms {
                    last_end_sec = Some(we / 1000.0);
                }
            }
            if let Some(end_s) = last_end_sec {
                if end_s >= line_start_sec {
                    body.push_str(&format_word_tag(end_s));
                }
            }
            out.push_str(&format_timestamp(line_start_sec));
            out.push_str(&body);
            out.push('\n');
            count += 1;
        } else if !l.text.trim().is_empty() {
            out.push_str(&format_timestamp(line_start_sec));
            out.push_str(&normalize_cjk_compat(l.text.trim()));
            if let Some(end_ms) = l.end_ms {
                let end_s = end_ms / 1000.0;
                if end_s > line_start_sec {
                    out.push_str(&format_word_tag(end_s));
                }
            }
            out.push('\n');
            count += 1;
        }
    }

    (out, count)
}

pub fn contains_japanese(s: &str) -> bool {
    s.chars().any(|c| {
        matches!(
            c as u32,
            0x3040..=0x309F | // Hiragana
            0x30A0..=0x30FF | // Katakana
            0xFF65..=0xFF9F | // Halfwidth Katakana
            0x3400..=0x4DBF | // CJK Unified Ideographs Extension A
            0x4E00..=0x9FFF   // CJK Unified Ideographs
        )
    })
}

pub fn strip_word_tags(body: &str) -> String {
    static RE_WORD_TS: OnceLock<Regex> = OnceLock::new();
    let re = RE_WORD_TS
        .get_or_init(|| Regex::new(r"<\d+:\d+(?:\.\d+)?>").expect("valid regex"));
    re.replace_all(body, "").trim().to_string()
}

fn extract_lrc_plain_text(raw_line: &str) -> Option<String> {
    static RE_LEADING_TS: OnceLock<Regex> = OnceLock::new();
    let re_ts = RE_LEADING_TS
        .get_or_init(|| Regex::new(r"^(?:\[\d+:\d+(?:\.\d+)?\]\s*)+").expect("valid regex"));
    let line = raw_line.trim_end_matches('\r');
    if line.is_empty() || line.starts_with('#') {
        return None;
    }
    let m = re_ts.find(line)?;
    let plain = strip_word_tags(&line[m.end()..]);
    if plain.is_empty() {
        None
    } else {
        Some(plain)
    }
}

fn extract_lrc_timestamp(raw_line: &str) -> Option<f64> {
    static RE_TS: OnceLock<Regex> = OnceLock::new();
    let re = RE_TS.get_or_init(|| Regex::new(r"^\[(\d+):(\d+(?:\.\d+)?)\]").expect("valid regex"));
    let caps = re.captures(raw_line.trim_end_matches('\r'))?;
    let mins: f64 = caps.get(1)?.as_str().parse().ok()?;
    let secs: f64 = caps.get(2)?.as_str().parse().ok()?;
    Some(mins * 60.0 + secs)
}

pub fn apply_romaji_map_to_lrc(lrc: &str, romaji_map: &HashMap<String, String>) -> String {
    let mut out = String::with_capacity(lrc.len() + lrc.len() / 2);
    for raw_line in lrc.lines() {
        let line = raw_line.trim_end_matches('\r');
        out.push_str(line);
        out.push('\n');
        if let Some(plain) = extract_lrc_plain_text(line) {
            if let Some(romaji) = romaji_map.get(&plain) {
                let r = romaji.trim();
                if !r.is_empty() {
                    out.push_str("# romaji: ");
                    out.push_str(r);
                    out.push('\n');
                }
            }
        }
    }
    out
}

pub fn sanitize_single_line_translation(s: &str) -> String {
    let normalized = s.replace("\r\n", " ").replace(['\n', '\r'], " ");
    normalized.split_whitespace().collect::<Vec<_>>().join(" ")
}

pub fn normalize_llm_batch_translations(orig_lines: &[String], raw: Vec<String>) -> Vec<String> {
    if orig_lines.len() > 1 && raw.len() == orig_lines.len() {
        let first = raw[0].trim();
        if !first.is_empty() && raw.iter().all(|r| r.trim() == first) {
            let split: Vec<&str> = first
                .lines()
                .map(str::trim)
                .filter(|l| !l.is_empty())
                .collect();
            if split.len() == orig_lines.len() {
                return split
                    .into_iter()
                    .map(sanitize_single_line_translation)
                    .collect();
            }
        }
    }
    raw.into_iter()
        .map(|s| sanitize_single_line_translation(&s))
        .collect()
}

pub fn extract_lrc_entries(lrc: &str) -> Vec<LrcVerseEntry> {
    let mut entries: Vec<LrcVerseEntry> = Vec::new();
    for raw_line in lrc.lines() {
        let line = raw_line.trim_end_matches('\r');
        if let Some(rom) = line.strip_prefix("# romaji: ") {
            if let Some(last) = entries.last_mut() {
                last.romaji = rom.trim().to_string();
            }
            continue;
        }
        if let Some(tr) = line.strip_prefix("# tr: ") {
            if let Some(last) = entries.last_mut() {
                last.translation = sanitize_single_line_translation(tr);
            }
            continue;
        }
        if line.starts_with('#') {
            continue;
        }
        if let Some(plain) = extract_lrc_plain_text(line) {
            let ts = extract_lrc_timestamp(line).unwrap_or(0.0);
            let idx = entries.len();
            entries.push(LrcVerseEntry {
                index: idx,
                time: ts,
                text: plain,
                romaji: String::new(),
                translation: String::new(),
            });
        }
    }
    entries
}

pub fn apply_translation_map_to_lrc(lrc: &str, tr_map: &HashMap<String, String>) -> String {
    fn emit_tr(out: &mut String, pending: &mut Option<String>, tr_map: &HashMap<String, String>) {
        if let Some(plain) = pending.take() {
            if let Some(tr) = tr_map.get(&plain) {
                let t = sanitize_single_line_translation(tr);
                if !t.is_empty() && !t.eq_ignore_ascii_case(plain.trim()) {
                    out.push_str("# tr: ");
                    out.push_str(&t);
                    out.push('\n');
                }
            }
        }
    }

    let mut out = String::with_capacity(lrc.len() + lrc.len() / 2);
    let mut pending_plain: Option<String> = None;

    for raw_line in lrc.lines() {
        let line = raw_line.trim_end_matches('\r');
        if line.starts_with("# tr: ") {
            continue;
        }
        if line.starts_with("# romaji: ") {
            out.push_str(line);
            out.push('\n');
            emit_tr(&mut out, &mut pending_plain, tr_map);
            continue;
        }
        if let Some(plain) = extract_lrc_plain_text(line) {
            emit_tr(&mut out, &mut pending_plain, tr_map);
            out.push_str(line);
            out.push('\n');
            pending_plain = Some(plain);
            continue;
        }
        emit_tr(&mut out, &mut pending_plain, tr_map);
        out.push_str(line);
        out.push('\n');
    }
    emit_tr(&mut out, &mut pending_plain, tr_map);
    out
}

pub fn normalize_lrc(raw: &str) -> (String, usize, bool) {
    static RE_TS: OnceLock<Regex> = OnceLock::new();
    static RE_WORD_TS: OnceLock<Regex> = OnceLock::new();
    static RE_WS: OnceLock<Regex> = OnceLock::new();

    let re_ts =
        RE_TS.get_or_init(|| Regex::new(r"\[(\d+):(\d+(?:\.\d+)?)\]").expect("valid regex"));
    let re_word_ts =
        RE_WORD_TS.get_or_init(|| Regex::new(r"<\d+:\d+(?:\.\d+)?>").expect("valid regex"));
    let re_ws = RE_WS.get_or_init(|| Regex::new(r"\s+").expect("valid regex"));

    let mut lines: Vec<(f64, String)> = Vec::new();
    let mut any_word_sync = false;
    let normalized_raw = normalize_cjk_compat(raw);

    for line in normalized_raw.lines() {
        let mut timestamps = Vec::new();
        let mut last_end = 0usize;
        for m in re_ts.captures_iter(line) {
            let full = m.get(0).unwrap();
            if full.start() != last_end && !line[last_end..full.start()].trim().is_empty() {
                break;
            }
            if let (Ok(mins), Ok(secs)) = (m[1].parse::<f64>(), m[2].parse::<f64>()) {
                timestamps.push(mins * 60.0 + secs);
                last_end = full.end();
            }
        }
        if timestamps.is_empty() {
            continue;
        }
        let body_raw = line[last_end..].trim();
        if re_word_ts.is_match(body_raw) {
            // Preserve inline word-sync tags verbatim; normalize runs of spaces outside tags
            let stripped = re_word_ts.replace_all(body_raw, "");
            if stripped.trim().is_empty() {
                continue;
            }
            any_word_sync = true;
            for ts in timestamps {
                lines.push((ts, body_raw.to_string()));
            }
        } else {
            let cleaned = re_ws.replace_all(body_raw, " ").trim().to_string();
            if cleaned.is_empty() {
                continue;
            }
            for ts in timestamps {
                lines.push((ts, cleaned.clone()));
            }
        }
    }

    lines.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap_or(std::cmp::Ordering::Equal));
    let count = lines.len();
    let mut out = String::new();
    for (ts, text) in lines {
        out.push_str(&format_timestamp(ts));
        out.push_str(&text);
        out.push('\n');
    }
    (out, count, any_word_sync)
}

fn plain_to_estimated_lrc(plain: &str, duration_sec: f64) -> (String, usize) {
    let normalized = normalize_cjk_compat(plain);
    let lines: Vec<&str> = normalized
        .lines()
        .map(str::trim)
        .filter(|l| !l.is_empty())
        .collect();
    if lines.is_empty() {
        return (String::new(), 0);
    }
    let dur = if duration_sec > 10.0 {
        duration_sec
    } else {
        180.0
    };
    let start = dur * 0.05;
    let end = dur * 0.92;
    let step = if lines.len() > 1 {
        (end - start) / ((lines.len() - 1) as f64)
    } else {
        0.0
    };

    let mut out = String::new();
    for (i, line) in lines.iter().enumerate() {
        out.push_str(&format_timestamp(start + step * (i as f64)));
        out.push_str(line);
        out.push('\n');
    }
    (out, lines.len())
}

pub fn clean_title(title: &str) -> String {
    static RE_PARENS: OnceLock<Regex> = OnceLock::new();
    static RE_DASH: OnceLock<Regex> = OnceLock::new();

    let re_parens = RE_PARENS.get_or_init(|| {
        Regex::new(
            r"(?i)\s*[\(\[][^\)\]]*(remaster|deluxe|edition|version|mono|stereo|live|bonus|feat\.?|ft\.?|acoustic|radio edit|anniversary)[^\)\]]*[\)\]]",
        )
        .expect("valid regex")
    });
    let re_dash = RE_DASH.get_or_init(|| {
        Regex::new(
            r"(?i)\s+[-–]\s+.*(remaster|deluxe|edition|version|mono|stereo|live|bonus|anniversary|radio edit|single).*$",
        )
        .expect("valid regex")
    });

    let step1 = re_parens.replace_all(title, "");
    let step2 = re_dash.replace_all(&step1, "");
    step2.trim().to_string()
}

pub fn clean_artist(artist: &str) -> String {
    static RE_FEAT: OnceLock<Regex> = OnceLock::new();
    let re_feat = RE_FEAT.get_or_init(|| {
        Regex::new(r"(?i)\s*(,|&|feat\.?|ft\.?|with)\s+.*$").expect("valid regex")
    });
    re_feat.replace(artist, "").trim().to_string()
}

fn build_translation_batches(
    ordered: &[String],
    chunk_size: usize,
    ctx_radius: usize,
) -> Vec<(Vec<String>, Vec<String>)> {
    if ordered.is_empty() || chunk_size == 0 {
        return Vec::new();
    }
    let mut batches = Vec::new();
    let mut start = 0;
    while start < ordered.len() {
        let end = (start + chunk_size).min(ordered.len());
        let lines = ordered[start..end].to_vec();
        let ctx_before_start = start.saturating_sub(ctx_radius);
        let ctx_after_end = (end + ctx_radius).min(ordered.len());
        let mut ctx = Vec::with_capacity((start - ctx_before_start) + (ctx_after_end - end));
        for s in &ordered[ctx_before_start..start] {
            ctx.push(s.clone());
        }
        for s in &ordered[end..ctx_after_end] {
            ctx.push(s.clone());
        }
        batches.push((lines, ctx));
        start = end;
    }
    batches
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ttml_emits_word_and_syllable_enhanced_lrc() {
        let sample = r#"
        <tt>
          <head><metadata><p begin="0:01.000">IGNORED</p></metadata></head>
          <body dur="1:20.000">
            <div>
              <p begin="0:00.300" end="0:03.092"><span begin="0:00.300" end="0:00.725">Is</span> <span begin="0:00.725" end="0:01.120">this</span> <span begin="0:01.120" end="0:01.575">re</span><span begin="0:01.575" end="0:02.390">al</span> <span ttm:role="x-bg">echo</span> <span begin="0:02.390" end="0:03.092">life&#39;s?</span></p>
              <p begin="1:02:03.456" end="1:02:05.000">Later line</p>
            </div>
          </body>
        </tt>"#;
        let (lrc, count, word_synced) = parse_ttml_to_lrc(sample);
        assert_eq!(count, 2);
        assert!(word_synced);
        assert_eq!(
            lrc,
            "[00:00.30]<00:00.30>Is <00:00.73>this <00:01.12>re<00:01.58>al <00:02.39>life's?<00:03.09>\n[62:03.46]Later line<62:05.00>\n"
        );
    }

    #[test]
    fn lrclib_lyricsfile_parses_real_yaml_words() {
        let sample = "\
version: '1.0'
metadata:
  title: Cremalleras
lines:
- text: Hoy no te voy a molestar
  start_ms: 12670
  end_ms: 17970
  words:
  - text: 'Hoy '
    start_ms: 12670
  - text: 'no '
    start_ms: 13557
  - text: 'te '
    start_ms: 14214
  - text: 'voy '
    start_ms: 14882
  - text: 'a '
    start_ms: 15758
  - text: molestar
    start_ms: 16207
- text: Si tu eres culpable yo más
  start_ms: 25030
  end_ms: 28210
  words:
  - text: 'Si '
    start_ms: 25030
  - text: 'yo '
    start_ms: 26710
  - text: más
    start_ms: 28180
";
        let (lrc, count) = parse_lrclib_lyricsfile(sample);
        assert_eq!(count, 2);
        assert_eq!(
            lrc,
            "[00:12.67]<00:12.67>Hoy <00:13.56>no <00:14.21>te <00:14.88>voy <00:15.76>a <00:16.21>molestar<00:17.97>\n[00:25.03]<00:25.03>Si <00:26.71>yo <00:28.18>más<00:28.21>\n"
        );
    }

    #[test]
    fn normalize_lrc_preserves_inline_word_tags() {
        let sample = "[ti:Test]\n[00:12.34]<00:12.34>Hello <00:12.80>world<00:13.50>\n[00:05.10]First   line\n";
        let (lrc, count, word_synced) = normalize_lrc(sample);
        assert_eq!(count, 2);
        assert!(word_synced);
        assert_eq!(
            lrc,
            "[00:05.10]First line\n[00:12.34]<00:12.34>Hello <00:12.80>world<00:13.50>\n"
        );
    }

    #[test]
    fn clean_title_strips_remaster_suffixes() {
        assert_eq!(
            clean_title("Bohemian Rhapsody - Remastered 2011"),
            "Bohemian Rhapsody"
        );
        assert_eq!(
            clean_title("Song Name (2009 Remaster) (feat. Someone)"),
            "Song Name"
        );
        assert_eq!(clean_title("Rosas"), "Rosas");
    }

    #[test]
    fn ttml_japanese_word_sync_normalizes_kangxi_radicals() {
        let sample = "<tt><body><p begin=\"0:08.328\" end=\"0:14.359\"><span begin=\"0:08.328\" end=\"0:08.733\">\u{2F06}</span><span begin=\"0:08.733\" end=\"0:09.062\">\u{2F08}</span><span begin=\"0:09.062\" end=\"0:09.381\">\u{2F00}</span><span begin=\"0:09.381\" end=\"0:09.617\">\u{2F94}</span></p></body></tt>";
        let (lrc, count, word_synced) = parse_ttml_to_lrc(sample);
        assert_eq!(count, 1);
        assert!(word_synced);
        assert_eq!(
            lrc,
            "[00:08.33]<00:08.33>二<00:08.73>人<00:09.06>一<00:09.38>言<00:09.62>\n"
        );
    }

    #[test]
    fn lrclib_japanese_yaml_no_spurious_spaces() {
        let sample = "\
lines:
- text: 夜に駆ける
  start_ms: 1000
  end_ms: 3500
  words:
  - text: 夜
    start_ms: 1000
  - text: に
    start_ms: 1500
  - text: 駆
    start_ms: 2000
  - text: ける
    start_ms: 2500
";
        let (lrc, count) = parse_lrclib_lyricsfile(sample);
        assert_eq!(count, 1);
        assert_eq!(
            lrc,
            "[00:01.00]<00:01.00>夜<00:01.50>に<00:02.00>駆<00:02.50>ける<00:03.50>\n"
        );
    }

    #[test]
    fn contains_japanese_detects_kana_kanji_and_ignores_latin() {
        assert!(contains_japanese("悲しみがとまらない"));
        assert!(contains_japanese("カメラ"));
        assert!(contains_japanese("都会はきらめく passion fruit"));
        assert!(contains_japanese("ｶﾀｶﾅ"));
        assert!(!contains_japanese("I Can't Stop The Loneliness"));
        assert!(!contains_japanese("Canción en español"));
        assert!(!contains_japanese(""));
    }

    #[test]
    fn apply_romaji_map_inserts_comment_after_japanese_and_enhanced_lrc_lines() {
        let lrc = "\
[00:05.00]I Can't Stop The Loneliness
[00:10.50]<00:10.50>悲しみが<00:11.80>とまらない<00:13.20>
[00:15.00]都会はきらめく passion fruit
";
        let mut map = HashMap::new();
        map.insert("悲しみがとまらない".to_string(), "kanashimi ga tomaranai".to_string());
        map.insert("都会はきらめく passion fruit".to_string(), "tokai wa kirameku passion fruit".to_string());

        let out = apply_romaji_map_to_lrc(lrc, &map);
        assert_eq!(
            out,
            "\
[00:05.00]I Can't Stop The Loneliness
[00:10.50]<00:10.50>悲しみが<00:11.80>とまらない<00:13.20>
# romaji: kanashimi ga tomaranai
[00:15.00]都会はきらめく passion fruit
# romaji: tokai wa kirameku passion fruit
"
        );
    }

    #[test]
    fn apply_translation_map_inserts_tr_after_romaji_and_is_idempotent() {
        let lrc = "\
[00:05.00]I Can't Stop The Loneliness
[00:10.50]<00:10.50>悲しみが<00:11.80>とまらない<00:13.20>
# romaji: kanashimi ga tomaranai
[00:15.00]Same Line
";
        let mut tr = HashMap::new();
        tr.insert(
            "I Can't Stop The Loneliness".to_string(),
            "No puedo detener la soledad".to_string(),
        );
        tr.insert(
            "悲しみがとまらない".to_string(),
            "La tristeza no se detiene".to_string(),
        );
        tr.insert("Same Line".to_string(), "same line".to_string());

        let expected = "\
[00:05.00]I Can't Stop The Loneliness
# tr: No puedo detener la soledad
[00:10.50]<00:10.50>悲しみが<00:11.80>とまらない<00:13.20>
# romaji: kanashimi ga tomaranai
# tr: La tristeza no se detiene
[00:15.00]Same Line
";
        let pass1 = apply_translation_map_to_lrc(lrc, &tr);
        assert_eq!(pass1, expected);
        let pass2 = apply_translation_map_to_lrc(&pass1, &tr);
        assert_eq!(pass2, expected);
    }

    #[test]
    fn build_translation_batches_preserves_order_and_neighbor_context() {
        let ordered: Vec<String> = (1..=8).map(|i| format!("L{i}")).collect();
        let batches = build_translation_batches(&ordered, 5, 2);
        assert_eq!(batches.len(), 2);
        assert_eq!(batches[0].0, vec!["L1", "L2", "L3", "L4", "L5"]);
        assert_eq!(batches[0].1, vec!["L6", "L7"]);
        assert_eq!(batches[1].0, vec!["L6", "L7", "L8"]);
        assert_eq!(batches[1].1, vec!["L4", "L5"]);

        let small: Vec<String> = vec!["A".into(), "B".into()];
        let single = build_translation_batches(&small, 5, 2);
        assert_eq!(single.len(), 1);
        assert_eq!(single[0].0, vec!["A", "B"]);
        assert!(single[0].1.is_empty());
    }

    #[test]
    fn normalize_llm_batch_splits_duplicated_multiline_block() {
        let orig: Vec<String> = (1..=5).map(|i| format!("orig-{i}")).collect();
        let dup = "Linea uno\nLinea dos\n\nLinea tres\r\nLinea cuatro\nLinea cinco".to_string();
        let raw = vec![dup.clone(), dup.clone(), dup.clone(), dup.clone(), dup];
        let fixed = normalize_llm_batch_translations(&orig, raw);
        assert_eq!(
            fixed,
            vec![
                "Linea uno",
                "Linea dos",
                "Linea tres",
                "Linea cuatro",
                "Linea cinco"
            ]
        );

        let mixed = normalize_llm_batch_translations(
            &["a".into(), "b".into()],
            vec!["uno\ndos".into(), "tres".into()],
        );
        assert_eq!(mixed, vec!["uno dos", "tres"]);
    }

    #[test]
    fn apply_translation_map_sanitizes_newlines() {
        let lrc = "[00:05.00]幸せについて\n# romaji: shiawase ni tsuite\n";
        let mut tr = HashMap::new();
        tr.insert(
            "幸せについて".to_string(),
            "Sobre la\nfelicidad\r\n  querida  ".to_string(),
        );
        let out = apply_translation_map_to_lrc(lrc, &tr);
        assert_eq!(
            out,
            "[00:05.00]幸せについて\n# romaji: shiawase ni tsuite\n# tr: Sobre la felicidad querida\n"
        );
    }

    #[test]
    fn override_store_roundtrip_and_apply() {
        let path = PathBuf::from(format!(
            "/tmp/cdplayer_test_tr_overrides_{}.json",
            std::process::id()
        ));
        let _ = fs::remove_file(&path);
        let mut map = HashMap::new();
        map.insert(
            tr_override_key("maaya|shiawase", "幸せについて"),
            "La felicidad, esa sensación".to_string(),
        );
        map.insert(
            tr_override_key("maaya|shiawase", "二行目"),
            String::new(),
        );
        save_tr_overrides(&path, &map).expect("save overrides");
        let loaded = load_tr_overrides(&path);
        assert_eq!(loaded, map);

        let lrc = "[00:05.00]幸せについて\n# tr: Mal traducido\n[00:10.00]二行目\n# tr: Borrar esto\n";
        let entries = extract_lrc_entries(lrc);
        assert_eq!(entries.len(), 2);
        let mut tr_map = HashMap::new();
        let prefix = "maaya|shiawase||";
        for (k, v) in &loaded {
            if let Some(orig) = k.strip_prefix(prefix) {
                if !v.is_empty() {
                    tr_map.insert(orig.to_string(), v.clone());
                }
            }
        }
        let applied = apply_translation_map_to_lrc(lrc, &tr_map);
        assert_eq!(
            applied,
            "[00:05.00]幸せについて\n# tr: La felicidad, esa sensación\n[00:10.00]二行目\n"
        );
        let _ = fs::remove_file(&path);
    }
}
