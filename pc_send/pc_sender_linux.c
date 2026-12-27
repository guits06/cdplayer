#define _GNU_SOURCE
#include "pc_protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <pwd.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CAP_RING_FRAMES 32768U
#define CAP_RING_MASK   (CAP_RING_FRAMES - 1U)
#define CAP_MAX_BACKLOG_MS 60U
#define CAP_PRE_ROLL_MS 16U

typedef enum {
    ST_IDLE = 0,
    ST_CONNECTING,
    ST_STREAMING,
    ST_RETRY_WAIT
} SenderState;

typedef struct {
    const char* host_override;
    uint16_t ctrl_port;
    uint32_t rate;
    const char* sink_name;
    int idle_timeout_sec;
    int retry_interval_sec;
    bool set_default;
    bool verbose;
} Config;

static Config g_cfg = {
    .host_override = NULL,
    .ctrl_port = PC_CTRL_PORT,
    .rate = 48000U,
    .sink_name = "rpi_cdplayer",
    .idle_timeout_sec = PC_DEFAULT_IDLE_SEC,
    .retry_interval_sec = PC_DEFAULT_RETRY_SEC,
    .set_default = false,
    .verbose = false
};

static volatile sig_atomic_t g_quit = 0;

/* SPSC Capture Ring: PA thread writes, net worker reads */
static float g_cap_ring[CAP_RING_FRAMES * 2U];
static atomic_size_t g_cap_w = 0;
static atomic_size_t g_cap_r = 0;
static pthread_mutex_t g_wake_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake_cond = PTHREAD_COND_INITIALIZER;
static atomic_bool g_pa_ready = false;

static char g_cached_ip[64] = {0};
static char g_cache_path[512] = {0};
static char g_hostname[64] = "linux-pc";

static void configure_sudo_pulse_environment(void) {
    if (geteuid() != 0) return;

    const char* sudo_uid = getenv("SUDO_UID");
    if (!sudo_uid || !sudo_uid[0]) return;

    char* end = NULL;
    errno = 0;
    unsigned long uid = strtoul(sudo_uid, &end, 10);
    if (errno != 0 || end == sudo_uid || *end != '\0') return;

    struct passwd* user = getpwuid((uid_t)uid);
    if (!user || !user->pw_dir || !user->pw_dir[0]) return;

    char runtime_dir[128];
    char socket_path[192];
    snprintf(runtime_dir, sizeof(runtime_dir), "/run/user/%lu", uid);
    snprintf(socket_path, sizeof(socket_path), "%s/pulse/native", runtime_dir);

    const char* pulse_server = getenv("PULSE_SERVER");
    if ((!pulse_server || !pulse_server[0]) && access(socket_path, F_OK) == 0) {
        char server[224];
        snprintf(server, sizeof(server), "unix:%s", socket_path);
        if (setenv("PULSE_SERVER", server, 1) == 0) {
            fprintf(stdout, "[sender] sudo: usando PulseAudio de %s\n", user->pw_name);
        }
    }

    const char* pulse_cookie = getenv("PULSE_COOKIE");
    if (!pulse_cookie || !pulse_cookie[0]) {
        char cookie_path[512];
        snprintf(cookie_path, sizeof(cookie_path), "%s/.config/pulse/cookie", user->pw_dir);
        if (access(cookie_path, R_OK) == 0) {
            (void)setenv("PULSE_COOKIE", cookie_path, 1);
        }
    }
}

static void request_audio_priority(void) {
    if (setpriority(PRIO_PROCESS, 0, -5) == 0) {
        fprintf(stdout, "[sender] Prioridad de audio elevada (nice -5).\n");
    } else if (errno == EACCES || errno == EPERM) {
        fprintf(stdout, "[sender] Sin permiso para elevar prioridad; continúa con prioridad normal (ejecuta con sudo).\n");
    } else {
        fprintf(stderr, "[sender] No se pudo elevar prioridad: %s\n", strerror(errno));
    }
    fflush(stdout);
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void on_sig(int sig) {
    (void)sig;
    g_quit = 1;
    pthread_mutex_lock(&g_wake_mutex);
    pthread_cond_broadcast(&g_wake_cond);
    pthread_mutex_unlock(&g_wake_mutex);
}

static void init_cache_path(void) {
    const char* xdg = getenv("XDG_STATE_HOME");
    const char* home = getenv("HOME");
    if (xdg && xdg[0]) {
        snprintf(g_cache_path, sizeof(g_cache_path), "%s/cdplayer_pi_ip", xdg);
    } else if (home && home[0]) {
        char dir[480];
        snprintf(dir, sizeof(dir), "%s/.cache", home);
        mkdir(dir, 0755);
        snprintf(g_cache_path, sizeof(g_cache_path), "%s/cdplayer_pi_ip", dir);
    }
    if (g_cache_path[0]) {
        FILE* f = fopen(g_cache_path, "r");
        if (f) {
            if (fgets(g_cached_ip, sizeof(g_cached_ip), f)) {
                size_t len = strlen(g_cached_ip);
                while (len > 0 && (g_cached_ip[len - 1] == '\n' || g_cached_ip[len - 1] == '\r' || g_cached_ip[len - 1] == ' ')) {
                    g_cached_ip[--len] = '\0';
                }
            }
            fclose(f);
        }
    }
}

static void save_cached_ip(const char* ip) {
    if (!ip || !ip[0] || strcmp(ip, g_cached_ip) == 0) return;
    snprintf(g_cached_ip, sizeof(g_cached_ip), "%.63s", ip);
    if (!g_cache_path[0]) return;
    FILE* f = fopen(g_cache_path, "w");
    if (f) {
        fprintf(f, "%s\n", ip);
        fclose(f);
    }
}

/* --- Capture Ring --- */
static size_t cap_avail(void) {
    size_t w = atomic_load_explicit(&g_cap_w, memory_order_acquire);
    size_t r = atomic_load_explicit(&g_cap_r, memory_order_relaxed);
    return w - r;
}

static void cap_write(const float* src, size_t frames) {
    size_t w = atomic_load_explicit(&g_cap_w, memory_order_relaxed);
    size_t r = atomic_load_explicit(&g_cap_r, memory_order_acquire);
    size_t used = w - r;
    if (used >= CAP_RING_FRAMES) return;
    size_t space = CAP_RING_FRAMES - used;
    if (frames > space) frames = space;

    size_t pos = w & CAP_RING_MASK;
    size_t part1 = CAP_RING_FRAMES - pos;
    if (part1 > frames) part1 = frames;
    size_t part2 = frames - part1;

    memcpy(g_cap_ring + pos * 2U, src, part1 * 2U * sizeof(float));
    if (part2 > 0) {
        memcpy(g_cap_ring, src + part1 * 2U, part2 * 2U * sizeof(float));
    }
    atomic_store_explicit(&g_cap_w, w + frames, memory_order_release);
}

static size_t cap_read(float* dst, size_t max_frames) {
    size_t w = atomic_load_explicit(&g_cap_w, memory_order_acquire);
    size_t r = atomic_load_explicit(&g_cap_r, memory_order_relaxed);
    size_t avail = w - r;
    if (avail == 0) return 0;
    if (max_frames > avail) max_frames = avail;

    size_t pos = r & CAP_RING_MASK;
    size_t part1 = CAP_RING_FRAMES - pos;
    if (part1 > max_frames) part1 = max_frames;
    size_t part2 = max_frames - part1;

    memcpy(dst, g_cap_ring + pos * 2U, part1 * 2U * sizeof(float));
    if (part2 > 0) {
        memcpy(dst + part1 * 2U, g_cap_ring, part2 * 2U * sizeof(float));
    }
    atomic_store_explicit(&g_cap_r, r + max_frames, memory_order_release);
    return max_frames;
}

static size_t cap_skip_oldest(size_t frames) {
    size_t w = atomic_load_explicit(&g_cap_w, memory_order_acquire);
    size_t r = atomic_load_explicit(&g_cap_r, memory_order_relaxed);
    size_t avail = w - r;
    if (frames > avail) frames = avail;
    atomic_store_explicit(&g_cap_r, r + frames, memory_order_release);
    return frames;
}

/* --- Networking Helpers --- */
static int tcp_connect_timeout(const char* ip, uint16_t port, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }

    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc != 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            close(fd);
            return -1;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 || so_err != 0) {
            close(fd);
            return -1;
        }
    }

    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    fcntl(fd, F_SETFL, flags); /* back to blocking for controlled read/write */
    return fd;
}

static bool tcp_send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool tcp_recv_line(int fd, char* buf, size_t cap, int timeout_ms) {
    size_t pos = 0;
    uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
    while (pos + 1U < cap) {
        uint64_t now = now_us();
        if (now >= deadline) return false;
        int rem_ms = (int)((deadline - now + 999ULL) / 1000ULL);
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, rem_ms);
        if (pr <= 0) return false;
        char c = 0;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return false;
        if (c == '\n') {
            buf[pos] = '\0';
            return true;
        }
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return true;
}

static bool resolve_host_ipv4(const char* host, char* out_ip, size_t cap) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    struct sockaddr_in* sa = (struct sockaddr_in*)res->ai_addr;
    bool ok = (inet_ntop(AF_INET, &sa->sin_addr, out_ip, (socklen_t)cap) != NULL);
    freeaddrinfo(res);
    return ok;
}

static bool discover_udp_pi(char* out_ip, size_t cap, uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    dest.sin_port = htons(port);
    dest.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    (void)sendto(fd, PC_DISCOVER_REQ, strlen(PC_DISCOVER_REQ), 0, (struct sockaddr*)&dest, sizeof(dest));

    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 150) > 0) {
        char buf[128];
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1U, 0, (struct sockaddr*)&src, &slen);
        if (n > 0) {
            buf[n] = '\0';
            if (strncmp(buf, PC_DISCOVER_REPLY, strlen(PC_DISCOVER_REPLY)) == 0) {
                bool ok = (inet_ntop(AF_INET, &src.sin_addr, out_ip, (socklen_t)cap) != NULL);
                close(fd);
                return ok;
            }
        }
    }
    close(fd);
    return false;
}

static int connect_best_pi(char* chosen_ip, size_t ip_cap) {
    const char* env_host = getenv("CDPLAYER_HOST");
    char candidates[6][64];
    int n_cand = 0;

    #define ADD_IP_STR(s) do { \
        const char* _s = (s); \
        if (_s && _s[0]) { \
            bool dup = false; \
            for (int _k = 0; _k < n_cand; _k++) { \
                if (strcmp(candidates[_k], _s) == 0) { dup = true; break; } \
            } \
            if (!dup && n_cand < 6) snprintf(candidates[n_cand++], sizeof(candidates[0]), "%s", _s); \
        } \
    } while (0)

    if (g_cfg.host_override) {
        char resolved[64];
        if (resolve_host_ipv4(g_cfg.host_override, resolved, sizeof(resolved))) {
            ADD_IP_STR(resolved);
        }
    } else if (env_host && env_host[0]) {
        char resolved[64];
        if (resolve_host_ipv4(env_host, resolved, sizeof(resolved))) {
            ADD_IP_STR(resolved);
        }
    }

    if (!g_cfg.host_override && !(env_host && env_host[0])) {
        if (g_cached_ip[0]) ADD_IP_STR(g_cached_ip);

        char disc_ip[64] = {0};
        if (discover_udp_pi(disc_ip, sizeof(disc_ip), g_cfg.ctrl_port)) {
            ADD_IP_STR(disc_ip);
        }

        char resolved[64];
        if (resolve_host_ipv4("rpicdplayer.local", resolved, sizeof(resolved))) ADD_IP_STR(resolved);
        if (resolve_host_ipv4("raspberrypi.local", resolved, sizeof(resolved))) ADD_IP_STR(resolved);
        ADD_IP_STR("192.168.0.212");
    }

    for (int i = 0; i < n_cand && !g_quit; i++) {
        int fd = tcp_connect_timeout(candidates[i], g_cfg.ctrl_port, 500);
        if (fd >= 0) {
            snprintf(chosen_ip, ip_cap, "%.63s", candidates[i]);
            save_cached_ip(candidates[i]);
            return fd;
        }
    }
    return -1;
}

static PcStreamProfile run_speed_probe(int udp_fd, double* out_mbps, double* out_rtt_ms, int* out_loss_pct) {
    uint8_t probe_pkt[PC_PROBE_SIZE];
    memset(probe_pkt, 0x5A, sizeof(probe_pkt));

    for (uint32_t i = 0; i < PC_PROBE_COUNT; i++) {
        pc_wr_header(probe_pkt, PC_PKT_PROBE, 0, i, 0, 0, (uint16_t)(PC_PROBE_SIZE - PC_HDR_SIZE));
        (void)send(udp_fd, probe_pkt, sizeof(probe_pkt), 0);
    }

    uint8_t end_pkt[PC_HDR_SIZE + 8U];
    uint64_t t0 = now_us();
    pc_wr_header(end_pkt, PC_PKT_PROBE_END, 0, PC_PROBE_COUNT, 0, 0, 8U);
    pc_wr_u64_le(end_pkt + PC_HDR_SIZE, t0);
    (void)send(udp_fd, end_pkt, sizeof(end_pkt), 0);

    struct pollfd pfd = { .fd = udp_fd, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 150) > 0) {
        uint8_t ack[256];
        ssize_t n = recv(udp_fd, ack, sizeof(ack), 0);
        if (n >= (ssize_t)(PC_HDR_SIZE + 20U) && pc_has_magic(ack, (size_t)n) && ack[5] == PC_PKT_PROBE_ACK) {
            uint64_t t1 = now_us();
            uint32_t rx_count = pc_rd_u32_le(ack + PC_HDR_SIZE + 0U);
            uint32_t span_us  = pc_rd_u32_le(ack + PC_HDR_SIZE + 4U);
            uint64_t echo_t0  = pc_rd_u64_le(ack + PC_HDR_SIZE + 8U);
            uint32_t rx_bytes = pc_rd_u32_le(ack + PC_HDR_SIZE + 16U);

            double rtt_ms = (echo_t0 > 0 && t1 >= echo_t0) ? ((double)(t1 - echo_t0) / 1000.0) : 2.0;
            int loss_pct = (rx_count >= PC_PROBE_COUNT) ? 0 : (int)(((PC_PROBE_COUNT - rx_count) * 100U) / PC_PROBE_COUNT);
            double mbps = 0.0;
            if (rx_count >= 2U && span_us >= 50U) {
                mbps = ((double)rx_bytes * 8.0) / (double)span_us;
            } else if (rx_count >= PC_PROBE_COUNT) {
                mbps = ((double)rx_bytes * 8.0) / fmax(rtt_ms * 1000.0, 200.0);
            }
            *out_mbps = mbps;
            *out_rtt_ms = rtt_ms;
            *out_loss_pct = loss_pct;
            return pc_select_stream_profile(g_cfg.rate, mbps, loss_pct, rtt_ms);
        }
    }

    *out_mbps = 0.0;
    *out_rtt_ms = -1.0;
    *out_loss_pct = 100;
    return pc_select_stream_profile(g_cfg.rate, 4.0, 5, 10.0); /* safe PCM16 fallback */
}

static void send_audio_packet(
    int udp_fd,
    const PcStreamProfile* prof,
    const float* frames,
    size_t n_frames,
    uint32_t* seq,
    uint32_t* rng_state,
    PcAdpcmState* adpcm_st
) {
    uint8_t pkt[PC_MAX_UDP_PACKET];
    size_t pay_len = 0;

    if (prof->format == PC_FMT_PCM24_LE) {
        pay_len = pc_pack_pcm24_le(frames, n_frames, pkt + PC_HDR_SIZE);
    } else if (prof->format == PC_FMT_PCM16_LE) {
        pay_len = pc_pack_pcm16_tpdf_le(frames, n_frames, pkt + PC_HDR_SIZE, rng_state);
    } else {
        pay_len = pc_encode_adpcm4(frames, n_frames, pkt + PC_HDR_SIZE, adpcm_st);
    }

    pc_wr_header(pkt, PC_PKT_AUDIO, prof->format, (*seq)++, prof->stream_rate, (uint16_t)n_frames, (uint16_t)pay_len);
    (void)send(udp_fd, pkt, PC_HDR_SIZE + pay_len, 0);
}

/* Simple 2:1 box-filtered decimation when capturing at 96k/88.2k and downgrading to 48k/44.1k */
static size_t maybe_downsample(const float* in, size_t in_frames, uint32_t in_rate, uint32_t out_rate, float* out) {
    if (in_rate == out_rate) {
        memcpy(out, in, in_frames * 2U * sizeof(float));
        return in_frames;
    }
    if (in_rate == out_rate * 2U) {
        size_t out_frames = in_frames / 2U;
        for (size_t i = 0; i < out_frames; i++) {
            out[i * 2U + 0U] = 0.5f * (in[(i * 2U) * 2U + 0U] + in[(i * 2U + 1U) * 2U + 0U]);
            out[i * 2U + 1U] = 0.5f * (in[(i * 2U) * 2U + 1U] + in[(i * 2U + 1U) * 2U + 1U]);
        }
        return out_frames;
    }
    memcpy(out, in, in_frames * 2U * sizeof(float));
    return in_frames;
}

static void* net_worker_func(void* arg) {
    (void)arg;
    SenderState st = ST_IDLE;
    int tcp_fd = -1;
    int udp_fd = -1;
    uint32_t seq = 0;
    uint32_t rng = 0x1234ABCDU;
    PcAdpcmState adpcm_st = { {0, 0}, {0, 0} };
    PcStreamProfile prof;
    memset(&prof, 0, sizeof(prof));

    uint64_t last_audio_us = 0;
    uint64_t retry_deadline_us = 0;
    uint64_t last_ping_us = 0;
    char pi_ip[64] = {0};

    /* Keep a short pre-roll so startup transients fit inside the latency budget. */
    size_t preroll_cap = (size_t)((g_cfg.rate * CAP_PRE_ROLL_MS) / 1000U);
    float* preroll = (float*)calloc(preroll_cap * 2U, sizeof(float));
    size_t preroll_w = 0, preroll_count = 0;

    float* pack_buf = (float*)calloc(PC_MAX_FRAME_BATCH * 2U, sizeof(float));
    size_t pack_fill = 0;
    float read_buf[1024 * 2];
    float ds_buf[1024 * 2];

    while (!g_quit) {
        if (cap_avail() == 0) {
            pthread_mutex_lock(&g_wake_mutex);
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 50000000L; /* 50 ms max wake */
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            if (cap_avail() == 0 && !g_quit) {
                pthread_cond_timedwait(&g_wake_cond, &g_wake_mutex, &ts);
            }
            pthread_mutex_unlock(&g_wake_mutex);
        }

        uint64_t now = now_us();
        size_t capture_backlog = cap_avail();
        size_t max_capture_backlog = (size_t)((g_cfg.rate * CAP_MAX_BACKLOG_MS) / 1000U);
        if (capture_backlog > max_capture_backlog) {
            size_t skipped = cap_skip_oldest(capture_backlog - max_capture_backlog);
            if (g_cfg.verbose && skipped > 0) {
                fprintf(stderr, "[sender] Descartados %zu frames de captura atrasados (cola limitada a %u ms).\n",
                        skipped, CAP_MAX_BACKLOG_MS);
            }
        }
        size_t n_frames = cap_read(read_buf, 1024U);
        bool has_signal = false;

        if (n_frames > 0) {
            float peak = pc_frames_peak_f32(read_buf, n_frames);
            if (peak > PC_SILENCE_THRESH) {
                has_signal = true;
                last_audio_us = now;
            }
        }

        if (st == ST_IDLE) {
            if (n_frames > 0) {
                for (size_t i = 0; i < n_frames; i++) {
                    preroll[preroll_w * 2U + 0U] = read_buf[i * 2U + 0U];
                    preroll[preroll_w * 2U + 1U] = read_buf[i * 2U + 1U];
                    preroll_w = (preroll_w + 1U) % preroll_cap;
                    if (preroll_count < preroll_cap) preroll_count++;
                }
            }
            if (has_signal) {
                if (g_cfg.verbose) fprintf(stderr, "[sender] Audio detectado en %s -> conectando con Pi...\n", g_cfg.sink_name);
                st = ST_CONNECTING;
            } else {
                continue;
            }
        }

        if (st == ST_RETRY_WAIT) {
            if (now >= last_audio_us && (now - last_audio_us) >= 1500000ULL) {
                if (g_cfg.verbose) fprintf(stderr, "[sender] Audio local pausado >=1.5s -> cancelando reintento de %ds\n", g_cfg.retry_interval_sec);
                preroll_w = preroll_count = 0;
                st = ST_IDLE;
                continue;
            }
            if (n_frames > 0) {
                for (size_t i = 0; i < n_frames; i++) {
                    preroll[preroll_w * 2U + 0U] = read_buf[i * 2U + 0U];
                    preroll[preroll_w * 2U + 1U] = read_buf[i * 2U + 1U];
                    preroll_w = (preroll_w + 1U) % preroll_cap;
                    if (preroll_count < preroll_cap) preroll_count++;
                }
            }
            if (now >= retry_deadline_us) {
                st = ST_CONNECTING;
            } else {
                continue;
            }
        }

        if (st == ST_CONNECTING) {
            tcp_fd = connect_best_pi(pi_ip, sizeof(pi_ip));
            if (tcp_fd < 0) {
                if (g_cfg.verbose) fprintf(stderr, "[sender] Pi no accesible. Reintento en %ds (si sigue sonando audio).\n", g_cfg.retry_interval_sec);
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            /* 3.1 PC -> PI: CHECK_BUSY */
            char line[256];
            if (!tcp_send_all(tcp_fd, "CHECK_BUSY\n", 11) || !tcp_recv_line(tcp_fd, line, sizeof(line), 800)) {
                close(tcp_fd);
                tcp_fd = -1;
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            /* 3.2 PI -> PC: "0" = free, "1 [reason]" = busy/unavailable */
            if (line[0] != '0') {
                fprintf(stderr, "[sender] Raspberry Pi no disponible (%s). Reintentando en %ds.\n", line, g_cfg.retry_interval_sec);
                fflush(stderr);
                close(tcp_fd);
                tcp_fd = -1;
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            /* 3.4.1 PC -> PI: REQ_PORT */
            char req[128];
            snprintf(req, sizeof(req), "REQ_PORT %s %u\n", g_hostname, g_cfg.rate);
            if (!tcp_send_all(tcp_fd, req, strlen(req)) || !tcp_recv_line(tcp_fd, line, sizeof(line), 1500)) {
                close(tcp_fd);
                tcp_fd = -1;
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            unsigned int udp_port = 0;
            if (sscanf(line, "PORT %u", &udp_port) != 1 || udp_port == 0 || udp_port > 65535) {
                fprintf(stderr, "[sender] Raspberry Pi no disponible / REQ_PORT rechazado (%s). Reintentando en %ds.\n", line, g_cfg.retry_interval_sec);
                fflush(stderr);
                close(tcp_fd);
                tcp_fd = -1;
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (udp_fd < 0) {
                close(tcp_fd);
                tcp_fd = -1;
                retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                st = ST_RETRY_WAIT;
                continue;
            }

            int sndbuf = 1024 * 1024;
            setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            int tos = 0xB8; /* DSCP EF */
            setsockopt(udp_fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

            struct sockaddr_in uaddr;
            memset(&uaddr, 0, sizeof(uaddr));
            uaddr.sin_family = AF_INET;
            uaddr.sin_port = htons((uint16_t)udp_port);
            inet_pton(AF_INET, pi_ip, &uaddr.sin_addr);
            (void)connect(udp_fd, (struct sockaddr*)&uaddr, sizeof(uaddr));

            /* Network bandwidth & RTT micro-probe */
            double mbps = 0.0, rtt_ms = 0.0;
            int loss_pct = 0;
            prof = run_speed_probe(udp_fd, &mbps, &rtt_ms, &loss_pct);

            char stream_cmd[160];
            snprintf(stream_cmd, sizeof(stream_cmd), "STREAM %u %s %u %.1f\n",
                     prof.stream_rate, prof.codec_label, prof.kbps, rtt_ms >= 0.0 ? rtt_ms : 0.0);
            (void)tcp_send_all(tcp_fd, stream_cmd, strlen(stream_cmd));

            fprintf(stdout, "[sender] Conectado a %s:%u | Enlace: %.1f Mbps, RTT: %.2f ms, loss: %d%% -> %s (%u kbps, %u frames/pkt)\n",
                    pi_ip, udp_port, mbps, rtt_ms, loss_pct, prof.codec_label, prof.kbps, prof.packet_frames);
            fflush(stdout);

            seq = 0;
            pack_fill = 0;
            memset(&adpcm_st, 0, sizeof(adpcm_st));
            last_ping_us = now_us();

            /* Flush 64 ms pre-roll buffer */
            if (preroll_count > 0) {
                size_t start = (preroll_w + preroll_cap - preroll_count) % preroll_cap;
                size_t flushed = 0;
                while (flushed < preroll_count) {
                    size_t batch = preroll_count - flushed;
                    if (batch > 512U) batch = 512U;
                    float tmp[512 * 2];
                    for (size_t i = 0; i < batch; i++) {
                        size_t idx = (start + flushed + i) % preroll_cap;
                        tmp[i * 2U + 0U] = preroll[idx * 2U + 0U];
                        tmp[i * 2U + 1U] = preroll[idx * 2U + 1U];
                    }
                    float tmp_ds[512 * 2];
                    size_t ds_n = maybe_downsample(tmp, batch, g_cfg.rate, prof.stream_rate, tmp_ds);
                    for (size_t i = 0; i < ds_n; i++) {
                        pack_buf[pack_fill * 2U + 0U] = tmp_ds[i * 2U + 0U];
                        pack_buf[pack_fill * 2U + 1U] = tmp_ds[i * 2U + 1U];
                        pack_fill++;
                        if (pack_fill == prof.packet_frames) {
                            send_audio_packet(udp_fd, &prof, pack_buf, pack_fill, &seq, &rng, &adpcm_st);
                            pack_fill = 0;
                        }
                    }
                    flushed += batch;
                }
                preroll_w = preroll_count = 0;
            }

            /* Set TCP control socket non-blocking so keepalive never stalls audio loop */
            {
                int tflags = fcntl(tcp_fd, F_GETFL, 0);
                if (tflags >= 0) (void)fcntl(tcp_fd, F_SETFL, tflags | O_NONBLOCK);
            }

            st = ST_STREAMING;
            continue; /* read_buf was already appended to preroll and flushed above */
        }

        if (st == ST_STREAMING) {
            if (n_frames > 0) {
                size_t ds_n = maybe_downsample(read_buf, n_frames, g_cfg.rate, prof.stream_rate, ds_buf);
                for (size_t i = 0; i < ds_n; i++) {
                    pack_buf[pack_fill * 2U + 0U] = ds_buf[i * 2U + 0U];
                    pack_buf[pack_fill * 2U + 1U] = ds_buf[i * 2U + 1U];
                    pack_fill++;
                    if (pack_fill == prof.packet_frames) {
                        send_audio_packet(udp_fd, &prof, pack_buf, pack_fill, &seq, &rng, &adpcm_st);
                        pack_fill = 0;
                    }
                }
            }

            /* Periodic TCP & UDP keepalive every 2 seconds (non-blocking TCP) */
            uint64_t t_now = now_us();
            if (t_now - last_ping_us >= 2000000ULL) {
                last_ping_us = t_now;
                ssize_t pn = send(tcp_fd, "PING\n", 5, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    if (g_cfg.verbose) fprintf(stderr, "[sender] Conexión TCP perdida con Pi.\n");
                    close(udp_fd);
                    close(tcp_fd);
                    udp_fd = tcp_fd = -1;
                    retry_deadline_us = t_now + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = has_signal ? ST_RETRY_WAIT : ST_IDLE;
                    continue;
                }
                uint8_t ping[PC_HDR_SIZE + 8U];
                pc_wr_header(ping, PC_PKT_PING, 0, seq, 0, 0, 8U);
                pc_wr_u64_le(ping + PC_HDR_SIZE, t_now);
                (void)send(udp_fd, ping, sizeof(ping), 0);
            }

            /* Drain non-blocking TCP replies (detect remote disconnect / UNAVAILABLE / preemption) */
            struct pollfd tpfd = { .fd = tcp_fd, .events = POLLIN, .revents = 0 };
            if (poll(&tpfd, 1, 0) > 0) {
                char drain[256];
                ssize_t rn = recv(tcp_fd, drain, sizeof(drain) - 1U, MSG_DONTWAIT);
                if (rn > 0) {
                    drain[rn] = '\0';
                    const char* msg = strstr(drain, "UNAVAILABLE");
                    if (msg != NULL) {
                        char clean[192];
                        size_t ci = 0;
                        while (msg[ci] != '\0' && msg[ci] != '\n' && msg[ci] != '\r' && ci + 1U < sizeof(clean)) {
                            clean[ci] = msg[ci];
                            ci++;
                        }
                        clean[ci] = '\0';
                        fprintf(stderr, "[sender] Raspberry Pi no disponible (%s). Desconectando...\n", clean);
                        fflush(stderr);
                        close(udp_fd);
                        close(tcp_fd);
                        udp_fd = tcp_fd = -1;
                        preroll_w = preroll_count = 0;
                        retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                        st = (now_us() - last_audio_us < 1500000ULL) ? ST_RETRY_WAIT : ST_IDLE;
                        continue;
                    }
                }
                if (rn == 0 || (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    if (g_cfg.verbose) fprintf(stderr, "[sender] Pi cerró la sesión de control.\n");
                    close(udp_fd);
                    close(tcp_fd);
                    udp_fd = tcp_fd = -1;
                    preroll_w = preroll_count = 0;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = (now_us() - last_audio_us < 1500000ULL) ? ST_RETRY_WAIT : ST_IDLE;
                    continue;
                }
            }

            /* Drain UDP PONGs */
            struct pollfd upfd = { .fd = udp_fd, .events = POLLIN, .revents = 0 };
            if (poll(&upfd, 1, 0) > 0) {
                uint8_t drain[128];
                (void)recv(udp_fd, drain, sizeof(drain), MSG_DONTWAIT);
            }

            /* 3.5 Silence auto-disconnect after idle_timeout_sec (default 60 s) */
            if ((t_now - last_audio_us) >= (uint64_t)g_cfg.idle_timeout_sec * 1000000ULL) {
                fprintf(stdout, "[sender] Silencio continuo durante %ds -> desconectando (BYE).\n", g_cfg.idle_timeout_sec);
                fflush(stdout);
                (void)tcp_send_all(tcp_fd, "BYE\n", 4);
                uint8_t bye[PC_HDR_SIZE];
                pc_wr_header(bye, PC_PKT_BYE, 0, seq, 0, 0, 0);
                (void)send(udp_fd, bye, sizeof(bye), 0);
                close(udp_fd);
                close(tcp_fd);
                udp_fd = tcp_fd = -1;
                preroll_w = preroll_count = 0;
                pack_fill = 0;
                st = ST_IDLE;
            }
        }
    }

    if (st == ST_STREAMING) {
        if (udp_fd >= 0) {
            uint8_t bye[PC_HDR_SIZE];
            pc_wr_header(bye, PC_PKT_BYE, 0, seq, 0, 0, 0);
            (void)send(udp_fd, bye, sizeof(bye), 0);
        }
        if (tcp_fd >= 0) {
            (void)tcp_send_all(tcp_fd, "BYE\n", 4);
        }
    }
    if (udp_fd >= 0) close(udp_fd);
    if (tcp_fd >= 0) close(tcp_fd);
    free(preroll);
    free(pack_buf);
    return NULL;
}

/* --- PulseAudio / PipeWire Async Callbacks --- */
typedef struct {
    pa_threaded_mainloop* ml;
    bool done;
    bool exists;
    uint32_t module_idx;
} PaOpCtx;

static void ctx_state_cb(pa_context* c, void* ud) {
    pa_threaded_mainloop* ml = (pa_threaded_mainloop*)ud;
    pa_context_state_t s = pa_context_get_state(c);
    if (s == PA_CONTEXT_READY || s == PA_CONTEXT_FAILED || s == PA_CONTEXT_TERMINATED) {
        pa_threaded_mainloop_signal(ml, 0);
    }
}

static void sink_check_cb(pa_context* c, const pa_sink_info* info, int eol, void* ud) {
    (void)c;
    PaOpCtx* op = (PaOpCtx*)ud;
    if (info != NULL) {
        op->exists = true;
    }
    if (eol != 0) {
        op->done = true;
        pa_threaded_mainloop_signal(op->ml, 0);
    }
}

static void load_mod_cb(pa_context* c, uint32_t idx, void* ud) {
    (void)c;
    PaOpCtx* op = (PaOpCtx*)ud;
    op->module_idx = idx;
    op->done = true;
    pa_threaded_mainloop_signal(op->ml, 0);
}

static void unload_mod_cb(pa_context* c, int success, void* ud) {
    (void)c;
    (void)success;
    PaOpCtx* op = (PaOpCtx*)ud;
    op->done = true;
    pa_threaded_mainloop_signal(op->ml, 0);
}

static void stream_read_cb(pa_stream* s, size_t nbytes, void* ud) {
    (void)nbytes;
    (void)ud;
    const void* data = NULL;
    size_t len = 0;
    while (pa_stream_peek(s, &data, &len) == 0 && len > 0) {
        if (data != NULL) {
            size_t frames = len / (2U * sizeof(float));
            if (frames > 0) {
                cap_write((const float*)data, frames);
                pthread_mutex_lock(&g_wake_mutex);
                pthread_cond_signal(&g_wake_cond);
                pthread_mutex_unlock(&g_wake_mutex);
            }
        }
        pa_stream_drop(s);
    }
}

static void print_help(const char* prog) {
    printf("Uso: %s [opciones]\n"
           "  --host <ip/host>        Host o IP de la Raspberry Pi (auto-discovery si se omite)\n"
           "  --ctrl-port <puerto>    Puerto TCP/UDP de control (defecto: 4010)\n"
           "  --rate <Hz>             Frecuencia de captura: 44100, 48000, 88200 o 96000 (defecto: 48000)\n"
           "  --sink-name <nombre>    Nombre del sink virtual PipeWire/PulseAudio (defecto: rpi_cdplayer)\n"
           "  --idle-timeout <seg>    Segundos de silencio antes de desconectar (defecto: 60)\n"
           "  --retry-interval <seg>  Segundos entre reintentos si la Pi está ocupada/apagada (defecto: 20)\n"
           "  --set-default           Fija el sink virtual como salida predeterminada del sistema\n"
           "  --verbose               Muestra trazas detalladas de estado\n"
           "  --help                  Muestra esta ayuda\n",
           prog);
}

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            g_cfg.host_override = argv[++i];
        } else if (strcmp(argv[i], "--ctrl-port") == 0 && i + 1 < argc) {
            g_cfg.ctrl_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            g_cfg.rate = pc_is_supported_rate((uint32_t)atoi(argv[++i]));
        } else if (strcmp(argv[i], "--sink-name") == 0 && i + 1 < argc) {
            g_cfg.sink_name = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout") == 0 && i + 1 < argc) {
            g_cfg.idle_timeout_sec = atoi(argv[++i]);
            if (g_cfg.idle_timeout_sec < 1) g_cfg.idle_timeout_sec = 1;
        } else if (strcmp(argv[i], "--retry-interval") == 0 && i + 1 < argc) {
            g_cfg.retry_interval_sec = atoi(argv[++i]);
            if (g_cfg.retry_interval_sec < 1) g_cfg.retry_interval_sec = 1;
        } else if (strcmp(argv[i], "--set-default") == 0) {
            g_cfg.set_default = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            g_cfg.verbose = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help(argv[0]);
            return 0;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    configure_sudo_pulse_environment();
    request_audio_priority();

    if (gethostname(g_hostname, sizeof(g_hostname) - 1U) != 0) {
        strcpy(g_hostname, "linux-pc");
    }
    init_cache_path();

    fprintf(stdout, "=== RPi Hi-Fi Audio Sender (Linux PipeWire/PulseAudio) ===\n");
    fprintf(stdout, "Sink virtual: %s | Captura: %u Hz float32 | Idle: %ds | Retry: %ds\n",
            g_cfg.sink_name, g_cfg.rate, g_cfg.idle_timeout_sec, g_cfg.retry_interval_sec);
    fflush(stdout);

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wake_cond, &cattr);
    pthread_condattr_destroy(&cattr);

    pthread_t net_th;
    pthread_create(&net_th, NULL, net_worker_func, NULL);

    while (!g_quit) {
        pa_threaded_mainloop* ml = pa_threaded_mainloop_new();
        if (!ml) {
            sleep(2);
            continue;
        }
        pa_mainloop_api* api = pa_threaded_mainloop_get_api(ml);
        pa_context* ctx = pa_context_new(api, "RPi-HiFi-Sender");
        if (!ctx) {
            pa_threaded_mainloop_free(ml);
            sleep(2);
            continue;
        }

        pa_context_set_state_callback(ctx, ctx_state_cb, ml);
        pa_threaded_mainloop_lock(ml);
        if (pa_threaded_mainloop_start(ml) < 0) {
            pa_threaded_mainloop_unlock(ml);
            pa_context_unref(ctx);
            pa_threaded_mainloop_free(ml);
            sleep(2);
            continue;
        }

        if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
            pa_threaded_mainloop_unlock(ml);
            pa_threaded_mainloop_stop(ml);
            pa_context_unref(ctx);
            pa_threaded_mainloop_free(ml);
            sleep(2);
            continue;
        }

        while (!g_quit) {
            pa_context_state_t cs = pa_context_get_state(ctx);
            if (cs == PA_CONTEXT_READY || cs == PA_CONTEXT_FAILED || cs == PA_CONTEXT_TERMINATED) break;
            pa_threaded_mainloop_wait(ml);
        }

        if (g_quit || pa_context_get_state(ctx) != PA_CONTEXT_READY) {
            pa_threaded_mainloop_unlock(ml);
            pa_context_disconnect(ctx);
            pa_threaded_mainloop_stop(ml);
            pa_context_unref(ctx);
            pa_threaded_mainloop_free(ml);
            if (!g_quit) sleep(2);
            continue;
        }

        /* Ensure virtual null sink exists */
        uint32_t loaded_mod = PA_INVALID_INDEX;
        PaOpCtx check_op = { .ml = ml, .done = false, .exists = false, .module_idx = PA_INVALID_INDEX };
        pa_operation* o = pa_context_get_sink_info_by_name(ctx, g_cfg.sink_name, sink_check_cb, &check_op);
        while (o && !check_op.done && !g_quit) pa_threaded_mainloop_wait(ml);
        if (o) pa_operation_unref(o);

        if (!check_op.exists && !g_quit) {
            char mod_args[256];
            snprintf(mod_args, sizeof(mod_args),
                     "sink_name=%s sink_properties=device.description=RPi_HiFi_SMSL_SU1 format=float32le rate=%u channels=2",
                     g_cfg.sink_name, g_cfg.rate);
            PaOpCtx load_op = { .ml = ml, .done = false, .exists = false, .module_idx = PA_INVALID_INDEX };
            o = pa_context_load_module(ctx, "module-null-sink", mod_args, load_mod_cb, &load_op);
            while (o && !load_op.done && !g_quit) pa_threaded_mainloop_wait(ml);
            if (o) pa_operation_unref(o);
            loaded_mod = load_op.module_idx;
            if (loaded_mod != PA_INVALID_INDEX) {
                fprintf(stdout, "[sender] Dispositivo virtual '%s' creado (module %u)\n", g_cfg.sink_name, loaded_mod);
                fflush(stdout);
            }
        }

        if (g_cfg.set_default && !g_quit) {
            pa_operation* do_op = pa_context_set_default_sink(ctx, g_cfg.sink_name, NULL, NULL);
            if (do_op) pa_operation_unref(do_op);
        }

        /* Open low-latency monitor capture stream */
        pa_sample_spec ss = {
            .format = PA_SAMPLE_FLOAT32LE,
            .rate = g_cfg.rate,
            .channels = 2
        };
        pa_proplist* props = pa_proplist_new();
        if (props) {
            char lat_str[32];
            snprintf(lat_str, sizeof(lat_str), "%u/%u", g_cfg.rate / 200U, g_cfg.rate); /* 5 ms quantum request */
            pa_proplist_sets(props, "node.latency", lat_str);
            pa_proplist_sets(props, PA_PROP_MEDIA_ROLE, "music");
        }
        pa_stream* stream = pa_stream_new_with_proplist(ctx, "RPi Hi-Fi Monitor", &ss, NULL, props);
        if (props) pa_proplist_free(props);
        char monitor_name[160];
        snprintf(monitor_name, sizeof(monitor_name), "%s.monitor", g_cfg.sink_name);

        uint32_t frag_frames = g_cfg.rate / 400U; /* 2.5 ms */
        if (frag_frames < 64U) frag_frames = 64U;
        pa_buffer_attr ba;
        ba.maxlength = (uint32_t)-1;
        ba.tlength = (uint32_t)-1;
        ba.prebuf = (uint32_t)-1;
        ba.minreq = (uint32_t)-1;
        ba.fragsize = frag_frames * 2U * sizeof(float);

        pa_stream_set_read_callback(stream, stream_read_cb, NULL);
        if (pa_stream_connect_record(stream, monitor_name, &ba,
                (pa_stream_flags_t)(PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE)) == 0) {
            atomic_store_explicit(&g_pa_ready, true, memory_order_release);
            fprintf(stdout, "[sender] Escuchando %s (frag %.1f ms). Listo en espera pasiva.\n",
                    monitor_name, ((double)frag_frames * 1000.0) / (double)g_cfg.rate);
            fflush(stdout);

            while (!g_quit) {
                pa_context_state_t cs = pa_context_get_state(ctx);
                pa_stream_state_t ss_st = pa_stream_get_state(stream);
                if (cs != PA_CONTEXT_READY || ss_st == PA_STREAM_FAILED || ss_st == PA_STREAM_TERMINATED) {
                    break;
                }
                pa_threaded_mainloop_unlock(ml);
                usleep(200000);
                pa_threaded_mainloop_lock(ml);
            }
        }

        atomic_store_explicit(&g_pa_ready, false, memory_order_release);
        pa_stream_disconnect(stream);
        pa_stream_unref(stream);

        if (loaded_mod != PA_INVALID_INDEX && pa_context_get_state(ctx) == PA_CONTEXT_READY) {
            PaOpCtx u_op = { .ml = ml, .done = false, .exists = false, .module_idx = PA_INVALID_INDEX };
            o = pa_context_unload_module(ctx, loaded_mod, unload_mod_cb, &u_op);
            while (o && !u_op.done) pa_threaded_mainloop_wait(ml);
            if (o) pa_operation_unref(o);
            fprintf(stdout, "[sender] Dispositivo virtual '%s' eliminado.\n", g_cfg.sink_name);
            fflush(stdout);
        }

        pa_threaded_mainloop_unlock(ml);
        pa_context_disconnect(ctx);
        pa_threaded_mainloop_stop(ml);
        pa_context_unref(ctx);
        pa_threaded_mainloop_free(ml);

        if (!g_quit) {
            sleep(2);
        }
    }

    pthread_mutex_lock(&g_wake_mutex);
    pthread_cond_broadcast(&g_wake_cond);
    pthread_mutex_unlock(&g_wake_mutex);
    pthread_join(net_th, NULL);
    return 0;
}
