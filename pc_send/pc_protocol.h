#ifndef PC_PROTOCOL_H
#define PC_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PC_PROTO_VERSION     1
#define PC_CTRL_PORT         4010
#define PC_LEGACY_RTP_PORT   3000
#define PC_DYNAMIC_PORT_MIN  4020
#define PC_DYNAMIC_PORT_MAX  4050

#define PC_DISCOVER_REQ      "PC_AUDIO_DISCOVER_V1"
#define PC_DISCOVER_REPLY    "PC_AUDIO_HERE_V1"

#define PC_MAGIC_0           'P'
#define PC_MAGIC_1           'C'
#define PC_MAGIC_2           'A'
#define PC_MAGIC_3           'U'

#define PC_HDR_SIZE          24

#define PC_PKT_PROBE         0x01
#define PC_PKT_PROBE_END     0x02
#define PC_PKT_PROBE_ACK     0x03
#define PC_PKT_PING          0x04
#define PC_PKT_PONG          0x05
#define PC_PKT_AUDIO         0x10
#define PC_PKT_BYE           0x1F

#define PC_FMT_PCM24_LE      1
#define PC_FMT_PCM16_LE      2
#define PC_FMT_ADPCM4        3

#define PC_PROBE_COUNT       12
#define PC_PROBE_SIZE        1400
#define PC_MAX_UDP_PACKET    2048
#define PC_MAX_FRAME_BATCH   480

#define PC_SILENCE_THRESH    1e-4f
#define PC_DEFAULT_IDLE_SEC  60
#define PC_DEFAULT_RETRY_SEC 20

typedef struct {
    uint32_t stream_rate;
    uint8_t  format;
    uint16_t packet_frames;
    uint32_t kbps;
    char     codec_label[32];
} PcStreamProfile;

typedef struct {
    int16_t pred[2];
    int8_t  index[2];
} PcAdpcmState;

static inline void pc_wr_u16_le(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void pc_wr_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void pc_wr_u64_le(uint8_t* p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xFFULL);
    p[1] = (uint8_t)((v >> 8) & 0xFFULL);
    p[2] = (uint8_t)((v >> 16) & 0xFFULL);
    p[3] = (uint8_t)((v >> 24) & 0xFFULL);
    p[4] = (uint8_t)((v >> 32) & 0xFFULL);
    p[5] = (uint8_t)((v >> 40) & 0xFFULL);
    p[6] = (uint8_t)((v >> 48) & 0xFFULL);
    p[7] = (uint8_t)((v >> 56) & 0xFFULL);
}

static inline uint16_t pc_rd_u16_le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t pc_rd_u32_le(const uint8_t* p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t pc_rd_u64_le(const uint8_t* p) {
    return ((uint64_t)p[0]) |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

static inline void pc_wr_header(
    uint8_t* pkt,
    uint8_t type,
    uint8_t fmt,
    uint32_t seq,
    uint32_t rate,
    uint16_t frames,
    uint16_t payload_len
) {
    pkt[0] = (uint8_t)PC_MAGIC_0;
    pkt[1] = (uint8_t)PC_MAGIC_1;
    pkt[2] = (uint8_t)PC_MAGIC_2;
    pkt[3] = (uint8_t)PC_MAGIC_3;
    pkt[4] = PC_PROTO_VERSION;
    pkt[5] = type;
    pkt[6] = fmt;
    pkt[7] = 0;
    pc_wr_u32_le(pkt + 8, seq);
    pc_wr_u32_le(pkt + 12, rate);
    pc_wr_u16_le(pkt + 16, frames);
    pc_wr_u16_le(pkt + 18, payload_len);
    pc_wr_u32_le(pkt + 20, 0);
}

static inline int pc_has_magic(const uint8_t* pkt, size_t len) {
    return (len >= PC_HDR_SIZE &&
            pkt[0] == (uint8_t)PC_MAGIC_0 &&
            pkt[1] == (uint8_t)PC_MAGIC_1 &&
            pkt[2] == (uint8_t)PC_MAGIC_2 &&
            pkt[3] == (uint8_t)PC_MAGIC_3 &&
            pkt[4] == PC_PROTO_VERSION);
}

static inline uint32_t pc_is_supported_rate(uint32_t rate) {
    if (rate == 44100U || rate == 48000U || rate == 88200U || rate == 96000U) {
        return rate;
    }
    return 48000U;
}

static inline PcStreamProfile pc_select_stream_profile(
    uint32_t capture_rate,
    double effective_mbps,
    int loss_pct,
    double rtt_ms
) {
    PcStreamProfile prof;
    memset(&prof, 0, sizeof(prof));

    uint32_t norm_rate = pc_is_supported_rate(capture_rate);
    uint32_t base_rate = (norm_rate == 44100U || norm_rate == 88200U) ? 44100U : 48000U;

    if (norm_rate >= 88200U && effective_mbps >= 18.0 && loss_pct == 0 && rtt_ms <= 8.0) {
        prof.stream_rate = norm_rate;
        prof.format = PC_FMT_PCM24_LE;
        prof.packet_frames = 240; /* ~2.5 ms @ 96k */
        prof.kbps = (norm_rate * 48U) / 1000U;
        if (norm_rate == 96000U) {
            strcpy(prof.codec_label, "24-bit/96kHz");
        } else {
            strcpy(prof.codec_label, "24-bit/88.2kHz");
        }
    } else if (effective_mbps >= 5.5 && loss_pct == 0) {
        prof.stream_rate = base_rate;
        prof.format = PC_FMT_PCM24_LE;
        prof.packet_frames = (base_rate == 44100U) ? 220U : 240U; /* ~5.0 ms (<=1500 MTU, halves IRQ load) */
        prof.kbps = (base_rate * 48U) / 1000U;
        if (base_rate == 44100U) {
            strcpy(prof.codec_label, "24-bit/44.1kHz");
        } else {
            strcpy(prof.codec_label, "24-bit/48kHz");
        }
    } else if (effective_mbps >= 2.2 && loss_pct <= 8) {
        prof.stream_rate = base_rate;
        prof.format = PC_FMT_PCM16_LE;
        prof.packet_frames = 240U;
        prof.kbps = (base_rate * 32U) / 1000U;
        if (base_rate == 44100U) {
            strcpy(prof.codec_label, "16-bit/44.1kHz");
        } else {
            strcpy(prof.codec_label, "16-bit/48kHz");
        }
    } else {
        prof.stream_rate = base_rate;
        prof.format = PC_FMT_ADPCM4;
        prof.packet_frames = 240U;
        prof.kbps = (base_rate * 8U) / 1000U;
        if (base_rate == 44100U) {
            strcpy(prof.codec_label, "ADPCM4/44.1kHz");
        } else {
            strcpy(prof.codec_label, "ADPCM4/48kHz");
        }
    }

    return prof;
}

static inline float pc_frames_peak_f32(const float* samples, size_t n_frames) {
    float peak = 0.0f;
    size_t count = n_frames * 2U;
    for (size_t i = 0; i < count; i++) {
        float s = samples[i];
        if (!(s == s)) continue; /* NaN guard */
        float a = s < 0.0f ? -s : s;
        if (a > peak) peak = a;
    }
    return peak;
}

static inline size_t pc_pack_pcm24_le(const float* in_f32, size_t n_frames, uint8_t* out) {
    size_t count = n_frames * 2U;
    for (size_t i = 0; i < count; i++) {
        float s = in_f32[i];
        if (!(s == s)) s = 0.0f;
        if (s > 1.0f) s = 1.0f;
        else if (s < -1.0f) s = -1.0f;
        int32_t v = (int32_t)lrintf(s * 8388607.0f);
        if (v > 8388607) v = 8388607;
        else if (v < -8388608) v = -8388608;
        uint32_t u = (uint32_t)v;
        out[i * 3U + 0U] = (uint8_t)(u & 0xFFU);
        out[i * 3U + 1U] = (uint8_t)((u >> 8) & 0xFFU);
        out[i * 3U + 2U] = (uint8_t)((u >> 16) & 0xFFU);
    }
    return count * 3U;
}

static inline void pc_unpack_pcm24_to_s32(const uint8_t* in, size_t n_frames, int32_t* out_s32) {
    size_t count = n_frames * 2U;
    for (size_t i = 0; i < count; i++) {
        const uint8_t* p = in + i * 3U;
        uint32_t u = ((uint32_t)p[0] << 8) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 24);
        out_s32[i] = (int32_t)u;
    }
}

static inline uint32_t pc_xorshift32(uint32_t* state) {
    uint32_t x = *state;
    if (x == 0U) x = 0x6D2B79F5U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static inline size_t pc_pack_pcm16_tpdf_le(
    const float* in_f32,
    size_t n_frames,
    uint8_t* out,
    uint32_t* rng_state
) {
    size_t count = n_frames * 2U;
    for (size_t i = 0; i < count; i++) {
        float s = in_f32[i];
        if (!(s == s)) s = 0.0f;
        if (s > 1.0f) s = 1.0f;
        else if (s < -1.0f) s = -1.0f;
        float r1 = (float)(pc_xorshift32(rng_state) & 0xFFFFU) / 65536.0f;
        float r2 = (float)(pc_xorshift32(rng_state) & 0xFFFFU) / 65536.0f;
        float dither = r1 - r2; /* TPDF in (-1, +1) LSB */
        int32_t v = (int32_t)lrintf(s * 32767.0f + dither);
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        uint16_t u = (uint16_t)(int16_t)v;
        pc_wr_u16_le(out + i * 2U, u);
    }
    return count * 2U;
}

static inline void pc_unpack_pcm16_to_s32(const uint8_t* in, size_t n_frames, int32_t* out_s32) {
    size_t count = n_frames * 2U;
    for (size_t i = 0; i < count; i++) {
        uint32_t u16 = (uint32_t)pc_rd_u16_le(in + i * 2U);
        out_s32[i] = (int32_t)(u16 << 16);
    }
}

static const int8_t pc_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int16_t pc_ima_step_table[89] = {
        7,     8,     9,    10,    11,    12,    13,    14,    16,    17,
       19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
       50,    55,    60,    66,    73,    80,    88,    97,   107,   118,
      130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
      337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
      876,   963,  1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
     2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
     5894,  6484,  7132,  7845,  8630,  9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static inline uint8_t pc_ima_enc_sample(int16_t sample, int16_t* predictor, int8_t* index) {
    int idx = (int)(*index);
    if (idx < 0) idx = 0;
    else if (idx > 88) idx = 88;
    int step = pc_ima_step_table[idx];
    int pred = (int)(*predictor);
    int diff = (int)sample - pred;
    uint8_t nibble = 0;
    if (diff < 0) {
        nibble = 8;
        diff = -diff;
    }
    int delta = step >> 3;
    if (diff >= step) {
        nibble |= 4;
        diff -= step;
        delta += step;
    }
    if (diff >= (step >> 1)) {
        nibble |= 2;
        diff -= (step >> 1);
        delta += (step >> 1);
    }
    if (diff >= (step >> 2)) {
        nibble |= 1;
        delta += (step >> 2);
    }
    if (nibble & 8) pred -= delta;
    else pred += delta;
    if (pred > 32767) pred = 32767;
    else if (pred < -32768) pred = -32768;
    idx += pc_ima_index_table[nibble];
    if (idx < 0) idx = 0;
    else if (idx > 88) idx = 88;
    *predictor = (int16_t)pred;
    *index = (int8_t)idx;
    return nibble & 0x0FU;
}

static inline int16_t pc_ima_dec_sample(uint8_t nibble, int16_t* predictor, int8_t* index) {
    int idx = (int)(*index);
    if (idx < 0) idx = 0;
    else if (idx > 88) idx = 88;
    int step = pc_ima_step_table[idx];
    int pred = (int)(*predictor);
    int delta = step >> 3;
    if (nibble & 4) delta += step;
    if (nibble & 2) delta += (step >> 1);
    if (nibble & 1) delta += (step >> 2);
    if (nibble & 8) pred -= delta;
    else pred += delta;
    if (pred > 32767) pred = 32767;
    else if (pred < -32768) pred = -32768;
    idx += pc_ima_index_table[nibble & 0x0FU];
    if (idx < 0) idx = 0;
    else if (idx > 88) idx = 88;
    *predictor = (int16_t)pred;
    *index = (int8_t)idx;
    return *predictor;
}

static inline size_t pc_encode_adpcm4(
    const float* in_f32,
    size_t n_frames,
    uint8_t* out,
    PcAdpcmState* st
) {
    /* 8-byte header with predictor+index so each packet is independently decodable on loss */
    pc_wr_u16_le(out + 0, (uint16_t)st->pred[0]);
    out[2] = (uint8_t)st->index[0];
    out[3] = 0;
    pc_wr_u16_le(out + 4, (uint16_t)st->pred[1]);
    out[6] = (uint8_t)st->index[1];
    out[7] = 0;

    for (size_t i = 0; i < n_frames; i++) {
        float fl = in_f32[i * 2U + 0U];
        float fr = in_f32[i * 2U + 1U];
        if (!(fl == fl)) fl = 0.0f;
        if (!(fr == fr)) fr = 0.0f;
        if (fl > 1.0f) fl = 1.0f;
        else if (fl < -1.0f) fl = -1.0f;
        if (fr > 1.0f) fr = 1.0f;
        else if (fr < -1.0f) fr = -1.0f;
        int16_t sl = (int16_t)lrintf(fl * 32767.0f);
        int16_t sr = (int16_t)lrintf(fr * 32767.0f);
        uint8_t nl = pc_ima_enc_sample(sl, &st->pred[0], &st->index[0]);
        uint8_t nr = pc_ima_enc_sample(sr, &st->pred[1], &st->index[1]);
        out[8U + i] = (uint8_t)((nl & 0x0FU) | ((nr & 0x0FU) << 4));
    }
    return 8U + n_frames;
}

static inline size_t pc_decode_adpcm4_to_s32(
    const uint8_t* in,
    size_t in_len,
    size_t max_frames,
    int32_t* out_s32
) {
    if (in_len < 8U) return 0;
    int16_t pred_l = (int16_t)pc_rd_u16_le(in + 0);
    int8_t  idx_l  = (int8_t)in[2];
    int16_t pred_r = (int16_t)pc_rd_u16_le(in + 4);
    int8_t  idx_r  = (int8_t)in[6];
    if (idx_l < 0) idx_l = 0;
    else if (idx_l > 88) idx_l = 88;
    if (idx_r < 0) idx_r = 0;
    else if (idx_r > 88) idx_r = 88;

    size_t n_frames = in_len - 8U;
    if (n_frames > max_frames) n_frames = max_frames;

    for (size_t i = 0; i < n_frames; i++) {
        uint8_t b = in[8U + i];
        int16_t sl = pc_ima_dec_sample(b & 0x0FU, &pred_l, &idx_l);
        int16_t sr = pc_ima_dec_sample((uint8_t)((b >> 4) & 0x0FU), &pred_r, &idx_r);
        out_s32[i * 2U + 0U] = (int32_t)((uint32_t)(uint16_t)sl << 16);
        out_s32[i * 2U + 1U] = (int32_t)((uint32_t)(uint16_t)sr << 16);
    }
    return n_frames;
}

#ifdef __cplusplus
}
#endif

#endif /* PC_PROTOCOL_H */
