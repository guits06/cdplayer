#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS

#include "pc_protocol.h"

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmsystem.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Explicit GUID definitions verified against MinGW-w64 headers (avoids libuuid gaps) */
static const GUID PC_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e,0x3d, 0xc4,0x57,0x92,0x91,0x69,0x2e }
};
static const GUID PC_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7,0x46, 0xde,0x8d,0xb6,0x36,0x17,0xe6 }
};
static const GUID PC_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1,0x78, 0xc2,0xf5,0x68,0xa7,0x03,0xb2 }
};
static const GUID PC_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, { 0xa4,0xde, 0x18,0x5c,0x39,0x5c,0xd3,0x17 }
};
static const GUID PC_IID_IAudioSessionManager2 = {
    0x77aa99a0, 0x1bd6, 0x484f, { 0x8b,0xc7, 0x2c,0x65,0x4c,0x9a,0x9b,0x6f }
};
static const GUID PC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};

typedef HANDLE (WINAPI *PFN_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
typedef BOOL (WINAPI *PFN_AvRevertMmThreadCharacteristics)(HANDLE);

typedef enum {
    ST_IDLE = 0,
    ST_CONNECTING,
    ST_STREAMING,
    ST_RETRY_WAIT
} SenderState;

typedef struct {
    char host_override[128];
    char device_filter[128];
    uint16_t ctrl_port;
    int idle_timeout_sec;
    int retry_interval_sec;
    bool loopback_default;
    bool daemon_mode;
    bool verbose;
    bool list_devices;
    bool install_startup;
    bool uninstall_startup;
} WinConfig;

static WinConfig g_cfg = {
    .host_override = "",
    .device_filter = "",
    .ctrl_port = PC_CTRL_PORT,
    .idle_timeout_sec = PC_DEFAULT_IDLE_SEC,
    .retry_interval_sec = PC_DEFAULT_RETRY_SEC,
    .loopback_default = false,
    .daemon_mode = false,
    .verbose = false,
    .list_devices = false,
    .install_startup = false,
    .uninstall_startup = false
};

static volatile LONG g_quit = 0;
static char g_cached_ip[64] = {0};
static char g_cache_path[MAX_PATH] = {0};
static char g_hostname[64] = "windows-pc";
static LARGE_INTEGER g_qpc_freq;

static uint64_t now_us(void) {
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (uint64_t)((cnt.QuadPart * 1000000LL) / g_qpc_freq.QuadPart);
}

static BOOL WINAPI on_console_ctrl(DWORD sig) {
    if (sig == CTRL_C_EVENT || sig == CTRL_CLOSE_EVENT || sig == CTRL_BREAK_EVENT || sig == CTRL_SHUTDOWN_EVENT) {
        InterlockedExchange(&g_quit, 1);
        return TRUE;
    }
    return FALSE;
}

static void init_cache_path(void) {
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", g_cache_path, MAX_PATH - 40);
    if (n > 0 && n < MAX_PATH - 40) {
        strcat(g_cache_path, "\\cdplayer_pi_ip.txt");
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

static int handle_startup_reg(bool install) {
    HKEY hkey = NULL;
    LONG rc = RegOpenKeyExA(
        HKEY_CURRENT_USER,
        "Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        0,
        KEY_SET_VALUE,
        &hkey
    );
    if (rc != ERROR_SUCCESS) {
        fprintf(stderr, "Error abriendo registro Run (code=%ld)\n", rc);
        return 1;
    }

    if (install) {
        char exe_path[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameA(NULL, exe_path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            RegCloseKey(hkey);
            return 1;
        }
        char val[MAX_PATH + 32];
        snprintf(val, sizeof(val), "\"%s\" --daemon", exe_path);
        rc = RegSetValueExA(hkey, "RPiCdPlayerSender", 0, REG_SZ, (const BYTE*)val, (DWORD)(strlen(val) + 1));
        RegCloseKey(hkey);
        if (rc != ERROR_SUCCESS) {
            fprintf(stderr, "Error guardando clave de auto-arranque (code=%ld)\n", rc);
            return 1;
        }
        printf("Auto-arranque instalado: %s\n", val);
        return 0;
    } else {
        (void)RegDeleteValueA(hkey, "RPiCdPlayerSender");
        RegCloseKey(hkey);
        printf("Auto-arranque eliminado.\n");
        return 0;
    }
}

/* --- Networking Helpers (Winsock2) --- */
static SOCKET tcp_connect_timeout(const char* ip, uint16_t port, int timeout_ms) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    int rc = connect(s, (struct sockaddr*)&addr, sizeof(addr));
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (rc != 0) {
        fd_set wset, eset;
        FD_ZERO(&wset);
        FD_ZERO(&eset);
        FD_SET(s, &wset);
        FD_SET(s, &eset);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sr = select(0, NULL, &wset, &eset, &tv);
        if (sr <= 0 || FD_ISSET(s, &eset)) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        int so_err = 0;
        int err_len = sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&so_err, &err_len) != 0 || so_err != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    return s;
}

static bool tcp_send_all(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, (int)(len - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool tcp_recv_line(SOCKET s, char* buf, size_t cap, int timeout_ms) {
    size_t pos = 0;
    uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
    while (pos + 1U < cap) {
        uint64_t now = now_us();
        if (now >= deadline) return false;
        int rem_ms = (int)((deadline - now + 999ULL) / 1000ULL);
        fd_set rset;
        FD_ZERO(&rset);
        FD_SET(s, &rset);
        struct timeval tv;
        tv.tv_sec = rem_ms / 1000;
        tv.tv_usec = (rem_ms % 1000) * 1000;
        if (select(0, &rset, NULL, NULL, &tv) <= 0) return false;
        char c = 0;
        int n = recv(s, &c, 1, 0);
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
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
    BOOL bcast = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    dest.sin_port = htons(port);
    dest.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    (void)sendto(s, PC_DISCOVER_REQ, (int)strlen(PC_DISCOVER_REQ), 0, (struct sockaddr*)&dest, sizeof(dest));

    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(s, &rset);
    struct timeval tv = { 0, 150000 };
    if (select(0, &rset, NULL, NULL, &tv) > 0) {
        char buf[128];
        struct sockaddr_in src;
        int slen = sizeof(src);
        int n = recvfrom(s, buf, (int)(sizeof(buf) - 1U), 0, (struct sockaddr*)&src, &slen);
        if (n > 0) {
            buf[n] = '\0';
            if (strncmp(buf, PC_DISCOVER_REPLY, strlen(PC_DISCOVER_REPLY)) == 0) {
                bool ok = (inet_ntop(AF_INET, &src.sin_addr, out_ip, (socklen_t)cap) != NULL);
                closesocket(s);
                return ok;
            }
        }
    }
    closesocket(s);
    return false;
}

static SOCKET connect_best_pi(char* chosen_ip, size_t ip_cap) {
    char candidates[6][64];
    int n_cand = 0;

    #define ADD_WIN_IP(s) do { \
        const char* _s = (s); \
        if (_s && _s[0]) { \
            bool dup = false; \
            for (int _k = 0; _k < n_cand; _k++) { \
                if (strcmp(candidates[_k], _s) == 0) { dup = true; break; } \
            } \
            if (!dup && n_cand < 6) snprintf(candidates[n_cand++], sizeof(candidates[0]), "%s", _s); \
        } \
    } while (0)

    char env_host[128] = {0};
    GetEnvironmentVariableA("CDPLAYER_HOST", env_host, sizeof(env_host));

    if (g_cfg.host_override[0]) {
        char resolved[64];
        if (resolve_host_ipv4(g_cfg.host_override, resolved, sizeof(resolved))) ADD_WIN_IP(resolved);
    } else if (env_host[0]) {
        char resolved[64];
        if (resolve_host_ipv4(env_host, resolved, sizeof(resolved))) ADD_WIN_IP(resolved);
    } else {
        if (g_cached_ip[0]) ADD_WIN_IP(g_cached_ip);
        char disc_ip[64] = {0};
        if (discover_udp_pi(disc_ip, sizeof(disc_ip), g_cfg.ctrl_port)) ADD_WIN_IP(disc_ip);
        char resolved[64];
        if (resolve_host_ipv4("rpicdplayer.local", resolved, sizeof(resolved))) ADD_WIN_IP(resolved);
        if (resolve_host_ipv4("raspberrypi.local", resolved, sizeof(resolved))) ADD_WIN_IP(resolved);
        ADD_WIN_IP("192.168.0.212");
    }

    for (int i = 0; i < n_cand && !g_quit; i++) {
        SOCKET s = tcp_connect_timeout(candidates[i], g_cfg.ctrl_port, 500);
        if (s != INVALID_SOCKET) {
            snprintf(chosen_ip, ip_cap, "%.63s", candidates[i]);
            save_cached_ip(candidates[i]);
            return s;
        }
    }
    return INVALID_SOCKET;
}

static PcStreamProfile run_speed_probe(
    SOCKET udp_sock,
    uint32_t target_rate,
    double* out_mbps,
    double* out_rtt_ms,
    int* out_loss_pct
) {
    uint8_t probe_pkt[PC_PROBE_SIZE];
    memset(probe_pkt, 0x5A, sizeof(probe_pkt));

    for (uint32_t i = 0; i < PC_PROBE_COUNT; i++) {
        pc_wr_header(probe_pkt, PC_PKT_PROBE, 0, i, 0, 0, (uint16_t)(PC_PROBE_SIZE - PC_HDR_SIZE));
        (void)send(udp_sock, (const char*)probe_pkt, (int)sizeof(probe_pkt), 0);
    }

    uint8_t end_pkt[PC_HDR_SIZE + 8U];
    uint64_t t0 = now_us();
    pc_wr_header(end_pkt, PC_PKT_PROBE_END, 0, PC_PROBE_COUNT, 0, 0, 8U);
    pc_wr_u64_le(end_pkt + PC_HDR_SIZE, t0);
    (void)send(udp_sock, (const char*)end_pkt, (int)sizeof(end_pkt), 0);

    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(udp_sock, &rset);
    struct timeval tv = { 0, 150000 };
    if (select(0, &rset, NULL, NULL, &tv) > 0) {
        uint8_t ack[256];
        int n = recv(udp_sock, (char*)ack, (int)sizeof(ack), 0);
        if (n >= (int)(PC_HDR_SIZE + 20U) && pc_has_magic(ack, (size_t)n) && ack[5] == PC_PKT_PROBE_ACK) {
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
            return pc_select_stream_profile(target_rate, mbps, loss_pct, rtt_ms);
        }
    }

    *out_mbps = 0.0;
    *out_rtt_ms = -1.0;
    *out_loss_pct = 100;
    return pc_select_stream_profile(target_rate, 4.0, 5, 10.0);
}

static void send_audio_packet(
    SOCKET udp_sock,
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
    (void)send(udp_sock, (const char*)pkt, (int)(PC_HDR_SIZE + pay_len), 0);
}

/* --- Device Enumeration & Matching --- */
static bool get_device_name_utf8(IMMDevice* dev, char* out, size_t cap) {
    IPropertyStore* store = NULL;
    if (FAILED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &store)) || !store) {
        return false;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    bool ok = false;
    if (SUCCEEDED(IPropertyStore_GetValue(store, &PKEY_Device_FriendlyName, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
            WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, out, (int)cap, NULL, NULL);
            ok = true;
        }
        PropVariantClear(&pv);
    }
    IPropertyStore_Release(store);
    return ok;
}

static bool str_icontains(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (_strnicmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static IMMDevice* find_endpoint_by_substr(IMMDeviceEnumerator* en, EDataFlow flow, const char* needle, char* out_name, size_t cap) {
    IMMDeviceCollection* col = NULL;
    if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col)) || !col) {
        return NULL;
    }
    UINT count = 0;
    IMMDeviceCollection_GetCount(col, &count);
    IMMDevice* found = NULL;
    for (UINT i = 0; i < count; i++) {
        IMMDevice* dev = NULL;
        if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
            char name[256] = {0};
            if (get_device_name_utf8(dev, name, sizeof(name)) && str_icontains(name, needle)) {
                if (out_name && cap > 0) snprintf(out_name, cap, "%s", name);
                found = dev;
                break;
            }
            IMMDevice_Release(dev);
        }
    }
    IMMDeviceCollection_Release(col);
    return found;
}

static void list_all_devices(IMMDeviceEnumerator* en) {
    const EDataFlow flows[2] = { eRender, eCapture };
    const char* labels[2] = { "RENDER (Salida)", "CAPTURE (Entrada)" };
    for (int f = 0; f < 2; f++) {
        printf("=== %s ===\n", labels[f]);
        IMMDeviceCollection* col = NULL;
        if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flows[f], DEVICE_STATE_ACTIVE, &col)) || !col) continue;
        UINT count = 0;
        IMMDeviceCollection_GetCount(col, &count);
        for (UINT i = 0; i < count; i++) {
            IMMDevice* dev = NULL;
            if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
                char name[256] = {0};
                if (get_device_name_utf8(dev, name, sizeof(name))) {
                    printf("  [%u] %s\n", i, name);
                }
                IMMDevice_Release(dev);
            }
        }
        IMMDeviceCollection_Release(col);
    }
}

/* Check IAudioSessionManager2 for any active session on the render endpoint */
static bool any_active_audio_session(IAudioSessionManager2* mgr) {
    if (!mgr) return false;
    IAudioSessionEnumerator* se = NULL;
    if (FAILED(IAudioSessionManager2_GetSessionEnumerator(mgr, &se)) || !se) {
        return false;
    }
    int count = 0;
    IAudioSessionEnumerator_GetCount(se, &count);
    bool active = false;
    for (int i = 0; i < count; i++) {
        IAudioSessionControl* ctrl = NULL;
        if (SUCCEEDED(IAudioSessionEnumerator_GetSession(se, i, &ctrl)) && ctrl) {
            AudioSessionState st = AudioSessionStateInactive;
            if (SUCCEEDED(IAudioSessionControl_GetState(ctrl, &st)) && st == AudioSessionStateActive) {
                active = true;
            }
            IAudioSessionControl_Release(ctrl);
            if (active) break;
        }
    }
    IAudioSessionEnumerator_Release(se);
    return active;
}

/* 4-point Hermite cubic interpolation helper */
static inline float hermite4(float y0, float y1, float y2, float y3, float t) {
    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

static size_t convert_mix_to_f32(
    const BYTE* data,
    UINT32 num_frames,
    DWORD flags,
    const WAVEFORMATEX* fmt,
    bool is_float,
    float* out_f32
) {
    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
        memset(out_f32, 0, (size_t)num_frames * 2U * sizeof(float));
        return num_frames;
    }
    WORD bits = fmt->wBitsPerSample;
    WORD ch = fmt->nChannels;
    WORD align = fmt->nBlockAlign;

    for (UINT32 f = 0; f < num_frames; f++) {
        const BYTE* p = data + (size_t)f * align;
        float l = 0.0f, r = 0.0f;
        if (is_float && bits == 32) {
            const float* fp = (const float*)p;
            l = fp[0];
            r = (ch > 1) ? fp[1] : l;
        } else if (bits == 16) {
            const int16_t* sp = (const int16_t*)p;
            l = (float)sp[0] / 32768.0f;
            r = (ch > 1) ? ((float)sp[1] / 32768.0f) : l;
        } else if (bits == 24) {
            uint32_t ul = ((uint32_t)p[0] << 8) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 24);
            l = (float)((int32_t)ul) / 2147483648.0f;
            if (ch > 1) {
                uint32_t ur = ((uint32_t)p[3] << 8) | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
                r = (float)((int32_t)ur) / 2147483648.0f;
            } else {
                r = l;
            }
        } else if (bits == 32) {
            const int32_t* ip = (const int32_t*)p;
            l = (float)ip[0] / 2147483648.0f;
            r = (ch > 1) ? ((float)ip[1] / 2147483648.0f) : l;
        }
        out_f32[f * 2U + 0U] = l;
        out_f32[f * 2U + 1U] = r;
    }
    return num_frames;
}

static void print_help(const char* prog) {
    printf("Uso: %s [opciones]\n"
           "  --host <ip/host>        Host o IP de la Raspberry Pi (auto-discovery si se omite)\n"
           "  --ctrl-port <puerto>    Puerto TCP/UDP de control (defecto: 4010)\n"
           "  --device <texto>        Subcadena del dispositivo virtual (auto-detecta VB-Cable)\n"
           "  --loopback-default      Usa WASAPI Loopback sobre la salida predeterminada\n"
           "  --idle-timeout <seg>    Segundos de silencio antes de desconectar (defecto: 60)\n"
           "  --retry-interval <seg>  Segundos entre reintentos si la Pi está ocupada/apagada (defecto: 20)\n"
           "  --daemon                Oculta la consola (modo segundo plano)\n"
           "  --install-startup       Registra auto-arranque en Windows (HKCU\\...\\Run)\n"
           "  --uninstall-startup     Elimina el auto-arranque de Windows\n"
           "  --list-devices          Lista los dispositivos WASAPI activos\n"
           "  --verbose               Muestra trazas detalladas\n"
           "  --help                  Muestra esta ayuda\n",
           prog);
}

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            snprintf(g_cfg.host_override, sizeof(g_cfg.host_override), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--ctrl-port") == 0 && i + 1 < argc) {
            g_cfg.ctrl_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            snprintf(g_cfg.device_filter, sizeof(g_cfg.device_filter), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--loopback-default") == 0) {
            g_cfg.loopback_default = true;
        } else if (strcmp(argv[i], "--idle-timeout") == 0 && i + 1 < argc) {
            g_cfg.idle_timeout_sec = atoi(argv[++i]);
            if (g_cfg.idle_timeout_sec < 1) g_cfg.idle_timeout_sec = 1;
        } else if (strcmp(argv[i], "--retry-interval") == 0 && i + 1 < argc) {
            g_cfg.retry_interval_sec = atoi(argv[++i]);
            if (g_cfg.retry_interval_sec < 1) g_cfg.retry_interval_sec = 1;
        } else if (strcmp(argv[i], "--daemon") == 0) {
            g_cfg.daemon_mode = true;
        } else if (strcmp(argv[i], "--install-startup") == 0) {
            g_cfg.install_startup = true;
        } else if (strcmp(argv[i], "--uninstall-startup") == 0) {
            g_cfg.uninstall_startup = true;
        } else if (strcmp(argv[i], "--list-devices") == 0) {
            g_cfg.list_devices = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            g_cfg.verbose = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help(argv[0]);
            return 0;
        }
    }

    if (g_cfg.install_startup) return handle_startup_reg(true);
    if (g_cfg.uninstall_startup) return handle_startup_reg(false);
    if (g_cfg.daemon_mode) {
        FreeConsole();
    }

    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
    QueryPerformanceFrequency(&g_qpc_freq);
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    /* Elevate audio thread using MMCSS "Pro Audio" if avrt.dll is present */
    HMODULE hAvrt = LoadLibraryA("avrt.dll");
    HANDLE hMmcss = NULL;
    PFN_AvRevertMmThreadCharacteristics fnAvRevert = NULL;
    if (hAvrt) {
        PFN_AvSetMmThreadCharacteristicsW fnAvSet = (PFN_AvSetMmThreadCharacteristicsW)
            (void*)GetProcAddress(hAvrt, "AvSetMmThreadCharacteristicsW");
        fnAvRevert = (PFN_AvRevertMmThreadCharacteristics)
            (void*)GetProcAddress(hAvrt, "AvRevertMmThreadCharacteristics");
        if (fnAvSet) {
            DWORD task_idx = 0;
            hMmcss = fnAvSet(L"Pro Audio", &task_idx);
        }
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "Error iniciando Winsock2\n");
        return 1;
    }
    if (gethostname(g_hostname, (int)sizeof(g_hostname) - 1) != 0) {
        strcpy(g_hostname, "windows-pc");
    }
    init_cache_path();

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        WSACleanup();
        return 1;
    }

    IMMDeviceEnumerator* en = NULL;
    hr = CoCreateInstance(&PC_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &PC_IID_IMMDeviceEnumerator, (void**)&en);
    if (FAILED(hr) || !en) {
        fprintf(stderr, "Error creando IMMDeviceEnumerator (0x%lx)\n", (unsigned long)hr);
        CoUninitialize();
        WSACleanup();
        return 1;
    }

    if (g_cfg.list_devices) {
        list_all_devices(en);
        IMMDeviceEnumerator_Release(en);
        CoUninitialize();
        WSACleanup();
        return 0;
    }

    /* Outer resilience loop: waits for VB-Cable or target device at boot */
    while (!g_quit) {
        IMMDevice* cap_dev = NULL;
        IMMDevice* session_dev = NULL;
        bool use_loopback = false;
        char dev_name[256] = {0};

        if (g_cfg.device_filter[0]) {
            cap_dev = find_endpoint_by_substr(en, eCapture, g_cfg.device_filter, dev_name, sizeof(dev_name));
            if (!cap_dev) {
                cap_dev = find_endpoint_by_substr(en, eRender, g_cfg.device_filter, dev_name, sizeof(dev_name));
                if (cap_dev) use_loopback = true;
            }
            if (use_loopback && cap_dev) {
                IMMDevice_AddRef(cap_dev);
                session_dev = cap_dev;
            }
        } else if (g_cfg.loopback_default) {
            if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &cap_dev)) && cap_dev) {
                use_loopback = true;
                get_device_name_utf8(cap_dev, dev_name, sizeof(dev_name));
                IMMDevice_AddRef(cap_dev);
                session_dev = cap_dev;
            }
        } else {
            /* Prefer VB-Cable Output capture pin (event-driven, dedicated virtual device) */
            cap_dev = find_endpoint_by_substr(en, eCapture, "CABLE Output", dev_name, sizeof(dev_name));
            session_dev = find_endpoint_by_substr(en, eRender, "CABLE Input", NULL, 0);
            if (!cap_dev && session_dev) {
                IMMDevice_AddRef(session_dev);
                cap_dev = session_dev;
                use_loopback = true;
                get_device_name_utf8(cap_dev, dev_name, sizeof(dev_name));
            }
        }

        if (!cap_dev) {
            if (!g_cfg.daemon_mode && g_cfg.verbose) {
                fprintf(stderr, "[win-sender] Esperando dispositivo virtual (VB-Cable Output/Input)...\n");
            }
            if (session_dev) IMMDevice_Release(session_dev);
            Sleep(5000);
            continue;
        }

        IAudioSessionManager2* sess_mgr = NULL;
        if (session_dev) {
            (void)IMMDevice_Activate(session_dev, &PC_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&sess_mgr);
        }

        IAudioClient* ac = NULL;
        if (FAILED(IMMDevice_Activate(cap_dev, &PC_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac)) || !ac) {
            if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
            if (session_dev) IMMDevice_Release(session_dev);
            IMMDevice_Release(cap_dev);
            Sleep(3000);
            continue;
        }

        WAVEFORMATEX* mix_fmt = NULL;
        if (FAILED(IAudioClient_GetMixFormat(ac, &mix_fmt)) || !mix_fmt) {
            IAudioClient_Release(ac);
            if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
            if (session_dev) IMMDevice_Release(session_dev);
            IMMDevice_Release(cap_dev);
            Sleep(3000);
            continue;
        }

        DWORD stream_flags = use_loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        bool event_driven = false;

        if (ev) {
            hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED,
                    stream_flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    200000 /* 20 ms */, 0, mix_fmt, NULL);
            if (SUCCEEDED(hr) && SUCCEEDED(IAudioClient_SetEventHandle(ac, ev))) {
                event_driven = true;
            } else {
                /* Some drivers reject event-driven loopback: cleanly recreate in polling mode */
                CloseHandle(ev);
                ev = NULL;
                IAudioClient_Release(ac);
                ac = NULL;
                if (FAILED(IMMDevice_Activate(cap_dev, &PC_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac)) || !ac) {
                    CoTaskMemFree(mix_fmt);
                    if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
                    if (session_dev) IMMDevice_Release(session_dev);
                    IMMDevice_Release(cap_dev);
                    Sleep(3000);
                    continue;
                }
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, 200000, 0, mix_fmt, NULL);
            }
        } else {
            hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, 200000, 0, mix_fmt, NULL);
        }

        if (FAILED(hr)) {
            if (ev) CloseHandle(ev);
            CoTaskMemFree(mix_fmt);
            IAudioClient_Release(ac);
            if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
            if (session_dev) IMMDevice_Release(session_dev);
            IMMDevice_Release(cap_dev);
            Sleep(3000);
            continue;
        }

        IAudioCaptureClient* cap_cli = NULL;
        if (FAILED(IAudioClient_GetService(ac, &PC_IID_IAudioCaptureClient, (void**)&cap_cli)) || !cap_cli) {
            if (ev) CloseHandle(ev);
            CoTaskMemFree(mix_fmt);
            IAudioClient_Release(ac);
            if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
            if (session_dev) IMMDevice_Release(session_dev);
            IMMDevice_Release(cap_dev);
            Sleep(3000);
            continue;
        }

        bool is_float = false;
        if (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            is_float = true;
        } else if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const WAVEFORMATEXTENSIBLE* ext = (const WAVEFORMATEXTENSIBLE*)mix_fmt;
            if (memcmp(&ext->SubFormat, &PC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0) {
                is_float = true;
            }
        }

        uint32_t in_rate = mix_fmt->nSamplesPerSec;
        bool native_rate = (in_rate == 44100U || in_rate == 48000U || in_rate == 88200U || in_rate == 96000U);
        uint32_t target_rate = native_rate ? in_rate : 48000U;

        if (!g_cfg.daemon_mode) {
            printf("[win-sender] Dispositivo: %s (%s, %u Hz, %s, event=%s)\n",
                   dev_name, use_loopback ? "loopback" : "capture", in_rate,
                   is_float ? "float32" : "pcm", event_driven ? "yes" : "poll");
            fflush(stdout);
        }

        IAudioClient_Start(ac);

        SenderState st = ST_IDLE;
        SOCKET tcp_sock = INVALID_SOCKET;
        SOCKET udp_sock = INVALID_SOCKET;
        uint32_t seq = 0;
        uint32_t rng = 0xCAFEBABEU;
        PcAdpcmState adpcm_st = { {0, 0}, {0, 0} };
        PcStreamProfile prof;
        memset(&prof, 0, sizeof(prof));

        uint64_t last_audio_us = 0;
        uint64_t retry_deadline_us = 0;
        uint64_t last_ping_us = 0;
        uint64_t last_sess_poll_us = 0;
        char pi_ip[64] = {0};

        size_t preroll_cap = (size_t)((target_rate * 16U) / 1000U);
        if (preroll_cap < 256U) preroll_cap = 256U;
        float* preroll = (float*)calloc(preroll_cap * 2U, sizeof(float));
        size_t preroll_w = 0, preroll_count = 0;

        float* pack_buf = (float*)calloc(PC_MAX_FRAME_BATCH * 2U, sizeof(float));
        size_t pack_fill = 0;
        float raw_buf[4096 * 2];
        float conv_buf[4096 * 2];
        float rs_hist[4 * 2] = {0};
        double rs_pos = 0.0;

        while (!g_quit) {
            if (event_driven && ev) {
                WaitForSingleObject(ev, 20);
            } else {
                Sleep(1);
            }

            size_t total_out = 0;
            bool dev_error = false;
            for (;;) {
                UINT32 pkt_len = 0;
                hr = IAudioCaptureClient_GetNextPacketSize(cap_cli, &pkt_len);
                if (FAILED(hr)) {
                    dev_error = true;
                    break;
                }
                if (pkt_len == 0) break;

                BYTE* data = NULL;
                UINT32 nframes = 0;
                DWORD flags = 0;
                hr = IAudioCaptureClient_GetBuffer(cap_cli, &data, &nframes, &flags, NULL, NULL);
                if (FAILED(hr)) {
                    dev_error = true;
                    break;
                }
                if (nframes > 4096U) nframes = 4096U;
                size_t got = convert_mix_to_f32(data, nframes, flags, mix_fmt, is_float, raw_buf);
                IAudioCaptureClient_ReleaseBuffer(cap_cli, nframes);

                if (native_rate) {
                    size_t copy = got;
                    if (total_out + copy > 4096U) copy = 4096U - total_out;
                    memcpy(conv_buf + total_out * 2U, raw_buf, copy * 2U * sizeof(float));
                    total_out += copy;
                } else {
                    /* 4-point Hermite cubic resample to 48000 Hz */
                    double step = (double)in_rate / 48000.0;
                    while (rs_pos + 2.0 < (double)got && total_out < 4096U) {
                        int idx = (int)rs_pos;
                        float frac = (float)(rs_pos - (double)idx);
                        float l[4], r[4];
                        for (int k = -1; k <= 2; k++) {
                            int si = idx + k;
                            if (si < 0) {
                                int hi = 3 + si;
                                if (hi < 0) hi = 0;
                                l[k + 1] = rs_hist[hi * 2 + 0];
                                r[k + 1] = rs_hist[hi * 2 + 1];
                            } else {
                                l[k + 1] = raw_buf[si * 2 + 0];
                                r[k + 1] = raw_buf[si * 2 + 1];
                            }
                        }
                        conv_buf[total_out * 2U + 0U] = hermite4(l[0], l[1], l[2], l[3], frac);
                        conv_buf[total_out * 2U + 1U] = hermite4(r[0], r[1], r[2], r[3], frac);
                        total_out++;
                        rs_pos += step;
                    }
                    rs_pos -= (double)got;
                    if (rs_pos < 0.0) rs_pos = 0.0;
                    if (got >= 3U) {
                        memcpy(rs_hist, raw_buf + (got - 3U) * 2U, 3U * 2U * sizeof(float));
                    }
                }
            }
            if (dev_error) break;

            uint64_t now = now_us();
            bool has_signal = (total_out > 0 && pc_frames_peak_f32(conv_buf, total_out) > PC_SILENCE_THRESH);

            /* Supplement PCM peak detection with IAudioSessionManager2 active session state */
            if (!has_signal && sess_mgr && (now - last_sess_poll_us >= 50000ULL)) {
                last_sess_poll_us = now;
                if (any_active_audio_session(sess_mgr) && total_out > 0) {
                    /* Only trigger immediately on PCM signal or active session transition */
                    has_signal = (pc_frames_peak_f32(conv_buf, total_out) > (PC_SILENCE_THRESH * 0.25f));
                }
            }
            if (has_signal) last_audio_us = now;

            if (st == ST_IDLE) {
                for (size_t i = 0; i < total_out; i++) {
                    preroll[preroll_w * 2U + 0U] = conv_buf[i * 2U + 0U];
                    preroll[preroll_w * 2U + 1U] = conv_buf[i * 2U + 1U];
                    preroll_w = (preroll_w + 1U) % preroll_cap;
                    if (preroll_count < preroll_cap) preroll_count++;
                }
                if (has_signal) {
                    st = ST_CONNECTING;
                } else {
                    continue;
                }
            }

            if (st == ST_RETRY_WAIT) {
                if (now >= last_audio_us && (now - last_audio_us) >= 1500000ULL) {
                    preroll_w = preroll_count = 0;
                    st = ST_IDLE;
                    continue;
                }
                for (size_t i = 0; i < total_out; i++) {
                    preroll[preroll_w * 2U + 0U] = conv_buf[i * 2U + 0U];
                    preroll[preroll_w * 2U + 1U] = conv_buf[i * 2U + 1U];
                    preroll_w = (preroll_w + 1U) % preroll_cap;
                    if (preroll_count < preroll_cap) preroll_count++;
                }
                if (now >= retry_deadline_us) st = ST_CONNECTING;
                else continue;
            }

            if (st == ST_CONNECTING) {
                tcp_sock = connect_best_pi(pi_ip, sizeof(pi_ip));
                if (tcp_sock == INVALID_SOCKET) {
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }

                char line[256];
                if (!tcp_send_all(tcp_sock, "CHECK_BUSY\n", 11) || !tcp_recv_line(tcp_sock, line, sizeof(line), 800)) {
                    closesocket(tcp_sock);
                    tcp_sock = INVALID_SOCKET;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }
                if (line[0] != '0') {
                    if (!g_cfg.daemon_mode) {
                        printf("[win-sender] Raspberry Pi no disponible (%s). Reintentando en %ds.\n", line, g_cfg.retry_interval_sec);
                        fflush(stdout);
                    }
                    closesocket(tcp_sock);
                    tcp_sock = INVALID_SOCKET;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }

                char req[128];
                snprintf(req, sizeof(req), "REQ_PORT %s %u\n", g_hostname, target_rate);
                unsigned int udp_port = 0;
                if (!tcp_send_all(tcp_sock, req, strlen(req)) ||
                    !tcp_recv_line(tcp_sock, line, sizeof(line), 1500)) {
                    closesocket(tcp_sock);
                    tcp_sock = INVALID_SOCKET;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }
                if (sscanf(line, "PORT %u", &udp_port) != 1 || udp_port == 0 || udp_port > 65535) {
                    if (!g_cfg.daemon_mode) {
                        printf("[win-sender] Raspberry Pi no disponible / REQ_PORT rechazado (%s). Reintentando en %ds.\n", line, g_cfg.retry_interval_sec);
                        fflush(stdout);
                    }
                    closesocket(tcp_sock);
                    tcp_sock = INVALID_SOCKET;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }

                udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (udp_sock == INVALID_SOCKET) {
                    closesocket(tcp_sock);
                    tcp_sock = INVALID_SOCKET;
                    retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                    st = ST_RETRY_WAIT;
                    continue;
                }

                int sndbuf = 1024 * 1024;
                setsockopt(udp_sock, SOL_SOCKET, SO_SNDBUF, (const char*)&sndbuf, sizeof(sndbuf));
                struct sockaddr_in uaddr;
                memset(&uaddr, 0, sizeof(uaddr));
                uaddr.sin_family = AF_INET;
                uaddr.sin_port = htons((uint16_t)udp_port);
                inet_pton(AF_INET, pi_ip, &uaddr.sin_addr);
                (void)connect(udp_sock, (struct sockaddr*)&uaddr, sizeof(uaddr));

                double mbps = 0.0, rtt_ms = 0.0;
                int loss_pct = 0;
                prof = run_speed_probe(udp_sock, target_rate, &mbps, &rtt_ms, &loss_pct);

                char scmd[160];
                snprintf(scmd, sizeof(scmd), "STREAM %u %s %u %.1f\n",
                         prof.stream_rate, prof.codec_label, prof.kbps, rtt_ms >= 0.0 ? rtt_ms : 0.0);
                (void)tcp_send_all(tcp_sock, scmd, strlen(scmd));

                if (!g_cfg.daemon_mode) {
                    printf("[win-sender] Conectado a %s:%u | %.1f Mbps, RTT %.2f ms, loss %d%% -> %s\n",
                           pi_ip, udp_port, mbps, rtt_ms, loss_pct, prof.codec_label);
                    fflush(stdout);
                }

                seq = 0;
                pack_fill = 0;
                memset(&adpcm_st, 0, sizeof(adpcm_st));
                last_ping_us = now_us();

                /* Flush 64 ms pre-roll */
                size_t start = (preroll_w + preroll_cap - preroll_count) % preroll_cap;
                for (size_t i = 0; i < preroll_count; i++) {
                    size_t idx = (start + i) % preroll_cap;
                    pack_buf[pack_fill * 2U + 0U] = preroll[idx * 2U + 0U];
                    pack_buf[pack_fill * 2U + 1U] = preroll[idx * 2U + 1U];
                    pack_fill++;
                    if (pack_fill == prof.packet_frames) {
                        send_audio_packet(udp_sock, &prof, pack_buf, pack_fill, &seq, &rng, &adpcm_st);
                        pack_fill = 0;
                    }
                }
                preroll_w = preroll_count = 0;
                {
                    u_long nb = 1;
                    (void)ioctlsocket(tcp_sock, FIONBIO, &nb);
                }
                st = ST_STREAMING;
                continue;
            }

            if (st == ST_STREAMING) {
                for (size_t i = 0; i < total_out; i++) {
                    pack_buf[pack_fill * 2U + 0U] = conv_buf[i * 2U + 0U];
                    pack_buf[pack_fill * 2U + 1U] = conv_buf[i * 2U + 1U];
                    pack_fill++;
                    if (pack_fill == prof.packet_frames) {
                        send_audio_packet(udp_sock, &prof, pack_buf, pack_fill, &seq, &rng, &adpcm_st);
                        pack_fill = 0;
                    }
                }

                uint64_t t_now = now_us();
                if (t_now - last_ping_us >= 2000000ULL) {
                    last_ping_us = t_now;
                    int pn = send(tcp_sock, "PING\n", 5, 0);
                    if (pn == 0 || (pn == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)) {
                        closesocket(udp_sock);
                        closesocket(tcp_sock);
                        udp_sock = tcp_sock = INVALID_SOCKET;
                        retry_deadline_us = t_now + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                        st = has_signal ? ST_RETRY_WAIT : ST_IDLE;
                        continue;
                    }
                    uint8_t ping[PC_HDR_SIZE + 8U];
                    pc_wr_header(ping, PC_PKT_PING, 0, seq, 0, 0, 8U);
                    pc_wr_u64_le(ping + PC_HDR_SIZE, t_now);
                    (void)send(udp_sock, (const char*)ping, (int)sizeof(ping), 0);
                }

                /* Non-blocking drain of TCP replies & UDP PONGs */
                fd_set tr;
                FD_ZERO(&tr);
                FD_SET(tcp_sock, &tr);
                struct timeval tv0 = { 0, 0 };
                if (select(0, &tr, NULL, NULL, &tv0) > 0) {
                    char drain[256];
                    int rn = recv(tcp_sock, drain, (int)(sizeof(drain) - 1U), 0);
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
                            if (!g_cfg.daemon_mode) {
                                printf("[win-sender] Raspberry Pi no disponible (%s). Desconectando...\n", clean);
                                fflush(stdout);
                            }
                            closesocket(udp_sock);
                            closesocket(tcp_sock);
                            udp_sock = tcp_sock = INVALID_SOCKET;
                            preroll_w = preroll_count = 0;
                            retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                            st = (now_us() - last_audio_us < 1500000ULL) ? ST_RETRY_WAIT : ST_IDLE;
                            continue;
                        }
                    }
                    if (rn <= 0) {
                        closesocket(udp_sock);
                        closesocket(tcp_sock);
                        udp_sock = tcp_sock = INVALID_SOCKET;
                        preroll_w = preroll_count = 0;
                        retry_deadline_us = now_us() + (uint64_t)g_cfg.retry_interval_sec * 1000000ULL;
                        st = (now_us() - last_audio_us < 1500000ULL) ? ST_RETRY_WAIT : ST_IDLE;
                        continue;
                    }
                }
                fd_set ur;
                FD_ZERO(&ur);
                FD_SET(udp_sock, &ur);
                if (select(0, &ur, NULL, NULL, &tv0) > 0) {
                    char drain[128];
                    (void)recv(udp_sock, drain, sizeof(drain), 0);
                }

                /* 3.5 Silence auto-disconnect after idle_timeout_sec (default 60 s) */
                if ((t_now - last_audio_us) >= (uint64_t)g_cfg.idle_timeout_sec * 1000000ULL) {
                    (void)tcp_send_all(tcp_sock, "BYE\n", 4);
                    uint8_t bye[PC_HDR_SIZE];
                    pc_wr_header(bye, PC_PKT_BYE, 0, seq, 0, 0, 0);
                    (void)send(udp_sock, (const char*)bye, (int)sizeof(bye), 0);
                    closesocket(udp_sock);
                    closesocket(tcp_sock);
                    udp_sock = tcp_sock = INVALID_SOCKET;
                    preroll_w = preroll_count = 0;
                    pack_fill = 0;
                    st = ST_IDLE;
                }
            }
        }

        if (st == ST_STREAMING) {
            if (udp_sock != INVALID_SOCKET) {
                uint8_t bye[PC_HDR_SIZE];
                pc_wr_header(bye, PC_PKT_BYE, 0, seq, 0, 0, 0);
                (void)send(udp_sock, (const char*)bye, (int)sizeof(bye), 0);
            }
            if (tcp_sock != INVALID_SOCKET) (void)tcp_send_all(tcp_sock, "BYE\n", 4);
        }
        if (udp_sock != INVALID_SOCKET) closesocket(udp_sock);
        if (tcp_sock != INVALID_SOCKET) closesocket(tcp_sock);
        free(preroll);
        free(pack_buf);

        IAudioClient_Stop(ac);
        IAudioCaptureClient_Release(cap_cli);
        if (ev) CloseHandle(ev);
        CoTaskMemFree(mix_fmt);
        IAudioClient_Release(ac);
        if (sess_mgr) IAudioSessionManager2_Release(sess_mgr);
        if (session_dev) IMMDevice_Release(session_dev);
        IMMDevice_Release(cap_dev);

        if (!g_quit) Sleep(2000);
    }

    IMMDeviceEnumerator_Release(en);
    CoUninitialize();
    WSACleanup();
    if (fnAvRevert && hMmcss) fnAvRevert(hMmcss);
    if (hAvrt) FreeLibrary(hAvrt);
    timeEndPeriod(1);
    return 0;
}
