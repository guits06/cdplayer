use std::ffi::c_char;
use std::ffi::c_int;

extern "C" {
    pub fn pc_audio_init() -> c_int;
    pub fn pc_audio_start_session(alsa_card_id: *const c_char, preferred_port: u16) -> c_int;
    pub fn pc_audio_stop_session();
    #[allow(dead_code)]
    pub fn pc_audio_set_volume(vol_l: c_int, vol_r: c_int, mute_l: c_int, mute_r: c_int);
    #[allow(dead_code)]
    pub fn pc_audio_is_running() -> c_int;
    #[allow(dead_code)]
    pub fn pc_audio_get_sample_rate() -> u32;
    pub fn pc_audio_get_error(out_buf: *mut c_char, buf_len: c_int);
    pub fn pc_audio_close();
}

pub fn get_error_string() -> String {
    let mut buf = [0 as c_char; 256];
    unsafe {
        pc_audio_get_error(buf.as_mut_ptr(), buf.len() as c_int);
    }
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&c| c != 0)
        .map(|&c| c as u8)
        .collect();
    String::from_utf8_lossy(&bytes).trim().to_string()
}
