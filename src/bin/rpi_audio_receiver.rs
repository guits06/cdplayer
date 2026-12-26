#[path = "../pc_audio_ffi.rs"]
mod pc_audio_ffi;

use clap::Parser;
use std::ffi::CString;
use tokio::signal;

#[derive(Parser, Debug)]
#[command(
    name = "rpi_audio_receiver",
    about = "Hi-Fi Native ALSA RPi Audio Receiver (PCM24/PCM16/ADPCM4/Legacy RTP L24)"
)]
struct Args {
    #[arg(long, default_value = "AUDIO", help = "ALSA DAC device name (default: AUDIO)")]
    dac: String,

    #[arg(long, default_value_t = 3000, help = "UDP port (default: 3000, 0 for auto)")]
    port: u16,
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let args = Args::parse();

    unsafe {
        pc_audio_ffi::pc_audio_init();
    }

    let c_dac = CString::new(args.dac.clone())?;
    let bound_port = unsafe { pc_audio_ffi::pc_audio_start_session(c_dac.as_ptr(), args.port) };
    if bound_port <= 0 {
        eprintln!(
            "Error iniciando receptor nativo: {}",
            pc_audio_ffi::get_error_string()
        );
        unsafe {
            pc_audio_ffi::pc_audio_close();
        }
        std::process::exit(1);
    }

    println!(
        "Native PC Audio Receiver activo en UDP {} (DAC: {})",
        bound_port, args.dac
    );

    let ctrl_c = signal::ctrl_c();
    #[cfg(unix)]
    let mut sigterm = signal::unix::signal(signal::unix::SignalKind::terminate())?;

    tokio::select! {
        _ = ctrl_c => {
            println!("Deteniendo receptor nativo...");
        }
        _ = sigterm.recv() => {
            println!("Deteniendo receptor nativo...");
        }
    }

    unsafe {
        pc_audio_ffi::pc_audio_stop_session();
        pc_audio_ffi::pc_audio_close();
    }

    Ok(())
}
