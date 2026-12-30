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
#include <csignal>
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
static bool g_cover_bytes_bt = false;
static std::string g_cover_bytes_url;
static std::atomic<int> g_cover_gen{0};

static std::mutex g_cover_req_mutex;
static std::condition_variable g_cover_req_cv;
static std::string g_cover_req_url;
static bool g_cover_req_bt = false;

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

// --- DATA STRUCTURES ---
struct TrackInfo {
    int track_num = 1;
    double duration = 0.0;
    std::string title;
    std::string artist;
};

struct RipData {
    bool active = false;
    std::string rip_status = "idle";
    std::string rip_stage;
    int rip_track = 0;
    std::string rip_track_title;
    double track_pct = 0.0;
    double disc_pct = 0.0;
    int completed_tracks = 0;
    int total_tracks = 0;
    double speed_x = 0.0;
    double bitrate_mbps = 0.0;
    int eta_seconds = -1;
    uint64_t bytes_written = 0;
    uint64_t est_total_bytes = 0;
    double nfs_free_gb = 0.0;
    std::string dest_dir;
    std::string server_label;
    std::string format_label;
    std::string integrity_label;
    int accuraterip_ok = 0;
    int accuraterip_checked = 0;
    std::string accuraterip_label;
    std::vector<std::string> track_states;
    std::string rip_error;
    std::string editor_url;
    std::string album_year;
    std::string album_genre;
    int disc_number = 0;
    int disc_total = 0;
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
    RipData rip;
};

static std::mutex g_state_mutex;
static PlayerData g_player;
static Uint32 g_last_status_tick = 0;
static std::atomic<bool> g_running(true);
static volatile sig_atomic_t g_sig_stop = 0;
static void handle_stop_signal(int) { g_sig_stop = 1; }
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
static std::atomic<uint64_t> g_action_seq{0};

static void queue_action(const std::string& endpoint, const std::string& payload = "") {
    g_action_seq.fetch_add(1, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_queue_mutex);
        if (endpoint == "/api/eject") {
            for (const auto& cmd : g_action_queue) {
                if (cmd.endpoint == "/api/eject") return;
            }
        } else if (endpoint == "/api/seek" || endpoint == "/api/volume") {
            for (auto& cmd : g_action_queue) {
                if (cmd.endpoint == endpoint) {
                    cmd.payload = payload;
                    g_queue_cv.notify_one();
                    return;
                }
            }
        }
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
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 500L);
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
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 500L);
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

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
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

static std::string json_extract_object(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\"";
    size_t search_from = 0;
    size_t pos = std::string::npos;
    while (search_from < json.size()) {
        size_t found = json.find(needle, search_from);
        if (found == std::string::npos) return "";
        size_t p = found + needle.size();
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) p++;
        if (p < json.size() && json[p] == ':') {
            p++;
            while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) p++;
            if (p < json.size() && json[p] == '{') {
                pos = p;
                break;
            }
        }
        search_from = found + needle.size();
    }
    if (pos == std::string::npos) return "";
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); i++) {
        char c = json[i];
        if (in_str) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) return json.substr(pos, i - pos + 1);
        }
    }
    return "";
}

static std::vector<std::string> json_extract_string_array(const std::string& json, const std::string& key) {
    std::vector<std::string> out;
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return out;
    pos = json.find('[', pos + needle.size());
    if (pos == std::string::npos) return out;
    size_t i = pos + 1;
    while (i < json.size()) {
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n' || json[i] == ',')) i++;
        if (i >= json.size() || json[i] == ']') break;
        if (json[i] != '"') {
            i++;
            continue;
        }
        i++;
        std::string item;
        bool escaped = false;
        while (i < json.size()) {
            char c = json[i++];
            if (escaped) {
                item.push_back(c);
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                break;
            } else {
                item.push_back(c);
            }
        }
        out.push_back(std::move(item));
    }
    return out;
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

// --- DEDICATED NON-BLOCKING COVER ART DOWNLOAD THREAD ---
static void cover_worker_func() {
    const std::string base_url = "http://127.0.0.1:8000";
    std::string settled_url;
    bool settled_bt = false;
    std::string failed_url;
    bool failed_bt = false;
    int fail_count = 0;
    auto next_retry = std::chrono::steady_clock::now();

    while (g_running) {
        std::string target_url;
        bool target_bt = false;
        {
            std::unique_lock<std::mutex> lk(g_cover_req_mutex);
            auto has_work = [&] {
                if (!g_running) return true;
                if (g_cover_req_url != settled_url || g_cover_req_bt != settled_bt) {
                    if (g_cover_req_url != failed_url || g_cover_req_bt != failed_bt) return true;
                    if (std::chrono::steady_clock::now() >= next_retry) return true;
                }
                return false;
            };
            if (!has_work()) {
                if (!failed_url.empty() && g_cover_req_url == failed_url && g_cover_req_bt == failed_bt) {
                    g_cover_req_cv.wait_until(lk, next_retry, has_work);
                } else {
                    g_cover_req_cv.wait(lk, has_work);
                }
            }
            if (!g_running) break;
            target_url = g_cover_req_url;
            target_bt = g_cover_req_bt;
        }

        if (target_url == settled_url && target_bt == settled_bt) continue;

        if (target_url.empty()) {
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                g_cover_bytes.clear();
                g_cover_bytes_bt = target_bt;
                g_cover_bytes_url.clear();
                g_cover_gen++;
            }
            settled_url.clear();
            settled_bt = target_bt;
            failed_url.clear();
            failed_bt = false;
            fail_count = 0;
            continue;
        }

        if (target_url != failed_url || target_bt != failed_bt) {
            fail_count = 0;
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                g_cover_bytes.clear();
                g_cover_bytes_bt = target_bt;
                g_cover_bytes_url.clear();
                g_cover_gen++;
            }
        }

        std::string img;
        long http_code = 0;
        CURLcode rc = CURLE_FAILED_INIT;
        CURL* c = curl_easy_init();
        if (c) {
            std::string full_url = (target_url[0] == '/') ? (base_url + target_url) : target_url;
            curl_easy_setopt(c, CURLOPT_URL, full_url.c_str());
            curl_easy_setopt(c, CURLOPT_USERAGENT, "RpiCdPlayer/1.0");
            curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
            curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
            // Force classic ECDHE curves to prevent OpenSSL 3.5 PQ ClientHello hang on CAA
            curl_easy_setopt(c, CURLOPT_SSL_EC_CURVES, "X25519:P-256:P-384");
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
            curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 15000L);
            curl_easy_setopt(c, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)(target_bt ? 32768L : 262144L));
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
            curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
            curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &img);
            rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http_code);
            curl_easy_cleanup(c);
        }

        // Discard stale result if requested URL or mode changed while downloading
        {
            std::lock_guard<std::mutex> lk(g_cover_req_mutex);
            if (g_cover_req_url != target_url || g_cover_req_bt != target_bt) continue;
        }

        if (rc == CURLE_OK && !img.empty()) {
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                g_cover_bytes = std::move(img);
                g_cover_bytes_bt = target_bt;
                g_cover_bytes_url = target_url;
                g_cover_gen++;
            }
            settled_url = target_url;
            settled_bt = target_bt;
            failed_url.clear();
            failed_bt = false;
            fail_count = 0;
        } else if (http_code == 404 || http_code == 410) {
            std::cerr << "[Cover] Download failed rc=" << (int)rc
                      << " (" << curl_easy_strerror(rc) << ")"
                      << " http=" << http_code
                      << " url=" << target_url << std::endl;
            // Permanent miss (release has no cover art): stop retrying until URL changes
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                g_cover_bytes.clear();
                g_cover_bytes_bt = target_bt;
                g_cover_bytes_url.clear();
                g_cover_gen++;
            }
            settled_url = target_url;
            settled_bt = target_bt;
            failed_url.clear();
            failed_bt = false;
            fail_count = 0;
        } else {
            std::cerr << "[Cover] Download failed rc=" << (int)rc
                      << " (" << curl_easy_strerror(rc) << ")"
                      << " http=" << http_code
                      << " url=" << target_url << std::endl;
            static const int BACKOFF_SECS[3] = {15, 45, 120};
            int delay_s = BACKOFF_SECS[std::min(fail_count, 2)];
            fail_count++;
            failed_url = target_url;
            failed_bt = target_bt;
            next_retry = std::chrono::steady_clock::now() + std::chrono::seconds(delay_s);
        }
    }
}

// --- BACKGROUND NETWORK THREAD ---
static void network_worker_func() {
    const std::string base_url = "http://127.0.0.1:8000";
    std::string last_published_cover;
    bool last_published_bt = false;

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

        uint64_t seq_before = g_action_seq.load(std::memory_order_acquire);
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

            std::string rip_obj = json_extract_object(json, "rip");
            if (!rip_obj.empty()) {
                data.rip.active = json_extract_bool(rip_obj, "active", false);
                data.rip.rip_status = json_extract_string(rip_obj, "rip_status");
                if (data.rip.rip_status.empty()) data.rip.rip_status = "idle";
                data.rip.rip_stage = json_extract_string(rip_obj, "rip_stage");
                data.rip.rip_track = (int)json_extract_number(rip_obj, "rip_track", 0);
                data.rip.rip_track_title = json_extract_string(rip_obj, "rip_track_title");
                data.rip.track_pct = std::clamp(json_extract_number(rip_obj, "track_pct", 0.0), 0.0, 100.0);
                data.rip.disc_pct = std::clamp(json_extract_number(rip_obj, "disc_pct", 0.0), 0.0, 100.0);
                data.rip.completed_tracks = (int)json_extract_number(rip_obj, "completed_tracks", 0);
                data.rip.total_tracks = (int)json_extract_number(rip_obj, "total_tracks", 0);
                data.rip.speed_x = json_extract_number(rip_obj, "speed_x", 0.0);
                data.rip.bitrate_mbps = json_extract_number(rip_obj, "bitrate_mbps", 0.0);
                data.rip.eta_seconds = (int)json_extract_number(rip_obj, "eta_seconds", -1);
                double bw = json_extract_number(rip_obj, "bytes_written", 0.0);
                double et = json_extract_number(rip_obj, "est_total_bytes", 0.0);
                data.rip.bytes_written = (bw > 0.0) ? (uint64_t)bw : 0;
                data.rip.est_total_bytes = (et > 0.0) ? (uint64_t)et : 0;
                data.rip.nfs_free_gb = json_extract_number(rip_obj, "nfs_free_gb", 0.0);
                data.rip.dest_dir = json_extract_string(rip_obj, "dest_dir");
                data.rip.server_label = json_extract_string(rip_obj, "server_label");
                data.rip.format_label = json_extract_string(rip_obj, "format_label");
                data.rip.integrity_label = json_extract_string(rip_obj, "integrity_label");
                data.rip.accuraterip_ok = (int)json_extract_number(rip_obj, "accuraterip_ok", 0);
                data.rip.accuraterip_checked = (int)json_extract_number(rip_obj, "accuraterip_checked", 0);
                data.rip.accuraterip_label = json_extract_string(rip_obj, "accuraterip_label");
                data.rip.track_states = json_extract_string_array(rip_obj, "track_states");
                data.rip.rip_error = json_extract_string(rip_obj, "rip_error");
                data.rip.editor_url = json_extract_string(rip_obj, "editor_url");
                data.rip.album_year = json_extract_string(rip_obj, "album_year");
                data.rip.album_genre = json_extract_string(rip_obj, "album_genre");
                data.rip.disc_number = (int)json_extract_number(rip_obj, "disc_number", 0);
                data.rip.disc_total = (int)json_extract_number(rip_obj, "disc_total", 0);
            }

            std::string raw_cover = json_extract_string(json, "cover_url");
            std::string desired_cover;
            if (!raw_cover.empty() &&
                (raw_cover.rfind("http://", 0) == 0 ||
                 raw_cover.rfind("https://", 0) == 0 ||
                 raw_cover[0] == '/')) {
                desired_cover = raw_cover;
            }
            if (desired_cover != last_published_cover || data.bluetooth_active != last_published_bt) {
                last_published_cover = desired_cover;
                last_published_bt = data.bluetooth_active;
                {
                    std::lock_guard<std::mutex> lk(g_cover_req_mutex);
                    g_cover_req_url = desired_cover;
                    g_cover_req_bt = data.bluetooth_active;
                }
                g_cover_req_cv.notify_one();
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

            if (g_action_seq.load(std::memory_order_acquire) == seq_before) {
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
            if (g_action_seq.load(std::memory_order_acquire) == seq_before) {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_player.state = "offline";
                g_last_status_tick = poll_tick;
            }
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

// Ultra-lightweight vertical gradient via 1x16 streaming texture (1 GPU blit, cached)
static SDL_Texture* g_grad_tex = nullptr;
static SDL_Color g_grad_top{0, 0, 0, 0};
static SDL_Color g_grad_bot{0, 0, 0, 0};
static bool g_grad_valid = false;

static inline bool colors_equal_exact(SDL_Color a, SDL_Color b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

static void draw_vertical_gradient(SDL_Renderer* r, int x, int y, int w, int h, SDL_Color top, SDL_Color bot) {
    if (!g_grad_tex) {
        g_grad_tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, 1, 16);
        g_grad_valid = false;
        if (g_grad_tex) {
            SDL_SetTextureBlendMode(g_grad_tex, SDL_BLENDMODE_NONE);
        }
    }
    if (!g_grad_tex) {
        fill(r, x, y, w, h, top);
        return;
    }
    if (!g_grad_valid || !colors_equal_exact(top, g_grad_top) || !colors_equal_exact(bot, g_grad_bot)) {
        Uint8 pixels[16 * 4];
        for (int i = 0; i < 16; i++) {
            SDL_Color c = lerp_color(top, bot, i / 15.0f);
            pixels[i * 4 + 0] = c.r;
            pixels[i * 4 + 1] = c.g;
            pixels[i * 4 + 2] = c.b;
            pixels[i * 4 + 3] = 255;
        }
        SDL_UpdateTexture(g_grad_tex, nullptr, pixels, 4);
        g_grad_top = top;
        g_grad_bot = bot;
        g_grad_valid = true;
    }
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
    SCREEN_VOLUME = 2,
    SCREEN_RIP = 3
};
static PanelScreen g_current_screen = SCREEN_PLAYER;

static bool can_open_rip(const PlayerData& p) {
    return !p.bluetooth_active && !p.pc_audio_active &&
           (p.rip.active || p.rip.rip_status == "done" || p.rip.rip_status == "error");
}

static bool can_start_rip(const PlayerData& p) {
    return !p.bluetooth_active && !p.pc_audio_active && !p.tracks.empty() &&
           !p.rip.active && p.state != "no_disc" && p.state != "offline";
}

enum RipModal {
    RIP_MODAL_NONE = 0,
    RIP_MODAL_ASK_COPY = 1,
    RIP_MODAL_ASK_META = 2,
    RIP_MODAL_WEB_URL = 3
};
static RipModal g_rip_modal = RIP_MODAL_NONE;
static bool g_play_hold_active = false;
static bool g_play_hold_triggered = false;
static Uint32 g_play_hold_start = 0;
static SDL_Rect g_play_hold_rect{0, 0, 0, 0};
static const Uint32 PLAY_HOLD_MS = 750;

enum TrModal {
    TR_MODAL_NONE = 0,
    TR_MODAL_EDIT = 1
};
struct TrEditState {
    std::string song_key;
    int line_index = -1;
    std::string line_text;
    std::string romaji;
    std::string initial_translation;
    std::string current_translation;
    std::string editor_url;
};
struct LyricVerseHit {
    SDL_Rect r;
    int idx;
};
static TrModal g_tr_modal = TR_MODAL_NONE;
static TrEditState g_tr_edit;
static std::vector<LyricVerseHit> g_lyric_verse_hits;
static bool g_lyric_hold_active = false;
static bool g_lyric_hold_triggered = false;
static Uint32 g_lyric_hold_start = 0;
static int g_lyric_hold_idx = -1;
static const Uint32 LYRIC_HOLD_MS = 650;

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
enum Act {
    A_NONE, A_BT, A_PC, A_PREV, A_PLAY, A_NEXT, A_EJECT, A_TRACK, A_SEEK,
    A_LYRICS, A_LYRICS_AREA, A_BACK, A_GO_PLAYER, A_GO_DAC, A_GO_VOL, A_MUTE_L, A_MUTE_R,
    A_RESET, A_MUTE_BOTH, A_GO_RIP, A_RIP_CANCEL, A_RIP_DISMISS, A_RIP_DETAILS,
    A_MODAL_NO, A_MODAL_YES, A_MODAL_EDIT_WEB, A_MODAL_START_RIP,
    A_TR_CLOSE, A_TR_CLEAR, A_TR_RETRANSLATE
};
struct Hit { SDL_Rect r; Act a; int arg; };
static std::vector<Hit> g_hits;
static bool g_show_lyrics = false;
static Act g_pressed_act = A_NONE;
static Uint32 g_pressed_until = 0;
static Uint32 g_eject_feedback_until = 0;
static Uint32 g_rip_cancel_confirm_until = 0;

struct LyricFontSet {
    FontPair act;    // active lyric line (bold)
    FontPair dim;    // adjacent lyric line (bold)
    FontPair rom;    // romaji normal (medium)
    FontPair rom_lg; // romaji enlarged when Spanish translation is ON (medium)
    FontPair tr;     // Spanish translation below romaji/verse (medium)
};
static const int LYRIC_SCALE_COUNT = 5;
static LyricFontSet g_lyric_fonts[LYRIC_SCALE_COUNT];
static const char* LYRIC_SCALE_LABELS[LYRIC_SCALE_COUNT] = {"XS", "S", "M", "L", "XL"};
static int g_lyric_font_level = 2;
static bool g_show_translation = false;
static int g_lyric_wrap_level = -1;
static bool g_lyric_wrap_tr = false;
static std::string g_lyric_toast_text;
static Uint32 g_lyric_toast_until = 0;
static Uint32 g_last_lyrics_tap_time = 0;
static int g_last_lyrics_tap_x = 0;
static int g_last_lyrics_tap_y = 0;
static std::string g_last_tr_req_song;

static const SDL_Color UI_PAPER = {0xEE, 0xF0, 0xEB, 255};
static const SDL_Color UI_INK   = {0x16, 0x18, 0x1D, 255};
static const SDL_Color UI_LINE  = {0xC8, 0xCC, 0xC4, 255};
static const SDL_Color UI_WHITE = {255, 255, 255, 255};

struct UiFonts { FontPair big, title, head, body, small, huge; };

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

static void transport(SDL_Renderer* r, int y, bool playing, Uint32 now, int x = 0, bool track_locked = false) {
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

    SDL_Color prev_fg = track_locked ? UI_LINE : ((g_pressed_act == A_PREV && now < g_pressed_until) ? acc : UI_INK);
    SDL_Color next_fg = track_locked ? UI_LINE : ((g_pressed_act == A_NEXT && now < g_pressed_until) ? acc : UI_INK);
    draw_icon_prev(r, x + 48, y + 40, 24, prev_fg);
    if (playing) draw_icon_pause(r, x + 160, y + 40, 24, UI_WHITE);
    else draw_icon_play(r, x + 162, y + 40, 24, UI_WHITE);
    draw_icon_next(r, x + 272, y + 40, 24, next_fg);
    if (!track_locked) g_hits.push_back({{x, y, 112, 80}, A_PREV, 0});
    g_hits.push_back({{x + 112, y, 96, 80}, A_PLAY, 0});
    if (!track_locked) g_hits.push_back({{x + 208, y, 112, 80}, A_NEXT, 0});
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
    std::string romaji;
    std::string translation;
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
    std::vector<WrappedLine> romaji_lines;
    std::vector<WrappedLine> tr_lines;
    int act_h = 32;
    int dim_h = 24;
    int romaji_h = 18;
    int tr_h = 18;
    bool act_ready = false;
    bool dim_ready = false;
    bool romaji_ready = false;
    bool tr_ready = false;
};

struct LyricsFileState {
    std::vector<LyricLine> lines;
    bool loading = false;
    bool plain = false;
    bool word_synced = false;
    bool tr_loading = false;
    bool tr_ready = false;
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
    g_lyrics_cache.tr_loading = false;
    g_lyrics_cache.tr_ready = false;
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
        if (l.rfind("# tr_status: loading", 0) == 0) {
            g_lyrics_cache.tr_loading = true;
            continue;
        }
        if (l.rfind("# tr_status: ready", 0) == 0) {
            g_lyrics_cache.tr_ready = true;
            continue;
        }
        if (l.rfind("# romaji: ", 0) == 0) {
            if (!g_lyrics_cache.lines.empty()) {
                g_lyrics_cache.lines.back().romaji = l.substr(10);
            }
            continue;
        }
        if (l.rfind("# tr: ", 0) == 0) {
            if (!g_lyrics_cache.lines.empty()) {
                g_lyrics_cache.lines.back().translation = l.substr(6);
            }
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

static WrappedLyricEntry& ensure_wrapped(size_t idx, const LyricFontSet& lf, bool need_active, bool need_dim) {
    if (g_wrapped_lyrics.size() != g_lyrics_cache.lines.size()) {
        g_wrapped_lyrics.assign(g_lyrics_cache.lines.size(), WrappedLyricEntry{});
    }
    WrappedLyricEntry& entry = g_wrapped_lyrics[idx];
    const LyricLine& ln = g_lyrics_cache.lines[idx];
    const std::string& full = ln.full_text;
    if (need_active && !entry.act_ready) {
        wrap_utf8_lines(lf.act, full, 412, entry.act_lines, &entry.act_h);
        if (entry.act_lines.empty()) entry.act_lines.push_back({full, 0, full.size(), 0});
        entry.act_ready = true;
    }
    if (need_dim && !entry.dim_ready) {
        wrap_utf8_lines(lf.dim, full, 412, entry.dim_lines, &entry.dim_h);
        if (entry.dim_lines.empty()) entry.dim_lines.push_back({full, 0, full.size(), 0});
        entry.dim_ready = true;
    }
    if (!ln.romaji.empty() && !entry.romaji_ready) {
        const FontPair& rom_fp = g_show_translation ? lf.rom_lg : lf.rom;
        wrap_utf8_lines(rom_fp, ln.romaji, 412, entry.romaji_lines, &entry.romaji_h);
        entry.romaji_ready = true;
    }
    if (g_show_translation && !ln.translation.empty() && !entry.tr_ready) {
        wrap_utf8_lines(lf.tr, ln.translation, 412, entry.tr_lines, &entry.tr_h);
        entry.tr_ready = true;
    }
    return entry;
}

static void ensure_active_metrics(int idx, const LyricFontSet& lf, const LyricLine& ln) {
    if (g_active_metrics.line_idx == idx && g_active_metrics.font == lf.act.main) return;
    WrappedLyricEntry& entry = ensure_wrapped((size_t)idx, lf, true, false);
    g_active_metrics.line_idx = idx;
    g_active_metrics.font = lf.act.main;
    g_active_metrics.lines = entry.act_lines;
    g_active_metrics.line_h = entry.act_h;
    g_active_metrics.spans.clear();

    auto measure_prefix = [&](const std::string& line_str, size_t nbytes) -> int {
        if (nbytes == 0 || line_str.empty()) return 0;
        if (nbytes >= line_str.size()) nbytes = line_str.size();
        return measure_utf8(lf.act, line_str.substr(0, nbytes));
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
                              int x, int y, int fill_px, int line_h, int act_step,
                              SDL_Color dim_col, SDL_Color act_col, Uint8 alpha) {
    if (line_str.empty()) return;
    text(r, f, line_str, dim_col, x, y, 0, false, false, alpha);
    if (fill_px > 0) {
        int clip_h = std::max(1, std::min(line_h + 2, act_step - 2));
        SDL_Rect clip{x, y - 1, fill_px, clip_h};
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
    g_lyric_verse_hits.clear();
    draw_vertical_gradient(r, 320, 0, 480, 480, g_theme_cur.bg_mid, g_theme_cur.bg_deep);
    g_hits.push_back({{320, 0, 480, 480}, A_LYRICS_AREA, 0});

    if (g_lyric_wrap_level != g_lyric_font_level || g_lyric_wrap_tr != g_show_translation) {
        g_wrapped_lyrics.assign(g_lyrics_cache.lines.size(), WrappedLyricEntry{});
        g_active_metrics.line_idx = -1;
        g_lyric_wrap_level = g_lyric_font_level;
        g_lyric_wrap_tr = g_show_translation;
    }

    auto draw_panel_pill = [&](const std::string& msg) {
        if (msg.empty()) return;
        int ph = 0;
        int pw = measure_utf8(f.small, msg, &ph);
        int box_w = pw + 20;
        int box_h = std::max(24, ph + 8);
        int bx = 786 - box_w;
        int by = 14;
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
        fill(r, bx, by, box_w, box_h, {g_theme_cur.bg_deep.r, g_theme_cur.bg_deep.g, g_theme_cur.bg_deep.b, 225});
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
        fill(r, bx, by, box_w, 2, g_theme_cur.accent);
        text(r, f.small, msg, g_theme_cur.lyrics_active, bx + box_w / 2, by + (box_h - ph) / 2, box_w - 8, false, true);
    };

    if (g_lyrics_cache.loading) {
        text(r, f.title, "Buscando letra…", g_theme_cur.lyrics_active, 348, 220, 412);
        return;
    }
    if (g_lyrics_cache.lines.empty()) {
        text(r, f.title, "Sin letra disponible", g_theme_cur.lyrics_active, 348, 220, 412);
        return;
    }

    const int scale_idx = std::clamp(g_lyric_font_level, 0, LYRIC_SCALE_COUNT - 1);
    const LyricFontSet& lf = g_lyric_fonts[scale_idx];
    const FontPair& rom_fp = g_show_translation ? lf.rom_lg : lf.rom;

    int n_lines = (int)g_lyrics_cache.lines.size();
    int cur = 0;
    for (int i = 0; i < n_lines; i++) {
        if (g_lyrics_cache.lines[i].start_t <= t) cur = i;
    }

    const int act_step = std::max(lf.act.main ? TTF_FontHeight(lf.act.main) : 28,
                                  lf.act.cjk ? TTF_FontHeight(lf.act.cjk) : 0) + 6;
    const int dim_step = std::max(lf.dim.main ? TTF_FontHeight(lf.dim.main) : 20,
                                  lf.dim.cjk ? TTF_FontHeight(lf.dim.cjk) : 0) + 5;
    const int romaji_step = std::max(rom_fp.main ? TTF_FontHeight(rom_fp.main) : 16,
                                     rom_fp.cjk ? TTF_FontHeight(rom_fp.cjk) : 0) + 2;
    const int tr_step = std::max(lf.tr.main ? TTF_FontHeight(lf.tr.main) : 16,
                                 lf.tr.cjk ? TTF_FontHeight(lf.tr.cjk) : 0) + 2;
    const int romaji_gap = g_show_translation ? 4 : 3;
    const int tr_gap = 3;
    auto extras_h_of = [&](const WrappedLyricEntry& e) -> int {
        int h = 0;
        if (!e.romaji_lines.empty()) h += romaji_gap + (int)e.romaji_lines.size() * romaji_step;
        if (g_show_translation && !e.tr_lines.empty()) h += tr_gap + (int)e.tr_lines.size() * tr_step;
        return h;
    };
    const int verse_gap = 18 + scale_idx * 2;
    const int center_y = 224;

    if (g_lyric_last_cur < 0 || std::abs(cur - g_lyric_last_cur) > 2) {
        g_lyric_scroll_px = 0.0f;
    } else if (cur != g_lyric_last_cur) {
        int dir = (cur > g_lyric_last_cur) ? 1 : -1;
        int lo = std::min(cur, g_lyric_last_cur);
        int hi = std::max(cur, g_lyric_last_cur);
        WrappedLyricEntry& e_lo = ensure_wrapped((size_t)lo, lf, true, true);
        WrappedLyricEntry& e_hi = ensure_wrapped((size_t)hi, lf, true, true);
        int shift = ((int)e_lo.act_lines.size() * act_step + extras_h_of(e_lo) +
                     (int)e_hi.act_lines.size() * act_step + extras_h_of(e_hi)) / 2 + verse_gap;
        for (int k = lo + 1; k < hi; k++) {
            WrappedLyricEntry& ek = ensure_wrapped((size_t)k, lf, false, true);
            shift += (int)ek.dim_lines.size() * dim_step + extras_h_of(ek) + verse_gap;
        }
        g_lyric_scroll_px += (float)(dir * shift);
    }
    g_lyric_last_cur = cur;
    g_lyric_scroll_px *= std::exp(-dt * 11.0f);
    if (std::fabs(g_lyric_scroll_px) < 0.5f) g_lyric_scroll_px = 0.0f;
    bool settled = (std::fabs(g_lyric_scroll_px) < 1.0f);

    SDL_Rect panel_clip{320, 12, 480, 456};
    SDL_RenderSetClipRect(r, &panel_clip);

    const LyricLine& active_ln = g_lyrics_cache.lines[cur];
    ensure_active_metrics(cur, lf, active_ln);
    WrappedLyricEntry& cur_entry = ensure_wrapped((size_t)cur, lf, true, false);
    int n_act = (int)g_active_metrics.lines.size();
    int cur_ext_h = extras_h_of(cur_entry);
    int h_cur = n_act * act_step + cur_ext_h;
    int y_cur = center_y - h_cur / 2 + (int)std::lround(g_lyric_scroll_px);

    // Compute pixel fill widths ONLY for word-synced lyrics (spans present).
    // Without word-sync (line-synced or plain), illuminate the entire active verse at once.
    const bool has_word_sync = !g_active_metrics.spans.empty();
    std::vector<int> fills(n_act, 0);
    if (has_word_sync) {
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
    }

    // Active verse: left accent bar + karaoke sweep (word-sync) or full-line highlight + optional romaji/ES
    float cur_dist = std::fabs((float)((y_cur + h_cur / 2) - center_y));
    Uint8 cur_alpha = (Uint8)std::clamp((int)(255.0f - std::max(0.0f, cur_dist - 80.0f) * 1.0f), 90, 255);
    fill(r, 334, y_cur + 2, 4, std::max(24, h_cur - 6), g_theme_cur.accent);
    for (int k = 0; k < n_act; k++) {
        if (has_word_sync) {
            draw_karaoke_line(r, lf.act, g_active_metrics.lines[k].text, 348, y_cur + k * act_step,
                              fills[k], g_active_metrics.line_h, act_step,
                              g_theme_cur.lyrics_dim, g_theme_cur.lyrics_active, cur_alpha);
        } else {
            text(r, lf.act, g_active_metrics.lines[k].text, g_theme_cur.lyrics_active,
                 348, y_cur + k * act_step, 0, false, false, cur_alpha);
        }
    }
    int cur_y_ext = y_cur + n_act * act_step;
    if (!cur_entry.romaji_lines.empty()) {
        SDL_Color rom_col = lerp_color(g_theme_cur.accent_soft, g_theme_cur.lyrics_active, 0.45f);
        Uint8 rom_alpha = (Uint8)std::clamp((int)std::lround(cur_alpha * (g_show_translation ? 0.90f : 0.85f)), 0, 255);
        int ry0 = cur_y_ext + romaji_gap;
        for (size_t k = 0; k < cur_entry.romaji_lines.size(); k++) {
            text(r, rom_fp, cur_entry.romaji_lines[k].text, rom_col,
                 348, ry0 + (int)k * romaji_step, 0, false, false, rom_alpha);
        }
        cur_y_ext = ry0 + (int)cur_entry.romaji_lines.size() * romaji_step;
    }
    if (g_show_translation && !cur_entry.tr_lines.empty()) {
        SDL_Color tr_col = lerp_color(UI_WHITE, g_theme_cur.accent_soft, 0.25f);
        Uint8 tr_alpha = (Uint8)std::clamp((int)std::lround(cur_alpha * 0.92f), 0, 255);
        int ty0 = cur_y_ext + tr_gap;
        for (size_t k = 0; k < cur_entry.tr_lines.size(); k++) {
            text(r, lf.tr, cur_entry.tr_lines[k].text, tr_col,
                 348, ty0 + (int)k * tr_step, 0, false, false, tr_alpha);
        }
    }
    {
        int vy0 = std::max(12, y_cur - 4);
        int vy1 = std::min(468, y_cur + h_cur + 4);
        if (vy1 > vy0 + 12) {
            g_lyric_verse_hits.push_back({{320, vy0, 480, vy1 - vy0}, cur});
            if (g_lyric_hold_active && g_lyric_hold_idx == cur && now >= g_lyric_hold_start + 120) {
                float hold_frac = std::clamp((now - g_lyric_hold_start) / (float)LYRIC_HOLD_MS, 0.0f, 1.0f);
                fill(r, 348, vy1 - 4, (int)std::lround(412.0f * hold_frac), 4, g_theme_cur.accent);
            }
        }
    }

    auto draw_adjacent_verse = [&](int idx, int y_start) {
        WrappedLyricEntry& entry = ensure_wrapped((size_t)idx, lf, false, true);
        int main_h = (int)entry.dim_lines.size() * dim_step;
        int h_i = main_h + extras_h_of(entry);
        float dist = std::fabs((float)((y_start + h_i / 2) - center_y));
        float base_alpha = std::clamp(235.0f - std::max(0.0f, dist - 70.0f) * 1.15f, 55.0f, 235.0f);
        for (size_t k = 0; k < entry.dim_lines.size(); k++) {
            int ly = y_start + (int)k * dim_step;
            if (settled && (ly < 14 || ly + dim_step > 466)) continue;
            float edge_dist = std::min((float)(ly - 12), (float)(468 - (ly + dim_step)));
            float edge_fade = std::clamp(edge_dist / 56.0f, 0.0f, 1.0f);
            Uint8 line_alpha = (Uint8)std::clamp((int)std::lround(base_alpha * edge_fade), 0, 255);
            if (line_alpha < 12) continue;
            text(r, lf.dim, entry.dim_lines[k].text, g_theme_cur.lyrics_dim,
                 348, ly, 0, false, false, line_alpha);
        }
        int y_ext = y_start + main_h;
        if (!entry.romaji_lines.empty()) {
            int ry0 = y_ext + romaji_gap;
            for (size_t k = 0; k < entry.romaji_lines.size(); k++) {
                int ly = ry0 + (int)k * romaji_step;
                if (settled && (ly < 14 || ly + romaji_step > 466)) continue;
                float edge_dist = std::min((float)(ly - 12), (float)(468 - (ly + romaji_step)));
                float edge_fade = std::clamp(edge_dist / 56.0f, 0.0f, 1.0f);
                Uint8 rom_alpha = (Uint8)std::clamp((int)std::lround(base_alpha * edge_fade * 0.72f), 0, 255);
                if (rom_alpha < 12) continue;
                text(r, rom_fp, entry.romaji_lines[k].text, g_theme_cur.lyrics_dim,
                     348, ly, 0, false, false, rom_alpha);
            }
            y_ext = ry0 + (int)entry.romaji_lines.size() * romaji_step;
        }
        if (g_show_translation && !entry.tr_lines.empty()) {
            SDL_Color tr_col = lerp_color(UI_WHITE, g_theme_cur.lyrics_dim, 0.45f);
            int ty0 = y_ext + tr_gap;
            for (size_t k = 0; k < entry.tr_lines.size(); k++) {
                int ly = ty0 + (int)k * tr_step;
                if (settled && (ly < 14 || ly + tr_step > 466)) continue;
                float edge_dist = std::min((float)(ly - 12), (float)(468 - (ly + tr_step)));
                float edge_fade = std::clamp(edge_dist / 56.0f, 0.0f, 1.0f);
                Uint8 tr_alpha = (Uint8)std::clamp((int)std::lround(base_alpha * edge_fade * 0.68f), 0, 255);
                if (tr_alpha < 12) continue;
                text(r, lf.tr, entry.tr_lines[k].text, tr_col,
                     348, ly, 0, false, false, tr_alpha);
            }
        }
        int vy0 = std::max(12, y_start - 4);
        int vy1 = std::min(468, y_start + h_i + 4);
        if (vy1 > vy0 + 12) {
            g_lyric_verse_hits.push_back({{320, vy0, 480, vy1 - vy0}, idx});
            if (g_lyric_hold_active && g_lyric_hold_idx == idx && now >= g_lyric_hold_start + 120) {
                float hold_frac = std::clamp((now - g_lyric_hold_start) / (float)LYRIC_HOLD_MS, 0.0f, 1.0f);
                fill(r, 348, vy1 - 4, (int)std::lround(412.0f * hold_frac), 4, g_theme_cur.accent);
            }
        }
    };

    // Previous verses walking upward with exact wrapped height (+ romaji + ES) and smooth edge fade
    int y_top = y_cur - verse_gap;
    for (int i = cur - 1; i >= 0 && y_top > 12; i--) {
        WrappedLyricEntry& entry = ensure_wrapped((size_t)i, lf, false, true);
        int h_i = (int)entry.dim_lines.size() * dim_step + extras_h_of(entry);
        int y_i = y_top - h_i;
        if (y_i + h_i < 12) break;
        draw_adjacent_verse(i, y_i);
        y_top = y_i - verse_gap;
    }

    // Next verses walking downward with exact wrapped height (+ romaji + ES) and smooth edge fade
    int y_bot = y_cur + h_cur + verse_gap;
    for (int i = cur + 1; i < n_lines && y_bot < 468; i++) {
        WrappedLyricEntry& entry = ensure_wrapped((size_t)i, lf, false, true);
        int h_i = (int)entry.dim_lines.size() * dim_step + extras_h_of(entry);
        draw_adjacent_verse(i, y_bot);
        y_bot += h_i + verse_gap;
    }

    SDL_RenderSetClipRect(r, nullptr);

    if (now < g_lyric_toast_until && !g_lyric_toast_text.empty()) {
        draw_panel_pill(g_lyric_toast_text);
    } else if (g_show_translation && g_lyrics_cache.tr_loading) {
        draw_panel_pill("Traduciendo ES…");
    }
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
    bool playing = p.bluetooth_active ? (p.bt_status == "playing")
                                      : (p.state == "playing" || p.state == "starting");
    bool rip_locked = p.rip.active;
    double prog = p.track_duration > 0 ? std::clamp(display_elapsed / p.track_duration, 0.0, 1.0) : 0.0;
    bool eject_busy = (now < g_eject_feedback_until);

    if (v == V_CD) {
        cover_panel(r, f, cover, p.album_title.empty() ? "CD de audio" : p.album_title);
        if (can_open_rip(p)) {
            const RipData& rd = p.rip;
            bool is_done = (rd.rip_status == "done");
            bool is_err = (rd.rip_status == "error");
            SDL_Color dot_col = is_done ? SDL_Color{0x2E, 0xE6, 0xA6, 255}
                               : is_err ? SDL_Color{0xFF, 0x55, 0x55, 255}
                                        : g_theme_cur.accent;
            if (rd.active) {
                float pulse = 0.5f + 0.5f * std::sin(now * 0.006f);
                dot_col = lerp_color(dot_col, UI_WHITE, 0.45f * pulse);
            }
            SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
            fill(r, 0, 438, 480, 42, {g_theme_cur.bg_deep.r, g_theme_cur.bg_deep.g, g_theme_cur.bg_deep.b, 225});
            SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
            fill(r, 0, 438, 480, 1, lerp_color(g_theme_cur.bg_mid, UI_WHITE, 0.22f));
            fill(r, 14, 453, 8, 8, dot_col);
            int total_t = rd.total_tracks > 0 ? rd.total_tracks : (int)p.tracks.size();
            int disc_pct_i = (int)std::lround(std::clamp(rd.disc_pct, 0.0, 100.0));
            std::string pill;
            if (is_done) {
                pill = "RIPEO COMPLETADO · " + std::to_string(total_t) + "/" + std::to_string(total_t);
            } else if (is_err) {
                pill = "ERROR EN RIPEO";
            } else {
                pill = "RIPEANDO FLAC · " + std::to_string(disc_pct_i) + "%";
                if (total_t > 0) {
                    pill += " (" + std::to_string(rd.completed_tracks) + "/" + std::to_string(total_t) + ")";
                }
            }
            text(r, f.small, pill, UI_WHITE, 30, 449, 340);
            text(r, f.small, "^ Subir", g_theme_cur.accent_soft, 466, 449, 96, true);
            int bar_w = (int)std::lround(480.0 * std::clamp(rd.disc_pct, 0.0, 100.0) / 100.0);
            fill(r, 0, 476, 480, 4, lerp_color(g_theme_cur.bg_deep, UI_INK, 0.55f));
            if (bar_w > 0) fill(r, 0, 476, bar_w, 4, is_done ? SDL_Color{0x2E, 0xE6, 0xA6, 255} : g_theme_cur.accent);
            // Pushed after cover_panel() so reverse hit-test selects A_GO_RIP over A_LYRICS
            g_hits.push_back({{0, 434, 480, 46}, A_GO_RIP, 0});
        }
        std::string cd_sub;
        if (!p.error_message.empty() && p.state == "error") {
            cd_sub = p.error_message;
        } else {
            cd_sub = p.album_artist;
            if (!p.rip.album_year.empty()) {
                if (!cd_sub.empty()) cd_sub += " · ";
                cd_sub += p.rip.album_year;
            }
            if (p.rip.disc_number > 0) {
                if (!cd_sub.empty()) cd_sub += " · ";
                cd_sub += "CD " + std::to_string(p.rip.disc_number);
                if (p.rip.disc_total > 1) cd_sub += "/" + std::to_string(p.rip.disc_total);
            }
        }
        header(r, f, 480,
               p.album_title.empty() ? "Álbum desconocido" : p.album_title,
               cd_sub);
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
            if (!rip_locked) g_hits.push_back({{480, y, 320, 48}, on ? A_SEEK : A_TRACK, p.tracks[i].track_num});
        }
        transport(r, 328, playing, now, 480, rip_locked);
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
        int sub_w = 288;
        if (g_lyrics_cache.word_synced && g_show_translation) sub_w = 176;
        else if (g_lyrics_cache.word_synced) sub_w = 216;
        else if (g_show_translation) sub_w = 248;
        header(r, f, 0, p.track_title, ly_sub, sub_w);
        if (g_show_translation) {
            int es_x = g_lyrics_cache.word_synced ? 200 : 268;
            int es_w = g_lyrics_cache.word_synced ? 34 : 36;
            fill(r, es_x, 48, es_w, 20, g_theme_cur.accent);
            text(r, f.small, "ES", UI_WHITE, es_x + es_w / 2, 49, es_w - 4, false, true, 250);
        }
        if (g_lyrics_cache.word_synced) {
            fill(r, 240, 48, 64, 20, lerp_color(g_theme_cur.bg_deep, g_theme_cur.accent, 0.45f));
            text(r, f.body, "SYNC", g_theme_cur.accent_soft, 272, 49, 60, false, true, 240);
        }
        {
            SDL_Color hint_col = lerp_color(UI_INK, UI_PAPER, 0.35f);
            text(r, f.small, "Doble toque: traducir", hint_col, 16, 104, 288);
            text(r, f.small, "Mantén un verso: editar", hint_col, 16, 128, 288);
            text(r, f.small, "Desliza: tamaño", hint_col, 16, 152, 288);
        }
        text(r, f.body, p.album_artist, lerp_color(UI_INK, UI_PAPER, 0.3f), 16, 246, 288);
        fill(r, 16, 280, 288, 8, UI_LINE);
        fill(r, 16, 280, (int)(288 * prog), 8, g_theme_cur.accent);
        if (!bt && !rip_locked && p.track_duration > 0) {
            g_hits.push_back({{16, 264, 288, 36}, A_SEEK, p.current_track});
        }
        text(r, f.body, format_time(display_elapsed), UI_INK, 16, 294);
        text(r, f.body, format_time(p.track_duration), UI_INK, 304, 294, 0, true);
        transport(r, 328, playing, now, 0, !bt && rip_locked);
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
        button(r, f.body, {480, 416, 107, 64}, "Bluetooth", rip_locked ? A_NONE : A_BT, UI_PAPER, rip_locked ? UI_LINE : UI_INK, now);
        button(r, f.body, {587, 416, 106, 64}, "Audio PC", rip_locked ? A_NONE : A_PC, UI_PAPER, rip_locked ? UI_LINE : UI_INK, now);
        button(r, f.body, {693, 416, 107, 64}, eject_busy ? "Abriendo…" : "Expulsar", A_EJECT,
               eject_busy ? g_theme_cur.accent : UI_PAPER, eject_busy ? UI_WHITE : UI_INK, now);
    } else if (v == V_BT) {
        button(r, f.head, {480, 416, 320, 64}, "Volver al CD", A_BACK, UI_PAPER, UI_INK, now);
    }
}

// ===== DAC Y VOLUMEN (estilo "Contraportada") =====
static const int VOL_Y = 72, VOL_H = 316;

static void row(SDL_Renderer* r, const UiFonts& f, int y, const std::string& k, const std::string& v) {
    int kw = text(r, f.body, k, UI_INK, 496, y + 14);
    text(r, f.body, v, UI_INK, 784, y + 14, std::max(40, 276 - kw), true);
    fill(r, 480, y + 47, 320, 1, UI_LINE);
}

static void draw_dac(SDL_Renderer* r, const UiFonts& f, const RealDacInfo& d, Uint32 now) {
    g_hits.clear();
    fill(r, 0, 0, 800, 480, UI_PAPER);
    fill(r, 0, 0, 480, 480, UI_INK);
    text(r, f.title, d.card_name, UI_WHITE, 32, 352, 416);
    text(r, f.head, d.connected ? "Conectado y activo" : "Desconectado", UI_WHITE, 32, 400, 416);
    text(r, f.body, d.card_desc, UI_WHITE, 32, 436, 416);
    header(r, f, 480, "DAC", "Ficha técnica");
    row(r, f, 88, "Salida", d.alsa_device);
    row(r, f, 136, "Fuente", d.active_source);
    row(r, f, 184, "Formato", d.current_format);
    row(r, f, 232, "Máximo", d.max_format);
    row(r, f, 280, "Frecuencias", d.rates_summary);
    row(r, f, 328, "Kernel", d.playback_status);
    button(r, f.body, {480, 416, 160, 64}, "Volumen", A_GO_VOL, UI_PAPER, UI_INK, now);
    button(r, f.body, {640, 416, 160, 64}, "Reproductor", A_GO_PLAYER, UI_PAPER, UI_INK, now);
    fill(r, 640, 416, 1, 64, UI_LINE);
}

static void draw_volume(SDL_Renderer* r, const UiFonts& f, int vl, int vr, bool ml, bool mr, Uint32 now) {
    g_hits.clear();
    fill(r, 0, 0, 800, 480, UI_PAPER);
    for (int i = 0; i < 2; i++) {
        int x = i ? 256 : 32, v = i ? vr : vl;
        bool m = i ? mr : ml;
        std::string ch = i ? "R" : "L";
        text(r, f.title, ch + (m ? "  silencio" : "  " + std::to_string(v) + "%"), UI_INK, x, 24);
        fill(r, x, VOL_Y, 192, VOL_H, UI_LINE);
        int h = m ? 0 : VOL_H * v / 100;
        fill(r, x, VOL_Y + VOL_H - h, 192, h, g_theme_cur.accent);
        SDL_Rect q{x, 404, 192, 56};
        button(r, f.body, q, (m ? "Activar " : "Silenciar ") + ch, i ? A_MUTE_R : A_MUTE_L,
               m ? UI_INK : UI_PAPER, m ? UI_WHITE : UI_INK, now);
    }
    fill(r, 480, 0, 1, 480, UI_LINE);
    bool bp = vl >= 100 && vr >= 100 && !ml && !mr;
    header(r, f, 480, "Volumen", "Salida directa al DAC");
    row(r, f, 88, "Estado", bp ? "Bit-perfect" : (ml || mr) ? "Silenciado" : "Atenuado");
    int a = ml ? 0 : vl, b = mr ? 0 : vr;
    row(r, f, 136, "Balance", a == b ? "Centro" : a > b ? "Izquierda" : "Derecha");
    button(r, f.head, {480, 288, 320, 64}, "Restaurar 100 %", A_RESET, g_theme_cur.accent, UI_WHITE, now);
    button(r, f.head, {480, 352, 320, 64}, (ml && mr) ? "Activar ambos" : "Silenciar ambos", A_MUTE_BOTH, UI_PAPER, UI_INK, now);
    button(r, f.body, {480, 416, 160, 64}, "Ficha DAC", A_GO_DAC, UI_PAPER, UI_INK, now);
    button(r, f.body, {640, 416, 160, 64}, "Reproductor", A_GO_PLAYER, UI_PAPER, UI_INK, now);
    fill(r, 640, 416, 1, 64, UI_LINE);
}

// ===== RIPEO BIT-PERFECT FLAC (SCREEN_RIP, estilo "Contraportada") =====
static std::string format_mb(uint64_t bytes) {
    double mb = (double)bytes / (1024.0 * 1024.0);
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(mb >= 100.0 ? 0 : 1) << mb;
    return oss.str();
}

static std::string format_gb(double gb) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(gb >= 100.0 ? 0 : 1) << gb;
    return oss.str();
}

static bool g_rip_details = false;

static void cell(SDL_Renderer* r, const UiFonts& f, int i, const std::string& k, const std::string& v, const std::string& sub) {
    int x = i % 2 ? 416 : 32, y = 80 + (i / 2) * 80;
    text(r, f.small, k, UI_INK, x, y + 6, 352);
    text(r, f.title, v, UI_INK, x, y + 23, 352);
    text(r, f.small, sub, UI_INK, x, y + 57, 352);
    fill(r, x, y + 78, 352, 1, UI_LINE);
}

static void draw_rip(SDL_Renderer* r, const UiFonts& f, const PlayerData& p,
                     SDL_Texture* cover, Uint32 now) {
    const RipData& rd = p.rip;
    g_hits.clear();
    fill(r, 0, 0, 800, 480, UI_PAPER);
    const SDL_Color dark = lerp_color(g_theme_cur.bg_deep, UI_INK, 0.55f), acc = g_theme_cur.accent;
    const int pct = (int)std::lround(std::clamp(rd.disc_pct, 0.0, 100.0));
    const int total = rd.total_tracks > 0 ? rd.total_tracks : (int)p.tracks.size();
    const std::string state = rd.rip_status == "done" ? "Copia completada" : rd.rip_status == "error" ? "Error al copiar"
                            : rd.rip_status == "cancelled" ? "Copia cancelada" : "Copiando el CD";

    if (g_rip_details) {
        text(r, f.title, "Detalles del ripeo · " + std::to_string(pct) + " %", UI_INK, 32, 20, 580);
        button(r, f.body, {648, 12, 120, 48}, "Cerrar", A_RIP_DETAILS, UI_PAPER, UI_INK, now);
        fill(r, 32, 68, 736, 3, UI_INK);
        char speed[24], rate[24];
        snprintf(speed, sizeof speed, "%.1fx", rd.speed_x);
        snprintf(rate, sizeof rate, "%.2f Mbps", rd.bitrate_mbps);
        cell(r, f, 0, "Velocidad", speed, rate);
        cell(r, f, 1, "Tamaño", format_mb(rd.bytes_written) + " MB", "de unos " + format_mb(rd.est_total_bytes) + " MB");
        cell(r, f, 2, "Formato", rd.format_label.empty() ? "FLAC -8" : rd.format_label, "");
        cell(r, f, 3, "Espacio libre", format_gb(rd.nfs_free_gb) + " GB", "en el servidor");
        cell(r, f, 4, "Integridad", rd.integrity_label.empty() ? "Pendiente" : rd.integrity_label, "");
        std::string ar_val = (rd.accuraterip_checked > 0)
            ? (std::to_string(rd.accuraterip_ok) + " de " + std::to_string(rd.accuraterip_checked))
            : (rd.completed_tracks > 0 ? "Sin registro" : "Pendiente");
        cell(r, f, 5, "AccurateRip", ar_val, rd.accuraterip_label);
        cell(r, f, 6, "VPS", rd.server_label.empty() ? "Sin datos" : rd.server_label, "");
        cell(r, f, 7, "Buffer óptico", std::to_string(std::clamp(p.buffer_fill_pct, 0, 100)) + " %", "de la lectura");
        text(r, f.small, rd.rip_error.empty() ? "Destino" : "Error", UI_INK, 32, 420);
        text(r, f.body, rd.rip_error.empty() ? rd.dest_dir : rd.rip_error, UI_INK, 32, 442, 736);
        return;
    }

    // Izquierda: progreso de la copia y reproducción
    fill(r, 0, 0, 480, 480, dark);
    SDL_Rect art{32, 32, 112, 112};
    if (cover) SDL_RenderCopy(r, cover, nullptr, &art); else fill(r, art.x, art.y, art.w, art.h, g_theme_cur.bg_mid);
    text(r, f.title, p.album_title.empty() ? "CD de audio" : p.album_title, UI_WHITE, 164, 56, 290);
    text(r, f.head, p.album_artist, UI_WHITE, 164, 96, 290);
    int w = text(r, f.huge, std::to_string(pct) + " %", UI_WHITE, 32, 164);
    std::string eta = rd.active && rd.eta_seconds >= 0 ? "Quedan unos " + std::to_string(std::max(1, (rd.eta_seconds + 59) / 60)) + " min" : "";
    text(r, f.head, eta, UI_WHITE, 48 + w, 206, std::max(10, 416 - w));
    if (total > 0) {
        for (int i = 0; i < total; i++) {
            int x0 = 32 + i * 420 / total, x1 = 32 + (i + 1) * 420 / total;
            SDL_Color c = lerp_color(dark, UI_WHITE, 0.2f);
            if (i < rd.completed_tracks) c = acc;
            else if (rd.active && i + 1 == rd.rip_track) c = lerp_color(acc, UI_WHITE, 0.4f);
            fill(r, x0, 252, std::max(2, x1 - x0 - 4), 12, c);
        }
    }
    const int cur = p.current_track;
    const bool playing = p.state == "playing";
    const bool locked = rd.active;
    text(r, f.small, "Sonando · pista " + std::to_string(cur) + (locked ? " · bloqueo ripeo" : ""), UI_WHITE, 32, 322, 416);
    std::string cur_title;
    for (const auto& ti : p.tracks) {
        if (ti.track_num == cur) {
            cur_title = ti.title;
            break;
        }
    }
    if (cur_title.empty() && cur >= 1 && cur <= (int)p.tracks.size()) cur_title = p.tracks[cur - 1].title;
    if (!cur_title.empty()) text(r, f.title, cur_title, UI_WHITE, 32, 342, 416);
    fill(r, 0, 399, 480, 1, lerp_color(dark, UI_WHITE, 0.25f));
    fill(r, 138, 400, 194, 80, (g_pressed_act == A_PLAY && now < g_pressed_until) ? lerp_color(acc, UI_WHITE, 0.25f) : acc);
    SDL_Color nav_fg = locked ? lerp_color(dark, UI_WHITE, 0.25f) : UI_WHITE;
    draw_icon_prev(r, 69, 440, 24, nav_fg);
    if (playing) draw_icon_pause(r, 235, 440, 24, UI_WHITE); else draw_icon_play(r, 237, 440, 24, UI_WHITE);
    draw_icon_next(r, 411, 440, 24, nav_fg);
    if (!locked) g_hits.push_back({{0, 400, 138, 80}, A_PREV, 0});
    g_hits.push_back({{138, 400, 194, 80}, A_PLAY, 0});
    if (!locked) g_hits.push_back({{332, 400, 148, 80}, A_NEXT, 0});

    // Derecha: estado de cada pista
    header(r, f, 480, state, "Pista " + std::to_string(rd.rip_track) + " de " + std::to_string(total) + " · FLAC");
    int first = std::max(0, std::min(rd.rip_track - 3, total - 5));
    for (int i = first; i < std::min(total, first + 5); i++) {
        int y = 88 + (i - first) * 48;
        int track_num = (i < (int)p.tracks.size()) ? p.tracks[i].track_num : (i + 1);
        std::string st = i < (int)rd.track_states.size() ? rd.track_states[i] : "";
        bool active = st == "active" || (rd.active && track_num == rd.rip_track);
        SDL_Color fg = active ? UI_WHITE : UI_INK;
        if (active) {
            fill(r, 480, y, 320, 48, dark);
            fill(r, 480, y, (int)(320 * std::clamp(rd.track_pct, 0.0, 100.0) / 100.0), 48, acc);
        } else fill(r, 480, y + 47, 320, 1, UI_LINE);
        text(r, f.body, std::to_string(track_num), fg, 496, y + 14);
        bool is_cur = (track_num == cur);
        if (is_cur) draw_icon_play(r, 534, y + 24, 12, fg);
        std::string title = i < (int)p.tracks.size() ? p.tracks[i].title : "Pista " + std::to_string(track_num);
        text(r, f.body, title, fg, is_cur ? 548 : 528, y + 14, is_cur ? 176 : 196);
        std::string mark = active ? std::to_string((int)rd.track_pct) + " %" : st == "error" ? "Error"
                         : st == "verified" ? "AR OK"
                         : st == "mismatch" ? "AR !"
                         : (st == "done" || i < rd.completed_tracks) ? "Lista" : "";
        text(r, f.body, mark, fg, 784, y + 14, 0, true);
        if (!locked) g_hits.push_back({{480, y, 320, 48}, A_TRACK, track_num});
    }
    text(r, f.body, rd.rip_error.empty() ? "Desliza hacia arriba: detalles" : rd.rip_error, UI_INK, 496, 364, 288);
    g_hits.push_back({{480, 340, 320, 72}, A_RIP_DETAILS, 0});

    if (rd.active) {
        bool confirm = now < g_rip_cancel_confirm_until;
        button(r, f.body, {480, 416, 160, 64}, confirm ? "¿Confirmar?" : "Cancelar", A_RIP_CANCEL,
               confirm ? acc : UI_PAPER, confirm ? UI_WHITE : UI_INK, now);
    } else {
        button(r, f.body, {480, 416, 160, 64}, "Cerrar", A_RIP_DISMISS, UI_PAPER, UI_INK, now);
    }
    button(r, f.body, {640, 416, 160, 64}, "Volver al CD", A_GO_PLAYER, UI_PAPER, UI_INK, now);
    fill(r, 640, 416, 1, 64, UI_LINE);
}

static void draw_rip_modal(SDL_Renderer* r, const UiFonts& f, const PlayerData& p,
                           RipModal modal, Uint32 now) {
    if (modal == RIP_MODAL_NONE) return;
    g_hits.clear();

    // Scrim backdrop over active player frame
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    fill(r, 0, 0, 800, 480, {0x0E, 0x10, 0x15, 200});
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);

    const SDL_Color acc = g_theme_cur.accent;
    const SDL_Color muted = lerp_color(UI_INK, UI_PAPER, 0.35f);

    if (modal == RIP_MODAL_ASK_COPY) {
        SDL_Rect card{110, 104, 580, 272};
        fill(r, card.x, card.y, card.w, card.h, UI_PAPER);
        fill(r, card.x, card.y, card.w, 6, acc);

        text(r, f.title, "¿Desea copiar el disco?", UI_INK, card.x + 32, card.y + 34, 516);
        std::string alb = p.album_title.empty() ? "Álbum desconocido" : p.album_title;
        std::string art = p.album_artist.empty() ? "Artista desconocido" : p.album_artist;
        std::string sub = alb + " · " + art + " · " + std::to_string((int)p.tracks.size()) + " pistas";
        text(r, f.head, sub, muted, card.x + 32, card.y + 86, 516);
        text(r, f.body, "FLAC bit-perfect en /srv/data500gb/CDRIP", UI_INK, card.x + 32, card.y + 132, 516);
        text(r, f.small, "El disco empezará desde la pista 1 al confirmar los metadatos.", muted, card.x + 32, card.y + 162, 516);

        fill(r, card.x, card.y + 208, card.w, 1, UI_LINE);
        button(r, f.head, {card.x, card.y + 208, 290, 64}, "NO", A_MODAL_NO, UI_PAPER, UI_INK, now);
        button(r, f.head, {card.x + 290, card.y + 208, 290, 64}, "SÍ", A_MODAL_YES, acc, UI_WHITE, now);
        fill(r, card.x + 290, card.y + 208, 1, 64, UI_LINE);
    } else if (modal == RIP_MODAL_ASK_META) {
        SDL_Rect card{70, 56, 660, 368};
        fill(r, card.x, card.y, card.w, card.h, UI_PAPER);
        fill(r, card.x, card.y, card.w, 6, acc);

        text(r, f.title, "¿Quieres mantener estos metadatos?", UI_INK, card.x + 32, card.y + 28, 596);

        auto mrow = [&](int y, const std::string& k, const std::string& v) {
            fill(r, card.x + 32, y + 42, card.w - 64, 1, UI_LINE);
            text(r, f.small, k, muted, card.x + 32, y + 12, 130);
            text(r, f.body, v.empty() ? "Sin definir" : v, UI_INK, card.x + 168, y + 10, 460);
        };

        std::string yg;
        if (!p.rip.album_year.empty() && !p.rip.album_genre.empty()) yg = p.rip.album_year + " · " + p.rip.album_genre;
        else if (!p.rip.album_year.empty()) yg = p.rip.album_year;
        else if (!p.rip.album_genre.empty()) yg = p.rip.album_genre;
        else yg = "Sin definir (editable en web)";

        std::string tr_summary = std::to_string((int)p.tracks.size()) + " pistas";
        if (!p.tracks.empty()) {
            tr_summary += " · " + std::to_string(p.tracks[0].track_num) + ". " + p.tracks[0].title;
            if (p.tracks.size() > 1) tr_summary += ", " + std::to_string(p.tracks[1].track_num) + ". " + p.tracks[1].title;
            if (p.tracks.size() > 2) tr_summary += "…";
        }

        std::string alb_row = p.album_title.empty() ? "Sin definir" : p.album_title;
        if (p.rip.disc_number > 0) {
            alb_row += " · CD " + std::to_string(p.rip.disc_number);
            if (p.rip.disc_total > 0) alb_row += "/" + std::to_string(p.rip.disc_total);
        }
        mrow(card.y + 84,  "Álbum",        alb_row);
        mrow(card.y + 132, "Artista",      p.album_artist);
        mrow(card.y + 180, "Año / Género", yg);
        mrow(card.y + 228, "Pistas",       tr_summary);

        fill(r, card.x, card.y + 304, card.w, 1, UI_LINE);
        button(r, f.head, {card.x, card.y + 304, 330, 64}, "NO · Editar en web", A_MODAL_EDIT_WEB, UI_PAPER, UI_INK, now);
        button(r, f.head, {card.x + 330, card.y + 304, 330, 64}, "SÍ · Empezar", A_MODAL_START_RIP, acc, UI_WHITE, now);
        fill(r, card.x + 330, card.y + 304, 1, 64, UI_LINE);
    } else if (modal == RIP_MODAL_WEB_URL) {
        SDL_Rect card{70, 72, 660, 336};
        fill(r, card.x, card.y, card.w, card.h, UI_PAPER);
        fill(r, card.x, card.y, card.w, 6, acc);

        text(r, f.title, "Editar metadatos del disco", UI_INK, card.x + 32, card.y + 28, 596);
        text(r, f.body, "Abre esta URL desde tu móvil o PC:", muted, card.x + 32, card.y + 74, 596);

        std::string url = p.rip.editor_url.empty() ? "http://192.168.0.212:8000/rip.html" : p.rip.editor_url;
        fill(r, card.x + 32, card.y + 110, card.w - 64, 64, UI_INK);
        int uw = measure_utf8(f.head, url);
        if (uw <= card.w - 92) {
            text(r, f.head, url, UI_WHITE, card.x + card.w / 2, card.y + 130, card.w - 84, false, true);
        } else {
            text(r, f.body, url, UI_WHITE, card.x + card.w / 2, card.y + 132, card.w - 84, false, true);
        }

        text(r, f.small, "Portada (jpg/webp/png) · Pistas · Artista, género, año · Búsqueda API", UI_INK, card.x + 32, card.y + 194, 596);
        text(r, f.small, "Al pulsar 'Guardar y empezar ripeo' en la web, arrancará solo.", muted, card.x + 32, card.y + 224, 596);

        fill(r, card.x, card.y + 272, card.w, 1, UI_LINE);
        button(r, f.head, {card.x, card.y + 272, 330, 64}, "Cancelar", A_MODAL_NO, UI_PAPER, UI_INK, now);
        button(r, f.head, {card.x + 330, card.y + 272, 330, 64}, "Empezar ya", A_MODAL_START_RIP, acc, UI_WHITE, now);
        fill(r, card.x + 330, card.y + 272, 1, 64, UI_LINE);
    }
}

static std::string tr_editor_url_from(const PlayerData& p) {
    if (!g_tr_edit.editor_url.empty()) return g_tr_edit.editor_url;
    if (!p.rip.editor_url.empty()) {
        std::string u = p.rip.editor_url;
        size_t pos = u.rfind("/rip.html");
        if (pos != std::string::npos) {
            u.replace(pos, 9, "/tr.html");
            return u;
        }
    }
    return "http://192.168.0.212:8000/tr.html";
}

static void draw_tr_modal(SDL_Renderer* r, const UiFonts& f, const PlayerData& p, Uint32 now) {
    if (g_tr_modal == TR_MODAL_NONE) return;
    g_hits.clear();

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    fill(r, 0, 0, 800, 480, {0x0E, 0x10, 0x15, 200});
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);

    const SDL_Color acc = g_theme_cur.accent;
    const SDL_Color muted = lerp_color(UI_INK, UI_PAPER, 0.35f);
    SDL_Rect card{60, 44, 680, 392};
    fill(r, card.x, card.y, card.w, card.h, UI_PAPER);
    fill(r, card.x, card.y, card.w, 6, acc);

    text(r, f.title, "Editar traducción", UI_INK, card.x + 32, card.y + 22, 616);
    fill(r, card.x + 32, card.y + 68, card.w - 64, 1, UI_LINE);

    text(r, f.small, "Verso original", muted, card.x + 32, card.y + 80, 616);
    text(r, f.head, g_tr_edit.line_text.empty() ? "—" : g_tr_edit.line_text, UI_INK, card.x + 32, card.y + 100, 616);
    if (!g_tr_edit.romaji.empty()) {
        text(r, f.small, g_tr_edit.romaji, muted, card.x + 32, card.y + 128, 616);
    }
    fill(r, card.x + 32, card.y + 154, card.w - 64, 1, UI_LINE);

    text(r, f.small, "Traducción actual", muted, card.x + 32, card.y + 164, 616);
    bool has_tr = !g_tr_edit.current_translation.empty();
    if (!has_tr) {
        text(r, f.body, "Sin traducción", muted, card.x + 32, card.y + 186, 616);
    } else {
        std::vector<WrappedLine> tr_lines;
        int tr_h = 20;
        wrap_utf8_lines(f.body, g_tr_edit.current_translation, 616, tr_lines, &tr_h);
        int step = std::max(20, tr_h + 2);
        if (tr_lines.size() <= 1) {
            text(r, f.body, g_tr_edit.current_translation, UI_INK, card.x + 32, card.y + 186, 616);
        } else {
            text(r, f.body, tr_lines[0].text, UI_INK, card.x + 32, card.y + 182, 616);
            std::string rest = g_tr_edit.current_translation.substr(tr_lines[0].byte_end);
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.erase(rest.begin());
            text(r, f.body, rest, UI_INK, card.x + 32, card.y + 182 + step, 616);
        }
    }

    std::string url = tr_editor_url_from(p);
    fill(r, card.x + 32, card.y + 236, card.w - 64, 54, UI_INK);
    int uw = measure_utf8(f.head, url);
    if (uw <= card.w - 92) {
        text(r, f.head, url, UI_WHITE, card.x + card.w / 2, card.y + 252, card.w - 84, false, true);
    } else {
        text(r, f.body, url, UI_WHITE, card.x + card.w / 2, card.y + 254, card.w - 84, false, true);
    }
    text(r, f.small, "Abre esta dirección para escribir tu traducción", muted,
         card.x + card.w / 2, card.y + 299, 616, false, true);

    int by = card.y + 328;
    fill(r, card.x, by, card.w, 1, UI_LINE);
    button(r, f.head, {card.x, by, 226, 64}, "Cerrar", A_TR_CLOSE, UI_PAPER, UI_INK, now);
    button(r, f.head, {card.x + 226, by, 227, 64}, "Quitar",
           has_tr ? A_TR_CLEAR : A_NONE, UI_PAPER, has_tr ? UI_INK : UI_LINE, now);
    button(r, f.head, {card.x + 453, by, 227, 64}, "Retraducir", A_TR_RETRANSLATE, acc, UI_WHITE, now);
    fill(r, card.x + 226, by, 1, 64, UI_LINE);
    fill(r, card.x + 453, by, 1, 64, UI_LINE);
}

// --- HEADLESS PREVIEW COVER & MOCK DATA ---
static SDL_Surface* create_synthetic_preview_cover() {
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, 480, 480, 32, SDL_PIXELFORMAT_RGBA32);
    if (!surf) return nullptr;
    Uint8* px = static_cast<Uint8*>(surf->pixels);
    for (int y = 0; y < 480; y++) {
        float ty = y / 479.0f;
        // City-pop coastal gradient: deep ocean teal -> sunlit turquoise -> warm coral horizon
        SDL_Color top{0x0D, 0x3B, 0x4E, 255};
        SDL_Color mid{0x1B, 0x8A, 0x9E, 255};
        SDL_Color bot{0xF2, 0x8C, 0x5E, 255};
        SDL_Color row_c = (ty < 0.62f)
            ? lerp_color(top, mid, ty / 0.62f)
            : lerp_color(mid, bot, (ty - 0.62f) / 0.38f);
        for (int x = 0; x < 480; x++) {
            float dx = (x - 240.0f) / 145.0f;
            float dy = (y - 255.0f) / 145.0f;
            float d2 = dx * dx + dy * dy;
            SDL_Color c = row_c;
            if (d2 < 1.0f && y < 328) {
                float st = std::clamp((y - 110.0f) / 218.0f, 0.0f, 1.0f);
                c = lerp_color({0xFF, 0xE6, 0x9E, 255}, {0xFF, 0x6F, 0x59, 255}, st);
                // Retro horizontal sun stripes
                if (y > 235 && ((y / 14) % 2 == 0)) c = row_c;
            }
            if (y >= 328) {
                float sea_t = (y - 328.0f) / 152.0f;
                c = lerp_color({0x10, 0x6A, 0x7B, 255}, {0x09, 0x26, 0x33, 255}, sea_t);
                float wave = std::sin(x * 0.045f + y * 0.12f);
                if (std::fabs(x - 240.0f) < (95.0f - sea_t * 35.0f) && wave > 0.35f) {
                    c = lerp_color(c, {0xFF, 0xB8, 0x78, 255}, 0.55f);
                }
            }
            Uint8* p = px + y * surf->pitch + x * 4;
            p[0] = c.r;
            p[1] = c.g;
            p[2] = c.b;
            p[3] = 255;
        }
    }
    return surf;
}

static SDL_Surface* create_synthetic_light_cover() {
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, 480, 480, 32, SDL_PIXELFORMAT_RGBA32);
    if (!surf) return nullptr;
    Uint8* px = static_cast<Uint8*>(surf->pixels);
    for (int y = 0; y < 480; y++) {
        float ty = y / 479.0f;
        SDL_Color row_c = lerp_color({0xF7, 0xF4, 0xD8, 255}, {0xFF, 0xFD, 0xF0, 255}, ty);
        if (y >= 300 && y < 340) {
            row_c = lerp_color(row_c, {0xF3, 0xD5, 0x9B, 255}, 0.55f);
        }
        for (int x = 0; x < 480; x++) {
            Uint8* p = px + y * surf->pitch + x * 4;
            p[0] = row_c.r;
            p[1] = row_c.g;
            p[2] = row_c.b;
            p[3] = 255;
        }
    }
    return surf;
}

enum PreviewKind {
    PREVIEW_RIP = 0,
    PREVIEW_RIP_DETAILS = 1,
    PREVIEW_CD_RIP = 2,
    PREVIEW_LYRICS_ROMAJI = 3,
    PREVIEW_RIP_MODAL1 = 4,
    PREVIEW_RIP_MODAL2 = 5,
    PREVIEW_RIP_MODAL3 = 6,
    PREVIEW_LYRICS_ES = 7,
    PREVIEW_LYRICS_LINE = 8,
    PREVIEW_TR_MODAL = 9
};

struct PreviewOpts {
    bool no_cover = false;
    bool light_cover = false;
    bool long_title = false;
};

static void load_preview_romaji_lyrics(Uint32 fake_now, bool with_es = false, bool word_synced = true) {
    g_lyrics_cache.lines.clear();
    g_wrapped_lyrics.clear();
    g_lyrics_cache.loading = false;
    g_lyrics_cache.plain = false;
    g_lyrics_cache.word_synced = word_synced;
    g_lyrics_cache.tr_loading = false;
    g_lyrics_cache.tr_ready = with_es;
    g_lyrics_cache.last_check = fake_now;
    g_active_metrics.line_idx = -1;
    g_lyric_last_cur = -1;
    g_lyric_scroll_px = 0.0f;

    auto push_ws = [with_es, word_synced](double t0, double t1, const std::string& full, const std::string& rom,
                                          const std::string& tr,
                                          const std::vector<std::pair<double, std::string>>& parts) {
        LyricLine ln;
        ln.start_t = t0;
        ln.end_t = t1;
        ln.full_text = full;
        ln.romaji = rom;
        if (with_es) ln.translation = tr;
        if (word_synced) {
            size_t off = 0;
            for (size_t i = 0; i < parts.size(); i++) {
                LyricSeg sg;
                sg.start_t = parts[i].first;
                sg.end_t = (i + 1 < parts.size()) ? parts[i + 1].first : t1;
                sg.byte_start = off;
                sg.text = parts[i].second;
                off += sg.text.size();
                sg.byte_end = off;
                ln.segs.push_back(std::move(sg));
            }
        }
        g_lyrics_cache.lines.push_back(std::move(ln));
    };

    push_ws(10.0, 14.0, "I Can't Stop The Loneliness", "", "No puedo detener la soledad", {});
    push_ws(14.5, 19.0, "悲しみがとまらない", "kanashimi ga tomara nai", "La tristeza no se detiene", {
        {14.5, "悲しみが"}, {16.2, "とまらない"}
    });
    push_ws(19.5, 24.5, "都会はきらめく passion fruit", "tokai wa kirameku passion fruit", "La ciudad brilla como fruta de la pasión", {
        {19.5, "都会は"}, {21.0, "きらめく "}, {22.6, "passion fruit"}
    });
    push_ws(25.0, 29.0, "君は優しい人だから", "kimi wa yasashii hito dakara", "Porque eres una persona amable", {});
    push_ws(29.5, 34.0, "Good-bye, summer days", "", "Adiós, días de verano", {});
    g_wrapped_lyrics.assign(g_lyrics_cache.lines.size(), WrappedLyricEntry{});
}

static int render_preview_bmp(const char* out_path, PreviewKind kind, const UiFonts& ui_fonts,
                              const PreviewOpts& opts) {
    SDL_Surface* canvas = SDL_CreateRGBSurfaceWithFormat(0, 800, 480, 32, SDL_PIXELFORMAT_RGBA32);
    if (!canvas) {
        std::cerr << "[Preview] Failed to create 800x480 canvas: " << SDL_GetError() << std::endl;
        return 1;
    }
    SDL_Renderer* sr = SDL_CreateSoftwareRenderer(canvas);
    if (!sr) {
        std::cerr << "[Preview] Failed to create software renderer: " << SDL_GetError() << std::endl;
        SDL_FreeSurface(canvas);
        return 1;
    }

    SDL_Surface* cov_surf = opts.no_cover ? nullptr
                          : opts.light_cover ? create_synthetic_light_cover()
                                             : create_synthetic_preview_cover();
    SDL_Texture* cov_tex = nullptr;
    if (cov_surf) {
        g_theme_cur = extract_palette_from_surface(cov_surf, make_palette_cd_default());
        g_theme_target = g_theme_cur;
        cov_tex = SDL_CreateTextureFromSurface(sr, cov_surf);
        SDL_FreeSurface(cov_surf);
    } else {
        g_theme_cur = make_palette_cd_default();
        g_theme_target = g_theme_cur;
    }

    PlayerData p;
    p.state = "playing";
    p.current_track = 4;
    p.elapsed_time = 152.0;
    p.track_duration = 246.0;
    p.album_title = "Timely!!";
    p.album_artist = "Anri";
    p.track_title = "A HOPE FROM SAD STREET";
    p.buffer_fill_pct = 78;
    p.bit_perfect = true;
    p.tracks = {
        {1, 232.0, "CAT'S EYE", "Anri"},
        {2, 246.0, "WINDY SUMMER", "Anri"},
        {3, 272.0, "STAY BY ME", "Anri"},
        {4, 246.0, "A HOPE FROM SAD STREET", "Anri"},
        {5, 259.0, "YOU ARE NOT ALONE", "Anri"},
        {6, 263.0, "悲しみがとまらない", "Anri"},
        {7, 248.0, "SHYNESS BOY", "Anri"},
        {8, 253.0, "LOST LOVE IN THE RAIN", "Anri"},
        {9, 255.0, "DRIVING MY LOVE", "Anri"},
        {10, 268.0, "GOOD-NIGHT FOR YOU", "Anri"},
        {11, 241.0, "REMEMBER SUMMER DAYS", "Anri"},
    };
    p.rip.active = true;
    p.rip.rip_status = "ripping";
    p.rip.rip_stage = "Streaming PCM -> VPS FLAC -8 · verificando MD5";
    p.rip.rip_track = 4;
    p.rip.rip_track_title = "A HOPE FROM SAD STREET";
    p.rip.track_pct = 62.0;
    p.rip.disc_pct = 36.0;
    p.rip.completed_tracks = 3;
    p.rip.total_tracks = 11;
    p.rip.speed_x = 2.0;
    p.rip.bitrate_mbps = 2.82;
    p.rip.eta_seconds = 862;
    p.rip.bytes_written = 98775859ULL;
    p.rip.est_total_bytes = 272629760ULL;
    p.rip.nfs_free_gb = 313.0;
    p.rip.dest_dir = "/srv/data500gb/CDRIP/Anri/Timely!!";
    p.rip.server_label = "192.168.0.205 · 12 ms";
    p.rip.format_label = "FLAC -8 · 16b/44.1k";
    p.rip.integrity_label = "SHA-256 + MD5 OK";
    p.rip.accuraterip_ok = 3;
    p.rip.accuraterip_checked = 3;
    p.rip.accuraterip_label = "3/3 verificadas";
    p.rip.track_states = {
        "verified", "verified", "verified", "active",
        "pending", "pending", "pending", "pending",
        "pending", "pending", "pending"
    };
    p.rip.editor_url = "http://192.168.0.212:8000/rip.html";
    p.rip.album_year = "1983";
    p.rip.album_genre = "City Pop";

    if (opts.long_title) {
        p.album_title = "Timely!! — Edición Especial de Coleccionista Remasterizada 1983";
        p.track_title = "悲しみがとまらない — Edición Especial Remasterizada (Live at Budokan 1983)";
    }

    Uint32 fake_now = 1234;
    if (kind == PREVIEW_RIP) {
        g_rip_details = false;
        draw_rip(sr, ui_fonts, p, cov_tex, fake_now);
    } else if (kind == PREVIEW_RIP_DETAILS) {
        g_rip_details = true;
        draw_rip(sr, ui_fonts, p, cov_tex, fake_now);
        g_rip_details = false;
    } else if (kind == PREVIEW_LYRICS_ROMAJI || kind == PREVIEW_LYRICS_ES || kind == PREVIEW_LYRICS_LINE) {
        p.current_track = 6;
        p.track_title = opts.long_title
            ? "悲しみがとまらない — Edición Especial Remasterizada (Live at Budokan 1983)"
            : "悲しみがとまらない";
        p.track_duration = 263.0;
        p.rip.active = false;
        p.rip.rip_status = "idle";
        g_show_translation = (kind == PREVIEW_LYRICS_ES);
        bool ws = (kind != PREVIEW_LYRICS_LINE);
        double demo_t = (kind == PREVIEW_LYRICS_LINE) ? 19.6 : 21.8;
        load_preview_romaji_lyrics(fake_now, g_show_translation, ws);
        draw_player(sr, ui_fonts, p, V_CD_LYRICS, cov_tex, nullptr, demo_t, fake_now, 0.016f);
        g_show_translation = false;
    } else if (kind == PREVIEW_TR_MODAL) {
        p.current_track = 6;
        p.track_title = opts.long_title
            ? "悲しみがとまらない — Edición Especial Remasterizada (Live at Budokan 1983)"
            : "悲しみがとまらない";
        p.track_duration = 263.0;
        p.rip.active = false;
        p.rip.rip_status = "idle";
        g_show_translation = true;
        load_preview_romaji_lyrics(fake_now, true, true);
        draw_player(sr, ui_fonts, p, V_CD_LYRICS, cov_tex, nullptr, 21.8, fake_now, 0.016f);
        g_tr_edit = TrEditState{};
        g_tr_edit.line_index = 2;
        if (opts.long_title) {
            g_tr_edit.line_text = "都会はきらめく passion fruit — とても長い日本語の歌詞テスト行です";
            g_tr_edit.romaji = "tokai wa kirameku passion fruit — totemo nagai nihongo no kashi tesuto gyou desu";
            g_tr_edit.current_translation = "La ciudad brilla como fruta de la pasión en una noche de verano interminable que nunca parece acabar cuando caminamos junto al mar";
        } else {
            g_tr_edit.line_text = "都会はきらめく passion fruit";
            g_tr_edit.romaji = "tokai wa kirameku passion fruit";
            g_tr_edit.current_translation = "La ciudad brilla como fruta de la pasión";
        }
        g_tr_edit.editor_url = "http://192.168.0.212:8000/tr.html";
        g_tr_modal = TR_MODAL_EDIT;
        draw_tr_modal(sr, ui_fonts, p, fake_now);
        g_tr_modal = TR_MODAL_NONE;
        g_show_translation = false;
    } else if (kind == PREVIEW_RIP_MODAL1 || kind == PREVIEW_RIP_MODAL2 || kind == PREVIEW_RIP_MODAL3) {
        p.rip.active = false;
        p.rip.rip_status = "idle";
        if (kind == PREVIEW_RIP_MODAL2) {
            p.rip.disc_number = 2;
            p.rip.disc_total = 2;
        }
        draw_player(sr, ui_fonts, p, V_CD, cov_tex, nullptr, 152.0, fake_now, 0.016f);
        RipModal m = (kind == PREVIEW_RIP_MODAL1) ? RIP_MODAL_ASK_COPY
                   : (kind == PREVIEW_RIP_MODAL2) ? RIP_MODAL_ASK_META
                                                  : RIP_MODAL_WEB_URL;
        draw_rip_modal(sr, ui_fonts, p, m, fake_now);
    } else {
        draw_player(sr, ui_fonts, p, V_CD, cov_tex, nullptr, 152.0, fake_now, 0.016f);
    }
    SDL_RenderPresent(sr);

    int save_rc = SDL_SaveBMP(canvas, out_path);
    if (save_rc != 0) {
        std::cerr << "[Preview] SDL_SaveBMP failed: " << SDL_GetError() << std::endl;
    }

    clear_text_cache();
    if (g_grad_tex) { SDL_DestroyTexture(g_grad_tex); g_grad_tex = nullptr; g_grad_valid = false; }
    if (cov_tex) SDL_DestroyTexture(cov_tex);
    SDL_DestroyRenderer(sr);
    SDL_FreeSurface(canvas);
    return (save_rc == 0) ? 0 : 1;
}

int main(int argc, char* argv[]) {
    std::signal(SIGTERM, handle_stop_signal);
    std::signal(SIGINT, handle_stop_signal);

    std::string preview_out;
    bool preview_mode = false;
    PreviewKind preview_kind = PREVIEW_RIP;
    PreviewOpts preview_opts;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--preview-rip" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_RIP;
            preview_out = argv[++i];
        } else if (arg == "--preview-rip-details" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_RIP_DETAILS;
            preview_out = argv[++i];
        } else if (arg == "--preview-cd-rip" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_CD_RIP;
            preview_out = argv[++i];
        } else if (arg == "--preview-lyrics-romaji" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_LYRICS_ROMAJI;
            preview_out = argv[++i];
        } else if (arg == "--preview-lyrics-es" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_LYRICS_ES;
            preview_out = argv[++i];
        } else if (arg == "--preview-lyrics-line" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_LYRICS_LINE;
            preview_out = argv[++i];
        } else if (arg == "--preview-no-cover") {
            preview_opts.no_cover = true;
        } else if (arg == "--preview-light-cover") {
            preview_opts.light_cover = true;
        } else if (arg == "--preview-long-title") {
            preview_opts.long_title = true;
        } else if (arg == "--preview-rip-modal1" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_RIP_MODAL1;
            preview_out = argv[++i];
        } else if (arg == "--preview-rip-modal2" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_RIP_MODAL2;
            preview_out = argv[++i];
        } else if (arg == "--preview-rip-modal3" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_RIP_MODAL3;
            preview_out = argv[++i];
        } else if (arg == "--preview-tr-modal" && i + 1 < argc) {
            preview_mode = true;
            preview_kind = PREVIEW_TR_MODAL;
            preview_out = argv[++i];
        }
    }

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
    int img_flags = IMG_INIT_JPG | IMG_INIT_PNG;
    if ((IMG_Init(img_flags) & img_flags) != img_flags) {
        std::cerr << "[Cover] IMG_Init warning: " << IMG_GetError() << std::endl;
    }

    std::vector<std::string> font_paths = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf",
        "/usr/share/fonts/truetype/droid/DroidSans-Bold.ttf"
    };
    std::string medium_font_path;
    std::string bold_font_path;
    for (const auto& p : font_paths) {
        FILE* f = fopen(p.c_str(), "rb");
        if (f) {
            fclose(f);
            bold_font_path = p;
            break;
        }
    }

    {
        char* base = SDL_GetBasePath();
        std::string dir = std::string(base ? base : "./") + "fonts/";
        if (base) SDL_free(base);
        medium_font_path = bold_font_path;
        if (std::ifstream(dir + "Archivo_500Medium.ttf")) medium_font_path = dir + "Archivo_500Medium.ttf";
        if (std::ifstream(dir + "Archivo_800ExtraBold.ttf")) bold_font_path = dir + "Archivo_800ExtraBold.ttf";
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
        const std::string& main_path = bold_fallback ? bold_font_path : medium_font_path;
        if (!main_path.empty()) fp.main = TTF_OpenFont(main_path.c_str(), pts);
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
    FontPair font_small = open_font_pair(13, false);
    FontPair font_big = open_font_pair(44, true);
    FontPair font_huge = open_font_pair(60, true);
    UiFonts ui_fonts{font_big, font_title, font_header, font_album, font_small, font_huge};

    const int ly_act_sz[LYRIC_SCALE_COUNT]    = {18, 22, 26, 31, 36};
    const int ly_dim_sz[LYRIC_SCALE_COUNT]    = {14, 16, 19, 22, 25};
    const int ly_rom_sz[LYRIC_SCALE_COUNT]    = {11, 12, 13, 15, 17};
    const int ly_rom_lg_sz[LYRIC_SCALE_COUNT] = {14, 16, 17, 19, 22};
    const int ly_tr_sz[LYRIC_SCALE_COUNT]     = {13, 14, 15, 17, 19};
    for (int i = 0; i < LYRIC_SCALE_COUNT; i++) {
        g_lyric_fonts[i].act    = open_font_pair(ly_act_sz[i], true);
        g_lyric_fonts[i].dim    = open_font_pair(ly_dim_sz[i], true);
        g_lyric_fonts[i].rom    = open_font_pair(ly_rom_sz[i], false);
        g_lyric_fonts[i].rom_lg = open_font_pair(ly_rom_lg_sz[i], false);
        g_lyric_fonts[i].tr     = open_font_pair(ly_tr_sz[i], false);
    }

    auto close_font_pair = [](FontPair& fp) {
        if (fp.main) { TTF_CloseFont(fp.main); fp.main = nullptr; }
        if (fp.cjk) { TTF_CloseFont(fp.cjk); fp.cjk = nullptr; }
    };
    auto close_all_lyric_fonts = [&]() {
        for (int i = 0; i < LYRIC_SCALE_COUNT; i++) {
            close_font_pair(g_lyric_fonts[i].act);
            close_font_pair(g_lyric_fonts[i].dim);
            close_font_pair(g_lyric_fonts[i].rom);
            close_font_pair(g_lyric_fonts[i].rom_lg);
            close_font_pair(g_lyric_fonts[i].tr);
        }
    };

    if (preview_mode) {
        int rc = render_preview_bmp(preview_out.c_str(), preview_kind, ui_fonts, preview_opts);
        close_all_lyric_fonts();
        close_font_pair(font_title);
        close_font_pair(font_header);
        close_font_pair(font_album);
        close_font_pair(font_small);
        close_font_pair(font_big);
        close_font_pair(font_huge);
        TTF_Quit();
        IMG_Quit();
        SDL_Quit();
        return rc;
    }

    constexpr int screen_w = 800;
    constexpr int screen_h = 480;
    SDL_DisplayMode cur_dm{};
    bool has_cur_dm = (SDL_GetCurrentDisplayMode(0, &cur_dm) == 0 && cur_dm.w > 0 && cur_dm.h > 0);
    SDL_DisplayMode target_mode{};
    bool found_exact_mode = false;
    int num_modes = SDL_GetNumDisplayModes(0);
    for (int i = 0; i < num_modes; i++) {
        SDL_DisplayMode cand{};
        if (SDL_GetDisplayMode(0, i, &cand) == 0 && cand.w == screen_w && cand.h == screen_h) {
            if (!found_exact_mode || cand.refresh_rate > target_mode.refresh_rate) {
                target_mode = cand;
                found_exact_mode = true;
            }
        }
    }
    std::cerr << "[Display] Initial mode: "
              << (has_cur_dm ? cur_dm.w : 0) << "x" << (has_cur_dm ? cur_dm.h : 0)
              << "@" << (has_cur_dm ? cur_dm.refresh_rate : 0) << "Hz"
              << " | modes=" << num_modes
              << " | found_800x480=" << (found_exact_mode ? 1 : 0)
              << std::endl;

    int win_w = found_exact_mode ? screen_w : (has_cur_dm ? cur_dm.w : screen_w);
    int win_h = found_exact_mode ? screen_h : (has_cur_dm ? cur_dm.h : screen_h);

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);

    SDL_Window* window = SDL_CreateWindow(
        "RPi CD Player Panel",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        win_w, win_h,
        SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN | SDL_WINDOW_OPENGL
    );
    if (!window) {
        window = SDL_CreateWindow(
            "RPi CD Player Panel",
            SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
            win_w, win_h,
            SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN
        );
    }
    if (!window) {
        window = SDL_CreateWindow("RPi CD Player Panel", 0, 0, win_w, win_h, SDL_WINDOW_SHOWN);
    }

    if (window && found_exact_mode) {
        if (SDL_SetWindowDisplayMode(window, &target_mode) != 0) {
            std::cerr << "[Display] SDL_SetWindowDisplayMode warning: " << SDL_GetError() << std::endl;
        }
        SDL_DisplayMode active_dm{};
        if (SDL_GetCurrentDisplayMode(0, &active_dm) == 0 &&
            (active_dm.w != screen_w || active_dm.h != screen_h)) {
            SDL_SetWindowFullscreen(window, 0);
            SDL_SetWindowSize(window, screen_w, screen_h);
            SDL_SetWindowDisplayMode(window, &target_mode);
            SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
        }
    }

    SDL_ShowCursor(SDL_DISABLE);

    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }

    int out_w = screen_w;
    int out_h = screen_h;
    if (renderer) {
        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
    }
    SDL_DisplayMode final_dm{};
    bool has_final_dm = (SDL_GetCurrentDisplayMode(0, &final_dm) == 0);
    std::cerr << "[Display] Active mode: "
              << (has_final_dm ? final_dm.w : 0) << "x" << (has_final_dm ? final_dm.h : 0)
              << "@" << (has_final_dm ? final_dm.refresh_rate : 0) << "Hz"
              << " | renderer output: " << out_w << "x" << out_h
              << " (found_800x480=" << (found_exact_mode ? 1 : 0) << ")"
              << std::endl;
    if (renderer && (out_w != screen_w || out_h != screen_h)) {
        SDL_RenderSetLogicalSize(renderer, screen_w, screen_h);
    }

    SDL_Texture* loading_disc_tex = create_loading_disc_tex(renderer);
    std::thread net_thread(network_worker_func);
    std::thread cover_thread(cover_worker_func);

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
    bool cd_tex_for_bt = false;
    int cd_gen = -1;

    int last_view = -1;
    Uint32 view_since = 0;
    View view = V_CD;

    PanelScreen last_screen = g_current_screen;
    bool prev_rip_active = false;
    Uint32 screen_since = 0;
    int screen_slide_dir = 0;
    int screen_slide_axis = 0; // 0 = horizontal (X), 1 = vertical (Y)

    RealDacInfo cached_dac;
    Uint32 last_dac_poll = 0;

    int touch_down_x = 0;
    int touch_down_y = 0;
    Uint32 touch_down_time = 0;
    bool touch_is_down = false;

    double ui_clock_pos = 0.0;
    bool ui_clock_valid = false;
    bool ui_clock_bt = false;
    int ui_clock_track = -1;
    std::string ui_clock_title;

    Uint32 prev_tick = SDL_GetTicks();
    SDL_Event ev;
    while (g_running) {
        if (g_sig_stop) {
            g_running = false;
            break;
        }
        Uint32 now = SDL_GetTicks();
        float dt = std::clamp((now - prev_tick) / 1000.0f, 0.001f, 0.1f);
        prev_tick = now;

        auto switch_screen = [&](PanelScreen next, int dir, int axis = 0) {
            if (next != g_current_screen) {
                last_screen = g_current_screen;
                g_current_screen = next;
                screen_since = now;
                screen_slide_dir = dir;
                screen_slide_axis = axis;
                g_rip_cancel_confirm_until = 0;
                g_rip_details = false;
                g_play_hold_active = false;
                g_play_hold_triggered = false;
                g_lyric_hold_active = false;
                g_lyric_hold_triggered = false;
                g_lyric_hold_idx = -1;
                if (next != SCREEN_PLAYER) {
                    g_rip_modal = RIP_MODAL_NONE;
                    g_tr_modal = TR_MODAL_NONE;
                }
            }
        };

        auto open_tr_edit_for_idx = [&](int idx, const PlayerData& cur) {
            if (idx < 0 || idx >= (int)g_lyrics_cache.lines.size()) return;
            const LyricLine& ln = g_lyrics_cache.lines[idx];
            g_tr_edit = TrEditState{};
            g_tr_edit.song_key = (cur.bluetooth_active ? "bt|" : "cd|") + cur.album_title + "|" + cur.track_title + "|" + std::to_string(cur.current_track);
            g_tr_edit.line_index = idx;
            g_tr_edit.line_text = ln.full_text;
            g_tr_edit.romaji = ln.romaji;
            g_tr_edit.initial_translation = ln.translation;
            g_tr_edit.current_translation = ln.translation;
            g_tr_edit.editor_url = "";
            g_tr_edit.editor_url = tr_editor_url_from(cur);
            g_tr_modal = TR_MODAL_EDIT;
            queue_action("/api/lyrics/edit/prepare",
                         "{\"line_index\": " + std::to_string(idx) +
                         ", \"line_text\": \"" + json_escape(ln.full_text) + "\"}");
        };

        auto trigger_translation_if_needed = [&](const std::string& song_key, double elapsed_s) {
            if (!g_show_translation || g_lyrics_cache.loading || g_lyrics_cache.lines.empty()) return;
            if (g_lyrics_cache.tr_ready || g_lyrics_cache.tr_loading) return;
            if (!song_key.empty() && song_key == g_last_tr_req_song) return;
            g_last_tr_req_song = song_key;
            queue_action("/api/lyrics/translate", "{\"start_time\": " + std::to_string(elapsed_s) + "}");
        };

        auto toggle_translation = [&](double elapsed_s) {
            g_show_translation = !g_show_translation;
            if (g_show_translation) {
                g_last_tr_req_song.clear();
                g_lyric_toast_text = g_lyrics_cache.tr_ready ? "Traducción ES" : "Traduciendo al español…";
                g_lyric_toast_until = now + 1600;
                PlayerData cur;
                {
                    std::lock_guard<std::mutex> lk(g_state_mutex);
                    cur = g_player;
                }
                std::string sk = (cur.bluetooth_active ? "bt|" : "cd|") + cur.album_title + "|" + cur.track_title + "|" + std::to_string(cur.current_track);
                trigger_translation_if_needed(sk, elapsed_s);
            } else {
                g_lyric_toast_text = "Traducción oculta";
                g_lyric_toast_until = now + 1200;
            }
        };

        // --- INPUT EVENT HANDLING ---
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                g_running = false;
            } else if (ev.type == SDL_KEYDOWN) {
                if (ev.key.keysym.sym == SDLK_ESCAPE) {
                    if (g_tr_modal != TR_MODAL_NONE) {
                        g_tr_modal = TR_MODAL_NONE;
                    } else if (g_rip_modal != RIP_MODAL_NONE) {
                        g_rip_modal = RIP_MODAL_NONE;
                    } else {
                        g_running = false;
                    }
                } else if (ev.key.keysym.sym == SDLK_e) {
                    if (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS) &&
                        g_tr_modal == TR_MODAL_NONE && g_rip_modal == RIP_MODAL_NONE &&
                        !g_lyrics_cache.lines.empty()) {
                        PlayerData cur;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            cur = g_player;
                        }
                        int idx = std::clamp(g_lyric_last_cur, 0, (int)g_lyrics_cache.lines.size() - 1);
                        open_tr_edit_for_idx(idx, cur);
                    }
                } else if (ev.key.keysym.sym == SDLK_q) {
                    g_running = false;
                } else if (ev.key.keysym.sym == SDLK_t) {
                    if (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS)) {
                        toggle_translation(ui_clock_pos);
                    }
                } else if (ev.key.keysym.sym == SDLK_MINUS || ev.key.keysym.sym == SDLK_KP_MINUS) {
                    if (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS)) {
                        g_lyric_font_level = std::max(0, g_lyric_font_level - 1);
                        g_lyric_toast_text = std::string("Letra · ") + LYRIC_SCALE_LABELS[g_lyric_font_level];
                        g_lyric_toast_until = now + 1400;
                    }
                } else if (ev.key.keysym.sym == SDLK_EQUALS || ev.key.keysym.sym == SDLK_PLUS || ev.key.keysym.sym == SDLK_KP_PLUS) {
                    if (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS)) {
                        g_lyric_font_level = std::min(LYRIC_SCALE_COUNT - 1, g_lyric_font_level + 1);
                        g_lyric_toast_text = std::string("Letra · ") + LYRIC_SCALE_LABELS[g_lyric_font_level];
                        g_lyric_toast_until = now + 1400;
                    }
                } else if (ev.key.keysym.sym == SDLK_r) {
                    if (g_current_screen == SCREEN_PLAYER && g_rip_modal == RIP_MODAL_NONE) {
                        PlayerData cur;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            cur = g_player;
                        }
                        if (can_start_rip(cur)) g_rip_modal = RIP_MODAL_ASK_COPY;
                    }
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
                } else if (ev.key.keysym.sym == SDLK_UP || ev.key.keysym.sym == SDLK_w) {
                    if (g_current_screen == SCREEN_PLAYER) {
                        PlayerData cur;
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            cur = g_player;
                        }
                        if (can_open_rip(cur)) switch_screen(SCREEN_RIP, 1, 1);
                    } else if (g_current_screen == SCREEN_RIP) {
                        g_rip_details = true;
                    }
                } else if (ev.key.keysym.sym == SDLK_DOWN || ev.key.keysym.sym == SDLK_s) {
                    if (g_current_screen == SCREEN_RIP) {
                        if (g_rip_details) g_rip_details = false;
                        else switch_screen(SCREEN_PLAYER, -1, 1);
                    }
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
                g_play_hold_active = false;
                g_play_hold_triggered = false;
                g_lyric_hold_active = false;
                g_lyric_hold_triggered = false;
                g_lyric_hold_idx = -1;

                if (g_tr_modal != TR_MODAL_NONE) {
                    SDL_Point pt{touch_x, touch_y};
                    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                        if (!SDL_PointInRect(&pt, &it->r)) continue;
                        Act act = it->a;
                        if (act == A_NONE) break;
                        g_pressed_act = act;
                        g_pressed_until = now + 160;
                        if (act == A_TR_CLOSE) {
                            g_tr_modal = TR_MODAL_NONE;
                        } else if (act == A_TR_CLEAR) {
                            queue_action("/api/lyrics/override",
                                         "{\"line_text\": \"" + json_escape(g_tr_edit.line_text) +
                                         "\", \"translation\": \"\"}");
                            g_tr_modal = TR_MODAL_NONE;
                            g_lyric_toast_text = "Traducción quitada";
                            g_lyric_toast_until = now + 1800;
                        } else if (act == A_TR_RETRANSLATE) {
                            queue_action("/api/lyrics/retranslate_line",
                                         "{\"line_index\": " + std::to_string(g_tr_edit.line_index) +
                                         ", \"line_text\": \"" + json_escape(g_tr_edit.line_text) + "\"}");
                            g_tr_modal = TR_MODAL_NONE;
                            g_lyric_toast_text = "Retraduciendo verso…";
                            g_lyric_toast_until = now + 2600;
                        }
                        break;
                    }
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }

                if (g_rip_modal != RIP_MODAL_NONE) {
                    SDL_Point pt{touch_x, touch_y};
                    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                        if (!SDL_PointInRect(&pt, &it->r)) continue;
                        Act act = it->a;
                        g_pressed_act = act;
                        g_pressed_until = now + 160;
                        if (act == A_MODAL_NO) {
                            g_rip_modal = RIP_MODAL_NONE;
                        } else if (act == A_MODAL_YES) {
                            g_rip_modal = RIP_MODAL_ASK_META;
                        } else if (act == A_MODAL_EDIT_WEB) {
                            queue_action("/api/rip/prepare", "{}");
                            g_rip_modal = RIP_MODAL_WEB_URL;
                        } else if (act == A_MODAL_START_RIP) {
                            g_rip_modal = RIP_MODAL_NONE;
                            queue_action("/api/rip/start", "{}");
                        }
                        break;
                    }
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }

                if (g_current_screen == SCREEN_PLAYER) {
                    PlayerData cur;
                    {
                        std::lock_guard<std::mutex> lk(g_state_mutex);
                        cur = g_player;
                    }
                    if (can_start_rip(cur)) {
                        SDL_Point pt{touch_x, touch_y};
                        for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it) {
                            if (it->a == A_PLAY && SDL_PointInRect(&pt, &it->r)) {
                                g_play_hold_active = true;
                                g_play_hold_start = now;
                                g_play_hold_rect = it->r;
                                break;
                            }
                        }
                    }
                    if (!g_play_hold_active && (view == V_CD_LYRICS || view == V_BT_LYRICS) &&
                        !g_lyrics_cache.loading && !g_lyrics_cache.lines.empty()) {
                        SDL_Point pt{touch_x, touch_y};
                        for (auto it = g_lyric_verse_hits.rbegin(); it != g_lyric_verse_hits.rend(); ++it) {
                            if (SDL_PointInRect(&pt, &it->r)) {
                                g_lyric_hold_active = true;
                                g_lyric_hold_start = now;
                                g_lyric_hold_idx = it->idx;
                                break;
                            }
                        }
                    }
                }

                if (g_current_screen == SCREEN_DAC || g_current_screen == SCREEN_VOLUME) {
                    SDL_Point pt{touch_x, touch_y};
                    bool hit = false;
                    for (const Hit& h : g_hits) {
                        if (!SDL_PointInRect(&pt, &h.r)) continue;
                        hit = true;
                        g_pressed_act = h.a;
                        g_pressed_until = now + 160;
                        if (h.a == A_GO_PLAYER) {
                            switch_screen(SCREEN_PLAYER, g_current_screen == SCREEN_DAC ? -1 : 1);
                        } else if (h.a == A_GO_DAC) {
                            switch_screen(SCREEN_DAC, -1);
                        } else if (h.a == A_GO_VOL) {
                            switch_screen(SCREEN_VOLUME, 1);
                        } else if (h.a == A_MUTE_L || h.a == A_MUTE_R || h.a == A_MUTE_BOTH) {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            bool both = !(g_player.mute_l && g_player.mute_r);
                            if (h.a == A_MUTE_L) g_player.mute_l = !g_player.mute_l;
                            else if (h.a == A_MUTE_R) g_player.mute_r = !g_player.mute_r;
                            else g_player.mute_l = g_player.mute_r = both;
                            const char* ch = (h.a == A_MUTE_L) ? "L" : (h.a == A_MUTE_R) ? "R" : "both";
                            queue_action("/api/volume/mute", std::string("{\"channel\": \"") + ch + "\"}");
                        } else if (h.a == A_RESET) {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            g_player.vol_l = g_player.vol_r = 100;
                            g_player.mute_l = g_player.mute_r = false;
                            queue_action("/api/volume/reset", "{}");
                        }
                        last_touch_action_time = now;
                        touch_is_down = false;
                        break;
                    }
                    bool in_l = (touch_x >= 32 && touch_x < 224);
                    bool in_r = (touch_x >= 256 && touch_x < 448);
                    if (!hit && g_current_screen == SCREEN_VOLUME && (in_l || in_r) &&
                        touch_y >= VOL_Y - 10 && touch_y <= VOL_Y + VOL_H + 10) {
                        int nv = (int)std::round(std::clamp(1.0 - (double)(touch_y - VOL_Y) / VOL_H, 0.0, 1.0) * 100.0);
                        const char* c = in_l ? "l" : "r";
                        {
                            std::lock_guard<std::mutex> lk(g_state_mutex);
                            (in_l ? g_player.vol_l : g_player.vol_r) = nv;
                            (in_l ? g_player.mute_l : g_player.mute_r) = false;
                        }
                        (in_l ? g_dragging_vol_l : g_dragging_vol_r) = true;
                        queue_action("/api/volume", std::string("{\"vol_") + c + "\": " + std::to_string(nv) + ", \"mute_" + c + "\": false}");
                        last_touch_action_time = now;
                    }
                }
            } else if (ev.type == SDL_MOUSEMOTION || ev.type == SDL_FINGERMOTION) {
                if (ev.type == SDL_MOUSEMOTION && ev.motion.which == SDL_TOUCH_MOUSEID) continue;
                int move_x = (ev.type == SDL_MOUSEMOTION) ? ev.motion.x : (int)(ev.tfinger.x * screen_w);
                int move_y = (ev.type == SDL_MOUSEMOTION) ? ev.motion.y : (int)(ev.tfinger.y * screen_h);
                if (g_play_hold_active && (std::abs(move_x - touch_down_x) > 30 || std::abs(move_y - touch_down_y) > 30)) {
                    g_play_hold_active = false;
                }
                if (g_lyric_hold_active && (std::abs(move_x - touch_down_x) > 24 || std::abs(move_y - touch_down_y) > 24)) {
                    g_lyric_hold_active = false;
                    g_lyric_hold_idx = -1;
                }
                if (g_current_screen == SCREEN_VOLUME) {
                    if (g_dragging_vol_l) {
                        double frac = std::clamp(1.0 - (double)(move_y - VOL_Y) / VOL_H, 0.0, 1.0);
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
                        double frac = std::clamp(1.0 - (double)(move_y - VOL_Y) / VOL_H, 0.0, 1.0);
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

                g_play_hold_active = false;
                if (g_play_hold_triggered) {
                    g_play_hold_triggered = false;
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }
                g_lyric_hold_active = false;
                g_lyric_hold_idx = -1;
                if (g_lyric_hold_triggered) {
                    g_lyric_hold_triggered = false;
                    touch_is_down = false;
                    last_touch_action_time = now;
                    continue;
                }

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

                    bool is_swipe_h = (abs_dx > 50 && abs_dx > abs_dy * 1.3 && duration < 700);
                    bool is_swipe_v = (abs_dy > 50 && abs_dy > abs_dx * 1.3 && duration < 700);
                    if (is_swipe_v) {
                        if (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS) && touch_down_x >= 320) {
                            g_last_lyrics_tap_time = 0;
                            if (dy < 0) {
                                g_lyric_font_level = std::max(0, g_lyric_font_level - 1);
                            } else {
                                g_lyric_font_level = std::min(LYRIC_SCALE_COUNT - 1, g_lyric_font_level + 1);
                            }
                            g_lyric_toast_text = std::string("Letra · ") + LYRIC_SCALE_LABELS[g_lyric_font_level];
                            g_lyric_toast_until = now + 1400;
                            last_touch_action_time = now;
                        } else if (dy < 0 && g_current_screen == SCREEN_PLAYER) {
                            PlayerData cur;
                            {
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                cur = g_player;
                            }
                            if (can_open_rip(cur)) {
                                switch_screen(SCREEN_RIP, 1, 1);
                                last_touch_action_time = now;
                            }
                        } else if (dy < 0 && g_current_screen == SCREEN_RIP) {
                            g_rip_details = true;
                            last_touch_action_time = now;
                        } else if (dy > 0 && g_current_screen == SCREEN_RIP) {
                            if (g_rip_details) g_rip_details = false;
                            else switch_screen(SCREEN_PLAYER, -1, 1);
                            last_touch_action_time = now;
                        }
                    } else if (is_swipe_h && g_current_screen != SCREEN_RIP) {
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
                    } else if (g_current_screen == SCREEN_RIP) {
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
                            PlayerData cur;
                            {
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                cur = g_player;
                            }
                            if (act == A_GO_PLAYER) {
                                switch_screen(SCREEN_PLAYER, -1, 1);
                            } else if (act == A_RIP_DETAILS) {
                                g_rip_details = !g_rip_details;
                            } else if (act == A_PREV) {
                                if (!cur.rip.active) queue_action("/api/prev");
                            } else if (act == A_NEXT) {
                                if (!cur.rip.active) queue_action("/api/next");
                            } else if (act == A_PLAY) {
                                queue_action((cur.state == "playing" || cur.state == "starting") ? "/api/pause" : cur.state == "paused" ? "/api/resume" : "/api/play");
                            } else if (act == A_TRACK) {
                                if (!cur.rip.active) queue_action("/api/play", "{\"track\": " + std::to_string(it->arg) + "}");
                            } else if (act == A_RIP_CANCEL) {
                                if (now < g_rip_cancel_confirm_until) {
                                    g_rip_cancel_confirm_until = 0;
                                    {
                                        std::lock_guard<std::mutex> lk(g_state_mutex);
                                        g_player.rip.active = false;
                                        g_player.rip.rip_status = "cancelled";
                                        g_player.rip.rip_stage = "Ripeo cancelado por el usuario";
                                    }
                                    queue_action("/api/rip/cancel", "{}");
                                    switch_screen(SCREEN_PLAYER, -1, 1);
                                } else {
                                    g_rip_cancel_confirm_until = now + 3000;
                                }
                            } else if (act == A_RIP_DISMISS) {
                                {
                                    std::lock_guard<std::mutex> lk(g_state_mutex);
                                    g_player.rip.active = false;
                                    g_player.rip.rip_status = "idle";
                                }
                                queue_action("/api/rip/dismiss", "{}");
                                switch_screen(SCREEN_PLAYER, -1, 1);
                            }
                            break;
                        }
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
                            if (act == A_LYRICS_AREA) {
                                bool is_dbl = (g_last_lyrics_tap_time > 0 &&
                                               (now - g_last_lyrics_tap_time) <= 450 &&
                                               std::abs(touch_up_x - g_last_lyrics_tap_x) <= 70 &&
                                               std::abs(touch_up_y - g_last_lyrics_tap_y) <= 70);
                                if (is_dbl) {
                                    g_last_lyrics_tap_time = 0;
                                    last_touch_action_time = now;
                                    toggle_translation(ui_clock_pos);
                                } else {
                                    // Record first tap without eating a fast second tap via the 80 ms debounce
                                    g_last_lyrics_tap_time = now;
                                    g_last_lyrics_tap_x = touch_up_x;
                                    g_last_lyrics_tap_y = touch_up_y;
                                }
                                break;
                            }
                            last_touch_action_time = now;
                            g_pressed_act = act;
                            g_pressed_until = now + 160;
                            bool bt = cur.bluetooth_active;
                            if (act == A_GO_RIP) {
                                switch_screen(SCREEN_RIP, 1, 1);
                            } else if (act == A_LYRICS) {
                                g_last_lyrics_tap_time = 0;
                                g_show_lyrics = !g_show_lyrics;
                            } else if (act == A_BT || (act == A_BACK && bt)) {
                                if (!bt && cur.rip.active) break;
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                g_player.bluetooth_active = !bt;
                                g_player.pc_audio_active = false;
                                queue_action(bt ? "/api/bluetooth/disable" : "/api/bluetooth/enable");
                            } else if (act == A_PC || act == A_BACK) {
                                if (!bt && cur.rip.active) break;
                                bool on = cur.pc_audio_active;
                                std::lock_guard<std::mutex> lk(g_state_mutex);
                                g_player.pc_audio_active = !on;
                                g_player.bluetooth_active = false;
                                if (on) {
                                    g_player.state = g_player.tracks.empty() ? "no_disc" : "idle";
                                }
                                queue_action(on ? "/api/pc_audio/disable" : "/api/pc_audio/enable");
                            } else if (act == A_PREV) {
                                if (!bt && cur.rip.active) break;
                                queue_action(bt ? "/api/bluetooth/prev" : "/api/prev");
                            } else if (act == A_NEXT) {
                                if (!bt && cur.rip.active) break;
                                queue_action(bt ? "/api/bluetooth/next" : "/api/next");
                            } else if (act == A_PLAY) {
                                if (bt) queue_action("/api/bluetooth/play_pause");
                                else queue_action((cur.state == "playing" || cur.state == "starting") ? "/api/pause" :
                                                  cur.state == "paused"  ? "/api/resume" : "/api/play");
                            } else if (act == A_EJECT) {
                                g_eject_feedback_until = now + 1500;
                                queue_action("/api/eject");
                            } else if (act == A_TRACK) {
                                if (!bt && cur.rip.active) break;
                                queue_action("/api/play", "{\"track\": " + std::to_string(it->arg) + "}");
                            } else if (act == A_SEEK && cur.track_duration > 0) {
                                if (!bt && cur.rip.active) break;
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
        double raw_target = state_snap.elapsed_time;
        if (is_playing && status_tick > 0 && now >= status_tick) {
            raw_target += std::min(2.0, (now - status_tick) / 1000.0);
        }
        if (state_snap.track_duration > 0) {
            raw_target = std::clamp(raw_target, 0.0, state_snap.track_duration);
        } else {
            raw_target = std::max(0.0, raw_target);
        }

        bool track_changed = !ui_clock_valid ||
                             (state_snap.bluetooth_active != ui_clock_bt) ||
                             (!state_snap.bluetooth_active && state_snap.current_track != ui_clock_track) ||
                             (state_snap.bluetooth_active && state_snap.track_title != ui_clock_title);
        if (track_changed) {
            ui_clock_pos = raw_target;
            ui_clock_valid = true;
            ui_clock_bt = state_snap.bluetooth_active;
            ui_clock_track = state_snap.current_track;
            ui_clock_title = state_snap.track_title;
        } else if (!is_playing) {
            if (std::fabs(raw_target - ui_clock_pos) > 0.35 || raw_target == 0.0) {
                ui_clock_pos = raw_target;
            }
        } else {
            ui_clock_pos += (double)dt;
            double err = raw_target - ui_clock_pos;
            double snap_thresh = state_snap.bluetooth_active ? 1.2 : 0.6;
            if (std::fabs(err) > snap_thresh) {
                ui_clock_pos = raw_target;
            } else if (err > 0.08) {
                ui_clock_pos += err * std::min(1.0, (double)dt * 6.0);
            } else if (err < -0.08) {
                // Monotonic brake: slow to 0.5x speed until target catches up (never steps backward)
                ui_clock_pos -= (double)dt * 0.5;
            }
        }
        if (state_snap.track_duration > 0) {
            ui_clock_pos = std::clamp(ui_clock_pos, 0.0, state_snap.track_duration);
        } else {
            ui_clock_pos = std::max(0.0, ui_clock_pos);
        }
        double display_elapsed = ui_clock_pos;

        // --- UPDATE COVER ART & DYNAMIC THEME PALETTE ---
        if (cd_gen != g_cover_gen) {
            std::string bytes_copy;
            std::string url_copy;
            bool bytes_bt = false;
            {
                std::lock_guard<std::mutex> lk(g_cover_mutex);
                cd_gen = g_cover_gen;
                bytes_copy = g_cover_bytes;
                bytes_bt = g_cover_bytes_bt;
                url_copy = g_cover_bytes_url;
            }
            if (cd_tex) { SDL_DestroyTexture(cd_tex); cd_tex = nullptr; }
            cd_tex_for_bt = bytes_bt;
            if (!bytes_copy.empty()) {
                SDL_Surface* surf = IMG_Load_RW(SDL_RWFromConstMem(bytes_copy.data(), (int)bytes_copy.size()), 1);
                if (surf) {
                    int sw = surf->w;
                    int sh = surf->h;
                    cd_palette = extract_palette_from_surface(
                        surf,
                        cd_tex_for_bt ? make_palette_bt_default() : make_palette_cd_default()
                    );
                    has_cd_palette = true;
                    cd_tex = SDL_CreateTextureFromSurface(renderer, surf);
                    SDL_FreeSurface(surf);
                    std::cerr << "[Cover] Loaded " << sw << "x" << sh
                              << " (" << bytes_copy.size() << " bytes) bt=" << (cd_tex_for_bt ? 1 : 0)
                              << " url=" << url_copy << std::endl;
                } else {
                    has_cd_palette = false;
                    std::cerr << "[Cover] IMG_Load_RW failed: " << IMG_GetError()
                              << " (" << bytes_copy.size() << " bytes) url=" << url_copy << std::endl;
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

        bool remote_matches_mode = (cd_tex_for_bt == state_snap.bluetooth_active);
        if (state_snap.pc_audio_active) g_theme_target = make_palette_pc_default();
        else if (state_snap.bluetooth_active) g_theme_target = has_bt_palette ? bt_palette : ((has_cd_palette && remote_matches_mode) ? cd_palette : make_palette_bt_default());
        else if (state_snap.state == "no_disc") g_theme_target = make_palette_nodisc_default();
        else g_theme_target = (has_cd_palette && remote_matches_mode) ? cd_palette : make_palette_cd_default();

        float color_lerp = std::min(1.0f, dt * 4.5f);
        g_theme_cur.bg_deep = lerp_color(g_theme_cur.bg_deep, g_theme_target.bg_deep, color_lerp);
        g_theme_cur.bg_mid = lerp_color(g_theme_cur.bg_mid, g_theme_target.bg_mid, color_lerp);
        g_theme_cur.accent = lerp_color(g_theme_cur.accent, g_theme_target.accent, color_lerp);
        g_theme_cur.accent_soft = lerp_color(g_theme_cur.accent_soft, g_theme_target.accent_soft, color_lerp);
        g_theme_cur.lyrics_dim = lerp_color(g_theme_cur.lyrics_dim, g_theme_target.lyrics_dim, color_lerp);
        g_theme_cur.lyrics_active = lerp_color(g_theme_cur.lyrics_active, g_theme_target.lyrics_active, color_lerp);
        bool color_animating = !palette_close(g_theme_cur, g_theme_target);

        if (g_play_hold_active && !g_play_hold_triggered) {
            if (!can_start_rip(state_snap)) {
                g_play_hold_active = false;
            } else if (now - g_play_hold_start >= PLAY_HOLD_MS) {
                g_play_hold_triggered = true;
                g_play_hold_active = false;
                touch_is_down = false;
                g_rip_modal = RIP_MODAL_ASK_COPY;
            }
        }
        if (g_rip_modal != RIP_MODAL_NONE && (state_snap.rip.active || !can_start_rip(state_snap))) {
            g_rip_modal = RIP_MODAL_NONE;
        }

        if (g_lyric_hold_active && !g_lyric_hold_triggered) {
            bool valid_view = (g_current_screen == SCREEN_PLAYER && (view == V_CD_LYRICS || view == V_BT_LYRICS));
            bool valid_idx = (g_lyric_hold_idx >= 0 && g_lyric_hold_idx < (int)g_lyrics_cache.lines.size());
            if (!valid_view || !valid_idx || g_rip_modal != RIP_MODAL_NONE || g_lyrics_cache.loading) {
                g_lyric_hold_active = false;
                g_lyric_hold_idx = -1;
            } else if (now - g_lyric_hold_start >= LYRIC_HOLD_MS) {
                g_lyric_hold_triggered = true;
                g_lyric_hold_active = false;
                touch_is_down = false;
                g_last_lyrics_tap_time = 0;
                open_tr_edit_for_idx(g_lyric_hold_idx, state_snap);
                g_lyric_hold_idx = -1;
            }
        }
        if (g_tr_modal != TR_MODAL_NONE) {
            std::string sk = (state_snap.bluetooth_active ? "bt|" : "cd|") + state_snap.album_title + "|" + state_snap.track_title + "|" + std::to_string(state_snap.current_track);
            if (g_current_screen != SCREEN_PLAYER || (view != V_CD_LYRICS && view != V_BT_LYRICS) ||
                sk != g_tr_edit.song_key || g_lyrics_cache.loading || g_lyrics_cache.lines.empty()) {
                g_tr_modal = TR_MODAL_NONE;
            } else {
                refresh_lyrics_file(now);
                int match_idx = -1;
                if (g_tr_edit.line_index >= 0 && g_tr_edit.line_index < (int)g_lyrics_cache.lines.size() &&
                    g_lyrics_cache.lines[g_tr_edit.line_index].full_text == g_tr_edit.line_text) {
                    match_idx = g_tr_edit.line_index;
                } else {
                    for (size_t i = 0; i < g_lyrics_cache.lines.size(); i++) {
                        if (g_lyrics_cache.lines[i].full_text == g_tr_edit.line_text) {
                            match_idx = (int)i;
                            break;
                        }
                    }
                }
                if (match_idx >= 0) {
                    const std::string& cur_tr = g_lyrics_cache.lines[match_idx].translation;
                    if (cur_tr != g_tr_edit.initial_translation) {
                        g_tr_modal = TR_MODAL_NONE;
                        g_lyric_toast_text = "Traducción actualizada";
                        g_lyric_toast_until = now + 2200;
                    }
                }
            }
        }

        if (state_snap.rip.active && !prev_rip_active) {
            g_rip_modal = RIP_MODAL_NONE;
            if (g_current_screen != SCREEN_RIP && can_open_rip(state_snap)) {
                switch_screen(SCREEN_RIP, 1, 1);
            }
        }
        prev_rip_active = state_snap.rip.active;

        if (g_current_screen == SCREEN_RIP && !can_open_rip(state_snap)) {
            switch_screen(SCREEN_PLAYER, -1, 1);
        }

        // Screen slide transition offset (280 ms ease-out, horizontal or vertical)
        float scr_t = std::min(1.0f, (now - screen_since) / 280.0f);
        bool screen_sliding = (scr_t < 1.0f && last_screen != g_current_screen);
        float scr_left = (1.0f - scr_t) * (1.0f - scr_t);
        int screen_ox = (screen_sliding && screen_slide_axis == 0) ? (int)(screen_slide_dir * 64.0f * scr_left) : 0;
        int screen_oy = (screen_sliding && screen_slide_axis == 1) ? (int)(screen_slide_dir * 96.0f * scr_left) : 0;
        (void)last_screen;

        // --- CLEAR BACKGROUND ---
        set_color(renderer, UI_PAPER);
        SDL_RenderClear(renderer);

        SDL_Rect screen_vp{screen_ox, screen_oy, screen_w, screen_h};
        SDL_RenderSetViewport(renderer, &screen_vp);

        // =========================================================================
        // SCREEN 4 (SWIPE UP): BIT-PERFECT FLAC RIP STATUS (SCREEN_RIP)
        // =========================================================================
        if (g_current_screen == SCREEN_RIP) {
            SDL_Texture* active_cover = remote_matches_mode ? cd_tex : nullptr;
            draw_rip(renderer, ui_fonts, state_snap, active_cover, now);

            SDL_RenderSetViewport(renderer, nullptr);
            SDL_RenderPresent(renderer);
            bool ui_anim = screen_sliding || color_animating || (now < g_pressed_until);
            Uint32 target = ui_anim ? 33 : (state_snap.rip.active ? 50 : 100);
            Uint32 ft = SDL_GetTicks() - now;
            if (ft < target) SDL_Delay(target - ft);
            continue;
        }

        // =========================================================================
        // SCREEN 2: CONNECTED ALSA DAC SCREEN (SCREEN_DAC)
        // =========================================================================
        if (g_current_screen == SCREEN_DAC) {
            if (last_dac_poll == 0 || now - last_dac_poll >= 1000) {
                cached_dac = detect_connected_dac(state_snap);
                last_dac_poll = now;
            }
            draw_dac(renderer, ui_fonts, cached_dac, now);

            SDL_RenderSetViewport(renderer, nullptr);
            SDL_RenderPresent(renderer);
            bool ui_anim = screen_sliding || color_animating || (now < g_pressed_until);
            Uint32 target = ui_anim ? 33 : 100;
            Uint32 ft = SDL_GetTicks() - now;
            if (ft < target) SDL_Delay(target - ft);
            continue;
        }

        // =========================================================================
        // SCREEN 3: CHANNEL VOLUME & BIT-PERFECT BALANCE (SCREEN_VOLUME)
        // =========================================================================
        if (g_current_screen == SCREEN_VOLUME) {
            draw_volume(renderer, ui_fonts, state_snap.vol_l, state_snap.vol_r,
                        state_snap.mute_l, state_snap.mute_r, now);

            SDL_RenderSetViewport(renderer, nullptr);
            SDL_RenderPresent(renderer);
            bool ui_anim = screen_sliding || color_animating || (now < g_pressed_until) ||
                           g_dragging_vol_l || g_dragging_vol_r;
            Uint32 target = ui_anim ? 33 : 100;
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
            SDL_Rect vp{screen_ox + (side ? (int)(48 * left) : 0), screen_oy + (up ? (int)(32 * left) : 0), 800, 480};
            fill(renderer, 0, 0, 800, 480, UI_PAPER);
            SDL_RenderSetViewport(renderer, &vp);
            g_hits.clear();
            SDL_Texture* active_cover = p.bluetooth_active
                ? (cover_tex ? cover_tex : (remote_matches_mode ? cd_tex : nullptr))
                : (remote_matches_mode ? cd_tex : nullptr);
            draw_player(renderer, ui_fonts, p, view, active_cover,
                        loading_disc_tex, display_elapsed, now, dt);
            if (g_show_translation && (view == V_CD_LYRICS || view == V_BT_LYRICS)) {
                std::string sk = (p.bluetooth_active ? "bt|" : "cd|") + p.album_title + "|" + p.track_title + "|" + std::to_string(p.current_track);
                trigger_translation_if_needed(sk, display_elapsed);
            }
            if (g_play_hold_active && g_rip_modal == RIP_MODAL_NONE) {
                float hold_frac = std::clamp((now - g_play_hold_start) / (float)PLAY_HOLD_MS, 0.0f, 1.0f);
                fill(renderer, g_play_hold_rect.x, g_play_hold_rect.y,
                     (int)std::lround(g_play_hold_rect.w * hold_frac), 5, UI_WHITE);
            }
            if (g_rip_modal != RIP_MODAL_NONE) {
                draw_rip_modal(renderer, ui_fonts, p, g_rip_modal, now);
            }
            if (g_tr_modal != TR_MODAL_NONE) {
                draw_tr_modal(renderer, ui_fonts, p, now);
            }
            SDL_RenderSetViewport(renderer, nullptr);

            if (t < 1.0f) {
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                fill(renderer, 0, 0, 800, 480, {UI_PAPER.r, UI_PAPER.g, UI_PAPER.b, (Uint8)(255 * left)});
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
            }
        }

        SDL_RenderPresent(renderer);

        // Pi 3B tuned frame pacing: gentler cadence while Bluetooth audio is active to protect PL011 UART
        Uint32 frame_time = SDL_GetTicks() - now;
        bool in_lyrics_playing = is_playing && (view == V_CD_LYRICS || view == V_BT_LYRICS);
        Uint32 target_time = 100;
        if (state_snap.bluetooth_active) {
            bool bt_fast = (now - view_since < 350) || screen_sliding || color_animating ||
                           (std::fabs(g_lyric_scroll_px) > 0.5f) || g_lyric_hold_active ||
                           (now < g_pressed_until) || (now < g_lyric_toast_until) ||
                           (in_lyrics_playing && g_lyrics_cache.word_synced);
            target_time = bt_fast ? 40 : (in_lyrics_playing ? 66 : 100);
        } else {
            bool animating = (now - view_since < 350) || screen_sliding || color_animating ||
                             (std::fabs(g_lyric_scroll_px) > 0.5f) || g_play_hold_active ||
                             g_lyric_hold_active || (now < g_lyric_toast_until) ||
                             (view == V_LOADING) || (in_lyrics_playing && g_lyrics_cache.word_synced) ||
                             (now < g_pressed_until);
            bool active_eq = is_playing || (view == V_PC);
            target_time = animating ? 33 : (active_eq ? 50 : 100);
        }
        if (frame_time < target_time) {
            SDL_Delay(target_time - frame_time);
        }
    }

    g_running = false;
    g_queue_cv.notify_all();
    g_cover_req_cv.notify_all();
    if (net_thread.joinable()) net_thread.join();
    if (cover_thread.joinable()) cover_thread.join();

    clear_text_cache();
    if (g_grad_tex) SDL_DestroyTexture(g_grad_tex);
    if (loading_disc_tex) SDL_DestroyTexture(loading_disc_tex);
    if (cd_tex) SDL_DestroyTexture(cd_tex);
    if (cover_tex) SDL_DestroyTexture(cover_tex);

    close_all_lyric_fonts();
    close_font_pair(font_title);
    close_font_pair(font_header);
    close_font_pair(font_album);
    close_font_pair(font_small);
    close_font_pair(font_big);
    close_font_pair(font_huge);

    TTF_Quit();
    IMG_Quit();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
