fn main() {
    println!("cargo:rerun-if-changed=cdda_engine.c");
    println!("cargo:rerun-if-changed=cdda_engine.h");
    println!("cargo:rerun-if-changed=pc_audio_engine.c");
    println!("cargo:rerun-if-changed=pc_audio_engine.h");
    println!("cargo:rerun-if-changed=pc_send/pc_protocol.h");

    cc::Build::new()
        .file("cdda_engine.c")
        .opt_level(3)
        .flag_if_supported("-pthread")
        .compile("cdda_engine");

    cc::Build::new()
        .file("pc_audio_engine.c")
        .include("pc_send")
        .opt_level(3)
        .flag_if_supported("-std=c11")
        .flag_if_supported("-pthread")
        .compile("pc_audio_engine");

    println!("cargo:rustc-link-lib=asound");
    println!("cargo:rustc-link-lib=m");
}
