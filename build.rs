fn main() {
    println!("cargo:rerun-if-changed=cdda_engine.c");
    println!("cargo:rerun-if-changed=cdda_engine.h");
    println!("cargo:rerun-if-changed=pc_audio_engine.c");
    println!("cargo:rerun-if-changed=pc_audio_engine.h");
    println!("cargo:rerun-if-changed=pc_send/pc_protocol.h");
    println!("cargo:rerun-if-changed=native/common/dsp_kernels.h");
    println!("cargo:rerun-if-changed=native/common/pcm_reference.c");
    println!("cargo:rerun-if-changed=native/common/gain_reference.c");
    println!("cargo:rerun-if-changed=native/common/plc_reference.c");
    println!("cargo:rerun-if-changed=native/arm64/pcm_s16_aarch64.S");
    println!("cargo:rerun-if-changed=native/arm64/pcm_s24_aarch64.S");
    println!("cargo:rerun-if-changed=native/arm64/gain_q31_aarch64.S");
    println!("cargo:rerun-if-changed=native/arm64/plc_q31_aarch64.S");

    let target_arch = std::env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
    let mut dsp_build = cc::Build::new();
    dsp_build
        .file("native/common/pcm_reference.c")
        .file("native/common/gain_reference.c")
        .file("native/common/plc_reference.c")
        .include("native/common")
        .opt_level(3)
        .flag_if_supported("-std=c11");
    if target_arch == "aarch64" {
        dsp_build
            .file("native/arm64/pcm_s16_aarch64.S")
            .file("native/arm64/pcm_s24_aarch64.S")
            .file("native/arm64/gain_q31_aarch64.S")
            .file("native/arm64/plc_q31_aarch64.S");
    }
    dsp_build.compile("dsp_kernels");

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
