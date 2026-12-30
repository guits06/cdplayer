use std::ffi::c_char;
use std::ffi::c_double;
use std::ffi::c_int;

pub const MAX_TRACKS: usize = 99;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CDTrackC {
    pub track_num: c_int,
    pub start_lba: c_int,
    pub total_sectors: c_int,
    pub duration_sec: c_int,
    pub title: [c_char; 128],
    pub artist: [c_char; 128],
}

impl Default for CDTrackC {
    fn default() -> Self {
        Self {
            track_num: 0,
            start_lba: 0,
            total_sectors: 0,
            duration_sec: 0,
            title: [0; 128],
            artist: [0; 128],
        }
    }
}

#[repr(C)]
pub struct CDDiscInfoC {
    pub album_title: [c_char; 128],
    pub album_artist: [c_char; 128],
    pub track_count: c_int,
    pub first_track: c_int,
    pub last_track: c_int,
    pub leadout_lba: c_int,
    pub tracks: [CDTrackC; MAX_TRACKS],
}

impl Default for CDDiscInfoC {
    fn default() -> Self {
        Self {
            album_title: [0; 128],
            album_artist: [0; 128],
            track_count: 0,
            first_track: 0,
            last_track: 0,
            leadout_lba: 0,
            tracks: [CDTrackC::default(); MAX_TRACKS],
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CDStatusC {
    pub state: c_int,
    pub current_track: c_int,
    pub elapsed_time: c_double,
    pub duration: c_double,
    pub buffer_fill_pct: c_int,
    pub error_msg: [c_char; 256],
}

impl Default for CDStatusC {
    fn default() -> Self {
        Self {
            state: 0,
            current_track: 1,
            elapsed_time: 0.0,
            duration: 0.0,
            buffer_fill_pct: 0,
            error_msg: [0; 256],
        }
    }
}

extern "C" {
    pub fn cdda_init(device_path: *const c_char, speed_x: c_int) -> c_int;
    pub fn cdda_read_disc_info(out_info: *mut CDDiscInfoC) -> c_int;
    pub fn cdda_play(track: c_int, seek_sec: c_double, alsa_device: *const c_char) -> c_int;
    pub fn cdda_play_and_rip(track: c_int, seek_sec: c_double, alsa_device: *const c_char) -> c_int;
    pub fn cdda_pause() -> c_int;
    pub fn cdda_resume() -> c_int;
    pub fn cdda_stop() -> c_int;
    pub fn cdda_get_status(out_status: *mut CDStatusC) -> c_int;
    pub fn cdda_rip_read(out_buf: *mut u8, max_bytes: c_int, timeout_ms: c_int) -> c_int;
    pub fn cdda_rip_get_error(out_msg: *mut c_char, max_len: c_int) -> c_int;
    pub fn cdda_rip_stop();
    pub fn cdda_set_track_title(track: c_int, title: *const c_char) -> c_int;
    pub fn cdda_set_device(device_path: *const c_char) -> c_int;
    pub fn cdda_set_channel_volume(vol_l: c_int, vol_r: c_int) -> c_int;
    pub fn cdda_set_channel_mute(mute_l: c_int, mute_r: c_int) -> c_int;
    #[allow(dead_code)]
    pub fn cdda_get_channel_volume(
        out_vol_l: *mut c_int,
        out_vol_r: *mut c_int,
        out_mute_l: *mut c_int,
        out_mute_r: *mut c_int,
    ) -> c_int;
    pub fn cdda_close();
}

/// Decodes raw CD-TEXT bytes as UTF-8 when valid (preserving Japanese/UTF-8),
/// falling back to Windows-1252 / ISO-8859-1 (IEC 61866 charset `0x00`) so
/// accented Latin titles such as `Cómo` never turn into U+FFFD.
pub fn decode_cdtext_bytes(bytes: &[u8]) -> String {
    if let Ok(s) = std::str::from_utf8(bytes) {
        return s.to_string();
    }
    let mut out = String::with_capacity(bytes.len());
    for &b in bytes {
        let ch = match b {
            0x80 => '\u{20AC}',
            0x82 => '\u{201A}',
            0x83 => '\u{0192}',
            0x84 => '\u{201E}',
            0x85 => '\u{2026}',
            0x86 => '\u{2020}',
            0x87 => '\u{2021}',
            0x88 => '\u{02C6}',
            0x89 => '\u{2030}',
            0x8A => '\u{0160}',
            0x8B => '\u{2039}',
            0x8C => '\u{0152}',
            0x8E => '\u{017D}',
            0x91 => '\u{2018}',
            0x92 => '\u{2019}',
            0x93 => '\u{201C}',
            0x94 => '\u{201D}',
            0x95 => '\u{2022}',
            0x96 => '\u{2013}',
            0x97 => '\u{2014}',
            0x98 => '\u{02DC}',
            0x99 => '\u{2122}',
            0x9A => '\u{0161}',
            0x9B => '\u{203A}',
            0x9C => '\u{0153}',
            0x9E => '\u{017E}',
            0x9F => '\u{0178}',
            _ => char::from(b),
        };
        out.push(ch);
    }
    out
}

pub fn c_char_to_string(buf: &[c_char]) -> String {
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&c| c != 0)
        .map(|&c| c as u8)
        .collect();
    decode_cdtext_bytes(&bytes).trim().to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn decode_cdtext_handles_latin1_cp1252_and_utf8() {
        assert_eq!(
            decode_cdtext_bytes(b"C\xf3mo no te voy a querer"),
            "Cómo no te voy a querer"
        );
        assert_eq!(
            decode_cdtext_bytes(b"\xa1Ni\xf1o, \xbfqu\xe9 \xe1rbol \xed\xf3\xfa\xfc?"),
            "¡Niño, ¿qué árbol íóúü?"
        );
        assert_eq!(
            decode_cdtext_bytes(b"Don\x92t stop\x85"),
            "Don\u{2019}t stop\u{2026}"
        );
        assert_eq!(
            decode_cdtext_bytes("悲しみがとまらない".as_bytes()),
            "悲しみがとまらない"
        );
    }

    #[test]
    fn c_char_to_string_stops_at_nul_and_trims() {
        let mut buf: [c_char; 32] = [0; 32];
        let raw = b"  C\xf3mo  \0ignored";
        for (i, &b) in raw.iter().enumerate() {
            buf[i] = b as c_char;
        }
        assert_eq!(c_char_to_string(&buf), "Cómo");
    }
}
