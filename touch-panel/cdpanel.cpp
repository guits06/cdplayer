#include <SDL2/SDL.h>
#if defined(__has_include)
  #if __has_include(<SDL2/SDL_ttf.h>)
    #include <SDL2/SDL_ttf.h>
  #elif __has_include(<SDL_ttf.h>)
    #include <SDL_ttf.h>
  #else
    #include <SDL2/SDL_ttf.h>
  #endif
#else
  #include <SDL2/SDL_ttf.h>
#endif
#if defined(__has_include)
  #if __has_include(<SDL2/SDL_image.h>)
    #include <SDL2/SDL_image.h>
  #else
    #include <SDL_image.h>
  #endif
#else
  #include <SDL2/SDL_image.h>
#endif
#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

static std::mutex g_cover_mutex;
static std::string g_cover_bytes;
static std::atomic<int> g_cover_gen{0};

// --- THEME PALETTES & DYNAMIC COVER COLOR EXTRACTION ---
struct ThemePalette {
    SDL_Color bg_deep;
    SDL_Color bg_mid;
    SDL_Color accent;
    SDL_Color accent_soft;
    SDL_Color lyrics_dim;
    SDL_Color lyrics_active;
};

static inline SDL_Color lerp_color(SDL_Color a, SDL_Color b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return {
        (Uint8)std::lround(a.r + (b.r - a.r) * t),
        (Uint8)std::lround(a.g + (b.g - a.g) * t),
        (Uint8)std::lround(a.b + (b.b - a.b) * t),
        (Uint8)std::lround(a.a + (b.a - a.a) * t)
    };
}

static inline bool colors_close(SDL_Color a, SDL_Color b) {
    return std::abs((int)a.r - (int)b.r) <= 1 &&
           std::abs((int)a.g - (int)b.g) <= 1 &&
           std::abs((int)a.b - (int)b.b) <= 1;
}

static inline bool palette_close(const ThemePalette& a, const ThemePalette& b) {
    return colors_close(a.bg_deep, b.bg_deep) &&
           colors_close(a.bg_mid, b.bg_mid) &&
           colors_close(a.accent, b.accent) &&
           colors_close(a.lyrics_dim, b.lyrics_dim);
}

static SDL_Color hsl_to_rgb(float h, float s, float l) {
    h = std::fmod(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    s = std::clamp(s, 0.0f, 1.0f);
    l = std::clamp(l, 0.0f, 1.0f);
    float c = (1.0f - std::fabs(2.0f * l - 1.0f)) * s;
    float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    float m = l - c * 0.5f;
    float r = 0, g = 0, b = 0;
    if (h < 60.0f)       { r = c; g = x; b = 0; }
    else if (h < 120.0f) { r = x; g = c; b = 0; }
    else if (h < 180.0f) { r = 0; g = c; b = x; }
    else if (h < 240.0f) { r = 0; g = x; b = c; }
    else if (h < 300.0f) { r = x; g = 0; b = c; }
    else                 { r = c; g = 0; b = x; }
    return {
        (Uint8)std::clamp((int)std::lround((r + m) * 255.0f), 0, 255),
        (Uint8)std::clamp((int)std::lround((g + m) * 255.0f), 0, 255),
        (Uint8)std::clamp((int)std::lround((b + m) * 255.0f), 0, 255),
        255
    };
}

static void rgb_to_hsl(Uint8 r8, Uint8 g8, Uint8 b8, float& h, float& s, float& l) {
    float r = r8 / 255.0f, g = g8 / 255.0f, b = b8 / 255.0f;
    float mx = std::max({r, g, b});
    float mn = std::min({r, g, b});
    float d = mx - mn;
    l = 0.5f * (mx + mn);
    if (d < 1e-5f) {
        h = 0.0f;
        s = 0.0f;
        return;
    }
    s = (l > 0.5f) ? d / (2.0f - mx - mn) : d / (mx + mn);
    if (mx == r) h = 60.0f * std::fmod(((g - b) / d) + 6.0f, 6.0f);
    else if (mx == g) h = 60.0f * (((b - r) / d) + 2.0f);
    else h = 60.0f * (((r - g) / d) + 4.0f);
}

static ThemePalette make_palette_cd_default() {
    return {
        {0x5C, 0x1E, 0x16, 255}, // bg_deep #5C1E16
        {0x8C, 0x2F, 0x23, 255}, // bg_mid  #8C2F23
        {0xFF, 0x6B, 0x4A, 255}, // accent  #FF6B4A
        {0xFF, 0x9E, 0x85, 255},
        {0xD6, 0xA8, 0xA0, 255}, // lyrics_dim
        {0xFF, 0xF8, 0xF0, 255}  // lyrics_active
    };
}

static ThemePalette make_palette_bt_default() {
    return {
        {0x11, 0x22, 0x55, 255}, // bg_deep #112255
        {0x1D, 0x3D, 0x8F, 255}, // bg_mid  #1D3D8F
        {0x56, 0xC2, 0xFF, 255}, // accent  #56C2FF
        {0x9C, 0xDA, 0xFF, 255},
        {0x9E, 0xB8, 0xE6, 255},
        {0xFF, 0xFF, 0xFF, 255}
    };
}

static ThemePalette make_palette_pc_default() {
    return {
        {0x0C, 0x33, 0x2C, 255}, // bg_deep #0C332C
        {0x15, 0x58, 0x4B, 255}, // bg_mid  #15584B
        {0x2E, 0xE6, 0xA6, 255}, // accent  #2EE6A6
        {0x86, 0xF2, 0xCB, 255},
        {0x90, 0xC8, 0xBC, 255},
        {0xF0, 0xFF, 0xF9, 255}
    };
}

static ThemePalette make_palette_nodisc_default() {
    return {
        {0x1D, 0x22, 0x36, 255}, // bg_deep #1D2236
        {0x2B, 0x33, 0x50, 255}, // bg_mid  #2B3350
        {0x6C, 0x8C, 0xFF, 255}, // accent  #6C8CFF
        {0xA6, 0xBA, 0xFF, 255},
        {0x9E, 0xA8, 0xC8, 255},
        {0xFF, 0xFF, 0xFF, 255}
    };
}

// Fast 16x16 grid sampler executed ONCE per cover art load (< 0.2 ms)
static ThemePalette extract_palette_from_surface(SDL_Surface* surf, const ThemePalette& fallback) {
    if (!surf || surf->w <= 0 || surf->h <= 0) return fallback;
    SDL_Surface* rgba = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
    if (!rgba) return fallback;

    const Uint8* px = static_cast<const Uint8*>(rgba->pixels);
    const int pitch = rgba->pitch;

    float best_score = -1.0f;
    float best_h = 220.0f, best_s = 0.55f;
    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
    int valid_cnt = 0;

    for (int gy = 0; gy < 16; gy++) {
        int y = (gy * rgba->h) / 16;
        for (int gx = 0; gx < 16; gx++) {
            int x = (gx * rgba->w) / 16;
            const Uint8* p = px + y * pitch + x * 4;
            Uint8 r = p[0], g = p[1], b = p[2], a = p[3];
            if (a < 180) continue;
            float h, s, l;
            rgb_to_hsl(r, g, b, h, s, l);
            if (l > 0.06f && l < 0.94f) {
                sum_r += r;
                sum_g += g;
                sum_b += b;
                valid_cnt++;
            }
            // Prefer rich mid-tone hues for accent/theme identity
            float lum_weight = 1.0f - std::fabs(l - 0.50f) * 1.6f;
            float score = s * std::max(0.0f, lum_weight);
            if (s > 0.16f && score > best_score) {
                best_score = score;
                best_h = h;
                best_s = s;
            }
        }
    }
    SDL_FreeSurface(rgba);

    if (best_score < 0.08f) {
        if (valid_cnt > 0) {
            float avg_h, avg_s, avg_l;
            rgb_to_hsl((Uint8)(sum_r / valid_cnt), (Uint8)(sum_g / valid_cnt), (Uint8)(sum_b / valid_cnt),
                       avg_h, avg_s, avg_l);
            best_h = (avg_s > 0.08f) ? avg_h : 220.0f;
            best_s = std::max(0.32f, avg_s);
        } else {
            return fallback;
        }
    }

    float bg_sat = std::clamp(best_s * 0.72f, 0.36f, 0.72f);
    float acc_sat = std::clamp(best_s * 1.15f, 0.65f, 0.94f);
    SDL_Color bg_deep = hsl_to_rgb(best_h, bg_sat, 0.15f);
    SDL_Color bg_mid = hsl_to_rgb(best_h + 14.0f, bg_sat * 0.92f, 0.25f);
    SDL_Color accent = hsl_to_rgb(best_h + 6.0f, acc_sat, 0.62f);
    SDL_Color accent_soft = lerp_color(accent, {255, 255, 255, 255}, 0.38f);
    SDL_Color lyrics_dim = lerp_color(bg_mid, {255, 255, 255, 255}, 0.45f);
    SDL_Color lyrics_active = lerp_color({255, 255, 255, 255}, accent, 0.12f);

    return {bg_deep, bg_mid, accent, accent_soft, lyrics_dim, lyrics_active};
}

static ThemePalette g_theme_cur = make_palette_cd_default();
static ThemePalette g_theme_target = make_palette_cd_default();

// --- CATPPUCCIN MOCHA PALETTE (DAC & Volume screens) ---
static const SDL_Color CTP_BASE      = {0x1E, 0x1E, 0x2E, 0xFF};
static const SDL_Color CTP_MANTLE    = {0x18, 0x18, 0x25, 0xFF};
static const SDL_Color CTP_CRUST     = {0x11, 0x11, 0x1B, 0xFF};
static const SDL_Color CTP_SURFACE0  = {0x31, 0x32, 0x44, 0xFF};
static const SDL_Color CTP_SURFACE1  = {0x45, 0x47, 0x5A, 0xFF};
static const SDL_Color CTP_SURFACE2  = {0x58, 0x5B, 0x70, 0xFF};
static const SDL_Color CTP_OVERLAY0  = {0x6C, 0x70, 0x86, 0xFF};
static const SDL_Color CTP_SUBTEXT0  = {0xA6, 0xAD, 0xC8, 0xFF};
static const SDL_Color CTP_TEXT      = {0xCD, 0xD6, 0xF4, 0xFF};
static const SDL_Color CTP_LAVENDER  = {0xB4, 0xBE, 0xFE, 0xFF};
static const SDL_Color CTP_BLUE      = {0x89, 0xB4, 0xFA, 0xFF};
static const SDL_Color CTP_GREEN     = {0xA6, 0xE3, 0xA1, 0xFF};
static const SDL_Color CTP_RED       = {0xF3, 0x8B, 0xA8, 0xFF};
static const SDL_Color CTP_PEACH     = {0xFA, 0xB3, 0x87, 0xFF};
static const SDL_Color CTP_MAUVE     = {0xCB, 0xA6, 0xF7, 0xFF};

// --- DATA STRUCTURES ---
struct TrackInfo {
    int track_num = 1;
    double duration = 0.0;
    std::string title;
    std::string artist;
};

struct PlayerData {
    std::string state = "idle";
    int current_track = 1;
    double elapsed_time = 0.0;
    double track_duration = 0.0;
    std::string album_title;
    std::string album_artist;
    std::string track_title;
    std::string error_message;
    std::string dac_name = "AUDIO";
    bool pc_audio_active = false;
    bool bluetooth_active = false;
    std::string bt_mode = "off";
    bool bt_connected = false;
    std::string bt_device_name;
    std::string bt_title;
    std::string bt_artist;
    std::string bt_album;
    std::string bt_status = "idle";
    double bt_duration = 0.0;
    double bt_elapsed = 0.0;
    int buffer_fill_pct = 0;
    int vol_l = 100;
    int vol_r = 100;
    bool mute_l = false;
    bool mute_r = false;
    bool bit_perfect = true;
    std::vector<TrackInfo> tracks;
};

static std::mutex g_state_mutex;
static PlayerData g_player;
static Uint32 g_last_status_tick = 0;
static std::atomic<bool> g_running(true);
static bool g_dragging_vol_l = false;
static bool g_dragging_vol_r = false;
static Uint32 g_last_vol_send_time = 0;

// Action Queue with condition variable for instant HTTP dispatch (< 5 ms)
struct ActionCmd {
    std::string endpoint;
    std::string payload;
};
static std::mutex g_queue_mutex;
static std::condition_variable g_queue_cv;
static std::deque<ActionCmd> g_action_queue;

static void queue_action(const std::string& endpoint, const std::string& payload = "") {
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        g_action_queue.push_back({endpoint, payload});
    }
    g_queue_cv.notify_one();
}

// --- CURL HTTP HELPER ---
static size_t curl_write_cb(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total = size * nmemb;
    std::string* s = static_cast<std::string*>(userp);
    s->append(static_cast<char*>(contents), total);
    return total;
}

static std::string http_get(const std::string& url) {
    CURL* curl = curl_easy_init();
    if (!curl) return "";
    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    return (res == CURLE_OK) ? response : "";
}

static bool http_post(const std::string& url, const std::string& json_body) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::string response;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    if (!json_body.empty()) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    } else {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "{}");
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 4500L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    CURLcode res = curl_easy_perform(curl);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return (res == CURLE_OK);
}

// --- MINIMAL JSON PARSER ---
static std::string json_extract_string(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos);
    if (pos == std::string::npos) return "";
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    size_t start = pos + 1;
    size_t end = start;
    while (end < json.size()) {
        if (json[end] == '"' && (end == start || json[end - 1] != '\\')) break;
        end++;
    }
    if (end >= json.size()) return "";
    std::string raw = json.substr(start, end - start);

    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char next = raw[i + 1];
            if (next == 'u' && i + 5 < raw.size()) {
                std::string hex_str = raw.substr(i + 2, 4);
                try {
                    uint32_t codepoint = std::stoul(hex_str, nullptr, 16);
                    if (codepoint <= 0x7F) {
                        out.push_back((char)codepoint);
                    } else if (codepoint <= 0x7FF) {
                        out.push_back((char)(0xC0 | ((codepoint >> 6) & 0x1F)));
                        out.push_back((char)(0x80 | (codepoint & 0x3F)));
                    } else if (codepoint <= 0xFFFF) {
                        out.push_back((char)(0xE0 | ((codepoint >> 12) & 0x0F)));
                        out.push_back((char)(0x80 | ((codepoint >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (codepoint & 0x3F)));
                    }
                    i += 5;
                    continue;
                } catch (...) {}
            } else if (next == '"') { out.push_back('"'); i++; continue; }
            else if (next == '\\') { out.push_back('\\'); i++; continue; }
            else if (next == '/') { out.push_back('/'); i++; continue; }
            else if (next == 'n') { out.push_back('\n'); i++; continue; }
        }
        out.push_back(raw[i]);
    }
    return out;
}

static double json_extract_number(const std::string& json, const std::string& key, double def = 0.0) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos);
    if (pos == std::string::npos) return def;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
    size_t end = pos;
    while (end < json.size() && ((json[end] >= '0' && json[end] <= '9') || json[end] == '.' || json[end] == '-')) end++;
    if (end > pos) {
        try {
            return std::stod(json.substr(pos, end - pos));
        } catch (...) {}
    }
    return def;
}

static bool json_extract_bool(const std::string& json, const std::string& key, bool def = false) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos);
    if (pos == std::string::npos) return def;
    size_t lim = json.find_first_of(",}", pos);
    if (json.find("true", pos) < lim) return true;
    if (json.find("false", pos) < lim) return false;
    return def;
}

static std::vector<TrackInfo> json_extract_tracks(const std::string& json) {
    std::vector<TrackInfo> list;
    size_t pos = json.find("\"tracks\"");
    if (pos == std::string::npos) return list;
    size_t array_start = json.find('[', pos);
    if (array_start == std::string::npos) return list;

    int bracket_depth = 0;
    size_t array_end = std::string::npos;
    bool in_str = false;
    for (size_t k = array_start; k < json.size(); k++) {
        if (json[k] == '"' && (k == 0 || json[k - 1] != '\\')) in_str = !in_str;
        if (!in_str) {
            if (json[k] == '[') bracket_depth++;
            else if (json[k] == ']') {
                bracket_depth--;
                if (bracket_depth == 0) {
                    array_end = k;
                    break;
                }
            }
        }
    }
    if (array_end == std::string::npos) return list;

    size_t cur = array_start;
    while (cur < array_end) {
        size_t obj_start = json.find('{', cur);
        if (obj_start == std::string::npos || obj_start >= array_end) break;

        int brace_depth = 0;
        size_t obj_end = std::string::npos;
        bool in_obj_str = false;
        for (size_t k = obj_start; k <= array_end; k++) {
            if (json[k] == '"' && (k == 0 || json[k - 1] != '\\')) in_obj_str = !in_obj_str;
            if (!in_obj_str) {
                if (json[k] == '{') brace_depth++;
                else if (json[k] == '}') {
                    brace_depth--;
                    if (brace_depth == 0) {
                        obj_end = k;
                        break;
                    }
                }
            }
        }
        if (obj_end == std::string::npos) break;

        std::string obj_str = json.substr(obj_start, obj_end - obj_start + 1);
        TrackInfo ti;
        ti.track_num = (int)json_extract_number(obj_str, "track", 1);
        ti.duration = json_extract_number(obj_str, "duration", 0.0);
        ti.title = json_extract_string(obj_str, "title");
        ti.artist = json_extract_string(obj_str, "artist");
        list.push_back(ti);
        cur = obj_end + 1;
    }
    return list;
}

// --- BACKGROUND NETWORK THREAD ---
static void network_worker_func() {
    const std::string base_url = "http://localhost:8000";
    std::string last_cover_url;
    Uint32 last_cover_fail_tick = 0;

    while (g_running) {
        // Drain all queued actions immediately
        bool did_cmd = false;
        while (g_running) {
            ActionCmd cmd;
            {
                std::lock_guard<std::mutex> lock(g_queue_mutex);
                if (g_action_queue.empty()) break;
                cmd = std::move(g_action_queue.front());
                g_action_queue.pop_front();
            }
            http_post(base_url + cmd.endpoint, cmd.payload);
            did_cmd = true;
        }
        if (did_cmd) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }

        std::string json = http_get(base_url + "/api/status");
        Uint32 poll_tick = SDL_GetTicks();
        if (!json.empty()) {
            PlayerData data;
            data.state = json_extract_string(json, "state");
            if (data.state.empty()) data.state = "idle";
            data.current_track = (int)json_extract_number(json, "current_track", 1);
            data.elapsed_time = json_extract_number(json, "elapsed_time", 0.0);
            data.album_title = json_extract_string(json, "album_title");
            data.album_artist = json_extract_string(json, "album_artist");
            data.error_message = json_extract_string(json, "error_message");
            data.dac_name = json_extract_string(json, "dac_name");
            if (data.dac_name.empty()) data.dac_name = "AUDIO";
            data.pc_audio_active = json_extract_bool(json, "pc_audio_active", false);
            data.bluetooth_active = json_extract_bool(json, "bluetooth_active", false);
            data.bt_mode = json_extract_string(json, "bt_mode");
            if (data.bt_mode.empty()) data.bt_mode = data.bluetooth_active ? "music" : "off";
            data.bt_connected = json_extract_bool(json, "bt_connected", false);
            data.bt_device_name = json_extract_string(json, "bt_device_name");
            data.bt_title = json_extract_string(json, "bt_title");
            data.bt_artist = json_extract_string(json, "bt_artist");
            data.bt_album = json_extract_string(json, "bt_album");
            data.bt_status = json_extract_string(json, "bt_status");
            data.bt_duration = json_extract_number(json, "bt_duration", 0.0);
            data.bt_elapsed = json_extract_number(json, "bt_elapsed", 0.0);
            data.buffer_fill_pct = (int)json_extract_number(json, "buffer_fill_pct", 0);
            data.vol_l = (int)json_extract_number(json, "vol_l", 100);
            data.vol_r = (int)json_extract_number(json, "vol_r", 100);
            data.mute_l = json_extract_bool(json, "mute_l", false);
            data.mute_r = json_extract_bool(json, "mute_r", false);
            data.bit_perfect = json_extract_bool(
                json,
                "bit_perfect",
                (data.vol_l >= 100 && data.vol_r >= 100 && !data.mute_l && !data.mute_r)
            );
            data.tracks = json_extract_tracks(json);

            std::string url = json_extract_string(json, "cover_url");
            if (url.empty()) {
                if (!last_cover_url.empty()) {
                    last_cover_url.clear();
                    std::lock_guard<std::mutex> lk(g_cover_mutex);
                    g_cover_bytes.clear();
                    g_cover_gen++;
                }
            } else if (!data.bluetooth_active && url != last_cover_url) {
                bool cooldown_ok = (last_cover_fail_tick == 0) || (poll_tick - last_cover_fail_tick >= 5000);
                if (cooldown_ok) {
                    std::string img;
                    bool ok = false;
                    CURL* c = curl_easy_init();
                    if (c) {
                        std::string full_url = (url[0] == '/') ? (base_url + url) : url;
                        curl_easy_setopt(c, CURLOPT_URL, full_url.c_str());
                        curl_easy_setopt(c, CURLOPT_USERAGENT, "RpiCdPlayer/1.0");
                        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
                        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 6000L);
                        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
                        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
                        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
                        curl_easy_setopt(c, CURLOPT_WRITEDATA, &img);
                        ok = (curl_easy_perform(c) == CURLE_OK) && !img.empty();
                        curl_easy_cleanup(c);
                    }
                    if (ok) {
                        last_cover_url = url;
                        last_cover_fail_tick = 0;
                        std::lock_guard<std::mutex> lk(g_cover_mutex);
                        g_cover_bytes = std::move(img);
                        g_cover_gen++;
                    } else {
                        last_cover_fail_tick = poll_tick;
                    }
                }
            }

            if (data.bluetooth_active) {
                data.track_duration = data.bt_duration;
                data.elapsed_time = data.bt_elapsed;
                data.track_title = data.bt_title.empty()
                    ? (data.bt_connected ? "Esperando audio..." : "Conecta tu móvil")
                    : data.bt_title;
                data.album_artist = data.bt_artist.empty()
                    ? (data.bt_connected ? "Dispositivo Bluetooth" : "Dispositivo: nasfuruiBT")
                    : data.bt_artist;
                data.album_title = data.bt_album.empty() ? "MODO BLUETOOTH AUDIO" : data.bt_album;
            } else {
                const TrackInfo* found = nullptr;
                for (const auto& t : data.tracks) {
                    if (t.track_num == data.current_track) {
                        found = &t;
                        break;
                    }
                }
                if (found) {
                    data.track_duration = found->duration;
                    data.track_title = found->title.empty()
                        ? ("Pista " + std::to_string(found->track_num))
                        : found->title;
                    if (!found->artist.empty() && data.album_artist.empty()) {
                        data.album_artist = found->artist;
                    }
                } else {
                    data.track_duration = 0.0;
                    data.track_title = "Pista " + std::to_string(data.current_track);
                }
            }

            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                if (g_dragging_vol_l) {
                    data.vol_l = g_player.vol_l;
                    data.mute_l = g_player.mute_l;
                }
                if (g_dragging_vol_r) {
                    data.vol_r = g_player.vol_r;
                    data.mute_r = g_player.mute_r;
                }
                g_player = std::move(data);
                g_last_status_tick = poll_tick;
            }
        } else {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_player.state = "offline";
            g_last_status_tick = poll_tick;
        }

        // Wake immediately if user taps a button, otherwise poll every 250 ms
        std::unique_lock<std::mutex> lk(g_queue_mutex);
        g_queue_cv.wait_for(lk, std::chrono::milliseconds(250), [] {
            return !g_running || !g_action_queue.empty();
        });
    }
}

// --- GRAPHICS & DRAWING PRIMITIVES ---
static void set_color(SDL_Renderer* ren, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
}

static void fill(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color c) {
    SDL_Rect q{x, y, w, h};
    set_color(r, c);
    SDL_RenderFillRect(r, &q);
}

// Ultra-lightweight vertical gradient via 1x16 streaming texture (1 GPU blit)
static SDL_Texture* g_grad_tex = nullptr;

static void draw_vertical_gradient(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color top, SDL_Color bot) {
    if (!g_grad_tex) {
        g_grad_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, 1, 16);
        if (g_grad_tex) {
            SDL_SetTextureBlendMode(g_grad_tex, SDL_BLENDMODE_NONE);
        }
    }
    if (!g_grad_tex) {
        fill(r, x, y, w, h, top);
        return;
    }
    Uint8 pixels[16 * 4];
    for (int i = 0; i < 16; i++) {
        SDL_Color c = lerp_color(top, bot, i / 15.0f);
        pixels[i * 4 + 0] = c.r;
        pixels[i * 4 + 1] = c.g;
        pixels[i * 4 + 2] = c.b;
        pixels[i * 4 + 3] = 255;
    }
    SDL_UpdateTexture(g_grad_tex, nullptr, pixels, 4);
    SDL_Rect dst{x, y, w, h};
    SDL_RenderCopy(r, g_grad_tex, nullptr, &dst);
}

static void draw_circle_filled(SDL_Renderer* ren, int cx, int cy, int radius, SDL_Color col) {
    set_color(ren, col);
    for (int dy = -radius; dy <= radius; dy++) {
        int dx = (int)std::sqrt((double)(radius * radius - dy * dy));
        SDL_RenderDrawLine(ren, cx - dx, cy + dy, cx + dx, cy + dy);
    }
}

static void draw_circle_outline(SDL_Renderer* ren, int cx, int cy, int radius, SDL_Color col) {
    set_color(ren, col);
    int x = radius;
    int y = 0;
    int err = 0;
    while (x >= y) {
        SDL_RenderDrawPoint(ren, cx + x, cy + y);
        SDL_RenderDrawPoint(ren, cx + y, cy + x);
        SDL_RenderDrawPoint(ren, cx - y, cy + x);
        SDL_RenderDrawPoint(ren, cx - x, cy + y);
        SDL_RenderDrawPoint(ren, cx - x, cy - y);
        SDL_RenderDrawPoint(ren, cx - y, cy - x);
        SDL_RenderDrawPoint(ren, cx + y, cy - x);
        SDL_RenderDrawPoint(ren, cx + x, cy - y);
        if (err <= 0) {
            y += 1;
            err += 2 * y + 1;
        }
        if (err > 0) {
            x -= 1;
            err -= 2 * x + 1;
        }
    }
}

static void draw_corner_arc(SDL_Renderer* ren, int cx, int cy, int radius, int quadrant, SDL_Color col) {
    set_color(ren, col);
    int x = radius;
    int y = 0;
    int err = 0;
    while (x >= y) {
        if (quadrant == 1) {
            SDL_RenderDrawPoint(ren, cx + x, cy - y);
            SDL_RenderDrawPoint(ren, cx + y, cy - x);
        } else if (quadrant == 2) {
            SDL_RenderDrawPoint(ren, cx - x, cy - y);
            SDL_RenderDrawPoint(ren, cx - y, cy - x);
        } else if (quadrant == 3) {
            SDL_RenderDrawPoint(ren, cx - x, cy + y);
            SDL_RenderDrawPoint(ren, cx - y, cy + x);
        } else if (quadrant == 4) {
            SDL_RenderDrawPoint(ren, cx + x, cy + y);
            SDL_RenderDrawPoint(ren, cx + y, cy + x);
        }
        if (err <= 0) {
            y += 1;
            err += 2 * y + 1;
        }
        if (err > 0) {
            x -= 1;
            err -= 2 * x + 1;
        }
    }
}

static void draw_rounded_rect(SDL_Renderer* ren, const SDL_Rect& r, int rad, SDL_Color col, bool do_fill) {
    set_color(ren, col);
    if (rad <= 0) {
        if (do_fill) SDL_RenderFillRect(ren, &r);
        else SDL_RenderDrawRect(ren, &r);
        return;
    }
    if (do_fill) {
        SDL_Rect mid = {r.x + rad, r.y, r.w - 2 * rad, r.h};
        SDL_RenderFillRect(ren, &mid);
        SDL_Rect left = {r.x, r.y + rad, rad, r.h - 2 * rad};
        SDL_RenderFillRect(ren, &left);
        SDL_Rect right = {r.x + r.w - rad, r.y + rad, rad, r.h - 2 * rad};
        SDL_RenderFillRect(ren, &right);

        draw_circle_filled(ren, r.x + rad, r.y + rad, rad, col);
        draw_circle_filled(ren, r.x + r.w - rad - 1, r.y + rad, rad, col);
        draw_circle_filled(ren, r.x + rad, r.y + r.h - rad - 1, rad, col);
        draw_circle_filled(ren, r.x + r.w - rad - 1, r.y + r.h - rad - 1, rad, col);
    } else {
        SDL_RenderDrawLine(ren, r.x + rad, r.y, r.x + r.w - rad, r.y);
        SDL_RenderDrawLine(ren, r.x + rad, r.y + r.h - 1, r.x + r.w - rad, r.y + r.h - 1);
        SDL_RenderDrawLine(ren, r.x, r.y + rad, r.x, r.y + r.h - rad);
        SDL_RenderDrawLine(ren, r.x + r.w - 1, r.y + rad, r.x + r.w - 1, r.y + r.h - rad);

        draw_corner_arc(ren, r.x + rad, r.y + rad, rad, 2, col);
        draw_corner_arc(ren, r.x + r.w - rad - 1, r.y + rad, rad, 1, col);
        draw_corner_arc(ren, r.x + rad, r.y + r.h - rad - 1, rad, 3, col);
        draw_corner_arc(ren, r.x + r.w - rad - 1, r.y + r.h - rad - 1, rad, 4, col);
    }
}

// 4-bar lightweight animated mini equalizer
static void draw_mini_eq(SDL_Renderer* r, int x, int base_y, int max_h, bool active, Uint32 now, SDL_Color col) {
    static const float freq[4] = {0.0085f, 0.0112f, 0.0073f, 0.0098f};
    static const float phase[4] = {0.0f, 1.4f, 2.7f, 4.1f};
    for (int i = 0; i < 4; i++) {
        int h = 4;
        if (active) {
            float v = 0.5f + 0.5f * std::sin(now * freq[i] + phase[i]);
            h = 4 + (int)(v * (max_h - 4));
        }
        fill(r, x + i * 6, base_y - h, 4, h, col);
    }
}

// Icon rendering helpers
static void draw_icon_play(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int hw = size / 2;
    for (int x = -hw + 2; x <= hw; x++) {
        int half_h = (int)((float)(hw - x) / (2.0f * hw - 2.0f) * hw);
        if (half_h < 0) half_h = 0;
        SDL_RenderDrawLine(ren, cx + x, cy - half_h, cx + x, cy + half_h);
    }
}

static void draw_icon_pause(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int bar_w = size / 4;
    int gap = size / 4;
    int hh = size / 2;
    SDL_Rect r1 = {cx - gap / 2 - bar_w, cy - hh, bar_w, size};
    SDL_Rect r2 = {cx + gap / 2, cy - hh, bar_w, size};
    SDL_RenderFillRect(ren, &r1);
    SDL_RenderFillRect(ren, &r2);
}

static void draw_icon_prev(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int hw = size / 2;
    SDL_Rect bar = {cx - hw, cy - hw, 3, size};
    SDL_RenderFillRect(ren, &bar);
    for (int x = 0; x < hw; x++) {
        int half_h = (int)((float)x / hw * hw);
        SDL_RenderDrawLine(ren, cx - hw + 4 + x, cy - half_h, cx - hw + 4 + x, cy + half_h);
    }
    for (int x = 0; x < hw; x++) {
        int half_h = (int)((float)x / hw * hw);
        SDL_RenderDrawLine(ren, cx + x, cy - half_h, cx + x, cy + half_h);
    }
}

static void draw_icon_next(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int hw = size / 2;
    SDL_Rect bar = {cx + hw - 3, cy - hw, 3, size};
    SDL_RenderFillRect(ren, &bar);
    for (int x = 0; x < hw; x++) {
        int half_h = (int)((float)(hw - x) / hw * hw);
        SDL_RenderDrawLine(ren, cx - hw + x, cy - half_h, cx - hw + x, cy + half_h);
    }
    for (int x = 0; x < hw; x++) {
        int half_h = (int)((float)(hw - x) / hw * hw);
        SDL_RenderDrawLine(ren, cx - 4 + x, cy - half_h, cx - 4 + x, cy + half_h);
    }
}

static void draw_icon_dac(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int hw = size / 2;
    SDL_Rect chip = {cx - hw + 4, cy - hw + 4, size - 8, size - 8};
    SDL_RenderDrawRect(ren, &chip);
    SDL_Rect core = {cx - 3, cy - 3, 6, 6};
    SDL_RenderFillRect(ren, &core);
    for (int i = -1; i <= 1; i++) {
        int py = cy + i * 5;
        SDL_RenderDrawLine(ren, cx - hw, py, cx - hw + 3, py);
        SDL_RenderDrawLine(ren, cx + hw - 3, py, cx + hw, py);
    }
    for (int i = -1; i <= 1; i++) {
        int px = cx + i * 5;
        SDL_RenderDrawLine(ren, px, cy - hw, px, cy - hw + 3);
        SDL_RenderDrawLine(ren, px, cy + hw - 3, px, cy + hw);
    }
}

static void draw_icon_speaker(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int s = size / 2;
    SDL_Rect box = {cx - s, cy - s / 2, s / 2 + 1, s};
    SDL_RenderFillRect(ren, &box);
    for (int x = 0; x <= s / 2; x++) {
        int half_h = (s / 2) + x;
        SDL_RenderDrawLine(ren, cx - s / 2 + x, cy - half_h, cx - s / 2 + x, cy + half_h);
    }
    draw_circle_outline(ren, cx + s / 4, cy, s / 2, col);
    draw_circle_outline(ren, cx + s / 4, cy, s - 1, col);
}

static void draw_icon_speaker_mute(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int s = size / 2;
    SDL_Rect box = {cx - s, cy - s / 2, s / 2 + 1, s};
    SDL_RenderFillRect(ren, &box);
    for (int x = 0; x <= s / 2; x++) {
        int half_h = (s / 2) + x;
        SDL_RenderDrawLine(ren, cx - s / 2 + x, cy - half_h, cx - s / 2 + x, cy + half_h);
    }
    int x1 = cx + 4, y1 = cy - 4;
    int x2 = cx + 11, y2 = cy + 4;
    SDL_RenderDrawLine(ren, x1, y1, x2, y2);
    SDL_RenderDrawLine(ren, x1 + 1, y1, x2 + 1, y2);
    SDL_RenderDrawLine(ren, x1, y2, x2, y1);
    SDL_RenderDrawLine(ren, x1 + 1, y2, x2 + 1, y1);
}

static void draw_icon_reset(SDL_Renderer* ren, int cx, int cy, int size, SDL_Color col) {
    set_color(ren, col);
    int r = size / 2 - 2;
    draw_circle_outline(ren, cx, cy, r, col);
    draw_circle_outline(ren, cx, cy, r - 1, col);
    SDL_RenderDrawLine(ren, cx, cy - r - 3, cx + 4, cy - r);
    SDL_RenderDrawLine(ren, cx, cy - r + 3, cx + 4, cy - r);
}

// --- UTF-8, KANGXI CJK NORMALIZATION & FONT PAIR FALLBACK ---
struct FontPair {
    TTF_Font* main = nullptr;
    TTF_Font* cjk = nullptr;
};

static const uint16_t KANGXI_TO_CJK[214] = {
    0x4E00, 0x4E28, 0x4E36, 0x4E3F, 0x4E59, 0x4E85, 0x4E8C, 0x4EA0, 0x4EBA, 0x513F, 0x5165, 0x516B,
    0x5182, 0x5196, 0x51AB, 0x51E0, 0x51F5, 0x5200, 0x529B, 0x52F9, 0x5315, 0x531A, 0x5338, 0x5341,
    0x535C, 0x5369, 0x5382, 0x53B6, 0x53C8, 0x53E3, 0x56D7, 0x571F, 0x58EB, 0x5902, 0x590A, 0x5915,
    0x5927, 0x5973, 0x5B50, 0x5B80, 0x5BF8, 0x5C0F, 0x5C22, 0x5C38, 0x5C6E, 0x5C71, 0x5DDB, 0x5DE5,
    0x5DF1, 0x5DFE, 0x5E72, 0x5E7A, 0x5E7F, 0x5EF4, 0x5EFE, 0x5F0B, 0x5F13, 0x5F50, 0x5F61, 0x5F73,
    0x5FC3, 0x6208, 0x6236, 0x624B, 0x652F, 0x6534, 0x6587, 0x6597, 0x65A4, 0x65B9, 0x65E0, 0x65E5,
    0x66F0, 0x6708, 0x6728, 0x6B20, 0x6B62, 0x6B79, 0x6BB3, 0x6BCB, 0x6BD4, 0x6BDB, 0x6C0F, 0x6C14,
    0x6C34, 0x706B, 0x722A, 0x7236, 0x723B, 0x723F, 0x7247, 0x7259, 0x725B, 0x72AC, 0x7384, 0x7389,
    0x74DC, 0x74E6, 0x7518, 0x751F, 0x7528, 0x7530, 0x758B, 0x7592, 0x7676, 0x767D, 0x76AE, 0x76BF,
    0x76EE, 0x77DB, 0x77E2, 0x77F3, 0x793A, 0x79B8, 0x79BE, 0x7A74, 0x7ACB, 0x7AF9, 0x7C73, 0x7CF8,
    0x7F36, 0x7F51, 0x7F8A, 0x7FBD, 0x8001, 0x800C, 0x8012, 0x8033, 0x807F, 0x8089, 0x81E3, 0x81EA,
    0x81F3, 0x81FC, 0x820C, 0x821B, 0x821F, 0x826E, 0x8272, 0x8278, 0x864D, 0x866B, 0x8840, 0x884C,
    0x8863, 0x897E, 0x898B, 0x89D2, 0x8A00, 0x8C37, 0x8C46, 0x8C55, 0x8C78, 0x8C9D, 0x8D64, 0x8D70,
    0x8DB3, 0x8EAB, 0x8ECA, 0x8F9B, 0x8FB0, 0x8FB5, 0x9091, 0x9149, 0x91C6, 0x91CC, 0x91D1, 0x9577,
    0x9580, 0x961C, 0x96B6, 0x96B9, 0x96E8, 0x9751, 0x975E, 0x9762, 0x9769, 0x97CB, 0x97ED, 0x97F3,
    0x9801, 0x98A8, 0x98DB, 0x98DF, 0x9996, 0x9999, 0x99AC, 0x9AA8, 0x9AD8, 0x9ADF, 0x9B25, 0x9B2F,
    0x9B32, 0x9B3C, 0x9B5A, 0x9CE5, 0x9E75, 0x9E7F, 0x9EA5, 0x9EBB, 0x9EC3, 0x9ECD, 0x9ED1, 0x9EF9,
    0x9EFD, 0x9F0E, 0x9F13, 0x9F20, 0x9F3B, 0x9F4A, 0x9F52, 0x9F8D, 0x9F9C, 0x9FA0,
};

static inline uint32_t normalize_cjk_codepoint(uint32_t cp) {
    if (cp >= 0x2F00U && cp <= 0x2FD5U) {
        return KANGXI_TO_CJK[cp - 0x2F00U];
    }
    return cp;
}

static inline bool is_cjk_cp(uint32_t cp) {
    return (cp >= 0x3000U && cp <= 0x303FU) ||
           (cp >= 0x3040U && cp <= 0x309FU) ||
           (cp >= 0x30A0U && cp <= 0x30FFU) ||
           (cp >= 0x3400U && cp <= 0x4DBFU) ||
           (cp >= 0x4E00U && cp <= 0x9FFFU) ||
           (cp >= 0xAC00U && cp <= 0xD7AFU) ||
           (cp >= 0xF900U && cp <= 0xFAFFU) ||
           (cp >= 0xFF00U && cp <= 0xFFEFU);
}

static inline bool is_cjk_no_line_end(uint32_t cp) {
    return cp == 0x300CU || cp == 0x300EU || cp == 0xFF08U || cp == 0x3010U ||
           cp == 0x300AU || cp == 0x3008U || cp == '(' || cp == '[';
}

static inline bool is_cjk_no_line_start(uint32_t cp) {
    return cp == 0x3001U || cp == 0x3002U || cp == 0xFF01U || cp == 0xFF1FU ||
           cp == 0xFF09U || cp == 0x300DU || cp == 0x300FU || cp == 0x3011U ||
           cp == 0x300BU || cp == 0x3009U || cp == 0x30FCU ||
           cp == 0x3063U || cp == 0x3083U || cp == 0x3085U || cp == 0x3087U ||
           cp == 0x30C3U || cp == 0x30E3U || cp == 0x30E5U || cp == 0x30E7U ||
           cp == ',' || cp == '.' || cp == '!' || cp == '?' || cp == ')' || cp == ']';
}

static uint32_t next_utf8_cp(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80U) {
        pos += 1;
        return b0;
    }
    if ((b0 & 0xE0U) == 0xC0U && pos + 1 < s.size()) {
        uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6) |
                      (uint32_t)(static_cast<unsigned char>(s[pos + 1]) & 0x3FU);
        pos += 2;
        return cp;
    }
    if ((b0 & 0xF0U) == 0xE0U && pos + 2 < s.size()) {
        uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12) |
                      ((uint32_t)(static_cast<unsigned char>(s[pos + 1]) & 0x3FU) << 6) |
                      (uint32_t)(static_cast<unsigned char>(s[pos + 2]) & 0x3FU);
        pos += 3;
        return cp;
    }
    if ((b0 & 0xF8U) == 0xF0U && pos + 3 < s.size()) {
        uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18) |
                      ((uint32_t)(static_cast<unsigned char>(s[pos + 1]) & 0x3FU) << 12) |
                      ((uint32_t)(static_cast<unsigned char>(s[pos + 2]) & 0x3FU) << 6) |
                      (uint32_t)(static_cast<unsigned char>(s[pos + 3]) & 0x3FU);
        pos += 4;
        return cp;
    }
    pos += 1;
    return 0xFFFD;
}

static void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | ((cp >> 6) & 0x1FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | ((cp >> 12) & 0x0FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | ((cp >> 18) & 0x07U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

struct FontRun {
    TTF_Font* font = nullptr;
    std::string text;
};

static std::vector<FontRun> split_font_runs(FontPair fp, const std::string& s) {
    std::vector<FontRun> runs;
    if (s.empty() || !fp.main) return runs;

    bool all_ascii = true;
    for (unsigned char c : s) {
        if (c >= 0x80U) { all_ascii = false; break; }
    }
    if (all_ascii || !fp.cjk) {
        if (all_ascii) {
            runs.push_back({fp.main, s});
            return runs;
        }
    }

    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = normalize_cjk_codepoint(next_utf8_cp(s, pos));
        TTF_Font* pick = fp.main;
        if (TTF_GlyphIsProvided32(fp.main, cp) == 0 && fp.cjk && TTF_GlyphIsProvided32(fp.cjk, cp) != 0) {
            pick = fp.cjk;
        }
        if (runs.empty() || runs.back().font != pick) {
            runs.push_back({pick, {}});
        }
        append_utf8_cp(runs.back().text, cp);
    }
    return runs;
}

static int measure_utf8(FontPair fp, const std::string& s, int* out_h = nullptr) {
    if (s.empty() || !fp.main) {
        if (out_h) *out_h = 0;
        return 0;
    }
    auto runs = split_font_runs(fp, s);
    int total_w = 0;
    int max_h = 0;
    for (const auto& run : runs) {
        int rw = 0, rh = 0;
        TTF_SizeUTF8(run.font, run.text.c_str(), &rw, &rh);
        total_w += rw;
        if (rh > max_h) max_h = rh;
    }
    if (out_h) *out_h = max_h;
    return total_w;
}

// --- UNIFIED BOUNDED TEXTURE CACHE ---
struct CachedTex {
    SDL_Texture* tex = nullptr;
    SDL_Point sz{0, 0};
};
static std::map<std::string, CachedTex> g_text_cache;

static void clear_text_cache() {
    for (auto& e : g_text_cache) {
        if (e.second.tex) SDL_DestroyTexture(e.second.tex);
    }
    g_text_cache.clear();
}

// Cache text texture in WHITE for dynamic color modulation (zero re-rasterization during crossfades!)
static CachedTex get_text_white(SDL_Renderer* r, FontPair fp, std::string s, int max_w = 0) {
    if (s.empty() || !fp.main) return {};
    std::string key = "W:" + std::to_string((uintptr_t)fp.main) + ":" + std::to_string(max_w) + ":" + s;
    auto it = g_text_cache.find(key);
    if (it == g_text_cache.end()) {
        int h = 0;
        int w = measure_utf8(fp, s, &h);
        if (max_w > 0 && w > max_w) {
            while (!s.empty() && w > max_w) {
                while (!s.empty() && (s.back() & 0xC0) == 0x80) s.pop_back();
                if (!s.empty()) s.pop_back();
                w = measure_utf8(fp, s + "…", &h);
            }
            s += "…";
        }

        auto runs = split_font_runs(fp, s);
        if (runs.empty()) return {};

        SDL_Surface* su = nullptr;
        SDL_Color white{255, 255, 255, 255};
        if (runs.size() == 1) {
            su = TTF_RenderUTF8_Blended(runs[0].font, runs[0].text.c_str(), white);
        } else {
            struct RenderedRun { SDL_Surface* surf; int ascent; int descent; };
            std::vector<RenderedRun> rruns;
            int total_w = 0;
            int max_ascent = 0;
            int max_descent = 0;
            for (const auto& run : runs) {
                SDL_Surface* rs = TTF_RenderUTF8_Blended(run.font, run.text.c_str(), white);
                if (!rs) continue;
                int asc = TTF_FontAscent(run.font);
                int desc = rs->h - asc;
                if (asc > max_ascent) max_ascent = asc;
                if (desc > max_descent) max_descent = desc;
                total_w += rs->w;
                rruns.push_back({rs, asc, desc});
            }
            int total_h = std::max(1, max_ascent + max_descent);
            if (total_w > 0 && !rruns.empty()) {
                su = SDL_CreateRGBSurfaceWithFormat(0, total_w, total_h, 32, SDL_PIXELFORMAT_RGBA32);
                if (su) {
                    SDL_FillRect(su, nullptr, 0);
                    int x_off = 0;
                    for (const auto& rr : rruns) {
                        SDL_SetSurfaceBlendMode(rr.surf, SDL_BLENDMODE_NONE);
                        SDL_Rect dst{x_off, std::max(0, max_ascent - rr.ascent), rr.surf->w, rr.surf->h};
                        SDL_BlitSurface(rr.surf, nullptr, su, &dst);
                        x_off += rr.surf->w;
                    }
                }
            }
            for (auto& rr : rruns) SDL_FreeSurface(rr.surf);
        }

        if (!su) return {};
        if (g_text_cache.size() > 320) clear_text_cache();
        SDL_Texture* tex = SDL_CreateTextureFromSurface(r, su);
        SDL_Point sz{su->w, su->h};
        SDL_FreeSurface(su);
        if (!tex) return {};
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        it = g_text_cache.emplace(key, CachedTex{tex, sz}).first;
    }
    return it->second;
}

static int text(SDL_Renderer* r, FontPair f, const std::string& s, SDL_Color c, int x, int y,
                int max_w = 0, bool right = false, bool center = false, Uint8 alpha = 255) {
    if (s.empty() || !f.main) return 0;
    CachedTex ct = get_text_white(r, f, s, max_w);
    if (!ct.tex) return 0;
    int dx = x;
    if (center) dx = x - ct.sz.x / 2;
    else if (right) dx = x - ct.sz.x;
    SDL_Rect q{dx, y, ct.sz.x, ct.sz.y};
    SDL_SetTextureColorMod(ct.tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(ct.tex, alpha);
    SDL_RenderCopy(r, ct.tex, nullptr, &q);
    return ct.sz.x;
}

static void render_text(SDL_Renderer* ren, FontPair font, const std::string& s, SDL_Color col,
                        int x, int y, bool center_x, bool right_align = false) {
    text(ren, font, s, col, x, y, 0, right_align, center_x);
}

static std::string format_time(double seconds) {
    int s = std::max(0, (int)std::floor(seconds));
    int m = s / 60;
    s %= 60;
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(2) << m << ":"
        << std::setfill('0') << std::setw(2) << s;
    return oss.str();
}

// --- SCREENS ENUM ---
enum PanelScreen {
    SCREEN_PLAYER = 0,
    SCREEN_DAC = 1,
    SCREEN_VOLUME = 2
};
static PanelScreen g_current_screen = SCREEN_PLAYER;

// --- DYNAMIC ALSA DAC DETECTION (KERNEL LEVEL) ---
struct RealDacInfo {
    bool connected = false;
    std::string card_name = "Sin DAC USB detectado";
    std::string card_id = "default";
    std::string card_desc = "Salida del sistema (ALSA)";
    std::string alsa_device = "default";
    std::string playback_status = "En reposo";
    std::string active_source = "En reposo";
    std::string current_format = "44.1 kHz / 16-bit PCM";
    std::string max_format = "PCM 16-bit / 24-bit";
    std::string rates_summary = "44.1 kHz, 48.0 kHz";
};

static RealDacInfo detect_connected_dac(const PlayerData& p) {
    RealDacInfo info;

    FILE* f_cards = fopen("/proc/asound/cards", "r");
    if (f_cards) {
        char line[512];
        bool found_card = false;
        std::string cur_id, cur_name;

        while (fgets(line, sizeof(line), f_cards)) {
            if (line[0] == ' ' && line[1] >= '0' && line[1] <= '9') {
                std::string s(line);
                size_t b1 = s.find('[');
                size_t b2 = s.find(']');
                size_t colon = s.find(':');
                if (b1 != std::string::npos && b2 != std::string::npos && colon != std::string::npos) {
                    cur_id = s.substr(b1 + 1, b2 - b1 - 1);
                    while (!cur_id.empty() && cur_id.back() == ' ') cur_id.pop_back();

                    size_t dash = s.find('-', colon);
                    if (dash != std::string::npos) {
                        cur_name = s.substr(dash + 1);
                        while (!cur_name.empty() && (cur_name.back() == '\n' || cur_name.back() == '\r' || cur_name.back() == ' ')) cur_name.pop_back();
                        while (!cur_name.empty() && cur_name.front() == ' ') cur_name.erase(cur_name.begin());
                    } else {
                        cur_name = cur_id;
                    }

                    if (cur_id == p.dac_name || s.find("USB-Audio") != std::string::npos) {
                        found_card = true;
                        info.card_name = cur_name;
                        info.card_id = cur_id;
                        info.alsa_device = (cur_id == "AUDIO") ? "hw:AUDIO,0" : ("plughw:" + cur_id);
                        info.connected = true;

                        if (fgets(line, sizeof(line), f_cards)) {
                            std::string d(line);
                            while (!d.empty() && (d.back() == '\n' || d.back() == '\r' || d.back() == ' ')) d.pop_back();
                            while (!d.empty() && d.front() == ' ') d.erase(d.begin());
                            info.card_desc = d;
                        }
                        break;
                    }
                }
            }
        }
        fclose(f_cards);

        if (!found_card) {
            info.connected = false;
            info.card_name = "Sin DAC USB conectado";
            info.alsa_device = "default (ALSA)";
            info.card_desc = "Dispositivo predeterminado del sistema";
        }
    }

    if (info.connected) {
        std::string stream_path = "/proc/asound/" + info.card_id + "/stream0";
        FILE* f_stream = fopen(stream_path.c_str(), "r");
        if (!f_stream) {
            stream_path = "/proc/asound/AUDIO/stream0";
            f_stream = fopen(stream_path.c_str(), "r");
        }
        if (f_stream) {
            char sline[512];
            bool has_dsd = false;
            bool has_32 = false;
            std::string rates_line;
            bool is_running = false;

            while (fgets(sline, sizeof(sline), f_stream)) {
                std::string sl(sline);
                if (sl.find("Status: Running") != std::string::npos) is_running = true;
                if (sl.find("DSD") != std::string::npos) has_dsd = true;
                if (sl.find("S32_LE") != std::string::npos || sl.find("Bits: 32") != std::string::npos) has_32 = true;
                if (rates_line.empty() && sl.find("Rates:") != std::string::npos) {
                    size_t rpos = sl.find("Rates:");
                    rates_line = sl.substr(rpos + 6);
                    while (!rates_line.empty() && (rates_line.back() == '\n' || rates_line.back() == '\r')) rates_line.pop_back();
                    while (!rates_line.empty() && rates_line.front() == ' ') rates_line.erase(rates_line.begin());
                }
            }
            fclose(f_stream);

            info.playback_status = is_running ? "Reproduciendo (Direct ALSA)" : "En reposo (Standby Bit-Perfect)";

            if (has_32 && has_dsd) info.max_format = "PCM hasta 32-bit (S32_LE) · DSD Nativo";
            else if (has_32) info.max_format = "PCM hasta 32-bit (S32_LE) Hi-Res";
            else info.max_format = "PCM 16-bit / 24-bit";

            if (!rates_line.empty()) {
                if (rates_line.find("768000") != std::string::npos) info.rates_summary = "44.1 kHz hasta 768.0 kHz";
                else if (rates_line.find("384000") != std::string::npos) info.rates_summary = "44.1 kHz hasta 384.0 kHz";
                else if (rates_line.find("192000") != std::string::npos) info.rates_summary = "44.1 kHz hasta 192.0 kHz";
                else if (rates_line.find("96000") != std::string::npos) info.rates_summary = "44.1 kHz hasta 96.0 kHz";
                else info.rates_summary = rates_line;
            } else {
                info.rates_summary = "44.1 kHz, 48.0 kHz";
            }
        }
    }

    if (p.bluetooth_active) {
        info.active_source = "Bluetooth Sink";
        info.current_format = "Bluetooth Audio (AAC/SBC · BlueALSA 5)";
        info.alsa_device = "bt_vol -> plughw:AUDIO (0.00 dB)";
        info.playback_status = (p.bt_status == "playing") ? "Streaming Activo" : "En espera";
    } else if (p.pc_audio_active) {
        info.active_source = "PC Audio (Red LAN 4010/UDP)";
        info.current_format = "48.0 kHz / 24-bit PCM (S32_LE)";
        info.playback_status = "Streaming Activo";
    } else if (p.state == "playing") {
        info.active_source = "CD Audio (Disco Óptico)";
        info.current_format = "44.1 kHz / 16-bit PCM (Red Book)";
        info.playback_status = p.bit_perfect ? "Bit-Perfect (hw:AUDIO,0 <<16)" : "Atenuación L/R activa";
    } else if (p.state == "paused") {
        info.active_source = "CD Audio (Disco Óptico)";
        info.current_format = "44.1 kHz / 16-bit PCM";
        info.playback_status = "Pausado (DAC Ready)";
    } else {
        info.active_source = "En reposo";
        info.current_format = "44.1 kHz / 16-bit PCM (Standby)";
        if (info.connected && info.playback_status.find("Reproduciendo") == std::string::npos) {
            info.playback_status = "En reposo (Standby Bit-Perfect)";
        }
    }

    return info;
}

// ===== INTERFAZ "CONTRAPORTADA" (800x480) =====
enum View { V_CD, V_CD_LYRICS, V_NODISC, V_LOADING, V_BT, V_BT_LYRICS, V_PC };
enum Act { A_NONE, A_BT, A_PC, A_PREV, A_PLAY, A_NEXT, A_EJECT, A_TRACK, A_SEEK, A_LYRICS, A_BACK };
struct Hit { SDL_Rect r; Act a; int arg; };
static std::vector<Hit> g_hits;
static bool g_show_lyrics = false;
static Act g_pressed_act = A_NONE;
static Uint32 g_pressed_until = 0;
static Uint32 g_eject_feedback_until = 0;

static const SDL_Color UI_PAPER = {0xEE, 0xF0, 0xEB, 255};
static const SDL_Color UI_INK   = {0x16, 0x18, 0x1D, 255};
static const SDL_Color UI_LINE  = {0xC8, 0xCC, 0xC4, 255};
static const SDL_Color UI_WHITE = {255, 255, 255, 255};

struct UiFonts { FontPair big, title, head, body; };

static SDL_Texture* create_loading_disc_tex(SDL_Renderer* r) {
    SDL_Texture* tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, 480, 480);
    if (!tex) return nullptr;
    SDL_SetRenderTarget(r, tex);
    fill(r, 0, 0, 480, 480, UI_INK);
    draw_circle_filled(r, 240, 240, 180, {0xC5, 0xC8, 0xC0, 255});
    draw_circle_filled(r, 240, 240, 65, UI_PAPER);
    draw_circle_filled(r, 240, 240, 22, UI_INK);
    SDL_SetRenderTarget(r, nullptr);
    return tex;
}

static void button(SDL_Renderer* r, FontPair f, SDL_Rect q, const std::string& label, Act a,
                   SDL_Color bg, SDL_Color fg, Uint32 now, SDL_Color stripe = {0, 0, 0, 0}) {
    bool flash = (a != A_NONE && a == g_pressed_act && now < g_pressed_until);
    SDL_Color draw_bg = flash ? lerp_color(bg, g_theme_cur.accent, 0.35f) : bg;
    fill(r, q.x, q.y, q.w, q.h, draw_bg);
    fill(r, q.x, q.y, q.w, 1, UI_LINE);
    if (stripe.a > 0) {
        fill(r, q.x, q.y, 6, q.h, stripe);
    }
    int h = 0;
    int w = measure_utf8(f, label, &h);
    text(r, f, label, fg, q.x + (q.w - w) / 2, q.y + (q.h - h) / 2);
    g_hits.push_back({q, a, 0});
}

static void transport(SDL_Renderer* r, int y, bool playing, Uint32 now, int x = 0) {
    SDL_Color acc = g_theme_cur.accent;
    SDL_Color play_bg = (g_pressed_act == A_PLAY && now < g_pressed_until)
        ? lerp_color(acc, UI_WHITE, 0.25f) : acc;

    fill(r, x + 112, y, 96, 80, play_bg);
    // Subtle pulsing highlight border on Play while playing
    if (playing) {
        float pulse = 0.5f + 0.5f * std::sin(now * 0.0052f);
        SDL_Color glow = lerp_color(acc, UI_WHITE, 0.25f + 0.45f * pulse);
        set_color(r, glow);
        SDL_Rect outer1{x + 112, y, 96, 80};
        SDL_Rect outer2{x + 114, y + 2, 92, 76};
        SDL_RenderDrawRect(r, &outer1);
        SDL_RenderDrawRect(r, &outer2);
    }

    SDL_Color prev_fg = (g_pressed_act == A_PREV && now < g_pressed_until) ? acc : UI_INK;
    SDL_Color next_fg = (g_pressed_act == A_NEXT && now < g_pressed_until) ? acc : UI_INK;
    draw_icon_prev(r, x + 48, y + 40, 24, prev_fg);
    if (playing) draw_icon_pause(r, x + 160, y + 40, 24, UI_WHITE);
    else draw_icon_play(r, x + 162, y + 40, 24, UI_WHITE);
    draw_icon_next(r, x + 272, y + 40, 24, next_fg);
    g_hits.push_back({{x, y, 112, 80}, A_PREV, 0});
    g_hits.push_back({{x + 112, y, 96, 80}, A_PLAY, 0});
    g_hits.push_back({{x + 208, y, 112, 80}, A_NEXT, 0});
}

static void header(SDL_Renderer* r, const UiFonts& f, int x, const std::string& a, const std::string& b,
                   int sub_max_w = 288) {
    text(r, f.head, a, UI_INK, x + 16, 16, 288);
    text(r, f.body, b, lerp_color(UI_INK, UI_PAPER, 0.35f), x + 16, 50, sub_max_w);
    fill(r, x, 85, 320, 3, g_theme_cur.accent);
}

// --- ENHANCED LRC KARAOKE PARSER & RENDERER ---
struct LyricSeg {
    double start_t = 0.0;
    double end_t = 0.0;
    size_t byte_start = 0; // byte offset inside full_text
    size_t byte_end = 0;
    std::string text;
};

struct LyricLine {
    double start_t = 0.0;
    double end_t = 0.0;
    std::string full_text;
    std::vector<LyricSeg> segs;
};

struct WrappedLine {
    std::string text;
    size_t byte_start = 0;
    size_t byte_end = 0;
    int width = 0;
};

struct WrappedLyricEntry {
    std::vector<WrappedLine> dim_lines;
    std::vector<WrappedLine> act_lines;
    int act_h = 32;
    int dim_h = 24;
    bool act_ready = false;
    bool dim_ready = false;
};

struct LyricsFileState {
    std::vector<LyricLine> lines;
    bool loading = false;
    bool plain = false;
    bool word_synced = false;
    time_t mtime = 0;
    ino_t ino = 0;
    off_t size = -1;
    Uint32 last_check = 0;
};
static LyricsFileState g_lyrics_cache;
static std::vector<WrappedLyricEntry> g_wrapped_lyrics;
static float g_lyric_scroll_px = 0.0f;
static int g_lyric_last_cur = -1;

// Cached wrapped metrics for active karaoke line (unlimited visual lines!)
struct ActiveLineMetrics {
    int line_idx = -1;
    TTF_Font* font = nullptr;
    std::vector<WrappedLine> lines;
    int line_h = 32;
    struct SegSpan { double s, e; int line_no; int x0; int x1; };
    std::vector<SegSpan> spans;
};
static ActiveLineMetrics g_active_metrics;

static bool parse_angle_tag(const std::string& s, size_t pos, double& out_t, size_t& out_end) {
    if (pos >= s.size() || s[pos] != '<') return false;
    size_t close = s.find('>', pos + 1);
    if (close == std::string::npos || close - pos > 16) return false;
    int m = 0, consumed = 0;
    float sec = 0.0f;
    std::string inside = s.substr(pos + 1, close - pos - 1);
    if (std::sscanf(inside.c_str(), "%d:%f%n", &m, &sec, &consumed) == 2 &&
        consumed == (int)inside.size()) {
        out_t = m * 60.0 + sec;
        out_end = close + 1;
        return true;
    }
    return false;
}

static void parse_enhanced_body(double line_start, const std::string& body, LyricLine& out) {
    out.start_t = line_start;
    out.end_t = line_start;
    out.full_text.clear();
    out.segs.clear();

    bool has_tag = false;
    double cur_tag_t = line_start;
    size_t pos = 0;
    bool seg_open = false;

    while (pos < body.size()) {
        if (body[pos] == '<') {
            double next_t = 0.0;
            size_t tag_end = 0;
            if (parse_angle_tag(body, pos, next_t, tag_end)) {
                has_tag = true;
                if (seg_open && !out.segs.empty()) {
                    out.segs.back().end_t = std::max(out.segs.back().start_t, next_t);
                }
                cur_tag_t = next_t;
                out.end_t = std::max(out.end_t, next_t);
                seg_open = false;
                pos = tag_end;
                continue;
            }
        }
        size_t next_lt = body.find('<', pos);
        if (next_lt == std::string::npos) next_lt = body.size();
        std::string chunk = body.substr(pos, next_lt - pos);
        if (!chunk.empty()) {
            if (has_tag) {
                LyricSeg seg;
                seg.start_t = cur_tag_t;
                seg.end_t = cur_tag_t;
                seg.byte_start = out.full_text.size();
                out.full_text += chunk;
                seg.byte_end = out.full_text.size();
                seg.text = std::move(chunk);
                out.segs.push_back(std::move(seg));
                seg_open = true;
            } else {
                out.full_text += chunk;
            }
        }
        pos = next_lt;
    }

    // Trim trailing whitespace from full_text
    while (!out.full_text.empty() && (out.full_text.back() == ' ' || out.full_text.back() == '\t')) {
        out.full_text.pop_back();
    }
}

static void refresh_lyrics_file(Uint32 now) {
    if (g_lyrics_cache.last_check != 0 && now - g_lyrics_cache.last_check < 400) {
        return;
    }
    g_lyrics_cache.last_check = now;

    struct stat st;
    if (stat("/tmp/current_lyrics.lrc", &st) != 0) {
        g_lyrics_cache.lines.clear();
        g_wrapped_lyrics.clear();
        g_lyrics_cache.loading = false;
        g_lyrics_cache.plain = false;
        g_lyrics_cache.word_synced = false;
        g_lyrics_cache.mtime = 0;
        g_lyrics_cache.ino = 0;
        g_lyrics_cache.size = -1;
        g_active_metrics.line_idx = -1;
        g_lyric_last_cur = -1;
        g_lyric_scroll_px = 0.0f;
        return;
    }

    if (st.st_mtime == g_lyrics_cache.mtime &&
        st.st_ino == g_lyrics_cache.ino &&
        st.st_size == g_lyrics_cache.size) {
        return;
    }

    g_lyrics_cache.mtime = st.st_mtime;
    g_lyrics_cache.ino = st.st_ino;
    g_lyrics_cache.size = st.st_size;
    g_lyrics_cache.lines.clear();
    g_wrapped_lyrics.clear();
    g_lyrics_cache.loading = false;
    g_lyrics_cache.plain = false;
    g_lyrics_cache.word_synced = false;
    g_active_metrics.line_idx = -1;
    g_lyric_last_cur = -1;
    g_lyric_scroll_px = 0.0f;

    std::ifstream in("/tmp/current_lyrics.lrc");
    std::string l;
    while (std::getline(in, l)) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.rfind("# status: loading", 0) == 0) {
            g_lyrics_cache.loading = true;
            continue;
        }
        if (l.rfind("# status: plain", 0) == 0) {
            g_lyrics_cache.plain = true;
            continue;
        }
        if (l.rfind("# wordsync: 1", 0) == 0) {
            g_lyrics_cache.word_synced = true;
            continue;
        }
        if (!l.empty() && l[0] == '#') continue;

        int m = 0, n = 0;
        float s = 0.0f;
        if (std::sscanf(l.c_str(), "[%d:%f]%n", &m, &s, &n) == 2 && n > 0) {
            size_t pos = (size_t)n;
            while (pos < l.size() && (l[pos] == ' ' || l[pos] == '\t')) pos++;
            std::string body = l.substr(pos);
            LyricLine parsed;
            parse_enhanced_body(m * 60.0 + s, body, parsed);
            if (!parsed.full_text.empty()) {
                if (!parsed.segs.empty()) g_lyrics_cache.word_synced = true;
                g_lyrics_cache.lines.push_back(std::move(parsed));
            }
        }
    }

    // Fill fallback end times for line-synced lyrics and trailing word segments (codepoint-weighted for CJK!)
    for (size_t i = 0; i < g_lyrics_cache.lines.size(); i++) {
        LyricLine& ln = g_lyrics_cache.lines[i];
        double est_raw = 0.0;
        size_t cp_pos = 0;
        while (cp_pos < ln.full_text.size()) {
            uint32_t cp = next_utf8_cp(ln.full_text, cp_pos);
            est_raw += is_cjk_cp(cp) ? 0.24 : 0.085;
        }
        double est_dur = std::clamp(est_raw, 1.8, 6.5);
        double next_start = (i + 1 < g_lyrics_cache.lines.size())
            ? g_lyrics_cache.lines[i + 1].start_t
            : (ln.start_t + est_dur);
        if (ln.end_t <= ln.start_t + 0.05) {
            ln.end_t = std::min(next_start, ln.start_t + est_dur);
            if (ln.end_t <= ln.start_t) ln.end_t = ln.start_t + 1.5;
        }
        for (size_t j = 0; j < ln.segs.size(); j++) {
            LyricSeg& sg = ln.segs[j];
            if (sg.end_t <= sg.start_t + 0.01) {
                double seg_next = (j + 1 < ln.segs.size()) ? ln.segs[j + 1].start_t : ln.end_t;
                sg.end_t = std::max(sg.start_t + 0.12, seg_next);
            }
        }
    }
    g_wrapped_lyrics.assign(g_lyrics_cache.lines.size(), WrappedLyricEntry{});
}

// Unlimited multi-line UTF-8 + CJK word-wrap: NEVER truncates any lyric line!
static void wrap_utf8_lines(FontPair fp, const std::string& s, int max_w,
                            std::vector<WrappedLine>& out, int* out_line_h = nullptr) {
    out.clear();
    int line_h = fp.main ? TTF_FontHeight(fp.main) : 28;
    if (out_line_h) *out_line_h = std::max(20, line_h);
    if (s.empty() || !fp.main) return;

    int full_h = 0;
    int full_w = measure_utf8(fp, s, &full_h);
    if (out_line_h && full_h > *out_line_h) *out_line_h = full_h;
    if (full_w <= max_w) {
        out.push_back({s, 0, s.size(), full_w});
        return;
    }

    size_t line_start = 0;
    while (line_start < s.size()) {
        size_t pos = line_start;
        size_t last_break_end = line_start;
        size_t last_break_next = line_start;
        int last_break_w = 0;
        size_t prev_pos = line_start;
        int prev_w = 0;
        bool wrapped = false;

        while (pos < s.size()) {
            size_t cur_pos = pos;
            uint32_t cp = next_utf8_cp(s, pos);
            std::string cand = s.substr(line_start, pos - line_start);
            int ch = 0;
            int cw = measure_utf8(fp, cand, &ch);
            if (out_line_h && ch > *out_line_h) *out_line_h = ch;

            if (cw > max_w && cur_pos > line_start) {
                if (last_break_end > line_start) {
                    out.push_back({s.substr(line_start, last_break_end - line_start),
                                   line_start, last_break_end, last_break_w});
                    line_start = last_break_next;
                } else {
                    out.push_back({s.substr(line_start, cur_pos - line_start),
                                   line_start, cur_pos, prev_w});
                    line_start = cur_pos;
                }
                wrapped = true;
                break;
            }

            if (cp == ' ' || cp == '\t') {
                size_t skip = pos;
                while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t')) skip++;
                last_break_end = cur_pos;
                last_break_next = skip;
                last_break_w = prev_w;
            } else if (is_cjk_cp(cp) && !is_cjk_no_line_end(cp) && pos < s.size()) {
                size_t peek = pos;
                uint32_t next_cp = next_utf8_cp(s, peek);
                if (!is_cjk_no_line_start(next_cp)) {
                    last_break_end = pos;
                    last_break_next = pos;
                    last_break_w = cw;
                }
            }

            prev_pos = pos;
            prev_w = cw;
        }

        if (!wrapped) {
            size_t end_pos = s.size();
            while (end_pos > line_start && (s[end_pos - 1] == ' ' || s[end_pos - 1] == '\t')) end_pos--;
            if (end_pos > line_start) {
                std::string tail = s.substr(line_start, end_pos - line_start);
                int th = 0;
                int tw = measure_utf8(fp, tail, &th);
                if (out_line_h && th > *out_line_h) *out_line_h = th;
                out.push_back({tail, line_start, end_pos, tw});
            }
            break;
        }
        (void)prev_pos;
    }
}

static WrappedLyricEntry& ensure_wrapped(size_t idx, const UiFonts& f, bool need_active, bool need_dim) {
    if (g_wrapped_lyrics.size() != g_lyrics_cache.lines.size()) {
        g_wrapped_lyrics.assign(g_lyrics_cache.lines.size(), WrappedLyricEntry{});
    }
    WrappedLyricEntry& entry = g_wrapped_lyrics[idx];
    const std::string& full = g_lyrics_cache.lines[idx].full_text;
    if (need_active && !entry.act_ready) {
        wrap_utf8_lines(f.title, full, 424, entry.act_lines, &entry.act_h);
        if (entry.act_lines.empty()) entry.act_lines.push_back({full, 0, full.size(), 0});
        entry.act_ready = true;
    }
    if (need_dim && !entry.dim_ready) {
        wrap_utf8_lines(f.head, full, 424, entry.dim_lines, &entry.dim_h);
        if (entry.dim_lines.empty()) entry.dim_lines.push_back({full, 0, full.size(), 0});
        entry.dim_ready = true;
    }
    return entry;
}

static void ensure_active_metrics(int idx, const UiFonts& f, const LyricLine& ln) {
    if (g_active_metrics.line_idx == idx && g_active_metrics.font == f.title.main) return;
    WrappedLyricEntry& entry = ensure_wrapped((size_t)idx, f, true, false);
    g_active_metrics.line_idx = idx;
    g_active_metrics.font = f.title.main;
    g_active_metrics.lines = entry.act_lines;
    g_active_metrics.line_h = entry.act_h;
    g_active_metrics.spans.clear();

    auto measure_prefix = [&](const std::string& line_str, size_t nbytes) -> int {
        if (nbytes == 0 || line_str.empty()) return 0;
        if (nbytes >= line_str.size()) nbytes = line_str.size();
        return measure_utf8(f.title, line_str.substr(0, nbytes));
    };

    for (const auto& sg : ln.segs) {
        for (size_t k = 0; k < g_active_metrics.lines.size(); k++) {
            const WrappedLine& wl = g_active_metrics.lines[k];
            if (sg.byte_end <= wl.byte_start || sg.byte_start >= wl.byte_end) continue;
            size_t rel_s = (sg.byte_start > wl.byte_start) ? (sg.byte_start - wl.byte_start) : 0;
            size_t rel_e = std::min(sg.byte_end, wl.byte_end) - wl.byte_start;
            g_active_metrics.spans.push_back({
                sg.start_t, sg.end_t, (int)k,
                measure_prefix(wl.text, rel_s),
                measure_prefix(wl.text, rel_e)
            });
        }
    }
}

static void draw_karaoke_line(SDL_Renderer* r, FontPair f, const std::string& line_str,
                              int x, int y, int fill_px, int line_h,
                              SDL_Color dim_col, SDL_Color act_col, Uint8 alpha) {
    if (line_str.empty()) return;
    text(r, f, line_str, dim_col, x, y, 0, false, false, alpha);
    if (fill_px > 0) {
        SDL_Rect clip{x, y - 2, fill_px, line_h + 6};
        SDL_Rect panel{320, 12, 480, 456};
        SDL_Rect final_clip;
        if (SDL_IntersectRect(&clip, &panel, &final_clip)) {
            SDL_RenderSetClipRect(r, &final_clip);
            text(r, f, line_str, act_col, x, y, 0, false, false, alpha);
            SDL_RenderSetClipRect(r, &panel);
        }
    }
}

static void lyrics_panel(SDL_Renderer* r, const UiFonts& f, double t, Uint32 now, float dt) {
    refresh_lyrics_file(now);
    draw_vertical_gradient(r, 320, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
    g_hits.push_back({{320, 0, 480, 480}, A_LYRICS, 0});

    if (g_lyrics_cache.loading) {
        text(r, f.title, "Buscando letra…", g_theme_cur.lyrics_active, 348, 220, 424);
        return;
    }
    if (g_lyrics_cache.lines.empty()) {
        text(r, f.title, "Sin letra disponible", g_theme_cur.lyrics_active, 348, 220, 424);
        return;
    }

    int n_lines = (int)g_lyrics_cache.lines.size();
    int cur = 0;
    for (int i = 0; i < n_lines; i++) {
        if (g_lyrics_cache.lines[i].start_t <= t) cur = i;
    }

    const int act_step = std::max(32, (f.title.main ? TTF_FontHeight(f.title.main) : 28) + 4);
    const int dim_step = std::max(24, (f.head.main ? TTF_FontHeight(f.head.main) : 20) + 4);
    const int verse_gap = 20;
    const int center_y = 224;

    if (g_lyric_last_cur < 0 || std::abs(cur - g_lyric_last_cur) > 2) {
        g_lyric_scroll_px = 0.0f;
    } else if (cur != g_lyric_last_cur) {
        int dir = (cur > g_lyric_last_cur) ? 1 : -1;
        int lo = std::min(cur, g_lyric_last_cur);
        int hi = std::max(cur, g_lyric_last_cur);
        WrappedLyricEntry& e_lo = ensure_wrapped((size_t)lo, f, true, true);
        WrappedLyricEntry& e_hi = ensure_wrapped((size_t)hi, f, true, true);
        int shift = ((int)e_lo.act_lines.size() * act_step + (int)e_hi.act_lines.size() * act_step) / 2 + verse_gap;
        for (int k = lo + 1; k < hi; k++) {
            WrappedLyricEntry& ek = ensure_wrapped((size_t)k, f, false, true);
            shift += (int)ek.dim_lines.size() * dim_step + verse_gap;
        }
        g_lyric_scroll_px += (float)(dir * shift);
    }
    g_lyric_last_cur = cur;
    g_lyric_scroll_px *= std::exp(-dt * 11.0f);
    if (std::fabs(g_lyric_scroll_px) < 0.5f) g_lyric_scroll_px = 0.0f;

    SDL_Rect panel_clip{320, 12, 480, 456};
    SDL_RenderSetClipRect(r, &panel_clip);

    const LyricLine& active_ln = g_lyrics_cache.lines[cur];
    ensure_active_metrics(cur, f, active_ln);
    int n_act = (int)g_active_metrics.lines.size();
    int h_cur = n_act * act_step;
    int y_cur = center_y - h_cur / 2 + (int)std::lround(g_lyric_scroll_px);

    // Compute pixel fill widths for ALL wrapped visual lines of the active verse
    std::vector<int> fills(n_act, 0);
    if (!g_active_metrics.spans.empty()) {
        for (const auto& sp : g_active_metrics.spans) {
            if (sp.line_no < 0 || sp.line_no >= n_act) continue;
            int px = 0;
            if (t >= sp.e) {
                px = sp.x1;
            } else if (t > sp.s) {
                double frac = std::clamp((t - sp.s) / std::max(0.05, sp.e - sp.s), 0.0, 1.0);
                px = sp.x0 + (int)((sp.x1 - sp.x0) * frac);
            } else {
                continue;
            }
            fills[sp.line_no] = std::max(fills[sp.line_no], px);
        }
    } else {
        double dur = std::max(0.4, active_ln.end_t - active_ln.start_t);
        double frac = std::clamp((t - active_ln.start_t) / dur, 0.0, 1.0);
        int total_w = 0;
        for (const auto& wl : g_active_metrics.lines) total_w += wl.width;
        int rem_w = (int)(total_w * frac);
        for (int k = 0; k < n_act; k++) {
            int take = std::min(g_active_metrics.lines[k].width, rem_w);
            fills[k] = std::max(0, take);
            rem_w -= take;
        }
    }

    // Active verse: left accent bar + all wrapped lines with karaoke sweep (max_w = 0 -> never truncated!)
    float cur_dist = std::fabs((float)((y_cur + h_cur / 2) - center_y));
    Uint8 cur_alpha = (Uint8)std::clamp((int)(255.0f - std::max(0.0f, cur_dist - 80.0f) * 1.0f), 90, 255);
    fill(r, 334, y_cur + 2, 4, std::max(24, h_cur - 4), g_theme_cur.accent);
    for (int k = 0; k < n_act; k++) {
        draw_karaoke_line(r, f.title, g_active_metrics.lines[k].text, 348, y_cur + k * act_step,
                          fills[k], g_active_metrics.line_h,
                          g_theme_cur.lyrics_dim, g_theme_cur.lyrics_active, cur_alpha);
    }

    // Previous verses walking upward with exact wrapped height (zero overlap, zero cut-offs!)
    int y_top = y_cur - verse_gap;
    for (int i = cur - 1; i >= 0 && y_top > 12; i--) {
        WrappedLyricEntry& entry = ensure_wrapped((size_t)i, f, false, true);
        int h_i = (int)entry.dim_lines.size() * dim_step;
        int y_i = y_top - h_i;
        if (y_i + h_i < 12) break;
        float dist = std::fabs((float)((y_i + h_i / 2) - center_y));
        Uint8 alpha = (Uint8)std::clamp((int)(235.0f - std::max(0.0f, dist - 70.0f) * 1.15f), 55, 235);
        for (size_t k = 0; k < entry.dim_lines.size(); k++) {
            text(r, f.head, entry.dim_lines[k].text, g_theme_cur.lyrics_dim,
                 348, y_i + (int)k * dim_step, 0, false, false, alpha);
        }
        y_top = y_i - verse_gap;
    }

    // Next verses walking downward with exact wrapped height (zero overlap, zero cut-offs!)
    int y_bot = y_cur + h_cur + verse_gap;
    for (int i = cur + 1; i < n_lines && y_bot < 468; i++) {
        WrappedLyricEntry& entry = ensure_wrapped((size_t)i, f, false, true);
        int h_i = (int)entry.dim_lines.size() * dim_step;
        if (y_bot >= 468) break;
        float dist = std::fabs((float)((y_bot + h_i / 2) - center_y));
        Uint8 alpha = (Uint8)std::clamp((int)(235.0f - std::max(0.0f, dist - 70.0f) * 1.15f), 55, 235);
        for (size_t k = 0; k < entry.dim_lines.size(); k++) {
            text(r, f.head, entry.dim_lines[k].text, g_theme_cur.lyrics_dim,
                 348, y_bot + (int)k * dim_step, 0, false, false, alpha);
        }
        y_bot += h_i + verse_gap;
    }

    SDL_RenderSetClipRect(r, nullptr);
}

static void cover_panel(SDL_Renderer* r, const UiFonts& f, SDL_Texture* cover, const std::string& title) {
    SDL_Rect q{0, 0, 480, 480};
    if (cover) {
        SDL_RenderCopy(r, cover, nullptr, &q);
    } else {
        draw_vertical_gradient(r, 0, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
        fill(r, 32, 376, 64, 5, g_theme_cur.accent);
        text(r, f.big, title, g_theme_cur.lyrics_active, 32, 392, 416);
    }
    g_hits.push_back({q, A_LYRICS, 0});
}

static void draw_player(SDL_Renderer* r, const UiFonts& f, const PlayerData& p, View v,
                        SDL_Texture* cover, SDL_Texture* loading_disc,
                        double display_elapsed, Uint32 now, float dt) {
    fill(r, 0, 0, 800, 480, UI_PAPER);
    bool playing = p.bluetooth_active ? (p.bt_status == "playing") : (p.state == "playing");
    double prog = p.track_duration > 0 ? std::clamp(display_elapsed / p.track_duration, 0.0, 1.0) : 0.0;
    bool eject_busy = (now < g_eject_feedback_until);

    if (v == V_CD) {
        cover_panel(r, f, cover, p.album_title.empty() ? "CD de audio" : p.album_title);
        header(r, f, 480,
               p.album_title.empty() ? "Álbum desconocido" : p.album_title,
               (p.error_message.empty() || p.state != "error") ? p.album_artist : p.error_message);
        int n = (int)p.tracks.size();
        int cur_idx = 0;
        for (int i = 0; i < n; i++) {
            if (p.tracks[i].track_num == p.current_track) {
                cur_idx = i;
                break;
            }
        }
        int first = std::max(0, std::min(cur_idx - 2, n - 5));
        for (int i = first; i < std::min(n, first + 5); i++) {
            int y = 88 + (i - first) * 48;
            bool on = (p.tracks[i].track_num == p.current_track);
            SDL_Color fg = on ? UI_WHITE : UI_INK;
            if (on) {
                fill(r, 480, y, 320, 48, g_theme_cur.bg_deep);
                fill(r, 480, y, (int)(320 * prog), 48, g_theme_cur.accent);
                draw_mini_eq(r, 492, y + 32, 16, playing, now, UI_WHITE);
                text(r, f.body, p.tracks[i].title, fg, 524, y + 14, 198);
            } else {
                fill(r, 480, y + 47, 320, 1, UI_LINE);
                text(r, f.body, std::to_string(p.tracks[i].track_num), fg, 496, y + 14);
                text(r, f.body, p.tracks[i].title, fg, 528, y + 14, 196);
            }
            text(r, f.body, format_time(on ? display_elapsed : p.tracks[i].duration), fg, 784, y + 14, 0, true);
            g_hits.push_back({{480, y, 320, 48}, on ? A_SEEK : A_TRACK, p.tracks[i].track_num});
        }
        transport(r, 328, playing, now, 480);
    } else if (v == V_NODISC) {
        draw_vertical_gradient(r, 0, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
        fill(r, 32, 340, 64, 5, g_theme_cur.accent);
        text(r, f.big, "Sin disco", UI_WHITE, 32, 360);
        text(r, f.head, "Inserta un CD de audio", g_theme_cur.lyrics_dim, 32, 424);
        header(r, f, 480, "Elige una fuente", "La bandeja está vacía");
        button(r, f.head, {480, 88, 320, 120}, "Bluetooth", A_BT, UI_PAPER, UI_INK, now, {0x38, 0x98, 0xFF, 255});
        button(r, f.head, {480, 208, 320, 120}, "Audio PC", A_PC, UI_PAPER, UI_INK, now, {0x1E, 0xC8, 0x96, 255});
        button(r, f.head, {480, 416, 320, 64}, eject_busy ? "Abriendo…" : "Abrir bandeja", A_EJECT,
               eject_busy ? lerp_color(g_theme_cur.accent, UI_WHITE, 0.25f) : g_theme_cur.accent, UI_WHITE, now);
    } else if (v == V_LOADING) {
        if (loading_disc) {
            SDL_Rect dst{0, 0, 480, 480};
            SDL_RenderCopy(r, loading_disc, nullptr, &dst);
        } else {
            draw_vertical_gradient(r, 0, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
        }
        float a0 = now * 0.0042f;
        for (int i = 0; i < 12; i++) {
            float a = a0 + i * 0.5235988f;
            int px = 240 + (int)(std::cos(a) * 176.0f) - 4;
            int py = 240 + (int)(std::sin(a) * 176.0f) - 4;
            SDL_Color c = (i >= 9) ? g_theme_cur.accent : SDL_Color{0xC5, 0xC8, 0xC0, 255};
            fill(r, px, py, 8, 8, c);
        }
        if (p.state == "offline") {
            header(r, f, 480, "Sin conexión", "Esperando servicio cdplayer…");
        } else {
            header(r, f, 480, "Leyendo disco", "Buscando las pistas…");
        }
        for (int i = 0; i < 5; i++) {
            fill(r, 528, 106 + i * 48, 150 + (i * 37) % 80, 12, UI_LINE);
            fill(r, 480, 135 + i * 48, 320, 1, UI_LINE);
        }
        button(r, f.head, {480, 416, 320, 64}, eject_busy ? "Abriendo…" : "Expulsar", A_EJECT,
               eject_busy ? g_theme_cur.accent : UI_PAPER, eject_busy ? UI_WHITE : UI_INK, now);
    } else if (v == V_BT) {
        cover_panel(r, f, cover, p.track_title);
        std::string bt_sub = p.bt_connected
            ? (p.bt_device_name.empty() ? "Conectado al móvil" : p.bt_device_name)
            : "Esperando móvil (nasfuruiBT)…";
        header(r, f, 480, "Bluetooth", bt_sub);
        draw_mini_eq(r, 496, 132, 16, playing, now, g_theme_cur.accent);
        text(r, f.head, p.track_title, UI_INK, 526, 112, 258);
        text(r, f.body, p.album_artist, lerp_color(UI_INK, UI_PAPER, 0.3f), 496, 148, 288);
        if (p.track_duration > 0) {
            fill(r, 496, 240, 288, 6, UI_LINE);
            fill(r, 496, 240, (int)(288 * prog), 6, g_theme_cur.accent);
            text(r, f.body, format_time(display_elapsed), UI_INK, 496, 254);
            text(r, f.body, format_time(p.track_duration), UI_INK, 784, 254, 0, true);
        }
        transport(r, 328, playing, now, 480);
    } else if (v == V_CD_LYRICS || v == V_BT_LYRICS) {
        bool bt = (v == V_BT_LYRICS);
        lyrics_panel(r, f, display_elapsed, now, dt);
        std::string ly_sub = g_lyrics_cache.word_synced
            ? "Letra sincronizada"
            : (g_lyrics_cache.plain ? "Letra (aprox.)" : "Letra");
        header(r, f, 0, p.track_title, ly_sub, g_lyrics_cache.word_synced ? 216 : 288);
        if (g_lyrics_cache.word_synced) {
            fill(r, 240, 48, 64, 20, lerp_color(g_theme_cur.bg_deep, g_theme_cur.accent, 0.45f));
            text(r, f.body, "SYNC", g_theme_cur.accent_soft, 272, 49, 60, false, true, 240);
        }
        text(r, f.body, p.album_artist, lerp_color(UI_INK, UI_PAPER, 0.3f), 16, 246, 288);
        fill(r, 16, 280, 288, 8, UI_LINE);
        fill(r, 16, 280, (int)(288 * prog), 8, g_theme_cur.accent);
        text(r, f.body, format_time(display_elapsed), UI_INK, 16, 294);
        text(r, f.body, format_time(p.track_duration), UI_INK, 304, 294, 0, true);
        transport(r, 328, playing, now);
        button(r, f.head, {0, 416, 320, 64}, bt ? "Ocultar letra" : "Ver pistas", A_LYRICS, UI_PAPER, UI_INK, now);
    } else {
        draw_vertical_gradient(r, 0, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
        draw_mini_eq(r, 32, 336, 40, true, now, g_theme_cur.accent);
        text(r, f.big, "Audio PC", UI_WHITE, 32, 360);
        text(r, f.head, "Sonando por el DAC", g_theme_cur.lyrics_dim, 32, 424);
        header(r, f, 480, "Recibiendo", p.album_artist.empty() ? "Transmisión activa" : p.album_artist);
        text(r, f.big, "24 bit", g_theme_cur.accent, 496, 112);
        text(r, f.title, "48 kHz", UI_INK, 496, 172);
        button(r, f.head, {480, 416, 320, 64}, "Volver al CD", A_BACK, UI_PAPER, UI_INK, now);
    }

    // Botonera inferior
    if (v == V_CD) {
        button(r, f.body, {480, 416, 107, 64}, "Bluetooth", A_BT, UI_PAPER, UI_INK, now);
        button(r, f.body, {587, 416, 106, 64}, "Audio PC", A_PC, UI_PAPER, UI_INK, now);
        button(r, f.body, {693, 416, 107, 64}, eject_busy ? "Abriendo…" : "Expulsar", A_EJECT,
               eject_busy ? g_theme_cur.accent : UI_PAPER, eject_busy ? UI_WHITE : UI_INK, now);
    } else if (v == V_BT) {
        button(r, f.head, {480, 416, 320, 64}, "Volver al CD", A_BACK, UI_PAPER, UI_INK, now);
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    // Prevent duplicated/stale mouse events emitted from touchscreen event0
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        std::cerr << "SDL_Init error: " << SDL_GetError() << std::endl;
        return 1;
    }
    if (TTF_Init() != 0) {
        std::cerr << "TTF_Init error: " << TTF_GetError() << std::endl;
        SDL_Quit();
        return 1;
    }

    std::vector<std::string> font_paths = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
        "/usr/share/fonts/truetype/droid/DroidSans-Bold.ttf"
    };
    std::string bold_font_path;
    for (const auto& p : font_paths) {
        FILE* f = fopen(p.c_str(), "rb");
        if (f) {
            fclose(f);
            bold_font_path = p;
            break;
        }
    }

    std::vector<std::string> cjk_paths = {
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"
    };
    std::string cjk_font_path;
    bool cjk_is_bold = false;
    for (const auto& p : cjk_paths) {
        FILE* f = fopen(p.c_str(), "rb");
        if (f) {
            fclose(f);
            cjk_font_path = p;
            cjk_is_bold = (p.find("Bold") != std::string::npos);
            break;
        }
    }

    auto open_font_pair = [&](int pts, bool bold_fallback) -> FontPair {
        FontPair fp;
        if (!bold_font_path.empty()) fp.main = TTF_OpenFont(bold_font_path.c_str(), pts);
        if (!cjk_font_path.empty()) {
            fp.cjk = TTF_OpenFont(cjk_font_path.c_str(), pts);
            if (fp.cjk && bold_fallback && !cjk_is_bold) {
                TTF_SetFontStyle(fp.cjk, TTF_STYLE_BOLD);
            }
        }
        return fp;
    };

    FontPair font_title = open_font_pair(26, true);
    FontPair font_header = open_font_pair(19, true);
    FontPair font_album = open_font_pair(16, false);
    FontPair font_badge = open_font_pair(14, false);
    FontPair font_mono = open_font_pair(16, false);
    FontPair font_big = open_font_pair(44, true);
    UiFonts ui_fonts{font_big, font_title, font_header, font_album};

    SDL_DisplayMode dm;
    int screen_w = 800;
    int screen_h = 480;
    if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
        screen_w = dm.w;
        screen_h = dm.h;
    }

    SDL_Window* window = SDL_CreateWindow(
        "RPi CD Player Panel",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        screen_w, screen_h,
        SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN
    );
    if (!window) {
        window = SDL_CreateWindow("RPi CD Player Panel", 0, 0, screen_w, screen_h, SDL_WINDOW_SHOWN);
    }

    SDL_ShowCursor(SDL_DISABLE);

    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }

    SDL_Texture* loading_disc_tex = create_loading_disc_tex(renderer);
    std::thread net_thread(network_worker_func);

    int center_x = screen_w / 2;
    Uint32 last_touch_action_time = 0;

    SDL_Texture* cover_tex = nullptr;
    ThemePalette bt_palette = make_palette_bt_default();
    bool has_bt_palette = false;
    time_t last_cover_mtime = 0;
    ino_t last_cover_ino = 0;
    Uint32 last_cover_check_time = 0;

    SDL_Texture* cd_tex = nullptr;
    ThemePalette cd_palette = make_palette_cd_default();
    bool has_cd_palette = false;
    int cd_gen = -1;

    int last_view = -1;
    Uint32 view_since = 0;
    View view = V_CD;

    PanelScreen last_screen = g_current_screen;
    Uint32 screen_since = 0;
    int screen_slide_dir = 0;

    RealDacInfo cached_dac;
    Uint32 last_dac_poll = 0;

    int touch_down_x = 0;
    int touch_down_y = 0;
    Uint32 touch_down_time = 0;
    bool touch_is_down = false;

    Uint32 prev_tick = SDL_GetTicks();
    SDL_Event ev;
    while (g_running) {
        Uint32 now = SDL_GetTicks();
        float dt = std::clamp((now - prev_tick) / 1000.0f, 0.001f, 0.1f);
        prev_tick = now;

        auto switch_screen = [&](PanelScreen next, int dir) {
            if (next != g_current_screen) {
                last_screen = g_current_screen;
                g_current_screen = next;
                screen_since = now;
                screen_slide_dir = dir;
            }
        };

        // --- INPUT EVENT HANDLING ---
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                g_running = false;
            } else if (ev.type == SDL_KEYDOWN) {
                if (ev.key.keysym.sym == SDLK_ESCAPE || ev.key.keysym.sym == SDLK_q) {
                    g_running = false;
                } else if (ev.key.keysym.sym == SDLK_SPACE) {
                    PlayerData cur;
                    {
                        std::lock_guard<std::mutex> lk(g_state_mutex);
                        cur = g_player;
                    }
                    if (cur.bluetooth_active) queue_action("/api/bluetooth/play_pause");
                    else if (cur.state == "playing") queue_action("/api/pause");
                    else if (cur.state == "paused") queue_action("/api/resume");
                    else queue_action("/api/play");
                } else if (ev.key.keysym.sym == SDLK_RIGHT || ev.key.keysym.sym == SDLK_d) {
                    if (g_current_screen == SCREEN_PLAYER) switch_screen(SCREEN_DAC, 1);
                    else if (g_current_screen == SCREEN_DAC) switch_screen(SCREEN_VOLUME, 1);
                } else if (ev.key.keysym.sym == SDLK_LEFT || ev.key.keysym.sym == SDLK_a) {
                    if (g_current_screen == SCREEN_VOLUME) switch_screen(SCREEN_DAC, -1);
                    else if (g_current_screen == SCREEN_DAC) switch_screen(SCREEN_PLAYER, -1);
                }
            } else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_FINGERDOWN) {
                if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.which == SDL_TOUCH_MOUSEID) continue;
                if (now - last_touch_action_time < 80) continue;

                int touch_x = (ev.type == SDL_MOUSEBUTTONDOWN) ? ev.button.x : (int)(ev.tfinger.x * screen_w);
                int touch_y = (ev.type == SDL_MOUSEBUTTONDOWN) ? ev.button.y : (int)(ev.tfinger.y * screen_h);

                touch_down_x = touch_x;
                touch_down_y = touch_y;
                touch_down_time = now;
                touch_is_down = true;

                if (g_current_screen == SCREEN_DAC) {
                    if (touch_x >= 16 && touch_x <= 170 && touch_y >= 9 && touch_y <= 52) {
                        switch_screen(SCREEN_PLAYER, -1);
                        last_touch_action_time = now;
                        touch_is_down = false;
                    } else if (touch_x >= (screen_w - 180) && touch_x <= screen_w && touch_y >= 9 && touch_y <= 52) {
                        switch_screen(SCREEN_VOLUME, 1);
                        last_touch_action_time = now;
                        touch_is_down = false;
                    }
                } else if (g_current_screen == SCREEN_VOLUME) {
                    if (touch_x >= 16 && touch_x <= 170 && touch_y >= 9 && touch_y <= 52) {
                        switch_screen(SCREEN_DAC, -1);
                        last_touch_action_time = now;
                        touch_is_down = false;
                    } else if (touch_x >= (screen_w - 180) && touch_x <= screen_w && touch_y >= 9 && touch_y <= 52) {
                        switch_screen(SCREEN_PLAYER, 1);
                        last_touch_action_time = now;
                        touch_is_down = false;
                    } else if (touch_x >= 120 && touch_x <= 270 && touch_y >= 120 && touch_y <= 355) {
                        g_dragging_vol_l = true;
                        double frac = std::clamp(1.0 - (double)(touch_y - 125) / 220.0, 0.0, 1.0);
                        int nv = (int)std::round(frac * 100.0);
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.vol_l = nv;
                            g_player.mute_l = false;
                        }
                        queue_action("/api/volume", "{\"vol_l\": " + std::to_string(nv) + ", \"mute_l\": false}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 530 && touch_x <= 680 && touch_y >= 120 && touch_y <= 355) {
                        g_dragging_vol_r = true;
                        double frac = std::clamp(1.0 - (double)(touch_y - 125) / 220.0, 0.0, 1.0);
                        int nv = (int)std::round(frac * 100.0);
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.vol_r = nv;
                            g_player.mute_r = false;
                        }
                        queue_action("/api/volume", "{\"vol_r\": " + std::to_string(nv) + ", \"mute_r\": false}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 120 && touch_x <= 280 && touch_y >= 355 && touch_y <= 430) {
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.mute_l = !g_player.mute_l;
                        }
                        queue_action("/api/volume/mute", "{\"channel\": \"L\"}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 500 && touch_x <= 680 && touch_y >= 355 && touch_y <= 430) {
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.mute_r = !g_player.mute_r;
                        }
                        queue_action("/api/volume/mute", "{\"channel\": \"R\"}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 260 && touch_x <= 540 && touch_y >= 225 && touch_y <= 290) {
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.vol_l = 100;
                            g_player.vol_r = 100;
                            g_player.mute_l = false;
                            g_player.mute_r = false;
                        }
                        queue_action("/api/volume/reset", "{}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 260 && touch_x <= 540 && touch_y >= 292 && touch_y <= 348) {
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            bool both_m = !(g_player.mute_l && g_player.mute_r);
                            g_player.mute_l = both_m;
                            g_player.mute_r = both_m;
                        }
                        queue_action("/api/volume/mute", "{\"channel\": \"both\"}");
                        last_touch_action_time = now;
                    } else if (touch_x >= 260 && touch_x <= 540 && touch_y >= 350 && touch_y <= 405) {
                        switch_screen(SCREEN_PLAYER, 1);
                        last_touch_action_time = now;
                        touch_is_down = false;
                    }
                }
            } else if (ev.type == SDL_MOUSEMOTION || ev.type == SDL_FINGERMOTION) {
                if (ev.type == SDL_MOUSEMOTION && ev.motion.which == SDL_TOUCH_MOUSEID) continue;
                int move_y = (ev.type == SDL_MOUSEMOTION) ? ev.motion.y : (int)(ev.tfinger.y * screen_h);
                if (g_current_screen == SCREEN_VOLUME) {
                    if (g_dragging_vol_l) {
                        double frac = std::clamp(1.0 - (double)(move_y - 125) / 220.0, 0.0, 1.0);
                        int nv = (int)std::round(frac * 100.0);
                        int old_v = 0;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            old_v = g_player.vol_l;
                            g_player.vol_l = nv;
                            g_player.mute_l = false;
                        }
                        if (nv != old_v && (now - g_last_vol_send_time > 75)) {
                            g_last_vol_send_time = now;
                            queue_action("/api/volume", "{\"vol_l\": " + std::to_string(nv) + ", \"mute_l\": false}");
                        }
                    } else if (g_dragging_vol_r) {
                        double frac = std::clamp(1.0 - (double)(move_y - 125) / 220.0, 0.0, 1.0);
                        int nv = (int)std::round(frac * 100.0);
                        int old_v = 0;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            old_v = g_player.vol_r;
                            g_player.vol_r = nv;
                            g_player.mute_r = false;
                        }
                        if (nv != old_v && (now - g_last_vol_send_time > 75)) {
                            g_last_vol_send_time = now;
                            queue_action("/api/volume", "{\"vol_r\": " + std::to_string(nv) + ", \"mute_r\": false}");
                        }
                    }
                }
            } else if (ev.type == SDL_MOUSEBUTTONUP || ev.type == SDL_FINGERUP) {
                if (ev.type == SDL_MOUSEBUTTONUP && ev.button.which == SDL_TOUCH_MOUSEID) continue;

                if (g_dragging_vol_l) {
                    g_dragging_vol_l = false;
                    int vl = 100;
                    {
                        std::lock_guard<std::mutex> lk(g_state_mutex);
                        vl = g_player.vol_l;
                    }
                    queue_action("/api/volume", "{\"vol_l\": " + std::to_string(vl) + ", \"mute_l\": false}");
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }
                if (g_dragging_vol_r) {
                    g_dragging_vol_r = false;
                    int vr = 100;
                    {
                        std::lock_guard<std::mutex> lk(g_state_mutex);
                        vr = g_player.vol_r;
                    }
                    queue_action("/api/volume", "{\"vol_r\": " + std::to_string(vr) + ", \"mute_r\": false}");
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }

                if (touch_is_down) {
                    touch_is_down = false;
                    int touch_up_x = (ev.type == SDL_MOUSEBUTTONUP) ? ev.button.x : (int)(ev.tfinger.x * screen_w);
                    int touch_up_y = (ev.type == SDL_MOUSEBUTTONUP) ? ev.button.y : (int)(ev.tfinger.y * screen_h);

                    int dx = touch_up_x - touch_down_x;
                    int dy = touch_up_y - touch_down_y;
                    int abs_dx = std::abs(dx);
                    int abs_dy = std::abs(dy);
                    Uint32 duration = now - touch_down_time;

                    bool is_swipe = (abs_dx > 50 && abs_dx > abs_dy * 1.3 && duration < 700);
                    if (is_swipe) {
                        if (dx > 0) {
                            if (g_current_screen == SCREEN_PLAYER) switch_screen(SCREEN_DAC, -1);
                            else if (g_current_screen == SCREEN_DAC) switch_screen(SCREEN_VOLUME, -1);
                            else if (g_current_screen == SCREEN_VOLUME) switch_screen(SCREEN_PLAYER, -1);
                        } else {
                            if (g_current_screen == SCREEN_VOLUME) switch_screen(SCREEN_DAC, 1);
                            else if (g_current_screen == SCREEN_DAC) switch_screen(SCREEN_PLAYER, 1);
                            else if (g_current_screen == SCREEN_PLAYER) switch_screen(SCREEN_VOLUME, 1);
                        }
                        last_touch_action_time = now;
                    } else if (g_current_screen == SCREEN_PLAYER) {
                        PlayerData cur;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            cur = g_player;
                        }
                        SDL_Point pt_down{touch_down_x, touch_down_y};
                        SDL_Point pt_up{touch_up_x, touch_up_y};
                        for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                            if (!SDL_PointInRect(&pt_down, &it->r) && !SDL_PointInRect(&pt_up, &it->r)) {
                                continue;
                            }
                            Act act = it->a;
                            last_touch_action_time = now;
                            g_pressed_act = act;
                            g_pressed_until = now + 160;
                            bool bt = cur.bluetooth_active;
                            if (act == A_LYRICS) {
                                g_show_lyrics = !g_show_lyrics;
                            } else if (act == A_BT || (act == A_BACK && bt)) {
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                g_player.bluetooth_active = !bt;
                                g_player.pc_audio_active = false;
                                queue_action(bt ? "/api/bluetooth/disable" : "/api/bluetooth/enable");
                            } else if (act == A_PC || act == A_BACK) {
                                bool on = cur.pc_audio_active;
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                g_player.pc_audio_active = !on;
                                g_player.bluetooth_active = false;
                                queue_action(on ? "/api/pc_audio/disable" : "/api/pc_audio/enable");
                            } else if (act == A_PREV) {
                                queue_action(bt ? "/api/bluetooth/prev" : "/api/prev");
                            } else if (act == A_NEXT) {
                                queue_action(bt ? "/api/bluetooth/next" : "/api/next");
                            } else if (act == A_PLAY) {
                                if (bt) queue_action("/api/bluetooth/play_pause");
                                else queue_action(cur.state == "playing" ? "/api/pause" :
                                                  cur.state == "paused"  ? "/api/resume" : "/api/play");
                            } else if (act == A_EJECT) {
                                g_eject_feedback_until = now + 1500;
                                queue_action("/api/eject");
                            } else if (act == A_TRACK) {
                                queue_action("/api/play", "{\"track\": " + std::to_string(it->arg) + "}");
                            } else if (act == A_SEEK && cur.track_duration > 0) {
                                double sec = std::clamp((touch_down_x - it->r.x) / (double)it->r.w, 0.0, 1.0) * cur.track_duration;
                                queue_action("/api/seek", "{\"position\": " + std::to_string(sec) + ", \"seconds\": " + std::to_string(sec) + "}");
                            }
                            break;
                        }
                    }
                }
            }
        }

        // --- SNAPSHOT THREAD-SAFE STATE + LOCAL ELAPSED INTERPOLATION ---
        PlayerData state_snap;
        Uint32 status_tick = now;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            state_snap = g_player;
            status_tick = g_last_status_tick;
        }

        bool is_playing = (state_snap.state == "playing") ||
                          (state_snap.bluetooth_active && state_snap.bt_status == "playing");
        double display_elapsed = state_snap.elapsed_time;
        if (is_playing && status_tick > 0 && now >= status_tick) {
            double extra = std::min(2.0, (now - status_tick) / 1000.0);
            display_elapsed += extra;
            if (state_snap.track_duration > 0) {
                display_elapsed = std::min(display_elapsed, state_snap.track_duration);
            }
        }

        // --- UPDATE COVER ART & DYNAMIC THEME PALETTE ---
        if (cd_gen != g_cover_gen) {
            std::string bytes_copy;
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                cd_gen = g_cover_gen;
                bytes_copy = g_cover_bytes;
            }
            if (cd_tex) { SDL_DestroyTexture(cd_tex); cd_tex = nullptr; }
            if (!bytes_copy.empty()) {
                SDL_Surface* surf = IMG_Load_RW(SDL_RWFromConstMem(bytes_copy.data(), (int)bytes_copy.size()), 1);
                if (surf) {
                    cd_palette = extract_palette_from_surface(surf, make_palette_cd_default());
                    has_cd_palette = true;
                    cd_tex = SDL_CreateTextureFromSurface(renderer, surf);
                    SDL_FreeSurface(surf);
                } else {
                    has_cd_palette = false;
                }
            } else {
                has_cd_palette = false;
            }
        }
        if (now - last_cover_check_time > 500) {
            last_cover_check_time = now;
            struct stat st;
            bool ok = state_snap.bluetooth_active && stat("/tmp/current_cover.bmp", &st) == 0;
            if (!ok || st.st_mtime != last_cover_mtime || st.st_ino != last_cover_ino) {
                if (cover_tex) { SDL_DestroyTexture(cover_tex); cover_tex = nullptr; }
                if (ok) {
                    SDL_Surface* surf = IMG_Load("/tmp/current_cover.bmp");
                    if (surf) {
                        bt_palette = extract_palette_from_surface(surf, make_palette_bt_default());
                        has_bt_palette = true;
                        cover_tex = SDL_CreateTextureFromSurface(renderer, surf);
                        SDL_FreeSurface(surf);
                    } else {
                        has_bt_palette = false;
                    }
                } else {
                    has_bt_palette = false;
                }
                last_cover_mtime = ok ? st.st_mtime : 0;
                last_cover_ino = ok ? st.st_ino : 0;
            }
        }

        if (state_snap.pc_audio_active) g_theme_target = make_palette_pc_default();
        else if (state_snap.bluetooth_active) g_theme_target = has_bt_palette ? bt_palette : make_palette_bt_default();
        else if (state_snap.state == "no_disc") g_theme_target = make_palette_nodisc_default();
        else g_theme_target = has_cd_palette ? cd_palette : make_palette_cd_default();

        float color_lerp = std::min(1.0f, dt * 4.5f);
        g_theme_cur.bg_deep = lerp_color(g_theme_cur.bg_deep, g_theme_target.bg_deep, color_lerp);
        g_theme_cur.bg_mid = lerp_color(g_theme_cur.bg_mid, g_theme_target.bg_mid, color_lerp);
        g_theme_cur.accent = lerp_color(g_theme_cur.accent, g_theme_target.accent, color_lerp);
        g_theme_cur.accent_soft = lerp_color(g_theme_cur.accent_soft, g_theme_target.accent_soft, color_lerp);
        g_theme_cur.lyrics_dim = lerp_color(g_theme_cur.lyrics_dim, g_theme_target.lyrics_dim, color_lerp);
        g_theme_cur.lyrics_active = lerp_color(g_theme_cur.lyrics_active, g_theme_target.lyrics_active, color_lerp);
        bool color_animating = !palette_close(g_theme_cur, g_theme_target);

        // Screen slide transition offset (280 ms ease-out)
        float scr_t = std::min(1.0f, (now - screen_since) / 280.0f);
        bool screen_sliding = (scr_t < 1.0f && last_screen != g_current_screen);
        float scr_left = (1.0f - scr_t) * (1.0f - scr_t);
        int screen_ox = screen_sliding ? (int)(screen_slide_dir * 64.0f * scr_left) : 0;
        (void)last_screen;

        // --- CLEAR BACKGROUND ---
        set_color(renderer, (g_current_screen == SCREEN_PLAYER) ? UI_PAPER : CTP_BASE);
        SDL_RenderClear(renderer);

        SDL_Rect screen_vp{screen_ox, 0, screen_w, screen_h};
        SDL_RenderSetViewport(renderer, &screen_vp);

        // =========================================================================
        // SCREEN 2: CONNECTED ALSA DAC SCREEN (SCREEN_DAC)
        // =========================================================================
        if (g_current_screen == SCREEN_DAC) {
            if (last_dac_poll == 0 || now - last_dac_poll >= 1000) {
                cached_dac = detect_connected_dac(state_snap);
                last_dac_poll = now;
            }
            const RealDacInfo& dac = cached_dac;

            SDL_Rect dac_top = {0, 0, screen_w, 54};
            set_color(renderer, CTP_MANTLE);
            SDL_RenderFillRect(renderer, &dac_top);
            set_color(renderer, CTP_SURFACE0);
            SDL_RenderDrawLine(renderer, 0, 54, screen_w, 54);

            draw_rounded_rect(renderer, {16, 9, 148, 36}, 8, CTP_SURFACE0, true);
            draw_icon_prev(renderer, 30, 27, 14, CTP_LAVENDER);
            render_text(renderer, font_badge, "REPRODUCTOR", CTP_LAVENDER, 48, 19, false);

            draw_icon_dac(renderer, center_x - 130, 20, 18, CTP_BLUE);
            render_text(renderer, font_header, "INFORMACIÓN DEL DAC", CTP_TEXT, center_x, 12, true);

            draw_circle_outline(renderer, center_x - 18, 38, 4, CTP_OVERLAY0);
            draw_circle_filled(renderer, center_x, 38, 4, CTP_LAVENDER);
            draw_circle_outline(renderer, center_x + 18, 38, 4, CTP_OVERLAY0);

            draw_rounded_rect(renderer, {screen_w - 170, 9, 154, 36}, 8, CTP_SURFACE0, true);
            render_text(renderer, font_badge, "VOLUMEN L/R", CTP_LAVENDER, screen_w - 156, 19, false);
            draw_icon_next(renderer, screen_w - 30, 27, 14, CTP_LAVENDER);

            int card1_x = 16, card1_y = 66, card1_w = (screen_w - 44) / 2, card1_h = 168;
            draw_rounded_rect(renderer, {card1_x, card1_y, card1_w, card1_h}, 10, CTP_MANTLE, true);
            draw_icon_dac(renderer, card1_x + 22, card1_y + 20, 16, CTP_MAUVE);
            render_text(renderer, font_album, "DISPOSITIVO DETECTADO", CTP_MAUVE, card1_x + 38, card1_y + 12, false);
            render_text(renderer, font_badge, "Nombre:", CTP_SUBTEXT0, card1_x + 18, card1_y + 42, false);
            render_text(renderer, font_badge, dac.card_name, CTP_TEXT, card1_x + 82, card1_y + 42, false);
            render_text(renderer, font_badge, "Salida:", CTP_SUBTEXT0, card1_x + 18, card1_y + 68, false);
            render_text(renderer, font_badge, dac.alsa_device, CTP_LAVENDER, card1_x + 82, card1_y + 68, false);
            render_text(renderer, font_badge, "Info:", CTP_SUBTEXT0, card1_x + 18, card1_y + 94, false);
            std::string short_desc = dac.card_desc.empty() ? "Dispositivo USB ALSA" : dac.card_desc;
            if (short_desc.size() > 32) short_desc = short_desc.substr(0, 32) + "...";
            render_text(renderer, font_badge, short_desc, CTP_TEXT, card1_x + 82, card1_y + 94, false);
            render_text(renderer, font_badge, "Estado:", CTP_SUBTEXT0, card1_x + 18, card1_y + 120, false);
            SDL_Color stat_col = dac.connected ? CTP_GREEN : CTP_PEACH;
            render_text(renderer, font_badge, dac.connected ? "● CONECTADO Y ACTIVO" : "● DESCONECTADO (CONSOLA)", stat_col, card1_x + 82, card1_y + 120, false);

            int card2_x = card1_x + card1_w + 12, card2_y = 66, card2_w = card1_w, card2_h = 168;
            draw_rounded_rect(renderer, {card2_x, card2_y, card2_w, card2_h}, 10, CTP_MANTLE, true);
            draw_circle_filled(renderer, card2_x + 22, card2_y + 20, 5, stat_col);
            render_text(renderer, font_album, "ESTADO DE REPRODUCCIÓN", stat_col, card2_x + 36, card2_y + 12, false);
            render_text(renderer, font_badge, "Fuente:", CTP_SUBTEXT0, card2_x + 18, card2_y + 42, false);
            render_text(renderer, font_badge, dac.active_source, CTP_TEXT, card2_x + 82, card2_y + 42, false);
            render_text(renderer, font_badge, "Formato:", CTP_SUBTEXT0, card2_x + 18, card2_y + 68, false);
            render_text(renderer, font_badge, dac.current_format, CTP_LAVENDER, card2_x + 82, card2_y + 68, false);
            render_text(renderer, font_badge, "Kernel:", CTP_SUBTEXT0, card2_x + 18, card2_y + 94, false);
            render_text(renderer, font_badge, dac.playback_status, CTP_TEXT, card2_x + 82, card2_y + 94, false);
            render_text(renderer, font_badge, "Ruta:", CTP_SUBTEXT0, card2_x + 18, card2_y + 120, false);
            render_text(renderer, font_badge, "Direct ALSA HW (Bit-Perfect)", CTP_SUBTEXT0, card2_x + 82, card2_y + 120, false);

            int card3_x = 16, card3_y = 246, card3_w = screen_w - 32, card3_h = 178;
            draw_rounded_rect(renderer, {card3_x, card3_y, card3_w, card3_h}, 10, CTP_MANTLE, true);
            render_text(renderer, font_album, "ESPECIFICACIONES DE HARDWARE Y FORMATOS", CTP_BLUE, card3_x + 20, card3_y + 14, false);
            render_text(renderer, font_badge, "Resolución / Formatos:", CTP_SUBTEXT0, card3_x + 20, card3_y + 44, false);
            render_text(renderer, font_badge, dac.max_format, CTP_TEXT, card3_x + 200, card3_y + 44, false);
            render_text(renderer, font_badge, "Frecuencias Muestreo:", CTP_SUBTEXT0, card3_x + 20, card3_y + 72, false);
            render_text(renderer, font_badge, dac.rates_summary, CTP_TEXT, card3_x + 200, card3_y + 72, false);
            render_text(renderer, font_badge, "Motor de Reproducción:", CTP_SUBTEXT0, card3_x + 20, card3_y + 100, false);
            render_text(renderer, font_badge, "Motor C CDDA (Buffer ~17.6MB / 100s RAM)", CTP_TEXT, card3_x + 200, card3_y + 100, false);
            render_text(renderer, font_badge, "Sincronización Reloj:", CTP_SUBTEXT0, card3_x + 20, card3_y + 128, false);
            render_text(renderer, font_badge, "USB Asíncrono 125µs / Hardware Clock", CTP_TEXT, card3_x + 200, card3_y + 128, false);

            render_text(renderer, font_badge, "Desliza ← para VOLUMEN L/R | Desliza → para REPRODUCTOR", CTP_OVERLAY0, center_x, screen_h - 24, true);

            SDL_RenderSetViewport(renderer, nullptr);
            SDL_RenderPresent(renderer);
            Uint32 target = screen_sliding ? 33 : 100;
            Uint32 ft = SDL_GetTicks() - now;
            if (ft < target) SDL_Delay(target - ft);
            continue;
        }

        // =========================================================================
        // SCREEN 3: CHANNEL VOLUME & BIT-PERFECT BALANCE (SCREEN_VOLUME)
        // =========================================================================
        if (g_current_screen == SCREEN_VOLUME) {
            SDL_Rect vol_top = {0, 0, screen_w, 54};
            set_color(renderer, CTP_MANTLE);
            SDL_RenderFillRect(renderer, &vol_top);
            set_color(renderer, CTP_SURFACE0);
            SDL_RenderDrawLine(renderer, 0, 54, screen_w, 54);

            draw_rounded_rect(renderer, {16, 9, 148, 36}, 8, CTP_SURFACE0, true);
            draw_icon_prev(renderer, 30, 27, 14, CTP_LAVENDER);
            render_text(renderer, font_badge, "INFO DAC", CTP_LAVENDER, 52, 19, false);

            draw_icon_speaker(renderer, center_x - 155, 20, 20, CTP_BLUE);
            render_text(renderer, font_header, "VOLUMEN DE CANALES (L / R)", CTP_TEXT, center_x, 12, true);

            draw_circle_outline(renderer, center_x - 18, 38, 4, CTP_OVERLAY0);
            draw_circle_outline(renderer, center_x, 38, 4, CTP_OVERLAY0);
            draw_circle_filled(renderer, center_x + 18, 38, 4, CTP_LAVENDER);

            draw_rounded_rect(renderer, {screen_w - 170, 9, 154, 36}, 8, CTP_SURFACE0, true);
            render_text(renderer, font_badge, "REPRODUCTOR", CTP_LAVENDER, screen_w - 156, 19, false);
            draw_icon_next(renderer, screen_w - 30, 27, 14, CTP_LAVENDER);

            int vl = state_snap.vol_l;
            int vr = state_snap.vol_r;
            bool ml = state_snap.mute_l;
            bool mr = state_snap.mute_r;
            bool is_bp = (vl >= 100 && vr >= 100 && !ml && !mr);

            int l_bar_x = 155, r_bar_x = 555, bar_y = 125, bar_w = 90, bar_h = 220;
            int mb_w = 120, mb_h = 44;

            // Canal L
            render_text(renderer, font_header, "CANAL L", CTP_BLUE, l_bar_x + bar_w / 2, 68, true);
            if (ml) render_text(renderer, font_header, "MUTE", CTP_RED, l_bar_x + bar_w / 2, 94, true);
            else if (vl >= 100) render_text(renderer, font_header, "100%", CTP_GREEN, l_bar_x + bar_w / 2, 94, true);
            else render_text(renderer, font_header, std::to_string(vl) + "%", CTP_TEXT, l_bar_x + bar_w / 2, 94, true);

            SDL_Rect l_bg = {l_bar_x, bar_y, bar_w, bar_h};
            draw_rounded_rect(renderer, l_bg, 12, CTP_SURFACE0, true);
            draw_rounded_rect(renderer, l_bg, 12, CTP_SURFACE2, false);
            if (vl > 0 && !ml) {
                int fill_h = std::min(bar_h - 8, (int)((vl / 100.0) * (bar_h - 8)));
                draw_rounded_rect(renderer, {l_bar_x + 4, bar_y + bar_h - 4 - fill_h, bar_w - 8, fill_h}, 8,
                                  (vl >= 100) ? CTP_GREEN : CTP_BLUE, true);
            } else if (ml) {
                set_color(renderer, CTP_RED);
                SDL_RenderDrawLine(renderer, l_bar_x + 10, bar_y + 10, l_bar_x + bar_w - 10, bar_y + bar_h - 10);
                SDL_RenderDrawLine(renderer, l_bar_x + 10, bar_y + bar_h - 10, l_bar_x + bar_w - 10, bar_y + 10);
            }
            set_color(renderer, CTP_SURFACE2);
            SDL_RenderDrawLine(renderer, l_bar_x - 12, bar_y + 4, l_bar_x - 4, bar_y + 4);
            render_text(renderer, font_mono, "0dB", CTP_SUBTEXT0, l_bar_x - 38, bar_y - 2, false);
            SDL_RenderDrawLine(renderer, l_bar_x - 8, bar_y + bar_h / 2, l_bar_x - 4, bar_y + bar_h / 2);
            render_text(renderer, font_mono, "-6", CTP_OVERLAY0, l_bar_x - 26, bar_y + bar_h / 2 - 8, false);
            SDL_RenderDrawLine(renderer, l_bar_x - 12, bar_y + bar_h - 4, l_bar_x - 4, bar_y + bar_h - 4);
            render_text(renderer, font_mono, "-∞", CTP_SUBTEXT0, l_bar_x - 26, bar_y + bar_h - 12, false);

            SDL_Rect l_mute_btn = {l_bar_x - (mb_w - bar_w) / 2, bar_y + bar_h + 18, mb_w, mb_h};
            draw_rounded_rect(renderer, l_mute_btn, 8, ml ? CTP_RED : CTP_SURFACE0, true);
            draw_rounded_rect(renderer, l_mute_btn, 8, ml ? CTP_RED : CTP_SURFACE2, false);
            if (ml) {
                draw_icon_speaker_mute(renderer, l_mute_btn.x + 24, l_mute_btn.y + 22, 16, CTP_CRUST);
                render_text(renderer, font_badge, "MUTED L", CTP_CRUST, l_mute_btn.x + 44, l_mute_btn.y + 14, false);
            } else {
                draw_icon_speaker(renderer, l_mute_btn.x + 22, l_mute_btn.y + 22, 16, CTP_LAVENDER);
                render_text(renderer, font_badge, "MUTE L", CTP_TEXT, l_mute_btn.x + 44, l_mute_btn.y + 14, false);
            }

            // Canal R
            render_text(renderer, font_header, "CANAL R", CTP_BLUE, r_bar_x + bar_w / 2, 68, true);
            if (mr) render_text(renderer, font_header, "MUTE", CTP_RED, r_bar_x + bar_w / 2, 94, true);
            else if (vr >= 100) render_text(renderer, font_header, "100%", CTP_GREEN, r_bar_x + bar_w / 2, 94, true);
            else render_text(renderer, font_header, std::to_string(vr) + "%", CTP_TEXT, r_bar_x + bar_w / 2, 94, true);

            SDL_Rect r_bg = {r_bar_x, bar_y, bar_w, bar_h};
            draw_rounded_rect(renderer, r_bg, 12, CTP_SURFACE0, true);
            draw_rounded_rect(renderer, r_bg, 12, CTP_SURFACE2, false);
            if (vr > 0 && !mr) {
                int fill_h = std::min(bar_h - 8, (int)((vr / 100.0) * (bar_h - 8)));
                draw_rounded_rect(renderer, {r_bar_x + 4, bar_y + bar_h - 4 - fill_h, bar_w - 8, fill_h}, 8,
                                  (vr >= 100) ? CTP_GREEN : CTP_BLUE, true);
            } else if (mr) {
                set_color(renderer, CTP_RED);
                SDL_RenderDrawLine(renderer, r_bar_x + 10, bar_y + 10, r_bar_x + bar_w - 10, bar_y + bar_h - 10);
                SDL_RenderDrawLine(renderer, r_bar_x + 10, bar_y + bar_h - 10, r_bar_x + bar_w - 10, bar_y + 10);
            }
            set_color(renderer, CTP_SURFACE2);
            SDL_RenderDrawLine(renderer, r_bar_x + bar_w + 4, bar_y + 4, r_bar_x + bar_w + 12, bar_y + 4);
            render_text(renderer, font_mono, "0dB", CTP_SUBTEXT0, r_bar_x + bar_w + 16, bar_y - 2, false);
            SDL_RenderDrawLine(renderer, r_bar_x + bar_w + 4, bar_y + bar_h / 2, r_bar_x + bar_w + 8, bar_y + bar_h / 2);
            render_text(renderer, font_mono, "-6", CTP_OVERLAY0, r_bar_x + bar_w + 12, bar_y + bar_h / 2 - 8, false);
            SDL_RenderDrawLine(renderer, r_bar_x + bar_w + 4, bar_y + bar_h - 4, r_bar_x + bar_w + 12, bar_y + bar_h - 4);
            render_text(renderer, font_mono, "-∞", CTP_SUBTEXT0, r_bar_x + bar_w + 16, bar_y + bar_h - 12, false);

            SDL_Rect r_mute_btn = {r_bar_x - (mb_w - bar_w) / 2, bar_y + bar_h + 18, mb_w, mb_h};
            draw_rounded_rect(renderer, r_mute_btn, 8, mr ? CTP_RED : CTP_SURFACE0, true);
            draw_rounded_rect(renderer, r_mute_btn, 8, mr ? CTP_RED : CTP_SURFACE2, false);
            if (mr) {
                draw_icon_speaker_mute(renderer, r_mute_btn.x + 24, r_mute_btn.y + 22, 16, CTP_CRUST);
                render_text(renderer, font_badge, "MUTED R", CTP_CRUST, r_mute_btn.x + 44, r_mute_btn.y + 14, false);
            } else {
                draw_icon_speaker(renderer, r_mute_btn.x + 22, r_mute_btn.y + 22, 16, CTP_LAVENDER);
                render_text(renderer, font_badge, "MUTE R", CTP_TEXT, r_mute_btn.x + 44, r_mute_btn.y + 14, false);
            }

            // Central column
            int cc_w = 230, cc_x = center_x - cc_w / 2;
            draw_rounded_rect(renderer, {cc_x, 68, cc_w, 82}, 10, CTP_MANTLE, true);
            draw_rounded_rect(renderer, {cc_x, 68, cc_w, 82}, 10, is_bp ? CTP_GREEN : CTP_SURFACE1, false);
            if (is_bp) {
                draw_circle_filled(renderer, cc_x + 24, 88, 6, CTP_GREEN);
                render_text(renderer, font_album, "ESTADO: BIT-PERFECT", CTP_GREEN, cc_x + 38, 80, false);
                render_text(renderer, font_badge, "100% Salida directa ALSA", CTP_TEXT, center_x, 106, true);
                render_text(renderer, font_badge, "Señal exacta sin alteración", CTP_SUBTEXT0, center_x, 126, true);
            } else {
                SDL_Color stat_col = (ml || mr) ? CTP_RED : CTP_PEACH;
                draw_circle_filled(renderer, cc_x + 24, 88, 6, stat_col);
                render_text(renderer, font_album, (ml || mr) ? "CANAL SILENCIADO" : "ATENUACIÓN ACTIVA", stat_col, cc_x + 38, 80, false);
                render_text(renderer, font_badge, (ml || mr) ? "Salida modificada (Mute)" : "Atenuación digital en C", CTP_TEXT, center_x, 106, true);
                render_text(renderer, font_badge, "Pulsa Reestablecer p/ Bit-Perfect", CTP_SUBTEXT0, center_x, 126, true);
            }

            draw_rounded_rect(renderer, {cc_x, 158, cc_w, 62}, 10, CTP_MANTLE, true);
            draw_rounded_rect(renderer, {cc_x, 158, cc_w, 62}, 10, CTP_SURFACE0, false);
            int bal_track_y = 178;
            set_color(renderer, CTP_SURFACE1);
            SDL_RenderDrawLine(renderer, center_x - 70, bal_track_y, center_x + 70, bal_track_y);
            SDL_RenderDrawLine(renderer, center_x - 70, bal_track_y + 1, center_x + 70, bal_track_y + 1);
            set_color(renderer, CTP_SURFACE2);
            SDL_RenderDrawLine(renderer, center_x, bal_track_y - 4, center_x, bal_track_y + 4);
            int diff = vr - vl;
            if (ml && !mr) diff = 100;
            else if (mr && !ml) diff = -100;
            else if (ml && mr) diff = 0;
            draw_circle_filled(renderer, center_x + (int)(diff * 0.65), bal_track_y, 5, is_bp ? CTP_GREEN : CTP_LAVENDER);
            if (diff == 0) render_text(renderer, font_badge, "BALANCE: CENTRO (0 dB)", CTP_SUBTEXT0, center_x, 196, true);
            else if (diff < 0) render_text(renderer, font_badge, "BALANCE: IZQUIERDA", CTP_PEACH, center_x, 196, true);
            else render_text(renderer, font_badge, "BALANCE: DERECHA", CTP_PEACH, center_x, 196, true);

            draw_rounded_rect(renderer, {cc_x, 230, cc_w, 56}, 10, CTP_SURFACE0, true);
            draw_rounded_rect(renderer, {cc_x, 230, cc_w, 56}, 10, is_bp ? CTP_GREEN : CTP_LAVENDER, false);
            draw_icon_reset(renderer, cc_x + 28, 258, 20, is_bp ? CTP_GREEN : CTP_LAVENDER);
            render_text(renderer, font_album, "REESTABLECER 100%", is_bp ? CTP_GREEN : CTP_LAVENDER, cc_x + 48, 240, false);
            render_text(renderer, font_badge, "Ambos al 100% (Bit-Perfect)", CTP_SUBTEXT0, cc_x + 48, 262, false);

            bool all_m = (ml && mr);
            draw_rounded_rect(renderer, {cc_x, 296, cc_w, 46}, 10, all_m ? CTP_RED : CTP_SURFACE0, true);
            draw_rounded_rect(renderer, {cc_x, 296, cc_w, 46}, 10, CTP_SURFACE2, false);
            if (all_m) {
                draw_icon_speaker(renderer, cc_x + 28, 319, 16, CTP_CRUST);
                render_text(renderer, font_album, "ACTIVAR AMBOS", CTP_CRUST, center_x, 310, true);
            } else {
                draw_icon_speaker_mute(renderer, cc_x + 28, 319, 16, CTP_PEACH);
                render_text(renderer, font_album, "SILENCIAR AMBOS", CTP_PEACH, center_x, 310, true);
            }

            draw_rounded_rect(renderer, {cc_x, 352, cc_w, 46}, 10, CTP_SURFACE0, true);
            draw_rounded_rect(renderer, {cc_x, 352, cc_w, 46}, 10, CTP_SURFACE1, false);
            draw_icon_prev(renderer, cc_x + 28, 375, 14, CTP_LAVENDER);
            render_text(renderer, font_badge, "IR AL REPRODUCTOR", CTP_LAVENDER, center_x, 366, true);

            render_text(renderer, font_badge, "Desliza → para INFO DAC | Toca o arrastra barras para regular volumen", CTP_OVERLAY0, center_x, screen_h - 24, true);

            SDL_RenderSetViewport(renderer, nullptr);
            SDL_RenderPresent(renderer);
            Uint32 target = (g_dragging_vol_l || g_dragging_vol_r || screen_sliding) ? 33 : 100;
            Uint32 ft = SDL_GetTicks() - now;
            if (ft < target) SDL_Delay(target - ft);
            continue;
        }

        // =========================================================================
        // SCREEN 4: REPRODUCTOR ("CONTRAPORTADA")
        // =========================================================================
        {
            const PlayerData& p = state_snap;
            if (p.pc_audio_active) view = V_PC;
            else if (p.bluetooth_active) view = g_show_lyrics ? V_BT_LYRICS : V_BT;
            else if (p.state == "no_disc") view = V_NODISC;
            else if (p.tracks.empty() || p.state == "offline") view = V_LOADING;
            else view = g_show_lyrics ? V_CD_LYRICS : V_CD;
            if (view == V_NODISC || view == V_LOADING || view == V_PC) g_show_lyrics = false;

            if ((int)view != last_view) {
                last_view = view;
                view_since = now;
            }
            float t = std::min(1.0f, (now - view_since) / 350.0f);
            float left = (1.0f - t) * (1.0f - t);
            bool side = (view == V_CD_LYRICS || view == V_BT_LYRICS);
            bool up = (view == V_BT || view == V_PC || view == V_LOADING);
            SDL_Rect vp{screen_ox + (side ? (int)(48 * left) : 0), up ? (int)(32 * left) : 0, 800, 480};
            fill(renderer, 0, 0, 800, 480, UI_PAPER);
            SDL_RenderSetViewport(renderer, &vp);
            g_hits.clear();
            draw_player(renderer, ui_fonts, p, view, p.bluetooth_active ? cover_tex : cd_tex,
                        loading_disc_tex, display_elapsed, now, dt);
            SDL_RenderSetViewport(renderer, nullptr);

            if (t < 1.0f) {
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                fill(renderer, 0, 0, 800, 480, {UI_PAPER.r, UI_PAPER.g, UI_PAPER.b, (Uint8)(255 * left)});
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
            }
        }

        SDL_RenderPresent(renderer);

        // Pi 3B tuned frame pacing: 30 FPS karaoke/transitions/loading/color lerp, 20 FPS playing, 10 FPS idle
        Uint32 frame_time = SDL_GetTicks() - now;
        bool in_lyrics_playing = is_playing && (view == V_CD_LYRICS || view == V_BT_LYRICS);
        bool animating = (now - view_since < 350) || screen_sliding || color_animating ||
                         (std::fabs(g_lyric_scroll_px) > 0.5f) ||
                         (view == V_LOADING) || in_lyrics_playing || (now < g_pressed_until);
        bool active_eq = is_playing || (view == V_PC);
        Uint32 target_time = animating ? 33 : (active_eq ? 50 : 100);
        if (frame_time < target_time) {
            SDL_Delay(target_time - frame_time);
        }
    }

    g_running = false;
    g_queue_cv.notify_all();
    if (net_thread.joinable()) net_thread.join();

    clear_text_cache();
    if (g_grad_tex) SDL_DestroyTexture(g_grad_tex);
    if (loading_disc_tex) SDL_DestroyTexture(loading_disc_tex);
    if (cd_tex) SDL_DestroyTexture(cd_tex);
    if (cover_tex) SDL_DestroyTexture(cover_tex);

    auto close_font_pair = [](FontPair& fp) {
        if (fp.main) { TTF_CloseFont(fp.main); fp.main = nullptr; }
        if (fp.cjk) { TTF_CloseFont(fp.cjk); fp.cjk = nullptr; }
    };
    close_font_pair(font_title);
    close_font_pair(font_header);
    close_font_pair(font_album);
    close_font_pair(font_badge);
    close_font_pair(font_mono);
    close_font_pair(font_big);

    TTF_Quit();
    IMG_Quit();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
