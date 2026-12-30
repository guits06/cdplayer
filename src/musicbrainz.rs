use serde::{Deserialize, Serialize};
use std::collections::HashMap;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct MbTrackInfo {
    pub track: i32,
    pub title: String,
    pub artist: String,
    pub duration: i32,
    pub formatted_duration: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct MbReleaseInfo {
    pub id: String,
    pub title: String,
    pub artist: String,
    pub year: String,
    pub cover_url: String,
    pub disc_number: i32,
    pub disc_total: i32,
    pub duration_diff: i32,
    pub tracks: Vec<MbTrackInfo>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct MusicBrainzResponse {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    pub releases: Vec<MbReleaseInfo>,
}

// Internal deserialization structures for MusicBrainz API
#[derive(Deserialize)]
struct RawMbRecording {
    title: Option<String>,
    length: Option<u64>,
    #[serde(rename = "artist-credit")]
    artist_credit: Option<Vec<RawArtistCredit>>,
}

#[derive(Deserialize)]
struct RawArtistCredit {
    name: Option<String>,
    artist: Option<RawArtist>,
}

#[derive(Deserialize)]
struct RawArtist {
    name: Option<String>,
}

#[derive(Deserialize)]
struct RawMbTrack {
    number: Option<String>,
    title: Option<String>,
    length: Option<u64>,
    recording: Option<RawMbRecording>,
}

#[derive(Deserialize)]
struct RawMbMedium {
    position: Option<i32>,
    tracks: Option<Vec<RawMbTrack>>,
}

#[derive(Deserialize)]
struct RawMbReleaseGroup {
    id: Option<String>,
    #[serde(rename = "first-release-date")]
    first_release_date: Option<String>,
}

pub fn extract_year_4(raw: Option<&str>) -> String {
    let Some(s) = raw.map(str::trim) else {
        return String::new();
    };
    let mut chars = s.chars();
    let mut out = String::with_capacity(4);
    for _ in 0..4 {
        match chars.next() {
            Some(c) if c.is_ascii_digit() => out.push(c),
            _ => return String::new(),
        }
    }
    out
}

#[derive(Deserialize)]
struct RawMbCoverArtArchive {
    front: Option<bool>,
}

#[derive(Deserialize)]
struct RawMbRelease {
    id: Option<String>,
    title: Option<String>,
    date: Option<String>,
    #[serde(rename = "artist-credit")]
    artist_credit: Option<Vec<RawArtistCredit>>,
    #[serde(rename = "release-group")]
    release_group: Option<RawMbReleaseGroup>,
    #[serde(rename = "cover-art-archive")]
    cover_art_archive: Option<RawMbCoverArtArchive>,
    media: Option<Vec<RawMbMedium>>,
}

#[derive(Deserialize)]
struct RawMbRoot {
    releases: Option<Vec<RawMbRelease>>,
}

pub async fn query_musicbrainz(
    offsets: &[(i32, i32)],
    leadout: i32,
    actual_durations: &HashMap<i32, i32>,
) -> MusicBrainzResponse {
    if offsets.is_empty() {
        return MusicBrainzResponse {
            error: Some("No hay datos TOC en memoria. Escanea el CD primero.".to_string()),
            releases: Vec::new(),
        };
    }

    let first_track = offsets[0].0;
    let last_track = offsets[offsets.len() - 1].0;
    let expected_track_count = offsets.len();

    let mb_offsets: Vec<String> = offsets.iter().map(|o| (o.1 + 150).to_string()).collect();
    let mb_leadout = if leadout > 0 {
        leadout + 150
    } else {
        offsets[offsets.len() - 1].1 + 150 + 300
    };

    let toc_str = format!(
        "{}+{}+{}+{}",
        first_track,
        last_track,
        mb_leadout,
        mb_offsets.join("+")
    );
    let url = format!(
        "https://musicbrainz.org/ws/2/discid/-?toc={}&fmt=json&inc=artist-credits+recordings+release-groups",
        urlencoding::encode(&toc_str)
    );

    let client = reqwest::Client::builder()
        .user_agent("RpiCdPlayer/1.0 (https://github.com/guillewan2/cdplayer)")
        .timeout(std::time::Duration::from_secs(12))
        .build();

    let client = match client {
        Ok(c) => c,
        Err(e) => {
            return MusicBrainzResponse {
                error: Some(format!("Error inicializando cliente HTTP: {}", e)),
                releases: Vec::new(),
            }
        }
    };

    let mut last_err = String::new();
    for attempt in 0..2 {
        if attempt > 0 {
            tokio::time::sleep(std::time::Duration::from_millis(1200)).await;
        }

        match client
            .get(&url)
            .header("Accept", "application/json")
            .send()
            .await
        {
            Ok(resp) => {
                if resp.status().is_success() {
                    match resp.json::<RawMbRoot>().await {
                        Ok(data) => {
                            let releases_raw = data.releases.unwrap_or_default();
                            if releases_raw.is_empty() {
                                return MusicBrainzResponse {
                                    error: Some("No se encontró el disco en MusicBrainz.".to_string()),
                                    releases: Vec::new(),
                                };
                            }

                            let mut results = Vec::new();
                            for rel in releases_raw {
                                let rel_id = rel.id.unwrap_or_default();
                                let title = rel.title.unwrap_or_else(|| "Desconocido".to_string());
                                let mut date_year = extract_year_4(rel.date.as_deref());
                                if date_year.is_empty() {
                                    date_year = extract_year_4(
                                        rel.release_group
                                            .as_ref()
                                            .and_then(|g| g.first_release_date.as_deref()),
                                    );
                                }

                                let mut artist = String::new();
                                if let Some(ac) = rel.artist_credit.as_ref() {
                                    if let Some(first_ac) = ac.first() {
                                        artist = first_ac
                                            .name
                                            .clone()
                                            .or_else(|| {
                                                first_ac.artist.as_ref().and_then(|a| a.name.clone())
                                            })
                                            .unwrap_or_default();
                                    }
                                }

                                let all_media = rel.media.unwrap_or_default();
                                let disc_total = all_media.len() as i32;

                                let mut matched_medium: Option<RawMbMedium> = None;
                                let mut disc_number = 1;

                                for medium in &all_media {
                                    if let Some(ref m_tracks) = medium.tracks {
                                        if m_tracks.len() == expected_track_count {
                                            matched_medium = Some(medium.clone());
                                            disc_number = medium.position.unwrap_or(1);
                                            break;
                                        }
                                    }
                                }
                                if matched_medium.is_none() {
                                    for medium in &all_media {
                                        if medium.tracks.is_some() {
                                            matched_medium = Some(medium.clone());
                                            disc_number = medium.position.unwrap_or(1);
                                            break;
                                        }
                                    }
                                }

                                let mut track_list = Vec::new();
                                let mut duration_diff = 0;

                                if let Some(medium) = matched_medium {
                                    let m_tracks = medium.tracks.unwrap_or_default();
                                    if m_tracks.len() != expected_track_count {
                                        duration_diff += 5000
                                            * (m_tracks.len() as i32 - expected_track_count as i32)
                                                .abs();
                                    }

                                    for tr in m_tracks {
                                        let tn_int = tr
                                            .number
                                            .as_ref()
                                            .and_then(|n| n.parse::<i32>().ok())
                                            .unwrap_or((track_list.len() + 1) as i32);

                                        let rec = tr.recording.as_ref();
                                        let tr_title = rec
                                            .and_then(|r| r.title.clone())
                                            .or(tr.title.clone())
                                            .unwrap_or_else(|| format!("Pista {}", tn_int));

                                        let mut tr_artist = String::new();
                                        if let Some(r) = rec {
                                            if let Some(r_ac) = r.artist_credit.as_ref() {
                                                if let Some(first_r_ac) = r_ac.first() {
                                                    tr_artist = first_r_ac
                                                        .name
                                                        .clone()
                                                        .or_else(|| {
                                                            first_r_ac
                                                                .artist
                                                                .as_ref()
                                                                .and_then(|a| a.name.clone())
                                                        })
                                                        .unwrap_or_default();
                                                }
                                            }
                                        }

                                        let tr_len_ms = rec
                                            .and_then(|r| r.length)
                                            .or(tr.length)
                                            .unwrap_or(0);
                                        let tr_dur = (tr_len_ms / 1000) as i32;

                                        if let Some(&actual_dur) = actual_durations.get(&tn_int) {
                                            if tr_dur > 0 {
                                                duration_diff += (actual_dur - tr_dur).abs();
                                            } else {
                                                duration_diff += 30;
                                            }
                                        } else {
                                            duration_diff += 30;
                                        }

                                        let mins = tr_dur / 60;
                                        let secs = tr_dur % 60;

                                        track_list.push(MbTrackInfo {
                                            track: tn_int,
                                            title: tr_title,
                                            artist: if tr_artist != artist {
                                                tr_artist
                                            } else {
                                                String::new()
                                            },
                                            duration: tr_dur,
                                            formatted_duration: format!("{:02}:{:02}", mins, secs),
                                        });
                                    }
                                } else {
                                    duration_diff = 99999;
                                }

                                let has_rel_front = rel
                                    .cover_art_archive
                                    .as_ref()
                                    .and_then(|c| c.front)
                                    .unwrap_or(false);
                                let rg_id = rel
                                    .release_group
                                    .as_ref()
                                    .and_then(|g| g.id.as_deref())
                                    .unwrap_or("");
                                let cover_url = if has_rel_front && !rel_id.is_empty() {
                                    format!("https://coverartarchive.org/release/{}/front-250", rel_id)
                                } else if !rg_id.is_empty() {
                                    format!(
                                        "https://coverartarchive.org/release-group/{}/front-250",
                                        rg_id
                                    )
                                } else if !rel_id.is_empty() {
                                    format!("https://coverartarchive.org/release/{}/front-250", rel_id)
                                } else {
                                    String::new()
                                };

                                results.push(MbReleaseInfo {
                                    id: rel_id,
                                    title,
                                    artist,
                                    year: date_year,
                                    cover_url,
                                    disc_number,
                                    disc_total,
                                    duration_diff,
                                    tracks: track_list,
                                });
                            }

                            results.sort_by_key(|r| r.duration_diff);
                            if results.len() > 10 {
                                results.truncate(10);
                            }

                            return MusicBrainzResponse {
                                error: None,
                                releases: results,
                            };
                        }
                        Err(e) => last_err = format!("Error parseando JSON de MusicBrainz: {}", e),
                    }
                } else {
                    last_err = format!("MusicBrainz status {}", resp.status());
                }
            }
            Err(e) => last_err = format!("Error consultando MusicBrainz: {}", e),
        }
    }

    MusicBrainzResponse {
        error: Some(last_err),
        releases: Vec::new(),
    }
}

#[derive(Deserialize)]
struct DeezerArtist {
    name: Option<String>,
}

#[derive(Deserialize)]
struct DeezerAlbum {
    id: Option<u64>,
    title: Option<String>,
    cover_big: Option<String>,
    cover_xl: Option<String>,
    cover_medium: Option<String>,
    artist: Option<DeezerArtist>,
}

#[derive(Deserialize)]
struct DeezerGenre {
    name: Option<String>,
}

#[derive(Deserialize)]
struct DeezerGenres {
    data: Option<Vec<DeezerGenre>>,
}

#[derive(Deserialize)]
struct DeezerAlbumDetail {
    release_date: Option<String>,
    genres: Option<DeezerGenres>,
}

#[derive(Deserialize)]
struct DeezerAlbumSearchResp {
    data: Option<Vec<DeezerAlbum>>,
}

#[derive(Deserialize)]
struct DeezerTrack {
    title: Option<String>,
    artist: Option<DeezerArtist>,
    album: Option<DeezerAlbum>,
}

#[derive(Deserialize)]
struct DeezerTrackSearchResp {
    data: Option<Vec<DeezerTrack>>,
}

#[derive(Deserialize)]
struct ItunesItem {
    #[serde(rename = "artistName")]
    artist_name: Option<String>,
    #[serde(rename = "collectionName")]
    collection_name: Option<String>,
    #[serde(rename = "trackName")]
    track_name: Option<String>,
    #[serde(rename = "artworkUrl100")]
    artwork_url_100: Option<String>,
    #[serde(rename = "releaseDate")]
    release_date: Option<String>,
    #[serde(rename = "primaryGenreName")]
    primary_genre_name: Option<String>,
}

#[derive(Debug, Clone, Default)]
pub struct AlbumEnrichment {
    pub cover_url: String,
    pub year: String,
    pub genre: String,
}

#[derive(Deserialize)]
struct ItunesSearchResp {
    results: Option<Vec<ItunesItem>>,
}

fn is_noise_tag(tag_inner: &str) -> bool {
    let lower = tag_inner.trim().to_ascii_lowercase();
    const KEYWORDS: &[&str] = &[
        "remaster",
        "official",
        "audio",
        "lyric",
        "video",
        "feat.",
        "feat ",
        "ft.",
        "ft ",
        "mv",
        "hd",
        "4k",
        "explicit",
        "clean",
        "bonus",
        "deluxe",
        "edition",
        "version",
        "visualizer",
    ];
    KEYWORDS.iter().any(|kw| lower.contains(kw))
}

pub fn clean_cover_query(s: &str) -> String {
    let mut out = s.trim().to_string();
    loop {
        let trimmed = out.trim();
        let lower = trimmed.to_ascii_lowercase();
        if lower.ends_with(" - topic") && trimmed.len() > 8 {
            out = trimmed[..trimmed.len() - 8].trim().to_string();
            continue;
        }
        if trimmed.ends_with(']') {
            if let Some(open) = trimmed.rfind('[') {
                if open > 0 {
                    out = trimmed[..open].trim().to_string();
                    continue;
                }
            }
        }
        if trimmed.ends_with(')') {
            if let Some(open) = trimmed.rfind('(') {
                if open > 0 && is_noise_tag(&trimmed[open + 1..trimmed.len() - 1]) {
                    out = trimmed[..open].trim().to_string();
                    continue;
                }
            }
        }
        out = trimmed.to_string();
        break;
    }
    out
}

pub fn norm_cover_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut prev_space = true;
    for ch in s.chars() {
        let mapped = match ch {
            '!' | '?' | '-' | '\'' | '"' | '.' | ',' | ':' | ';' | '(' | ')' | '[' | ']' | '/'
            | '&' | '_' => ' ',
            other => other,
        };
        if mapped.is_whitespace() {
            if !prev_space {
                out.push(' ');
                prev_space = true;
            }
        } else {
            for lc in mapped.to_lowercase() {
                out.push(lc);
            }
            prev_space = false;
        }
    }
    out.trim().to_string()
}

fn score_pair(want: &str, cand: &str) -> i32 {
    if want.is_empty() || cand.is_empty() {
        return 0;
    }
    if want == cand {
        return 60;
    }
    if want.chars().count() >= 2
        && cand.chars().count() >= 2
        && (cand.contains(want) || want.contains(cand))
    {
        return 35;
    }
    0
}

pub fn score_cover_match(
    want_artist: &str,
    want_album: &str,
    want_track: &str,
    cand_artist: &str,
    cand_album: &str,
    cand_track: &str,
) -> i32 {
    let wa = norm_cover_str(want_artist);
    let wb = norm_cover_str(want_album);
    let wt = norm_cover_str(want_track);
    let ca = norm_cover_str(cand_artist);
    let cb = norm_cover_str(cand_album);
    let ct = norm_cover_str(cand_track);

    score_pair(&wa, &ca) + score_pair(&wb, &cb) + score_pair(&wt, &ct)
}

pub fn itunes_artwork_to_size(url: &str, compact: bool) -> String {
    let target = if compact { "250x250bb" } else { "500x500bb" };
    for pat in ["100x100bb", "60x60bb", "30x30bb"] {
        if url.contains(pat) {
            return url.replace(pat, target);
        }
    }
    url.to_string()
}

#[cfg(test)]
pub fn itunes_artwork_to_500(url: &str) -> String {
    itunes_artwork_to_size(url, false)
}

fn pick_deezer_cover(album: &DeezerAlbum, compact: bool) -> String {
    if compact {
        album
            .cover_medium
            .as_deref()
            .filter(|s| !s.is_empty())
            .or_else(|| album.cover_big.as_deref().filter(|s| !s.is_empty()))
            .or_else(|| album.cover_xl.as_deref().filter(|s| !s.is_empty()))
            .unwrap_or_default()
            .to_string()
    } else {
        album
            .cover_big
            .as_deref()
            .filter(|s| !s.is_empty())
            .or_else(|| album.cover_xl.as_deref().filter(|s| !s.is_empty()))
            .or_else(|| album.cover_medium.as_deref().filter(|s| !s.is_empty()))
            .unwrap_or_default()
            .to_string()
    }
}

fn accept_album_candidate(want_artist: &str, want_album: &str, cand_album: &str, score: i32) -> bool {
    let wa = norm_cover_str(want_artist);
    let wb = norm_cover_str(want_album);
    let cb = norm_cover_str(cand_album);
    if !wa.is_empty() && !wb.is_empty() {
        score >= 70 || (score >= 60 && wb == cb && wb.chars().count() >= 5)
    } else if !wb.is_empty() {
        score >= 60
    } else {
        false
    }
}

fn accept_track_candidate(want_artist: &str, want_track: &str, cand_track: &str, score: i32) -> bool {
    let wa = norm_cover_str(want_artist);
    let wt = norm_cover_str(want_track);
    let ct = norm_cover_str(cand_track);
    if !wa.is_empty() && !wt.is_empty() {
        score >= 70 || (score >= 60 && wt == ct && wt.chars().count() >= 5)
    } else if !wt.is_empty() {
        score >= 60
    } else {
        false
    }
}

async fn fetch_deezer_album_detail(
    client: &reqwest::Client,
    album_id: u64,
) -> (String, String) {
    let url = format!("https://api.deezer.com/album/{}", album_id);
    let Ok(resp) = client
        .get(&url)
        .timeout(std::time::Duration::from_secs(4))
        .send()
        .await
    else {
        return (String::new(), String::new());
    };
    if !resp.status().is_success() {
        return (String::new(), String::new());
    }
    let Ok(detail) = resp.json::<DeezerAlbumDetail>().await else {
        return (String::new(), String::new());
    };
    let year = extract_year_4(detail.release_date.as_deref());
    let genre = detail
        .genres
        .and_then(|g| g.data)
        .and_then(|list| {
            list.into_iter()
                .filter_map(|item| item.name)
                .map(|n| n.trim().to_string())
                .find(|n| !n.is_empty())
        })
        .unwrap_or_default();
    (year, genre)
}

async fn try_itunes_enrichment(
    client: &reqwest::Client,
    artist_q: &str,
    album_q: &str,
    track_q: &str,
    country: Option<&str>,
    compact: bool,
) -> Option<AlbumEnrichment> {
    let (entity, term, is_album) = if !album_q.is_empty() {
        let q = if artist_q.is_empty() {
            album_q.to_string()
        } else {
            format!("{} {}", artist_q, album_q)
        };
        ("album", q, true)
    } else if !track_q.is_empty() {
        let q = if artist_q.is_empty() {
            track_q.to_string()
        } else {
            format!("{} {}", artist_q, track_q)
        };
        ("song", q, false)
    } else {
        return None;
    };

    let country_param = country
        .map(|c| format!("&country={}", urlencoding::encode(c)))
        .unwrap_or_default();
    let url = format!(
        "https://itunes.apple.com/search?entity={}&limit=6{}&term={}",
        entity,
        country_param,
        urlencoding::encode(&term)
    );

    let resp = client.get(&url).send().await.ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let body = resp.json::<ItunesSearchResp>().await.ok()?;
    let items = body.results.unwrap_or_default();

    let mut best_score = 0;
    let mut best: Option<AlbumEnrichment> = None;
    for item in items {
        let art_url = item.artwork_url_100.unwrap_or_default();
        let year = extract_year_4(item.release_date.as_deref());
        let genre = item
            .primary_genre_name
            .unwrap_or_default()
            .trim()
            .to_string();
        if art_url.is_empty() && year.is_empty() && genre.is_empty() {
            continue;
        }
        let cand_artist = item.artist_name.unwrap_or_default();
        let cand_album = item.collection_name.unwrap_or_default();
        let cand_track = item.track_name.unwrap_or_default();
        let score = if is_album {
            score_cover_match(artist_q, album_q, "", &cand_artist, &cand_album, "")
        } else {
            score_cover_match(artist_q, album_q, track_q, &cand_artist, &cand_album, &cand_track)
        };
        let accepted = if is_album {
            accept_album_candidate(artist_q, album_q, &cand_album, score)
        } else {
            accept_track_candidate(artist_q, track_q, &cand_track, score)
        };
        if accepted && score > best_score {
            best_score = score;
            best = Some(AlbumEnrichment {
                cover_url: if art_url.is_empty() {
                    String::new()
                } else {
                    itunes_artwork_to_size(&art_url, compact)
                },
                year,
                genre,
            });
        }
    }

    best
}

pub async fn resolve_album_enrichment(
    artist: &str,
    album: &str,
    track: &str,
    fallback_caa_url: &str,
) -> AlbumEnrichment {
    let mut out = AlbumEnrichment::default();
    let artist_q = clean_cover_query(artist);
    let album_q = clean_cover_query(album);
    let track_q = clean_cover_query(track);
    let mut matched_dz_album_id: Option<u64> = None;

    let client = reqwest::Client::builder()
        .user_agent("RpiCdPlayer/1.0 (https://github.com/guillewan2/cdplayer)")
        .timeout(std::time::Duration::from_secs(5))
        .build();

    if let Ok(client) = client {
        // Provider 1: Deezer Album Search
        if !album_q.is_empty() {
            let query = if artist_q.is_empty() {
                album_q.clone()
            } else {
                format!("{} {}", artist_q, album_q)
            };
            let url = format!(
                "https://api.deezer.com/search/album?limit=6&q={}",
                urlencoding::encode(&query)
            );
            if let Ok(resp) = client.get(&url).send().await {
                if resp.status().is_success() {
                    if let Ok(body) = resp.json::<DeezerAlbumSearchResp>().await {
                        let mut best_score = 0;
                        let mut best_url = String::new();
                        let mut best_id = None;
                        for cand in body.data.unwrap_or_default() {
                            let cand_url = pick_deezer_cover(&cand, false);
                            let cand_album = cand.title.unwrap_or_default();
                            let cand_artist = cand
                                .artist
                                .and_then(|a| a.name)
                                .unwrap_or_default();
                            let score = score_cover_match(
                                &artist_q,
                                &album_q,
                                "",
                                &cand_artist,
                                &cand_album,
                                "",
                            );
                            if accept_album_candidate(&artist_q, &album_q, &cand_album, score)
                                && score > best_score
                            {
                                best_score = score;
                                best_url = cand_url;
                                best_id = cand.id;
                            }
                        }
                        if !best_url.is_empty() {
                            out.cover_url = best_url;
                        }
                        matched_dz_album_id = best_id;
                    }
                }
            }
        }

        // Provider 2: Deezer Track Search (if cover still empty)
        if out.cover_url.is_empty() && !track_q.is_empty() {
            let query = if artist_q.is_empty() {
                track_q.clone()
            } else {
                format!("{} {}", artist_q, track_q)
            };
            let url = format!(
                "https://api.deezer.com/search/track?limit=6&q={}",
                urlencoding::encode(&query)
            );
            if let Ok(resp) = client.get(&url).send().await {
                if resp.status().is_success() {
                    if let Ok(body) = resp.json::<DeezerTrackSearchResp>().await {
                        let mut best_score = 0;
                        let mut best_url = String::new();
                        let mut best_id = None;
                        for cand in body.data.unwrap_or_default() {
                            let Some(alb) = cand.album.as_ref() else {
                                continue;
                            };
                            let cand_url = pick_deezer_cover(alb, false);
                            let cand_track = cand.title.unwrap_or_default();
                            let cand_artist = cand
                                .artist
                                .and_then(|a| a.name)
                                .unwrap_or_default();
                            let cand_album = alb.title.clone().unwrap_or_default();
                            let score = score_cover_match(
                                &artist_q,
                                &album_q,
                                &track_q,
                                &cand_artist,
                                &cand_album,
                                &cand_track,
                            );
                            if accept_track_candidate(&artist_q, &track_q, &cand_track, score)
                                && score > best_score
                            {
                                best_score = score;
                                best_url = cand_url;
                                best_id = alb.id;
                            }
                        }
                        if !best_url.is_empty() {
                            out.cover_url = best_url;
                        }
                        if matched_dz_album_id.is_none() {
                            matched_dz_album_id = best_id;
                        }
                    }
                }
            }
        }

        if let Some(alb_id) = matched_dz_album_id {
            let (dy, dg) = fetch_deezer_album_detail(&client, alb_id).await;
            if out.year.is_empty() && !dy.is_empty() {
                out.year = dy;
            }
            if out.genre.is_empty() && !dg.is_empty() {
                out.genre = dg;
            }
        }

        // Provider 3: iTunes Search API (fill any missing cover, year, or genre)
        if out.cover_url.is_empty() || out.year.is_empty() || out.genre.is_empty() {
            if let Some(it) =
                try_itunes_enrichment(&client, &artist_q, &album_q, &track_q, None, false).await
            {
                if out.cover_url.is_empty() && !it.cover_url.is_empty() {
                    out.cover_url = it.cover_url;
                }
                if out.year.is_empty() && !it.year.is_empty() {
                    out.year = it.year;
                }
                if out.genre.is_empty() && !it.genre.is_empty() {
                    out.genre = it.genre;
                }
            }
        }
        if out.cover_url.is_empty() || out.year.is_empty() || out.genre.is_empty() {
            if let Some(it) =
                try_itunes_enrichment(&client, &artist_q, &album_q, &track_q, Some("jp"), false)
                    .await
            {
                if out.cover_url.is_empty() && !it.cover_url.is_empty() {
                    out.cover_url = it.cover_url;
                }
                if out.year.is_empty() && !it.year.is_empty() {
                    out.year = it.year;
                }
                if out.genre.is_empty() && !it.genre.is_empty() {
                    out.genre = it.genre;
                }
            }
        }
    }

    // Provider 4: Cover Art Archive fallback
    if out.cover_url.is_empty() && !fallback_caa_url.is_empty() {
        out.cover_url = fallback_caa_url.to_string();
    }
    out
}

async fn try_itunes_cover(
    client: &reqwest::Client,
    artist_q: &str,
    album_q: &str,
    track_q: &str,
    country: Option<&str>,
    compact: bool,
) -> Option<String> {
    let (entity, term, is_album) = if !album_q.is_empty() {
        let q = if artist_q.is_empty() {
            album_q.to_string()
        } else {
            format!("{} {}", artist_q, album_q)
        };
        ("album", q, true)
    } else if !track_q.is_empty() {
        let q = if artist_q.is_empty() {
            track_q.to_string()
        } else {
            format!("{} {}", artist_q, track_q)
        };
        ("song", q, false)
    } else {
        return None;
    };

    let country_param = country
        .map(|c| format!("&country={}", urlencoding::encode(c)))
        .unwrap_or_default();
    let url = format!(
        "https://itunes.apple.com/search?entity={}&limit=6{}&term={}",
        entity,
        country_param,
        urlencoding::encode(&term)
    );

    let resp = client.get(&url).send().await.ok()?;
    if !resp.status().is_success() {
        return None;
    }
    let body = resp.json::<ItunesSearchResp>().await.ok()?;
    let items = body.results.unwrap_or_default();

    let mut best_score = 0;
    let mut best_url = String::new();
    for item in items {
        let art_url = item.artwork_url_100.unwrap_or_default();
        if art_url.is_empty() {
            continue;
        }
        let cand_artist = item.artist_name.unwrap_or_default();
        let cand_album = item.collection_name.unwrap_or_default();
        let cand_track = item.track_name.unwrap_or_default();
        let score = if is_album {
            score_cover_match(artist_q, album_q, "", &cand_artist, &cand_album, "")
        } else {
            score_cover_match(artist_q, album_q, track_q, &cand_artist, &cand_album, &cand_track)
        };
        let accepted = if is_album {
            accept_album_candidate(artist_q, album_q, &cand_album, score)
        } else {
            accept_track_candidate(artist_q, track_q, &cand_track, score)
        };
        if accepted && score > best_score {
            best_score = score;
            best_url = itunes_artwork_to_size(&art_url, compact);
        }
    }

    if best_url.is_empty() {
        None
    } else {
        Some(best_url)
    }
}

#[allow(dead_code)]
pub async fn resolve_cover_art_url(
    artist: &str,
    album: &str,
    track: &str,
    fallback_caa_url: &str,
) -> String {
    resolve_cover_art_url_sized(artist, album, track, fallback_caa_url, false).await
}

pub async fn resolve_cover_art_url_sized(
    artist: &str,
    album: &str,
    track: &str,
    fallback_caa_url: &str,
    compact: bool,
) -> String {
    let artist_q = clean_cover_query(artist);
    let album_q = clean_cover_query(album);
    let track_q = clean_cover_query(track);

    let client = reqwest::Client::builder()
        .user_agent("RpiCdPlayer/1.0 (https://github.com/guillewan2/cdplayer)")
        .timeout(std::time::Duration::from_secs(5))
        .build();

    if let Ok(client) = client {
        // Provider 1: Deezer Album Search
        if !album_q.is_empty() {
            let query = if artist_q.is_empty() {
                album_q.clone()
            } else {
                format!("{} {}", artist_q, album_q)
            };
            let url = format!(
                "https://api.deezer.com/search/album?limit=6&q={}",
                urlencoding::encode(&query)
            );
            if let Ok(resp) = client.get(&url).send().await {
                if resp.status().is_success() {
                    if let Ok(body) = resp.json::<DeezerAlbumSearchResp>().await {
                        let mut best_score = 0;
                        let mut best_url = String::new();
                        for cand in body.data.unwrap_or_default() {
                            let cand_url = pick_deezer_cover(&cand, compact);
                            if cand_url.is_empty() {
                                continue;
                            }
                            let cand_album = cand.title.unwrap_or_default();
                            let cand_artist = cand
                                .artist
                                .and_then(|a| a.name)
                                .unwrap_or_default();
                            let score = score_cover_match(
                                &artist_q,
                                &album_q,
                                "",
                                &cand_artist,
                                &cand_album,
                                "",
                            );
                            if accept_album_candidate(&artist_q, &album_q, &cand_album, score)
                                && score > best_score
                            {
                                best_score = score;
                                best_url = cand_url;
                            }
                        }
                        if !best_url.is_empty() {
                            return best_url;
                        }
                    }
                }
            }
        }

        // Provider 2: Deezer Track Search
        if !track_q.is_empty() {
            let query = if artist_q.is_empty() {
                track_q.clone()
            } else {
                format!("{} {}", artist_q, track_q)
            };
            let url = format!(
                "https://api.deezer.com/search/track?limit=6&q={}",
                urlencoding::encode(&query)
            );
            if let Ok(resp) = client.get(&url).send().await {
                if resp.status().is_success() {
                    if let Ok(body) = resp.json::<DeezerTrackSearchResp>().await {
                        let mut best_score = 0;
                        let mut best_url = String::new();
                        for cand in body.data.unwrap_or_default() {
                            let Some(alb) = cand.album.as_ref() else {
                                continue;
                            };
                            let cand_url = pick_deezer_cover(alb, compact);
                            if cand_url.is_empty() {
                                continue;
                            }
                            let cand_track = cand.title.unwrap_or_default();
                            let cand_artist = cand
                                .artist
                                .and_then(|a| a.name)
                                .unwrap_or_default();
                            let cand_album = alb.title.clone().unwrap_or_default();
                            let score = score_cover_match(
                                &artist_q,
                                &album_q,
                                &track_q,
                                &cand_artist,
                                &cand_album,
                                &cand_track,
                            );
                            if accept_track_candidate(&artist_q, &track_q, &cand_track, score)
                                && score > best_score
                            {
                                best_score = score;
                                best_url = cand_url;
                            }
                        }
                        if !best_url.is_empty() {
                            return best_url;
                        }
                    }
                }
            }
        }

        // Provider 3: iTunes Search API (default store, then country=jp)
        if let Some(url) =
            try_itunes_cover(&client, &artist_q, &album_q, &track_q, None, compact).await
        {
            return url;
        }
        if let Some(url) =
            try_itunes_cover(&client, &artist_q, &album_q, &track_q, Some("jp"), compact).await
        {
            return url;
        }
    }

    // Provider 4: Cover Art Archive fallback
    fallback_caa_url.to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clean_cover_query_strips_topic_and_noise_tags() {
        assert_eq!(clean_cover_query("Anri - Topic"), "Anri");
        assert_eq!(
            clean_cover_query("CAT'S EYE (Official Audio) [Remastered]"),
            "CAT'S EYE"
        );
        assert_eq!(clean_cover_query("Timely!! (2009 Remaster)"), "Timely!!");
        assert_eq!(
            clean_cover_query("Track Name (feat. Someone)"),
            "Track Name"
        );
    }

    #[test]
    fn score_cover_match_prefers_exact_and_rejects_false_positives() {
        let good = score_cover_match("Anri", "Timely!!", "", "Anri", "Timely!!", "");
        assert!(accept_album_candidate("Anri", "Timely!!", "Timely!!", good));

        let bad = score_cover_match(
            "Anri",
            "Timely!!",
            "",
            "Tin Pan Annie",
            "Family Christmas",
            "",
        );
        assert!(!accept_album_candidate(
            "Anri",
            "Timely!!",
            "Family Christmas",
            bad
        ));

        let serani = score_cover_match(
            "Serani Poji",
            "One-room survival",
            "",
            "Serani Poji",
            "one-room survival",
            "",
        );
        assert!(accept_album_candidate(
            "Serani Poji",
            "One-room survival",
            "one-room survival",
            serani
        ));

        let jp_artist = score_cover_match("Anri", "Timely!!", "", "杏里", "Timely!!", "");
        assert!(accept_album_candidate(
            "Anri",
            "Timely!!",
            "Timely!!",
            jp_artist
        ));

        let ytm_artist = clean_cover_query("Serani Poji - Topic");
        let ytm_track = clean_cover_query("Pipo Password (Official Audio)");
        let ytm_score = score_cover_match(
            &ytm_artist,
            "",
            &ytm_track,
            "Serani Poji",
            "one-room survival",
            "Pipo Password",
        );
        assert!(accept_track_candidate(
            &ytm_artist,
            &ytm_track,
            "Pipo Password",
            ytm_score
        ));
    }

    #[test]
    fn itunes_artwork_upgrades_resolution() {
        assert_eq!(
            itunes_artwork_to_500("https://is1-ssl.mzstatic.com/image/thumb/a/100x100bb.jpg"),
            "https://is1-ssl.mzstatic.com/image/thumb/a/500x500bb.jpg"
        );
        assert_eq!(
            itunes_artwork_to_500("https://is1-ssl.mzstatic.com/image/thumb/a/60x60bb.jpg"),
            "https://is1-ssl.mzstatic.com/image/thumb/a/500x500bb.jpg"
        );
        assert_eq!(
            itunes_artwork_to_500("https://is1-ssl.mzstatic.com/image/thumb/a/30x30bb.jpg"),
            "https://is1-ssl.mzstatic.com/image/thumb/a/500x500bb.jpg"
        );
    }

    #[test]
    fn extract_year_4_parses_dates_and_rejects_invalid() {
        assert_eq!(extract_year_4(Some("1997-09-09T07:00:00Z")), "1997");
        assert_eq!(extract_year_4(Some("1983")), "1983");
        assert_eq!(extract_year_4(Some(" 2024-05 ")), "2024");
        assert_eq!(extract_year_4(Some("")), "");
        assert_eq!(extract_year_4(Some("abcd")), "");
        assert_eq!(extract_year_4(Some("99")), "");
        assert_eq!(extract_year_4(None), "");
    }
}

// Module for simple urlencoding
mod urlencoding {
    pub fn encode(data: &str) -> String {
        let mut result = String::with_capacity(data.len());
        for byte in data.bytes() {
            match byte {
                b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => {
                    result.push(byte as char);
                }
                b'+' => {
                    result.push_str("%2B");
                }
                _ => {
                    result.push_str(&format!("%{:02X}", byte));
                }
            }
        }
        result
    }
}

impl Clone for RawMbMedium {
    fn clone(&self) -> Self {
        Self {
            position: self.position,
            tracks: self.tracks.as_ref().map(|v| {
                v.iter()
                    .map(|t| RawMbTrack {
                        number: t.number.clone(),
                        title: t.title.clone(),
                        length: t.length,
                        recording: t.recording.as_ref().map(|r| RawMbRecording {
                            title: r.title.clone(),
                            length: r.length,
                            artist_credit: r.artist_credit.as_ref().map(|ac| {
                                ac.iter()
                                    .map(|a| RawArtistCredit {
                                        name: a.name.clone(),
                                        artist: a.artist.as_ref().map(|art| RawArtist {
                                            name: art.name.clone(),
                                        }),
                                    })
                                    .collect()
                            }),
                        }),
                    })
                    .collect()
            }),
        }
    }
}
