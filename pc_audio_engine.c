#define _GNU_SOURCE
#include "pc_audio_engine.h"
#include "pc_protocol.h"

#include <alsa/asoundlib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define PC_RING_FRAMES     16384U
#define PC_RING_MASK       (PC_RING_FRAMES - 1U)
#define PC_TOTAL_MIN_MS    28U
#define PC_TOTAL_MAX_MS    72U
#define PC_TOTAL_UP_MS      8U
#define PC_TOTAL_DOWN_MS    2U
#define PC_TOTAL_STABLE_US 60000000ULL

typedef struct {
    int32_t data[PC_RING_FRAMES * 2U];
    atomic_size_t write_idx;
    atomic_size_t read_idx;
} PcRingBuffer;

typedef struct {
    bool initialized;
    atomic_bool running;
    atomic_bool stop_requested;
    atomic_bool has_audio;
    atomic_uint incoming_rate;

    int udp_fd;
    uint16_t bound_port;
    char alsa_card_id[64];

    atomic_int vol_l;
    atomic_int vol_r;
    atomic_bool mute_l;
    atomic_bool mute_r;

    pthread_t rx_thread;
    pthread_t tx_thread;
    bool threads_alive;

    pthread_mutex_t lifecycle_mutex;
    pthread_mutex_t err_mutex;
    char error_msg[256];

    PcRingBuffer ring;
} PcAudioEngine;

static PcAudioEngine g_pc = {0};

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void try_set_rt_priority(int prio) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static void set_error(const char* msg) {
    pthread_mutex_lock(&g_pc.err_mutex);
    snprintf(g_pc.error_msg, sizeof(g_pc.error_msg), "%s", msg ? msg : "");
    pthread_mutex_unlock(&g_pc.err_mutex);
}

static void ring_reset(PcRingBuffer* rb) {
    atomic_store_explicit(&rb->write_idx, 0, memory_order_relaxed);
    atomic_store_explicit(&rb->read_idx, 0, memory_order_relaxed);
}

static size_t ring_avail(const PcRingBuffer* rb) {
    size_t w = atomic_load_explicit(&rb->write_idx, memory_order_acquire);
    size_t r = atomic_load_explicit(&rb->read_idx, memory_order_relaxed);
    return w - r;
}

static size_t ring_write_s32(PcRingBuffer* rb, const int32_t* src, size_t n_frames) {
    size_t w = atomic_load_explicit(&rb->write_idx, memory_order_relaxed);
    size_t r = atomic_load_explicit(&rb->read_idx, memory_order_acquire);
    size_t used = w - r;
    if (used >= PC_RING_FRAMES) {
        return 0;
    }
    size_t space = PC_RING_FRAMES - used;
    if (n_frames > space) {
        n_frames = space;
    }
    size_t pos = w & PC_RING_MASK;
    size_t part1 = PC_RING_FRAMES - pos;
    if (part1 > n_frames) part1 = n_frames;
    size_t part2 = n_frames - part1;

    memcpy(rb->data + pos * 2U, src, part1 * 2U * sizeof(int32_t));
    if (part2 > 0) {
        memcpy(rb->data, src + part1 * 2U, part2 * 2U * sizeof(int32_t));
    }

    atomic_store_explicit(&rb->write_idx, w + n_frames, memory_order_release);
    return n_frames;
}

static size_t ring_read_s32(PcRingBuffer* rb, int32_t* dst, size_t n_frames) {
    size_t w = atomic_load_explicit(&rb->write_idx, memory_order_acquire);
    size_t r = atomic_load_explicit(&rb->read_idx, memory_order_relaxed);
    size_t avail = w - r;
    if (avail == 0) {
        return 0;
    }
    if (n_frames > avail) {
        n_frames = avail;
    }
    size_t pos = r & PC_RING_MASK;
    size_t part1 = PC_RING_FRAMES - pos;
    if (part1 > n_frames) part1 = n_frames;
    size_t part2 = n_frames - part1;

    memcpy(dst, rb->data + pos * 2U, part1 * 2U * sizeof(int32_t));
    if (part2 > 0) {
        memcpy(dst + part1 * 2U, rb->data, part2 * 2U * sizeof(int32_t));
    }

    atomic_store_explicit(&rb->read_idx, r + n_frames, memory_order_release);
    return n_frames;
}

static void ring_skip_s32(PcRingBuffer* rb, size_t skip_frames) {
    size_t w = atomic_load_explicit(&rb->write_idx, memory_order_acquire);
    size_t r = atomic_load_explicit(&rb->read_idx, memory_order_relaxed);
    size_t avail = w - r;
    if (skip_frames > avail) skip_frames = avail;
    atomic_store_explicit(&rb->read_idx, r + skip_frames, memory_order_release);
}

static int try_open_pcm(
    const char* dev_name,
    unsigned int req_rate,
    unsigned int period_target,
    unsigned int buffer_mult,
    snd_pcm_t** out_pcm,
    bool* out_is_s16
) {
    snd_pcm_t* pcm = NULL;
    int err = snd_pcm_open(&pcm, dev_name, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
        return err;
    }

    snd_pcm_hw_params_t* hw;
    snd_pcm_hw_params_alloca(&hw);
    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    /* Disable implicit software resampling on hw/plughw when possible */
    (void)snd_pcm_hw_params_set_rate_resample(pcm, hw, 0);

    if ((err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    bool is_s16 = false;
    if (snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S32_LE) < 0) {
        if ((err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0) {
            snd_pcm_close(pcm);
            return err;
        }
        is_s16 = true;
    }

    if ((err = snd_pcm_hw_params_set_channels(pcm, hw, 2)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    unsigned int actual_rate = req_rate;
    if ((err = snd_pcm_hw_params_set_rate_near(pcm, hw, &actual_rate, 0)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    snd_pcm_uframes_t period = period_target;
    snd_pcm_uframes_t buffer = period_target * buffer_mult;
    (void)snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, 0);
    (void)snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);

    if ((err = snd_pcm_hw_params(pcm, hw)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    snd_pcm_sw_params_t* sw;
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(pcm, sw) == 0) {
        (void)snd_pcm_sw_params_set_start_threshold(pcm, sw, period * 2U);
        (void)snd_pcm_sw_params_set_avail_min(pcm, sw, period);
        (void)snd_pcm_sw_params(pcm, sw);
    }

    if ((err = snd_pcm_prepare(pcm)) < 0) {
        snd_pcm_close(pcm);
        return err;
    }

    *out_pcm = pcm;
    *out_is_s16 = is_s16;
    return 0;
}

static snd_pcm_t* open_alsa_best(const char* card_id, unsigned int rate, bool* out_is_s16, char* chosen, size_t chosen_len) {
    char candidates[6][96];
    int n_cand = 0;

    if (card_id && strcmp(card_id, "AUDIO") == 0) {
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "hw:AUDIO,0");
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "plughw:AUDIO");
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "stream_vol");
    } else if (card_id && card_id[0] && strcmp(card_id, "default") != 0 && strcmp(card_id, "disconnected") != 0) {
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "plughw:%.80s", card_id);
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "plughw:Headphones");
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "default");
    } else {
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "plughw:Headphones");
        snprintf(candidates[n_cand++], sizeof(candidates[0]), "default");
    }

    unsigned int low_period = rate / 200U; /* ~5.0 ms (240 @ 48k, 220 @ 44.1k, 480 @ 96k) */
    if (low_period < 128U) low_period = 128U;
    unsigned int safe_period = rate / 100U; /* ~10.0 ms */
    if (safe_period < 128U) safe_period = 128U;

    for (int i = 0; i < n_cand; i++) {
        snd_pcm_t* pcm = NULL;
        bool is_s16 = false;
        if (try_open_pcm(candidates[i], rate, low_period, 6U, &pcm, &is_s16) == 0) {
            *out_is_s16 = is_s16;
            snprintf(chosen, chosen_len, "%.95s", candidates[i]);
            return pcm;
        }
        if (try_open_pcm(candidates[i], rate, safe_period, 4U, &pcm, &is_s16) == 0) {
            *out_is_s16 = is_s16;
            snprintf(chosen, chosen_len, "%.95s", candidates[i]);
            return pcm;
        }
    }
    return NULL;
}

static void* udp_rx_thread_func(void* arg) {
    (void)arg;
    try_set_rt_priority(55);
    uint8_t buf[PC_MAX_UDP_PACKET];
    int32_t decode_buf[PC_MAX_FRAME_BATCH * 2U];
    int32_t plc_buf[PC_MAX_FRAME_BATCH * 2U];

    bool has_seq = false;
    uint32_t expected_seq = 0;
    int32_t prev_rx_l = 0;
    int32_t prev_rx_r = 0;
    uint32_t prev_rate = 0;

    uint32_t probe_rx_count = 0;
    uint32_t probe_rx_bytes = 0;
    uint64_t probe_first_us = 0;
    uint64_t probe_last_us = 0;

    while (!atomic_load_explicit(&g_pc.stop_requested, memory_order_relaxed)) {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        ssize_t n = recvfrom(g_pc.udp_fd, buf, sizeof(buf), 0, (struct sockaddr*)&src, &src_len);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            break;
        }

        uint64_t now_us = monotonic_us();

        if (pc_has_magic(buf, (size_t)n)) {
            uint8_t ptype = buf[5];
            uint8_t pfmt = buf[6];
            uint32_t seq = pc_rd_u32_le(buf + 8);
            uint32_t pkt_rate = pc_rd_u32_le(buf + 12);
            uint16_t frames = pc_rd_u16_le(buf + 16);
            uint16_t payload_len = pc_rd_u16_le(buf + 18);

            if (ptype == PC_PKT_PROBE) {
                if (seq == 0 || (probe_last_us > 0 && now_us - probe_last_us > 500000ULL)) {
                    probe_rx_count = 0;
                    probe_rx_bytes = 0;
                    probe_first_us = now_us;
                }
                if (probe_rx_count == 0) {
                    probe_first_us = now_us;
                }
                probe_last_us = now_us;
                probe_rx_count++;
                probe_rx_bytes += (uint32_t)n;
                continue;
            }

            if (ptype == PC_PKT_PROBE_END) {
                uint64_t client_tx_us = 0;
                if ((size_t)n >= PC_HDR_SIZE + 8U) {
                    client_tx_us = pc_rd_u64_le(buf + PC_HDR_SIZE);
                }
                uint32_t span_us = 0;
                if (probe_last_us > probe_first_us) {
                    uint64_t diff = probe_last_us - probe_first_us;
                    span_us = (diff > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)diff;
                }
                uint8_t ack[PC_HDR_SIZE + 20U];
                pc_wr_header(ack, PC_PKT_PROBE_ACK, 0, seq, 0, 0, 20U);
                pc_wr_u32_le(ack + PC_HDR_SIZE + 0U, probe_rx_count);
                pc_wr_u32_le(ack + PC_HDR_SIZE + 4U, span_us);
                pc_wr_u64_le(ack + PC_HDR_SIZE + 8U, client_tx_us);
                pc_wr_u32_le(ack + PC_HDR_SIZE + 16U, probe_rx_bytes);
                (void)sendto(g_pc.udp_fd, ack, sizeof(ack), 0, (struct sockaddr*)&src, src_len);

                probe_rx_count = 0;
                probe_rx_bytes = 0;
                probe_first_us = 0;
                probe_last_us = 0;
                continue;
            }

            if (ptype == PC_PKT_PING) {
                uint8_t pong[PC_HDR_SIZE + 8U];
                pc_wr_header(pong, PC_PKT_PONG, 0, seq, 0, 0, 8U);
                if ((size_t)n >= PC_HDR_SIZE + 8U) {
                    memcpy(pong + PC_HDR_SIZE, buf + PC_HDR_SIZE, 8U);
                } else {
                    memset(pong + PC_HDR_SIZE, 0, 8U);
                }
                (void)sendto(g_pc.udp_fd, pong, sizeof(pong), 0, (struct sockaddr*)&src, src_len);
                continue;
            }

            if (ptype == PC_PKT_BYE) {
                atomic_store_explicit(&g_pc.stop_requested, true, memory_order_relaxed);
                break;
            }

            if (ptype == PC_PKT_AUDIO) {
                if ((size_t)n < PC_HDR_SIZE + (size_t)payload_len || frames == 0 || frames > PC_MAX_FRAME_BATCH) {
                    continue;
                }
                const uint8_t* payload = buf + PC_HDR_SIZE;
                size_t decoded_frames = 0;
                if (pfmt == PC_FMT_PCM24_LE && payload_len >= (uint16_t)(frames * 6U)) {
                    pc_unpack_pcm24_to_s32(payload, frames, decode_buf);
                    decoded_frames = frames;
                } else if (pfmt == PC_FMT_PCM16_LE && payload_len >= (uint16_t)(frames * 4U)) {
                    pc_unpack_pcm16_to_s32(payload, frames, decode_buf);
                    decoded_frames = frames;
                } else if (pfmt == PC_FMT_ADPCM4) {
                    decoded_frames = pc_decode_adpcm4_to_s32(payload, payload_len, frames, decode_buf);
                }

                if (decoded_frames > 0) {
                    uint32_t valid_rate = pc_is_supported_rate(pkt_rate);
                    if (has_seq && valid_rate == prev_rate) {
                        int32_t diff = (int32_t)(seq - expected_seq);
                        if (diff < 0 && diff > -1000) {
                            continue; /* drop out-of-order or duplicate packet */
                        }
                        if (diff >= 1 && diff <= 2) {
                            size_t bridge = (size_t)diff * decoded_frames;
                            if (bridge > PC_MAX_FRAME_BATCH) bridge = PC_MAX_FRAME_BATCH;
                            int32_t next_l = decode_buf[0];
                            int32_t next_r = decode_buf[1];
                            for (size_t bi = 0; bi < bridge; bi++) {
                                double t = (double)(bi + 1U) / (double)(bridge + 1U);
                                plc_buf[bi * 2U + 0U] = (int32_t)((double)prev_rx_l + ((double)next_l - (double)prev_rx_l) * t);
                                plc_buf[bi * 2U + 1U] = (int32_t)((double)prev_rx_r + ((double)next_r - (double)prev_rx_r) * t);
                            }
                            (void)ring_write_s32(&g_pc.ring, plc_buf, bridge);
                        }
                    }
                    atomic_store_explicit(&g_pc.incoming_rate, valid_rate, memory_order_release);
                    (void)ring_write_s32(&g_pc.ring, decode_buf, decoded_frames);
                    prev_rx_l = decode_buf[(decoded_frames - 1U) * 2U + 0U];
                    prev_rx_r = decode_buf[(decoded_frames - 1U) * 2U + 1U];
                    expected_seq = seq + 1U;
                    prev_rate = valid_rate;
                    has_seq = true;
                    atomic_store_explicit(&g_pc.has_audio, true, memory_order_release);
                }
                continue;
            }
        }

        /* Legacy compatibility: RFC 3190 RTP L24 (48 kHz 24-bit Big-Endian, Android app) */
        if (n > 12 && (buf[0] & 0xC0) == 0x80 && (buf[1] & 0x7F) == 96) {
            size_t pay_len = (size_t)n - 12U;
            size_t frames = pay_len / 6U;
            if (frames > 0 && frames <= PC_MAX_FRAME_BATCH && (pay_len % 6U) == 0) {
                const uint8_t* p = buf + 12U;
                for (size_t i = 0; i < frames * 2U; i++) {
                    uint32_t u = ((uint32_t)p[i * 3U + 0U] << 24) |
                                 ((uint32_t)p[i * 3U + 1U] << 16) |
                                 ((uint32_t)p[i * 3U + 2U] << 8);
                    decode_buf[i] = (int32_t)u;
                }
                atomic_store_explicit(&g_pc.incoming_rate, 48000U, memory_order_release);
                (void)ring_write_s32(&g_pc.ring, decode_buf, frames);
                atomic_store_explicit(&g_pc.has_audio, true, memory_order_release);
            }
        }
    }

    return NULL;
}

static void* alsa_tx_thread_func(void* arg) {
    (void)arg;
    try_set_rt_priority(60);
    snd_pcm_t* pcm = NULL;
    bool is_s16 = false;
    unsigned int open_rate = 0;
    char chosen_dev[96] = {0};

    int32_t frame_buf[512 * 2];
    int16_t s16_buf[512 * 2];
    int32_t last_l = 0;
    int32_t last_r = 0;
    bool primed = false;
    bool need_fade_in = false;
    double ema_fill = 0.0;
    int slip_cooldown = 0;
    unsigned int total_target_ms = PC_TOTAL_MIN_MS;
    uint64_t last_jitter_adjust_us = monotonic_us();

    while (!atomic_load_explicit(&g_pc.stop_requested, memory_order_relaxed)) {
        if (!atomic_load_explicit(&g_pc.has_audio, memory_order_acquire)) {
            usleep(2000);
            continue;
        }

        unsigned int desired_rate = atomic_load_explicit(&g_pc.incoming_rate, memory_order_acquire);
        if (desired_rate == 0) desired_rate = 48000U;

        if (!pcm || desired_rate != open_rate) {
            if (pcm) {
                snd_pcm_drop(pcm);
                snd_pcm_close(pcm);
                pcm = NULL;
            }
            char card_copy[64];
            snprintf(card_copy, sizeof(card_copy), "%s", g_pc.alsa_card_id);
            pcm = open_alsa_best(card_copy, desired_rate, &is_s16, chosen_dev, sizeof(chosen_dev));
            if (!pcm) {
                set_error("No se pudo abrir salida ALSA para PC Audio");
                fprintf(stderr, "[pc_audio_engine] Error abriendo ALSA para '%s' @ %u Hz\n", card_copy, desired_rate);
                fflush(stderr);
                usleep(200000);
                continue;
            }
            open_rate = desired_rate;
            primed = false;
            need_fade_in = false;
            ema_fill = (double)((open_rate * total_target_ms) / 1000U);
            slip_cooldown = 0;
            fprintf(stderr, "[pc_audio_engine] ALSA abierto: %s (%s, %u Hz)\n",
                    chosen_dev, is_s16 ? "S16_LE" : "S32_LE", open_rate);
            fflush(stderr);
        }

        size_t chunk_frames = open_rate / 200U; /* ~5.0 ms matching ALSA period */
        if (chunk_frames < 128U) chunk_frames = 128U;
        if (chunk_frames > 512U) chunk_frames = 512U;

        uint64_t now_us = monotonic_us();
        if (total_target_ms > PC_TOTAL_MIN_MS &&
            now_us - last_jitter_adjust_us >= PC_TOTAL_STABLE_US) {
            total_target_ms = (total_target_ms > PC_TOTAL_MIN_MS + PC_TOTAL_DOWN_MS)
                ? total_target_ms - PC_TOTAL_DOWN_MS
                : PC_TOTAL_MIN_MS;
            last_jitter_adjust_us = now_us;
            fprintf(stderr, "[pc_audio_engine] Audio estable; buffer objetivo reducido a %u ms.\n",
                    total_target_ms);
            fflush(stderr);
        }

        size_t target_total_frames = (open_rate * total_target_ms) / 1000U;
        size_t max_backlog = target_total_frames + (open_rate * 40U) / 1000U;

        snd_pcm_sframes_t alsa_delay = 0;
        bool pcm_running = (snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
        bool have_delay = (pcm_running && snd_pcm_delay(pcm, &alsa_delay) == 0 && alsa_delay >= 0);
        size_t hw_queued = have_delay ? (size_t)alsa_delay : 0U;
        size_t avail = ring_avail(&g_pc.ring);

        if (avail > max_backlog) {
            size_t desired_ring = target_total_frames;
            if (hw_queued >= target_total_frames) {
                desired_ring = chunk_frames * 2U;
            } else {
                desired_ring = target_total_frames - hw_queued;
                if (desired_ring < chunk_frames * 2U) desired_ring = chunk_frames * 2U;
            }
            if (avail > desired_ring) {
                ring_skip_s32(&g_pc.ring, avail - desired_ring);
                avail = ring_avail(&g_pc.ring);
                ema_fill = (double)(avail + hw_queued);
            }
        }

        if (!primed) {
            if (avail < target_total_frames) {
                usleep(1000);
                continue;
            }
            primed = true;
            ema_fill = (double)(avail + hw_queued);
        }

        if (avail == 0) {
            /* Keep waiting seamlessly as long as ALSA hardware DMA still holds > 2.5 ms */
            if (have_delay && hw_queued > (chunk_frames / 2U)) {
                usleep(500);
                continue;
            }
            /* Short grace poll (~1.5 ms) before declaring a real underrun */
            for (int w = 0; w < 3 && avail == 0 && !atomic_load_explicit(&g_pc.stop_requested, memory_order_relaxed); w++) {
                usleep(500);
                avail = ring_avail(&g_pc.ring);
            }
        }

        size_t got = 0;
        if (avail == 0) {
            if (primed && (last_l != 0 || last_r != 0)) {
                unsigned int previous_target_ms = total_target_ms;
                if (total_target_ms < PC_TOTAL_MAX_MS) {
                    unsigned int next_target_ms = total_target_ms + PC_TOTAL_UP_MS;
                    total_target_ms = (next_target_ms < PC_TOTAL_MAX_MS)
                        ? next_target_ms
                        : PC_TOTAL_MAX_MS;
                }
                last_jitter_adjust_us = now_us;
                fprintf(stderr,
                        "[pc_audio_engine] Audio underrun real; buffer objetivo %u -> %u ms (máximo %u ms, hw=%zu).\n",
                        previous_target_ms, total_target_ms, PC_TOTAL_MAX_MS, hw_queued);
                fflush(stderr);
            }
            /* Graceful fade-out to prevent click on genuine underrun */
            for (size_t i = 0; i < chunk_frames; i++) {
                float g = 1.0f - ((float)i / (float)chunk_frames);
                frame_buf[i * 2U + 0U] = (int32_t)((float)last_l * g);
                frame_buf[i * 2U + 1U] = (int32_t)((float)last_r * g);
            }
            last_l = 0;
            last_r = 0;
            primed = false;
            need_fade_in = true;
            got = chunk_frames;
        } else {
            size_t to_read = (avail < chunk_frames) ? avail : chunk_frames;
            got = ring_read_s32(&g_pc.ring, frame_buf, to_read);
            if (got == 0) {
                continue;
            }

            if (need_fade_in) {
                size_t fade_n = open_rate / 500U; /* ~2 ms */
                if (fade_n > got) fade_n = got;
                for (size_t i = 0; i < fade_n; i++) {
                    float g = (float)(i + 1U) / (float)fade_n;
                    frame_buf[i * 2U + 0U] = (int32_t)((float)frame_buf[i * 2U + 0U] * g);
                    frame_buf[i * 2U + 1U] = (int32_t)((float)frame_buf[i * 2U + 1U] * g);
                }
                need_fade_in = false;
            }

            /* Gentle micro-drift compensation using EMA of total (ring + ALSA) fill */
            ema_fill = ema_fill * 0.995 + (double)(ring_avail(&g_pc.ring) + hw_queued) * 0.005;
            if (slip_cooldown > 0) {
                slip_cooldown--;
            } else if (got >= 4U && ema_fill > (double)target_total_frames * 1.65) {
                /* Drop 1 frame by crossfading last 2 frames */
                frame_buf[(got - 2U) * 2U + 0U] = (int32_t)(((int64_t)frame_buf[(got - 2U) * 2U + 0U] + frame_buf[(got - 1U) * 2U + 0U]) / 2);
                frame_buf[(got - 2U) * 2U + 1U] = (int32_t)(((int64_t)frame_buf[(got - 2U) * 2U + 1U] + frame_buf[(got - 1U) * 2U + 1U]) / 2);
                got--;
                slip_cooldown = 40;
            } else if (got < 512U && got >= 2U && ema_fill < (double)target_total_frames * 0.55) {
                /* Insert 1 interpolated frame */
                int32_t al = frame_buf[(got - 1U) * 2U + 0U];
                int32_t ar = frame_buf[(got - 1U) * 2U + 1U];
                int32_t bl = frame_buf[(got - 2U) * 2U + 0U];
                int32_t br = frame_buf[(got - 2U) * 2U + 1U];
                frame_buf[got * 2U + 0U] = al;
                frame_buf[got * 2U + 1U] = ar;
                frame_buf[(got - 1U) * 2U + 0U] = (int32_t)(((int64_t)bl + al) / 2);
                frame_buf[(got - 1U) * 2U + 1U] = (int32_t)(((int64_t)br + ar) / 2);
                got++;
                slip_cooldown = 40;
            }

            last_l = frame_buf[(got - 1U) * 2U + 0U];
            last_r = frame_buf[(got - 1U) * 2U + 1U];
        }

        /* Bit-perfect bypass at 100% unmuted; exact 64-bit integer L/R scaling otherwise */
        int vl = atomic_load_explicit(&g_pc.vol_l, memory_order_relaxed);
        int vr = atomic_load_explicit(&g_pc.vol_r, memory_order_relaxed);
        bool ml = atomic_load_explicit(&g_pc.mute_l, memory_order_relaxed);
        bool mr = atomic_load_explicit(&g_pc.mute_r, memory_order_relaxed);

        if (vl < 100 || vr < 100 || ml || mr) {
            for (size_t i = 0; i < got; i++) {
                int32_t sl = frame_buf[i * 2U + 0U];
                int32_t sr = frame_buf[i * 2U + 1U];
                sl = (ml || vl <= 0) ? 0 : (vl >= 100 ? sl : (int32_t)(((int64_t)sl * vl) / 100));
                sr = (mr || vr <= 0) ? 0 : (vr >= 100 ? sr : (int32_t)(((int64_t)sr * vr) / 100));
                frame_buf[i * 2U + 0U] = sl;
                frame_buf[i * 2U + 1U] = sr;
            }
        }

        snd_pcm_uframes_t offset = 0;
        while (offset < (snd_pcm_uframes_t)got && !atomic_load_explicit(&g_pc.stop_requested, memory_order_relaxed)) {
            snd_pcm_sframes_t written;
            if (is_s16) {
                for (size_t i = 0; i < (size_t)got * 2U; i++) {
                    s16_buf[i] = (int16_t)(frame_buf[i] >> 16);
                }
                written = snd_pcm_writei(pcm, s16_buf + offset * 2U, (snd_pcm_uframes_t)got - offset);
            } else {
                written = snd_pcm_writei(pcm, frame_buf + offset * 2U, (snd_pcm_uframes_t)got - offset);
            }

            if (written < 0) {
                if (written == -EPIPE) {
                    snd_pcm_prepare(pcm);
                } else if (written == -ESTRPIPE) {
                    int rerr;
                    while ((rerr = snd_pcm_resume(pcm)) == -EAGAIN &&
                           !atomic_load_explicit(&g_pc.stop_requested, memory_order_relaxed)) {
                        usleep(50000);
                    }
                    if (rerr < 0) snd_pcm_prepare(pcm);
                } else if (written == -EAGAIN || written == -EINTR) {
                    continue;
                } else {
                    set_error("DAC desconectado durante PC Audio");
                    fprintf(stderr, "[pc_audio_engine] ALSA write error: %s\n", snd_strerror((int)written));
                    fflush(stderr);
                    snd_pcm_close(pcm);
                    pcm = NULL;
                    open_rate = 0;
                    usleep(100000);
                    break;
                }
            } else {
                offset += (snd_pcm_uframes_t)written;
            }
        }
    }

    if (pcm) {
        snd_pcm_drop(pcm);
        snd_pcm_close(pcm);
    }

    atomic_store_explicit(&g_pc.running, false, memory_order_release);
    return NULL;
}

int pc_audio_init(void) {
    if (g_pc.initialized) return 0;
    memset(&g_pc, 0, sizeof(g_pc));
    pthread_mutex_init(&g_pc.lifecycle_mutex, NULL);
    pthread_mutex_init(&g_pc.err_mutex, NULL);
    g_pc.udp_fd = -1;
    atomic_init(&g_pc.running, false);
    atomic_init(&g_pc.stop_requested, false);
    atomic_init(&g_pc.has_audio, false);
    atomic_init(&g_pc.incoming_rate, 48000U);
    atomic_init(&g_pc.vol_l, 100);
    atomic_init(&g_pc.vol_r, 100);
    atomic_init(&g_pc.mute_l, false);
    atomic_init(&g_pc.mute_r, false);
    atomic_init(&g_pc.ring.write_idx, 0);
    atomic_init(&g_pc.ring.read_idx, 0);
    g_pc.initialized = true;
    return 0;
}

static void stop_session_locked(void) {
    if (!g_pc.threads_alive && g_pc.udp_fd < 0) {
        atomic_store_explicit(&g_pc.running, false, memory_order_release);
        return;
    }

    atomic_store_explicit(&g_pc.stop_requested, true, memory_order_release);

    if (g_pc.threads_alive) {
        pthread_join(g_pc.rx_thread, NULL);
        pthread_join(g_pc.tx_thread, NULL);
        g_pc.threads_alive = false;
    }

    if (g_pc.udp_fd >= 0) {
        close(g_pc.udp_fd);
        g_pc.udp_fd = -1;
    }

    g_pc.bound_port = 0;
    atomic_store_explicit(&g_pc.has_audio, false, memory_order_release);
    atomic_store_explicit(&g_pc.running, false, memory_order_release);
    ring_reset(&g_pc.ring);
}

static int bind_udp_socket(uint16_t preferred_port, uint16_t* out_port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    int rcvbuf = 2 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000; /* 100 ms receive timeout for clean shutdown */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (preferred_port > 0) {
        addr.sin_port = htons(preferred_port);
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            *out_port = preferred_port;
            return fd;
        }
        close(fd);
        return -1;
    }

    for (uint16_t p = PC_DYNAMIC_PORT_MIN; p <= PC_DYNAMIC_PORT_MAX; p++) {
        addr.sin_port = htons(p);
        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            *out_port = p;
            return fd;
        }
    }

    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
        socklen_t len = sizeof(addr);
        if (getsockname(fd, (struct sockaddr*)&addr, &len) == 0) {
            *out_port = ntohs(addr.sin_port);
            return fd;
        }
    }

    close(fd);
    return -1;
}

int pc_audio_start_session(const char* alsa_card_id, uint16_t preferred_port) {
    if (!g_pc.initialized) {
        pc_audio_init();
    }

    pthread_mutex_lock(&g_pc.lifecycle_mutex);
    stop_session_locked();

    uint16_t bound_port = 0;
    int fd = bind_udp_socket(preferred_port, &bound_port);
    if (fd < 0) {
        set_error("No se pudo abrir puerto UDP para PC Audio");
        pthread_mutex_unlock(&g_pc.lifecycle_mutex);
        return -1;
    }

    snprintf(g_pc.alsa_card_id, sizeof(g_pc.alsa_card_id), "%s",
             (alsa_card_id && alsa_card_id[0]) ? alsa_card_id : "AUDIO");
    g_pc.udp_fd = fd;
    g_pc.bound_port = bound_port;
    set_error("");
    ring_reset(&g_pc.ring);
    atomic_store_explicit(&g_pc.has_audio, false, memory_order_release);
    atomic_store_explicit(&g_pc.incoming_rate, 48000U, memory_order_release);
    atomic_store_explicit(&g_pc.stop_requested, false, memory_order_release);
    atomic_store_explicit(&g_pc.running, true, memory_order_release);

    if (pthread_create(&g_pc.rx_thread, NULL, udp_rx_thread_func, NULL) != 0) {
        close(fd);
        g_pc.udp_fd = -1;
        g_pc.bound_port = 0;
        atomic_store_explicit(&g_pc.running, false, memory_order_release);
        set_error("No se pudo crear hilo UDP RX");
        pthread_mutex_unlock(&g_pc.lifecycle_mutex);
        return -2;
    }

    if (pthread_create(&g_pc.tx_thread, NULL, alsa_tx_thread_func, NULL) != 0) {
        atomic_store_explicit(&g_pc.stop_requested, true, memory_order_release);
        pthread_join(g_pc.rx_thread, NULL);
        close(fd);
        g_pc.udp_fd = -1;
        g_pc.bound_port = 0;
        atomic_store_explicit(&g_pc.running, false, memory_order_release);
        set_error("No se pudo crear hilo ALSA TX");
        pthread_mutex_unlock(&g_pc.lifecycle_mutex);
        return -3;
    }

    g_pc.threads_alive = true;
    pthread_mutex_unlock(&g_pc.lifecycle_mutex);
    return (int)bound_port;
}

void pc_audio_stop_session(void) {
    if (!g_pc.initialized) return;
    pthread_mutex_lock(&g_pc.lifecycle_mutex);
    stop_session_locked();
    pthread_mutex_unlock(&g_pc.lifecycle_mutex);
}

void pc_audio_set_volume(int vol_l, int vol_r, int mute_l, int mute_r) {
    if (!g_pc.initialized) return;
    if (vol_l < 0) vol_l = 0;
    if (vol_l > 100) vol_l = 100;
    if (vol_r < 0) vol_r = 0;
    if (vol_r > 100) vol_r = 100;
    atomic_store_explicit(&g_pc.vol_l, vol_l, memory_order_relaxed);
    atomic_store_explicit(&g_pc.vol_r, vol_r, memory_order_relaxed);
    atomic_store_explicit(&g_pc.mute_l, mute_l != 0, memory_order_relaxed);
    atomic_store_explicit(&g_pc.mute_r, mute_r != 0, memory_order_relaxed);
}

int pc_audio_is_running(void) {
    if (!g_pc.initialized) return 0;
    return atomic_load_explicit(&g_pc.running, memory_order_acquire) ? 1 : 0;
}

uint32_t pc_audio_get_sample_rate(void) {
    if (!g_pc.initialized) return 0;
    return atomic_load_explicit(&g_pc.incoming_rate, memory_order_acquire);
}

void pc_audio_get_error(char* out_buf, int buf_len) {
    if (!out_buf || buf_len <= 0) return;
    if (!g_pc.initialized) {
        out_buf[0] = '\0';
        return;
    }
    pthread_mutex_lock(&g_pc.err_mutex);
    snprintf(out_buf, (size_t)buf_len, "%s", g_pc.error_msg);
    pthread_mutex_unlock(&g_pc.err_mutex);
}

void pc_audio_close(void) {
    if (!g_pc.initialized) return;
    pc_audio_stop_session();
    pthread_mutex_destroy(&g_pc.lifecycle_mutex);
    pthread_mutex_destroy(&g_pc.err_mutex);
    g_pc.initialized = false;
}
