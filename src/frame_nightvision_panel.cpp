// SPDX-License-Identifier: GPL-3.0-or-later
//
// Splinter Frame dashboard app for Steam Frame.
//
// A small SteamVR dashboard overlay ("Splinter Frame") that toggles the existing
// frame-nightvision backend (Room View Night Vision and the upper side-camera
// view) through /home/steamos/.local/bin/frame-nightvision. Config snapshots and
// restore logic stay in that backend; sliders persist their live UI settings
// directly and the backend watchdog reasserts IR flood brightness while Night
// Vision is active. Side cameras do not control the IR floods.
//
// Modes:
//   (no args)              run the dashboard overlay (SteamVR auto-launch)
//   --show                 open the dashboard panel (or start the panel)
//   --register             register the manifest + enable auto-launch
//   --unregister           remove the manifest registration + disable auto-launch
//   --screenshot FILE      render the current UI state to a PNG (no VR needed)
//   --gen-assets DIR       generate icon.png, header.png, capsule.png
//   --run-action CODE      run one backend action (used via systemd-run)

#include <openvr.h>
#include <vulkan/vulkan.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "sidecam_shm.h"

namespace {

static constexpr const char *APP_KEY = "dev.framenv.app";
static constexpr const char *OVERLAY_KEY = "dev.framenv.panel";
static constexpr const char *PANEL_NAME = "Splinter Frame";
static constexpr uint32_t TEX_W = 800;
static constexpr uint32_t TEX_H = 684;

// Scene IR flood LED (mp3317): 12-bit current code 0..4095 maps linearly to
// 0..160 mA per side. Four of six channels (two per side) are populated.
// Forced-Enabled operation is continuous rather than XRService's Auto PWM, and
// the boost converter's MP3317 protection starts tripping around 125 mA at a
// full battery (even lower as battery voltage drops). Cap the supported range
// at 75 mA so there is margin across the battery discharge curve and no
// cycle-by-cycle/over-voltage hiccup or audible pop.
static constexpr const char *IR_LED_DIR = "/sys/class/leds/mp3317-scene-illum-ir";
static constexpr const char *VRCMD = "/opt/steamvr/bin/linuxarm64/vrcmd";
static constexpr const char *IR_EMITTER_MODE_KEY = "driver_cv.infraredEmittersMode";
static constexpr int IR_EMITTER_MODE_ENABLED = 1;
static constexpr int IR_CURRENT_MAX_MA = 160;
static constexpr int IR_RAW_MAX = 4095;
static constexpr int IR_RAW_MIN = 128;      // 5 mA safe nonzero floor
static constexpr int IR_MA_MIN = 5;
static constexpr int IR_MA_MAX = 75;
static constexpr int IR_RAW_CAP =
    (IR_MA_MAX * IR_RAW_MAX + IR_CURRENT_MAX_MA / 2) / IR_CURRENT_MAX_MA;
static constexpr int IR_RAW_DEFAULT = 1279; // 50 mA SteamVR default

static std::string g_home = "/home/steamos";
static volatile sig_atomic_t g_stop = 0;
static FILE *g_log = nullptr;

static void on_signal(int) { g_stop = 1; }

static std::string home_path(const char *rel) { return g_home + "/" + rel; }
static std::string asset_dir() { return home_path(".local/share/frame-nightvision-app"); }
static std::string app_lib_dir() { return home_path(".local/lib/frame-nightvision-app"); }
static std::string sidecam_hook_path() { return app_lib_dir() + "/libsidecam-hook.so"; }
static std::string sidecam_dropin_path() { return home_path(".config/systemd/user/steamvr.service.d/sidecam.conf"); }
static std::string sidecam_positions_path() { return home_path(".config/frame-sidecam/positions"); }
static std::string ir_brightness_path() { return home_path(".config/frame-nightvision/ir-brightness"); }
static std::string ir_floods_path() { return home_path(".config/frame-nightvision/ir-floods"); }
static std::string state_dir() { return home_path(".local/state/frame-nightvision"); }
static std::string cli_path() { return home_path(".local/bin/frame-nightvision"); }
static std::string manifest_path() { return asset_dir() + "/nightvision.vrmanifest"; }
static std::string icon_path();
static std::string panel_log_path() { return state_dir() + "/panel.log"; }
static std::string action_path() { return state_dir() + "/app-action.json"; }
static std::string show_socket_path() { return "/tmp/frame-nightvision-panel.sock"; }
static std::string server_state_path() { return state_dir() + "/state.json"; }
static std::string side_state_path() { return state_dir() + "/sidecam.json"; }

static bool read_file(const std::string &path, std::string &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

static bool atomic_write(const std::string &path, const std::string &data, mode_t mode = 0644) {
    std::error_code ec;
    std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    std::string tmp = path + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    const char *p = data.data();
    size_t left = data.size();
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) {
            close(fd);
            unlink(tmp.c_str());
            return false;
        }
        p += n;
        left -= size_t(n);
    }
    (void)fchmod(fd, mode);
    close(fd);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

// SteamVR caches overlay thumbnail images by filename, so replacing icon.png in
// place can leave the old thumbnail visible. Use a content-addressed copy to
// give SetOverlayFromFile a fresh path whenever the artwork changes.
static std::string icon_path() {
    const std::string source = asset_dir() + "/icon.png";
    std::string data;
    if (!read_file(source, data) || data.empty()) return source;
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : data) {
        hash ^= uint64_t(c);
        hash *= 1099511628211ULL;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "/icon-%016llx.png", (unsigned long long)hash);
    const std::string versioned = asset_dir() + name;
    std::string existing;
    if (!read_file(versioned, existing) || existing != data) {
        if (!atomic_write(versioned, data, 0644)) return source;
    }
    return versioned;
}

static void log_init() {
    std::error_code ec;
    std::filesystem::create_directories(state_dir(), ec);
    std::string p = panel_log_path();
    // Keep the log small: truncate when it grows beyond 256 KiB.
    std::error_code ec2;
    auto sz = std::filesystem::file_size(p, ec2);
    bool truncate = !ec2 && sz > 256 * 1024;
    g_log = fopen(p.c_str(), truncate ? "w" : "a");
}

static void log_msg(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    time_t now = time(nullptr);
    struct tm tm_now {};
    localtime_r(&now, &tm_now);
    char ts[32] = {};
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tm_now);
    std::fprintf(stderr, "%s %s\n", ts, buf);
    if (g_log) {
        std::fprintf(g_log, "%s %s\n", ts, buf);
        std::fflush(g_log);
    }
}

static std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

static std::string last_nonempty_line(const std::string &text) {
    size_t end = text.size();
    while (end > 0) {
        size_t start = text.rfind('\n', end - 1);
        if (start == std::string::npos) start = 0;
        else start++;
        std::string line = trim(text.substr(start, end - start));
        if (!line.empty()) {
            if (line.size() > 220) line = line.substr(0, 217) + "...";
            return line;
        }
        if (start == 0) break;
        end = start - 1;
    }
    return "";
}

static std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(char(c));
            }
        }
    }
    return out;
}

static bool json_get_string(const std::string &text, const std::string &key, std::string &out) {
    std::string needle = "\"" + key + "\"";
    size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;
    pos = text.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) pos++;
    if (pos >= text.size() || text[pos] != '"') return false;
    pos++;
    std::string val;
    while (pos < text.size()) {
        char c = text[pos++];
        if (c == '"') {
            out = val;
            return true;
        }
        if (c == '\\' && pos < text.size()) {
            char e = text[pos++];
            switch (e) {
            case 'n': val.push_back('\n'); break;
            case 'r': val.push_back('\r'); break;
            case 't': val.push_back('\t'); break;
            case '"': val.push_back('"'); break;
            case '\\': val.push_back('\\'); break;
            default: val.push_back(e); break;
            }
        } else {
            val.push_back(c);
        }
    }
    return false;
}

static bool json_get_bool(const std::string &text, const std::string &key, bool &out) {
    std::string needle = "\"" + key + "\"";
    size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;
    pos = text.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) pos++;
    if (text.compare(pos, 4, "true") == 0) {
        out = true;
        return true;
    }
    if (text.compare(pos, 5, "false") == 0) {
        out = false;
        return true;
    }
    return false;
}

static bool json_get_int(const std::string &text, const std::string &key, long long &out) {
    std::string needle = "\"" + key + "\"";
    size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;
    pos = text.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos++;
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) pos++;
    size_t start = pos;
    if (pos < text.size() && (text[pos] == '-' || text[pos] == '+')) pos++;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') pos++;
    if (pos == start) return false;
    try {
        out = std::stoll(text.substr(start, pos - start));
        return true;
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// App-owned side-camera preload + peripheral preview positions
// ---------------------------------------------------------------------------

static constexpr int VIEW_TEX_W = 1280;
static constexpr int VIEW_TEX_H = 1557;
static constexpr int LEGACY_VIEW_TEX_H = 480;
static constexpr int OLD_NORM_VIEW_TEX_H = 1920;
static constexpr int PREVIEW_BASE_W = 160;
static constexpr int PREVIEW_BASE_H = 213;
static constexpr int POS_EDGE_MIN = 0;
static constexpr int POS_EDGE_PHYS_MIN = 150;
static constexpr int POS_Y_MIN = 0;
static constexpr int POS_Y_MAX = 500;
static constexpr int POS_Y_PHYS_MIN = 100;
static constexpr int POS_Y_PHYS_MAX = 400;
static constexpr int POS_Y_CENTER = 250;
static constexpr int POS_SCALE_MIN = 50;
static constexpr int POS_SCALE_MAX = 200;
static constexpr int POS_SCALE_DEFAULT = 100;
static constexpr int POS_FORMAT_VERSION = 3;
static constexpr double VIEW_PIXEL_M = 0.001875;
static constexpr double VIEW_VERTICAL_CENTER_M = -0.2854;
static constexpr double VIEW_TOP_M = VIEW_VERTICAL_CENTER_M + double(VIEW_TEX_H) * 0.5 * VIEW_PIXEL_M;

struct SidePositions {
    int left_x = 210;
    int left_y = POS_Y_CENTER;
    int right_x = 910;
    int right_y = POS_Y_CENTER;
    int scale = POS_SCALE_DEFAULT;
    bool operator==(const SidePositions &o) const {
        return left_x == o.left_x && left_y == o.left_y && right_x == o.right_x && right_y == o.right_y &&
               scale == o.scale;
    }
    bool operator!=(const SidePositions &o) const { return !(*this == o); }
};

static int clamp_pos(int v, int lo, int hi) { return std::max(lo, std::min(hi, v)); }

static void preview_size(int scale, int &w, int &h) {
    scale = clamp_pos(scale, POS_SCALE_MIN, POS_SCALE_MAX);
    w = (PREVIEW_BASE_W * scale + 50) / 100;
    h = (PREVIEW_BASE_H * scale + 50) / 100;
}

static void clamp_side_positions(SidePositions &p) {
    p.scale = clamp_pos(p.scale, POS_SCALE_MIN, POS_SCALE_MAX);
    int pw = 0, ph = 0;
    preview_size(p.scale, pw, ph);
    int inset_max = VIEW_TEX_W / 2 - pw; // mirrors may touch at the centre, never overlap
    int left_inset = clamp_pos(p.left_x, POS_EDGE_PHYS_MIN, inset_max);
    int right_inset = clamp_pos(VIEW_TEX_W - (p.right_x + pw), POS_EDGE_PHYS_MIN, inset_max);
    p.left_x = left_inset;
    p.right_x = VIEW_TEX_W - pw - right_inset;
    p.left_y = clamp_pos(p.left_y, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
    p.right_y = clamp_pos(p.right_y, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
}

static SidePositions read_side_positions() {
    SidePositions p;
    std::string text;
    if (!read_file(sidecam_positions_path(), text)) return p;
    int version = 1;
    bool have_left_y = false, have_right_y = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string raw = trim(line.substr(eq + 1));
        if (raw.empty()) continue;
        try {
            int v = std::stoi(raw);
            if (key == "left_x") p.left_x = v;
            else if (key == "left_y") { p.left_y = v; have_left_y = true; }
            else if (key == "right_x") p.right_x = v;
            else if (key == "right_y") { p.right_y = v; have_right_y = true; }
            else if (key == "scale") p.scale = v;
            else if (key == "version") version = v;
        } catch (...) {
        }
    }
    if (version < POS_FORMAT_VERSION) {
        int pw = 0, ph = 0;
        preview_size(clamp_pos(p.scale, POS_SCALE_MIN, POS_SCALE_MAX), pw, ph);
        double span = double(VIEW_TEX_H - ph);
        auto convert_old = [&](int old_y) {
            double center_m = 0.0;
            if (version < 2) {
                center_m = (double(LEGACY_VIEW_TEX_H) * 0.5 - (double(old_y) + double(ph) * 0.5)) * VIEW_PIXEL_M;
            } else {
                center_m = (double(OLD_NORM_VIEW_TEX_H - ph) *
                            (0.5 - double(old_y) / double(POS_Y_MAX))) * VIEW_PIXEL_M;
            }
            double y = double(POS_Y_MAX) *
                       (((VIEW_TOP_M - center_m) / VIEW_PIXEL_M - double(ph) * 0.5) / span);
            return clamp_pos(int(std::lround(y)), POS_Y_MIN, POS_Y_MAX);
        };
        if (have_left_y) p.left_y = convert_old(p.left_y);
        if (have_right_y) p.right_y = convert_old(p.right_y);
    }
    clamp_side_positions(p);
    return p;
}

static std::string side_positions_text(const SidePositions &p) {
    std::ostringstream ss;
    ss << "left_x=" << p.left_x << "\n";
    ss << "left_y=" << p.left_y << "\n";
    ss << "right_x=" << p.right_x << "\n";
    ss << "right_y=" << p.right_y << "\n";
    ss << "scale=" << p.scale << "\n";
    ss << "version=" << POS_FORMAT_VERSION << "\n";
    return ss.str();
}

static bool write_side_positions(const SidePositions &p) {
    SidePositions clean = p;
    clamp_side_positions(clean);
    return atomic_write(sidecam_positions_path(), side_positions_text(clean), 0644);
}

// Convert between the UI's milliamps and the mp3317 driver's 12-bit code.
static int ir_raw_to_ma(int raw) {
    if (raw <= 0) return 0;
    int ma = (raw * IR_CURRENT_MAX_MA + IR_RAW_MAX / 2) / IR_RAW_MAX;
    return clamp_pos(ma, 1, IR_MA_MAX);
}

static int ir_ma_to_raw(int ma) {
    ma = clamp_pos(ma, IR_MA_MIN, IR_MA_MAX);
    return (ma * IR_RAW_MAX + IR_CURRENT_MAX_MA / 2) / IR_CURRENT_MAX_MA;
}

static int read_ir_raw() {
    std::string text;
    if (!read_file(ir_brightness_path(), text)) return IR_RAW_DEFAULT;
    try {
        int stored = std::stoi(trim(text));
        int raw = clamp_pos(stored, IR_RAW_MIN, IR_RAW_CAP);
        if (raw != stored) {
            // Migrate saved targets above the safe continuous cap so the file
            // matches the value the UI and watchdog actually apply.
            if (!atomic_write(ir_brightness_path(), std::to_string(raw) + "\n", 0644)) {
                log_msg("could not clamp saved IR brightness (raw %d -> %d)", stored, raw);
            }
        }
        return raw;
    } catch (...) {
        return IR_RAW_DEFAULT;
    }
}

static bool write_ir_raw(int raw) {
    raw = clamp_pos(raw, IR_RAW_MIN, IR_RAW_CAP);
    return atomic_write(ir_brightness_path(), std::to_string(raw) + "\n", 0644);
}

static bool read_ir_floods_enabled() {
    std::string text;
    if (!read_file(ir_floods_path(), text)) return true;
    std::string v = trim(text);
    for (char &c : v)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    if (v == "0" || v == "off" || v == "false" || v == "no" || v == "disabled") return false;
    if (v == "1" || v == "on" || v == "true" || v == "yes" || v == "enabled") return true;
    return true;
}

static bool write_ir_floods_enabled(bool enabled) {
    return atomic_write(ir_floods_path(), enabled ? "1\n" : "0\n", 0644);
}

static bool write_ir_attr(const char *name, const std::string &value) {
    const std::string path = std::string(IR_LED_DIR) + "/" + name;
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        log_msg("could not open IR LED %s: %s", name, std::strerror(errno));
        return false;
    }
    const char *p = value.data();
    size_t left = value.size();
    bool ok = true;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) {
            ok = false;
            break;
        }
        p += n;
        left -= size_t(n);
    }
    int saved = errno;
    close(fd);
    if (!ok) log_msg("could not write IR LED %s: %s", name, std::strerror(saved));
    return ok;
}

static bool apply_ir_off_live(bool feature_active) {
    if (!feature_active) return true;
    std::string state, brightness;
    if (!read_file(std::string(IR_LED_DIR) + "/led_state", state)) return false;
    if (!read_file(std::string(IR_LED_DIR) + "/brightness", brightness)) return false;
    if (trim(state) != "Enable" && trim(brightness) == "0") return true;
    bool was_enabled = trim(state) == "Enable";
    if (!write_ir_attr("brightness", "0\n")) return false;
    if (was_enabled && !write_ir_attr("led_state", "0\n")) return false;
    if (!read_file(std::string(IR_LED_DIR) + "/led_state", state)) return false;
    if (!read_file(std::string(IR_LED_DIR) + "/brightness", brightness)) return false;
    return trim(state) != "Enable" && trim(brightness) == "0";
}

// The mp3317 driver ignores its standard brightness attribute while the
// emitters are enabled; its "Current Set/led_current" attribute takes
// "<left> <right>" 12-bit codes and updates the live current immediately.
static bool apply_ir_live(int raw, bool feature_active, bool floods_enabled) {
    if (!feature_active) return true; // preference saved for next activation
    if (!floods_enabled) return apply_ir_off_live(true);
    raw = clamp_pos(raw, IR_RAW_MIN, IR_RAW_CAP);
    std::string state;
    if (!read_file(std::string(IR_LED_DIR) + "/led_state", state)) return false;
    if (trim(state) != "Enable") {
        if (!write_ir_attr("led_state", "1\n")) return false;
        if (!read_file(std::string(IR_LED_DIR) + "/led_state", state)) return false;
        if (trim(state) != "Enable") return false;
    }
    std::string live;
    if (read_file(std::string(IR_LED_DIR) + "/brightness", live)) {
        try {
            if (std::stoi(trim(live)) == raw) return true;
        } catch (...) {
        }
    }
    if (!write_ir_attr("Current Set/led_current",
                       std::to_string(raw) + " " + std::to_string(raw) + "\n"))
        return false;
    if (!read_file(std::string(IR_LED_DIR) + "/brightness", live)) return false;
    try {
        return std::stoi(trim(live)) == raw;
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// Manual tracking-camera exposure preference + short-lived XRService lease.
// The panel persists the preference locally (like IR brightness/positions)
// and refreshes the shared-memory lease while Night Vision is on. The backend
// watchdog also refreshes the same lease, so closing the panel or the dashboard
// does not drop manual exposure; a dead XRService hook restores auto exposure
// when the lease expires.
// ---------------------------------------------------------------------------

static constexpr int EXPOSURE_MIN_US = static_cast<int>(NIGHTVISION_EXPOSURE_MIN_US);
static constexpr int EXPOSURE_MAX_US = static_cast<int>(NIGHTVISION_EXPOSURE_MAX_US);
static constexpr int EXPOSURE_DEFAULT_US = static_cast<int>(NIGHTVISION_EXPOSURE_DEFAULT_US);

struct ManualExposureSetting {
    bool enabled = false;
    int exposure_us = EXPOSURE_DEFAULT_US;
};

struct ExposureHookControl {
    NightvisionExposureCtl *ctl = nullptr;
    void *map = nullptr;
    bool map_error_logged = false;
    bool lock_error_logged = false;
};

static std::string manual_exposure_path() { return home_path(".config/frame-nightvision/manual-exposure"); }
static std::string manual_exposure_lock_path() { return manual_exposure_path() + ".lock"; }

static int clamp_exposure_us(int us) { return clamp_pos(us, EXPOSURE_MIN_US, EXPOSURE_MAX_US); }

static ManualExposureSetting read_manual_exposure_setting() {
    ManualExposureSetting s;
    std::string text;
    if (!read_file(manual_exposure_path(), text)) return s;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string raw = trim(line.substr(eq + 1));
        if (raw.empty()) continue;
        for (char &ch : key) {
            if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        }
        if (key == "enabled") {
            std::string val = raw;
            for (char &ch : val) {
                if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
            }
            s.enabled = (val == "1" || val == "true" || val == "yes" || val == "on");
        } else if (key == "exposure_us") {
            try {
                long long v = std::stoll(raw);
                s.exposure_us = clamp_exposure_us(int(std::max<long long>(0, std::min<long long>(1000000, v))));
            } catch (...) {
            }
        }
    }
    return s;
}

static std::string manual_exposure_text(const ManualExposureSetting &s) {
    std::ostringstream ss;
    ss << "enabled=" << (s.enabled ? 1 : 0) << "\n";
    ss << "exposure_us=" << clamp_exposure_us(s.exposure_us) << "\n";
    return ss.str();
}

static bool write_manual_exposure_file(const ManualExposureSetting &s) {
    return atomic_write(manual_exposure_path(), manual_exposure_text(s), 0644);
}

static int manual_exposure_lock_acquire() {
    std::error_code ec;
    std::filesystem::path p(manual_exposure_lock_path());
    std::filesystem::create_directories(p.parent_path(), ec);
    int fd = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    return fd;
}

static void manual_exposure_lock_release(int fd) {
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

static uint32_t panel_monotonic_ms32() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<uint32_t>(static_cast<uint64_t>(ts.tv_sec) * 1000ull +
                                 static_cast<uint64_t>(ts.tv_nsec) / 1000000ull);
}

static NightvisionExposureCtl *exposure_ctl_ensure(ExposureHookControl &state) {
    if (state.ctl) return state.ctl;
    int fd = open(NIGHTVISION_EXPOSURE_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return nullptr;
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        close(fd);
        return nullptr;
    }
    if (st.st_size < static_cast<off_t>(sizeof(NightvisionExposureCtl)) &&
        ftruncate(fd, static_cast<off_t>(sizeof(NightvisionExposureCtl))) != 0) {
        close(fd);
        return nullptr;
    }
    void *p = mmap(nullptr, sizeof(NightvisionExposureCtl), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    auto *c = static_cast<NightvisionExposureCtl *>(p);
    if (c->magic != NIGHTVISION_EXPOSURE_MAGIC || c->version != NIGHTVISION_EXPOSURE_VERSION) {
        memset(c, 0, sizeof(*c));
        c->version = NIGHTVISION_EXPOSURE_VERSION;
        __atomic_store_n(&c->magic, NIGHTVISION_EXPOSURE_MAGIC, __ATOMIC_RELEASE);
    }
    state.ctl = c;
    state.map = p;
    return c;
}

static void exposure_ctl_write(ExposureHookControl &state, bool active, int exposure_us) {
    NightvisionExposureCtl *c = exposure_ctl_ensure(state);
    if (!c) {
        if (!state.map_error_logged) {
            state.map_error_logged = true;
            log_msg("manual exposure: could not open lease control: %s", std::strerror(errno));
        }
        return;
    }
    exposure_us = clamp_exposure_us(exposure_us);
    __atomic_store_n(&c->exposure_us, static_cast<uint32_t>(exposure_us), __ATOMIC_RELAXED);
    if (active) {
        __atomic_store_n(&c->pid, static_cast<uint32_t>(getpid()), __ATOMIC_RELAXED);
        __atomic_store_n(&c->enabled, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&c->heartbeat_ms, panel_monotonic_ms32(), __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&c->heartbeat_ms, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->enabled, 0u, __ATOMIC_RELAXED);
    }
}

static void manual_exposure_refresh(ExposureHookControl &state, bool nv_active) {
    int lock_fd = manual_exposure_lock_acquire();
    if (lock_fd < 0) {
        if (!state.lock_error_logged) {
            state.lock_error_logged = true;
            log_msg("manual exposure: could not lock preference: %s", std::strerror(errno));
        }
        return;
    }
    state.lock_error_logged = false;
    ManualExposureSetting s = read_manual_exposure_setting();
    exposure_ctl_write(state, nv_active && s.enabled, s.exposure_us);
    manual_exposure_lock_release(lock_fd);
}

static bool manual_exposure_save(ExposureHookControl &state, bool nv_active, const ManualExposureSetting &setting) {
    ManualExposureSetting clean = setting;
    clean.exposure_us = clamp_exposure_us(clean.exposure_us);
    int lock_fd = manual_exposure_lock_acquire();
    if (lock_fd < 0) {
        if (!state.lock_error_logged) {
            state.lock_error_logged = true;
            log_msg("manual exposure: could not lock preference: %s", std::strerror(errno));
        }
        return false;
    }
    state.lock_error_logged = false;
    bool ok = write_manual_exposure_file(clean);
    exposure_ctl_write(state, ok && nv_active && clean.enabled, clean.exposure_us);
    manual_exposure_lock_release(lock_fd);
    return ok;
}

static void stop_exposure_hook(ExposureHookControl &state) {
    // Leave the shared lease alone when the panel exits: the backend watchdog
    // may still be refreshing it for Night Vision. If nothing else refreshes
    // it, the 3 s lease expires and the XRService hook restores auto exposure.
    if (state.map) {
        munmap(state.map, sizeof(NightvisionExposureCtl));
        state.map = nullptr;
        state.ctl = nullptr;
    }
}

static bool run_command_quiet(const std::vector<std::string> &args) {
    if (args.empty()) return false;
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        std::vector<char *> argv;
        for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    if (pid < 0) return false;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool run_command_capture(const std::vector<std::string> &args, std::string &out,
                                int timeout_ms) {
    out.clear();
    if (args.empty()) return false;
    int pfd[2];
    if (pipe(pfd) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        std::vector<char *> argv;
        for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return false;
    }
    struct pollfd p = {pfd[0], POLLIN, 0};
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool timed_out = false;
    while (true) {
        auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
        if (remain <= 0) {
            timed_out = true;
            break;
        }
        int pr = poll(&p, 1, int(remain));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        char buf[512];
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n > 0) {
            if (out.size() < 8192) out.append(buf, size_t(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    if (timed_out) kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    return !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool read_vrcmd_int(const char *key, int &value) {
    std::string out;
    if (!run_command_capture({VRCMD, "--settings-int", key}, out, 1500)) return false;
    const std::string prefix = std::string(key) + "=";
    std::istringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (line.rfind(prefix, 0) != 0) continue;
        try {
            value = std::stoi(trim(line.substr(prefix.size())));
            return true;
        } catch (...) {
            return false;
        }
    }
    return false;
}

// In Auto (2) XRService modulates the IR emitter pulse width with camera
// exposure, so a nearby IR floodlight drives the emitters off and dark scenes
// drive them to high beam. Keep the live mode Enabled (1) only while Night
// Vision is active; the backend snapshot/restores the original mode on off.
static void reassert_panel_ir_emitter_mode() {
    int mode = -1;
    if (!read_vrcmd_int(IR_EMITTER_MODE_KEY, mode)) return;
    if (mode == IR_EMITTER_MODE_ENABLED) return;
    if (!run_command_quiet({VRCMD, "--set-settings-int", IR_EMITTER_MODE_KEY,
                            std::to_string(IR_EMITTER_MODE_ENABLED)})) {
        log_msg("could not reassert IR emitter mode Enabled (live mode was %d)", mode);
    }
}

// The backend holds the state-dir lock for the whole on/off/side action; skip
// reasserting while a command is in flight so a CLI toggle cannot race the
// panel into undoing the restored LED/mode state.
static bool backend_command_running() {
    std::string path = state_dir() + "/lock";
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    bool busy = flock(fd, LOCK_EX | LOCK_NB) != 0;
    if (!busy) flock(fd, LOCK_UN);
    close(fd);
    return busy;
}

// Keep the inert XRService preload + systemd drop-in attached to the Night
// Vision app.  This makes the hook dormant-but-preloaded on future SteamVR
// starts and self-heals missing/mangled user files after SteamOS updates.
static bool ensure_sidecam_preload(bool log_changes) {
    bool changed = false;
    const std::string hook = sidecam_hook_path();
    const std::string backup = asset_dir() + "/libsidecam-hook.so";
    const std::string legacy = home_path(".local/lib/sidecam/libsidecam-hook.so");
    struct stat st{};
    bool have_runtime = stat(hook.c_str(), &st) == 0 && st.st_size > 0;
    if (!have_runtime) {
        std::string data;
        if (read_file(backup, data) || read_file(legacy, data)) {
            if (!data.empty() && atomic_write(hook, data, 0755)) {
                have_runtime = true;
                changed = true;
                if (log_changes) log_msg("restored side-camera hook library from app assets");
            }
        }
    }
    if (have_runtime) {
        struct stat bst{};
        if (stat(backup.c_str(), &bst) != 0 || bst.st_size <= 0) {
            std::string data;
            if (read_file(hook, data) && !data.empty() && atomic_write(backup, data, 0755)) changed = true;
        }
    }
    if (!have_runtime) {
        if (log_changes) log_msg("side-camera hook unavailable; cannot install preload drop-in");
        return changed;
    }
    const std::string dropin = sidecam_dropin_path();
    const std::string want = "# Managed by frame-nightvision side-camera view and dashboard app\n"
                             "[Service]\n"
                             "Environment=\"LD_PRELOAD=" + hook + "\"\n";
    std::string old;
    bool same = read_file(dropin, old) && old == want;
    if (!same) {
        if (atomic_write(dropin, want, 0644)) {
            changed = true;
            if (log_changes) log_msg("installed side-camera preload drop-in");
        }
    }
    if (changed) {
        std::vector<std::string> reload_args;
        reload_args.push_back("/usr/bin/systemctl");
        reload_args.push_back("--user");
        reload_args.push_back("daemon-reload");
        bool ok = run_command_quiet(reload_args);
        if (log_changes) log_msg("systemctl --user daemon-reload: %s", ok ? "ok" : "failed");
    }
    return changed;
}

// ---------------------------------------------------------------------------
// Tiny CPU canvas with anti-aliased rounded rectangles and FreeType text.
// ---------------------------------------------------------------------------

struct Color {
    uint8_t r = 0, g = 0, b = 0;
    float a = 1.0f;
};

static Color rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) { return Color{r, g, b, a}; }

struct Canvas {
    int w = 0, h = 0;
    std::vector<uint8_t> px;

    Canvas(int W, int H) : w(W), h(H), px(size_t(W) * size_t(H) * 4, 0) {}

    void blend(int x, int y, const Color &c, float cov) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        float sa = c.a * cov;
        if (sa <= 0.0f) return;
        if (sa > 1.0f) sa = 1.0f;
        uint8_t *p = &px[(size_t(y) * size_t(w) + size_t(x)) * 4];
        float da = float(p[3]) / 255.0f;
        float oa = sa + da * (1.0f - sa);
        if (oa <= 0.0f) {
            p[0] = p[1] = p[2] = p[3] = 0;
            return;
        }
        float inv = 1.0f / oa;
        p[0] = uint8_t(std::lround((c.r * sa + p[0] * da * (1.0f - sa)) * inv));
        p[1] = uint8_t(std::lround((c.g * sa + p[1] * da * (1.0f - sa)) * inv));
        p[2] = uint8_t(std::lround((c.b * sa + p[2] * da * (1.0f - sa)) * inv));
        p[3] = uint8_t(std::lround(oa * 255.0f));
    }

    void clear(const Color &c) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint8_t *p = &px[(size_t(y) * size_t(w) + size_t(x)) * 4];
                p[0] = c.r;
                p[1] = c.g;
                p[2] = c.b;
                p[3] = uint8_t(std::lround(std::max(0.0f, std::min(1.0f, c.a)) * 255.0f));
            }
    }

    void vertical_gradient(const Color &top, const Color &bottom) {
        for (int y = 0; y < h; y++) {
            float t = (h > 1) ? float(y) / float(h - 1) : 0.0f;
            Color c = rgba(uint8_t(std::lround(top.r + (bottom.r - top.r) * t)),
                           uint8_t(std::lround(top.g + (bottom.g - top.g) * t)),
                           uint8_t(std::lround(top.b + (bottom.b - top.b) * t)),
                           top.a + (bottom.a - top.a) * t);
            for (int x = 0; x < w; x++) blend(x, y, c, 1.0f);
        }
    }

    void fill_rect(float x, float y, float ww, float hh, const Color &c) {
        int x0 = std::max(0, int(std::floor(x)));
        int y0 = std::max(0, int(std::floor(y)));
        int x1 = std::min(w, int(std::ceil(x + ww)));
        int y1 = std::min(h, int(std::ceil(y + hh)));
        for (int py = y0; py < y1; py++)
            for (int pxx = x0; pxx < x1; pxx++) blend(pxx, py, c, 1.0f);
    }

    static float sd_round_rect(float px, float py, float x, float y, float ww, float hh, float r) {
        float cx = x + ww * 0.5f, cy = y + hh * 0.5f;
        float hx = ww * 0.5f, hy = hh * 0.5f;
        r = std::max(0.0f, std::min(r, std::min(hx, hy)));
        float qx = std::fabs(px - cx) - (hx - r);
        float qy = std::fabs(py - cy) - (hy - r);
        float ax = std::max(qx, 0.0f), ay = std::max(qy, 0.0f);
        return std::sqrt(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
    }

    void round_rect(float x, float y, float ww, float hh, float r, const Color &c) {
        int x0 = std::max(0, int(std::floor(x - 1.0f)));
        int y0 = std::max(0, int(std::floor(y - 1.0f)));
        int x1 = std::min(w, int(std::ceil(x + ww + 1.0f)));
        int y1 = std::min(h, int(std::ceil(y + hh + 1.0f)));
        for (int py = y0; py < y1; py++)
            for (int pxx = x0; pxx < x1; pxx++) {
                float d = sd_round_rect(pxx + 0.5f, py + 0.5f, x, y, ww, hh, r);
                float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
                if (cov > 0.0f) blend(pxx, py, c, cov);
            }
    }

    void round_rect_stroke(float x, float y, float ww, float hh, float r, float thickness, const Color &c) {
        int x0 = std::max(0, int(std::floor(x - 1.0f)));
        int y0 = std::max(0, int(std::floor(y - 1.0f)));
        int x1 = std::min(w, int(std::ceil(x + ww + 1.0f)));
        int y1 = std::min(h, int(std::ceil(y + hh + 1.0f)));
        float half = thickness * 0.5f;
        for (int py = y0; py < y1; py++)
            for (int pxx = x0; pxx < x1; pxx++) {
                float d = sd_round_rect(pxx + 0.5f, py + 0.5f, x, y, ww, hh, r);
                float cov = std::max(0.0f, std::min(1.0f, 0.5f - (std::fabs(d) - half)));
                if (cov > 0.0f) blend(pxx, py, c, cov);
            }
    }

    void circle(float cx, float cy, float radius, const Color &c) {
        int x0 = std::max(0, int(std::floor(cx - radius - 1.0f)));
        int y0 = std::max(0, int(std::floor(cy - radius - 1.0f)));
        int x1 = std::min(w, int(std::ceil(cx + radius + 1.0f)));
        int y1 = std::min(h, int(std::ceil(cy + radius + 1.0f)));
        for (int py = y0; py < y1; py++)
            for (int pxx = x0; pxx < x1; pxx++) {
                float d = std::hypot(float(pxx) + 0.5f - cx, float(py) + 0.5f - cy) - radius;
                float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
                if (cov > 0.0f) blend(pxx, py, c, cov);
            }
    }

    void circle_stroke(float cx, float cy, float radius, float thickness, const Color &c) {
        float half = thickness * 0.5f;
        float outer = radius + half + 1.0f;
        int x0 = std::max(0, int(std::floor(cx - outer)));
        int y0 = std::max(0, int(std::floor(cy - outer)));
        int x1 = std::min(w, int(std::ceil(cx + outer)));
        int y1 = std::min(h, int(std::ceil(cy + outer)));
        for (int py = y0; py < y1; py++)
            for (int pxx = x0; pxx < x1; pxx++) {
                float d = std::fabs(std::hypot(float(pxx) + 0.5f - cx, float(py) + 0.5f - cy) - radius);
                float cov = std::max(0.0f, std::min(1.0f, 0.5f - (d - half)));
                if (cov > 0.0f) blend(pxx, py, c, cov);
            }
    }

    // Composite another canvas onto this one at integer coordinates.
    void composite(const Canvas &src, int dx, int dy, float opacity) {
        if (opacity <= 0.0f) return;
        for (int sy = 0; sy < src.h; sy++) {
            int ty = dy + sy;
            if (ty < 0 || ty >= h) continue;
            for (int sx = 0; sx < src.w; sx++) {
                int tx = dx + sx;
                if (tx < 0 || tx >= w) continue;
                const uint8_t *sp = &src.px[(size_t(sy) * size_t(src.w) + size_t(sx)) * 4];
                if (sp[3] == 0) continue;
                blend(tx, ty, rgba(sp[0], sp[1], sp[2], (float(sp[3]) / 255.0f) * opacity), 1.0f);
            }
        }
    }
};

// ---------------------------------------------------------------------------
// FreeType text renderer
// ---------------------------------------------------------------------------

struct Glyph {
    int left = 0, top = 0, w = 0, h = 0, advance = 0;
    std::vector<uint8_t> alpha;
};

class TextRenderer {
public:
    bool init() {
        if (FT_Init_FreeType(&lib_) != 0) return false;
        const char *regular = "/usr/share/fonts/noto/NotoSans-Regular.ttf";
        const char *bold = "/usr/share/fonts/noto/NotoSans-Bold.ttf";
        if (FT_New_Face(lib_, regular, 0, &faces_[0]) != 0) return false;
        if (FT_New_Face(lib_, bold, 0, &faces_[1]) != 0) return false;
        return true;
    }

    int cap_height(int face, int px) {
        auto k = std::make_pair(face, px);
        auto it = cap_.find(k);
        if (it != cap_.end()) return it->second;
        const Glyph &h = get(face, px, 'H');
        int ch = h.h > 0 ? h.h : int(std::lround(px * 0.7f));
        cap_[k] = ch;
        return ch;
    }

    int width(int face, int px, const std::string &s) {
        int total = 0;
        for (unsigned char c : s) total += get(face, px, c).advance;
        return total;
    }

    // y is the visual center of capital letters; align: 0=left, 1=center, 2=right.
    void draw(Canvas &cv, float x, float y_center, const std::string &s, int px, const Color &c, int face = 0,
              int align = 0) {
        if (!faces_[face]) return;
        int w = width(face, px, s);
        float start = x;
        if (align == 1) start -= w * 0.5f;
        else if (align == 2) start -= float(w);
        int baseline = int(std::lround(y_center + float(cap_height(face, px)) * 0.5f));
        int pen = int(std::lround(start));
        for (unsigned char ch : s) {
            const Glyph &g = get(face, px, ch);
            if (g.w > 0 && g.h > 0) {
                for (int row = 0; row < g.h; row++) {
                    const uint8_t *src = &g.alpha[size_t(row) * g.w];
                    int py = baseline - g.top + row;
                    for (int col = 0; col < g.w; col++) {
                        uint8_t a = src[col];
                        if (a) cv.blend(pen + g.left + col, py, c, float(a) / 255.0f);
                    }
                }
            }
            pen += g.advance;
        }
    }

private:
    FT_Library lib_ = nullptr;
    FT_Face faces_[2] = {nullptr, nullptr};
    std::unordered_map<uint64_t, Glyph> cache_;
    std::map<std::pair<int, int>, int> cap_;

    const Glyph &get(int face, int px, uint32_t ch) {
        uint64_t key = (uint64_t(face) << 48) | (uint64_t(px) << 32) | ch;
        auto it = cache_.find(key);
        if (it != cache_.end()) return it->second;
        Glyph g;
        FT_Face f = faces_[face];
        FT_Set_Pixel_Sizes(f, 0, uint32_t(px));
        if (FT_Load_Char(f, ch, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0) {
            FT_GlyphSlot slot = f->glyph;
            g.left = slot->bitmap_left;
            g.top = slot->bitmap_top;
            g.w = int(slot->bitmap.width);
            g.h = int(slot->bitmap.rows);
            g.advance = int(slot->advance.x >> 6);
            if (g.w > 0 && g.h > 0) {
                g.alpha.resize(size_t(g.w) * size_t(g.h));
                for (int row = 0; row < g.h; row++) {
                    memcpy(&g.alpha[size_t(row) * g.w], slot->bitmap.buffer + size_t(row) * slot->bitmap.pitch,
                           size_t(g.w));
                }
            }
        } else {
            g.advance = px / 2;
        }
        auto res = cache_.emplace(key, std::move(g));
        return res.first->second;
    }
};

// ---------------------------------------------------------------------------
// PNG output (zlib only)
// ---------------------------------------------------------------------------

static void append_be32(std::string &s, uint32_t v) {
    s.push_back(char((v >> 24) & 0xff));
    s.push_back(char((v >> 16) & 0xff));
    s.push_back(char((v >> 8) & 0xff));
    s.push_back(char(v & 0xff));
}

static void png_chunk(std::string &out, const char type[4], const std::string &data) {
    append_be32(out, uint32_t(data.size()));
    out.append(type, 4);
    out.append(data);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef *>(type), 4);
    if (!data.empty()) crc = crc32(crc, reinterpret_cast<const Bytef *>(data.data()), uInt(data.size()));
    append_be32(out, uint32_t(crc));
}

static bool write_png(const std::string &path, const Canvas &c) {
    std::string raw;
    raw.reserve((size_t(c.w) * 4 + 1) * size_t(c.h));
    for (int y = 0; y < c.h; y++) {
        raw.push_back('\0');
        const uint8_t *row = &c.px[size_t(y) * size_t(c.w) * 4];
        raw.append(reinterpret_cast<const char *>(row), size_t(c.w) * 4);
    }
    uLongf zlen = compressBound(uLong(raw.size()));
    std::string z(zlen, '\0');
    if (compress2(reinterpret_cast<Bytef *>(&z[0]), &zlen, reinterpret_cast<const Bytef *>(raw.data()), uLong(raw.size()),
                  Z_BEST_SPEED) != Z_OK)
        return false;
    z.resize(zlen);

    std::string out;
    out.append("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    append_be32(ihdr, uint32_t(c.w));
    append_be32(ihdr, uint32_t(c.h));
    ihdr.push_back(8); // bit depth
    ihdr.push_back(6); // RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", "");
    return atomic_write(path, out);
}

// ---------------------------------------------------------------------------
// Vulkan texture uploader for the overlay (same approach as sidecam_viewer)
// ---------------------------------------------------------------------------

#define VK_CHECK(x)                                                                                                    \
    do {                                                                                                               \
        VkResult r_ = (x);                                                                                             \
        if (r_ != VK_SUCCESS) {                                                                                        \
            log_msg("Vulkan call failed: %s (%d)", #x, int(r_));                                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static std::vector<std::string> split_ws(const std::string &s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

struct VkUploader {
    VkInstance instance{};
    VkPhysicalDevice pdev{};
    VkDevice dev{};
    VkQueue queue{};
    uint32_t family = 0;
    VkCommandPool pool{};
    struct Slot {
        VkImage image{};
        VkDeviceMemory image_mem{};
        VkBuffer staging{};
        VkDeviceMemory staging_mem{};
        void *mapped = nullptr;
        VkCommandBuffer cmd{};
        VkFence fence{};
        bool initialized = false;
    } slots[2];
    int next = 0;
    uint32_t w = 0, h = 0;

    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties p;
        vkGetPhysicalDeviceMemoryProperties(pdev, &p);
        for (uint32_t i = 0; i < p.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
        log_msg("no suitable Vulkan memory type");
        exit(1);
    }

    void init(uint32_t width, uint32_t height) {
        w = width;
        h = height;
        char buf[4096] = {};
        vr::VRCompositor()->GetVulkanInstanceExtensionsRequired(buf, sizeof(buf));
        auto iext_s = split_ws(buf);
        std::vector<const char *> iext;
        for (auto &s : iext_s) iext.push_back(s.c_str());
        log_msg("vulkan instance extensions: %s", buf);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "frame-nightvision-panel";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = uint32_t(iext.size());
        ici.ppEnabledExtensionNames = iext.data();
        VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));

        uint64_t out = 0;
        vr::VRSystem()->GetOutputDevice(&out, vr::TextureType_Vulkan, instance);
        pdev = reinterpret_cast<VkPhysicalDevice>(out);
        if (!pdev) {
            uint32_t n = 1;
            vkEnumeratePhysicalDevices(instance, &n, &pdev);
        }
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pdev, &props);
        log_msg("vulkan device: %s", props.deviceName);

        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pdev, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qf(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(pdev, &nq, qf.data());
        for (uint32_t i = 0; i < nq; i++)
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                family = i;
                break;
            }

        memset(buf, 0, sizeof(buf));
        vr::VRCompositor()->GetVulkanDeviceExtensionsRequired(pdev, buf, sizeof(buf));
        auto dext_s = split_ws(buf);
        std::vector<const char *> dext;
        for (auto &s : dext_s) dext.push_back(s.c_str());
        log_msg("vulkan device extensions: %s", buf);
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(dext.size());
        dci.ppEnabledExtensionNames = dext.data();
        VK_CHECK(vkCreateDevice(pdev, &dci, nullptr, &dev));
        vkGetDeviceQueue(dev, family, 0, &queue);

        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(dev, &pci, nullptr, &pool));

        for (auto &s : slots) {
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = VK_FORMAT_R8G8B8A8_UNORM;
            ii.extent = {w, h, 1};
            ii.mipLevels = 1;
            ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VK_CHECK(vkCreateImage(dev, &ii, nullptr, &s.image));
            VkMemoryRequirements mr;
            vkGetImageMemoryRequirements(dev, s.image, &mr);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VK_CHECK(vkAllocateMemory(dev, &ai, nullptr, &s.image_mem));
            VK_CHECK(vkBindImageMemory(dev, s.image, s.image_mem, 0));

            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = VkDeviceSize(w) * h * 4;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            VK_CHECK(vkCreateBuffer(dev, &bi, nullptr, &s.staging));
            vkGetBufferMemoryRequirements(dev, s.staging, &mr);
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex =
                mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VK_CHECK(vkAllocateMemory(dev, &ai, nullptr, &s.staging_mem));
            VK_CHECK(vkBindBufferMemory(dev, s.staging, s.staging_mem, 0));
            VK_CHECK(vkMapMemory(dev, s.staging_mem, 0, bi.size, 0, &s.mapped));

            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            VK_CHECK(vkAllocateCommandBuffers(dev, &cai, &s.cmd));
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            VK_CHECK(vkCreateFence(dev, &fci, nullptr, &s.fence));
        }
    }

    static void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                        VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = from;
        b.newLayout = to;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &b);
    }

    vr::EVROverlayError present(vr::VROverlayHandle_t overlay, const uint8_t *pixels) {
        Slot &s = slots[next];
        next ^= 1;
        VK_CHECK(vkWaitForFences(dev, 1, &s.fence, VK_TRUE, UINT64_MAX));
        VK_CHECK(vkResetFences(dev, 1, &s.fence));
        memcpy(s.mapped, pixels, size_t(w) * h * 4);

        VkCommandBufferBeginInfo bb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(s.cmd, &bb));
        barrier(s.cmd, s.image, s.initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(s.cmd, s.staging, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(s.cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VK_CHECK(vkEndCommandBuffer(s.cmd));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s.cmd;
        VK_CHECK(vkQueueSubmit(queue, 1, &si, s.fence));
        VK_CHECK(vkWaitForFences(dev, 1, &s.fence, VK_TRUE, UINT64_MAX));
        s.initialized = true;

        vr::VRVulkanTextureData_t data{};
        data.m_nImage = uint64_t(s.image);
        data.m_pDevice = dev;
        data.m_pPhysicalDevice = pdev;
        data.m_pInstance = instance;
        data.m_pQueue = queue;
        data.m_nQueueFamilyIndex = family;
        data.m_nWidth = w;
        data.m_nHeight = h;
        data.m_nFormat = VK_FORMAT_R8G8B8A8_UNORM;
        data.m_nSampleCount = 1;
        vr::Texture_t tex{&data, vr::TextureType_Vulkan, vr::ColorSpace_Auto};
        return vr::VROverlay()->SetOverlayTexture(overlay, &tex);
    }
};

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

enum ControlId {
    CTL_NONE = 0,
    CTL_NV,
    CTL_SIDE,
    CTL_RESET_POS,
    CTL_MANUAL_EXP,
    CTL_IR_FLOODS,
    CTL_SLIDER_EDGE,
    CTL_SLIDER_VERTICAL,
    CTL_SLIDER_SCALE,
    CTL_SLIDER_IR,
    CTL_SLIDER_EXPOSURE,
};

static bool is_slider_control(ControlId id) {
    return id == CTL_SLIDER_EDGE || id == CTL_SLIDER_VERTICAL || id == CTL_SLIDER_SCALE;
}

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && px <= x + w && py >= y && py <= y + h; }
};

struct Controls {
    Rect nv{556, 111, 188, 48};
    Rect ir_floods{58, 168, 104, 26};
    Rect slider_ir{178, 166, 564, 30};
    Rect manual_exp{58, 203, 104, 26};
    Rect slider_exposure{178, 201, 564, 30};
    Rect side{556, 291, 188, 58};
    Rect reset_pos{630, 466, 112, 24};
    Rect slider_edge{58, 504, 684, 30};
    Rect slider_vertical{58, 538, 684, 30};
    Rect slider_scale{58, 572, 684, 30};
};

static int preview_edge_phys_max(const SidePositions &p) {
    int pw = 0, ph = 0;
    preview_size(p.scale, pw, ph);
    return VIEW_TEX_W / 2 - pw; // touch at centre, never overlap
}

static int preview_edge_max(const SidePositions &p) {
    return preview_edge_phys_max(p) - POS_EDGE_PHYS_MIN;
}

static int preview_y_max(const SidePositions &p) {
    (void)p;
    return POS_Y_PHYS_MAX - POS_Y_PHYS_MIN;
}

static int shared_edge_inset(const SidePositions &p) {
    int pw = 0, ph = 0;
    preview_size(p.scale, pw, ph);
    int edge_max = preview_edge_phys_max(p);
    int left_inset = clamp_pos(p.left_x, POS_EDGE_PHYS_MIN, edge_max);
    int right_inset = clamp_pos(VIEW_TEX_W - (p.right_x + pw), POS_EDGE_PHYS_MIN, edge_max);
    return (left_inset + right_inset + 1) / 2 - POS_EDGE_PHYS_MIN;
}

static int shared_vertical(const SidePositions &p) {
    int y = clamp_pos((p.left_y + p.right_y + 1) / 2, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
    return y - POS_Y_PHYS_MIN;
}

static int shared_scale(const SidePositions &p) {
    return clamp_pos(p.scale, POS_SCALE_MIN, POS_SCALE_MAX);
}

static void set_shared_edge_inset(SidePositions &p, int slider_value) {
    int inset_max = preview_edge_phys_max(p);
    int inset = clamp_pos(slider_value + POS_EDGE_PHYS_MIN, POS_EDGE_PHYS_MIN, inset_max);
    int pw = 0, ph = 0;
    preview_size(p.scale, pw, ph);
    int max_x = VIEW_TEX_W - pw;
    p.left_x = inset;
    p.right_x = max_x - inset;
    clamp_side_positions(p);
}

static void set_shared_vertical(SidePositions &p, int slider_value) {
    int y = clamp_pos(slider_value + POS_Y_PHYS_MIN, POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
    p.left_y = y;
    p.right_y = y;
    clamp_side_positions(p);
}

static void set_shared_scale(SidePositions &p, int scale) {
    scale = clamp_pos(scale, POS_SCALE_MIN, POS_SCALE_MAX);
    if (scale == p.scale) return;
    int old_w = 0, old_h = 0, new_w = 0, new_h = 0;
    preview_size(p.scale, old_w, old_h);
    preview_size(scale, new_w, new_h);
    // Keep each preview's inset from its screen edge and its physical vertical
    // center.  Vertical position is normalised 0..500 across the available
    // travel, so remap it when the preview size (and travel span) changes.
    int left_gap = p.left_x;
    int right_gap = VIEW_TEX_W - (p.right_x + old_w);
    auto physical_center = [&](int y, int ph) {
        return VIEW_TOP_M - (double(y) * double(VIEW_TEX_H - ph) / double(POS_Y_MAX) + double(ph) * 0.5) * VIEW_PIXEL_M;
    };
    auto y_from_physical_center = [&](double center_m, int ph) {
        double span = double(VIEW_TEX_H - ph);
        double y = double(POS_Y_MAX) * (((VIEW_TOP_M - center_m) / VIEW_PIXEL_M - double(ph) * 0.5) / span);
        return clamp_pos(int(std::lround(y)), POS_Y_PHYS_MIN, POS_Y_PHYS_MAX);
    };
    double left_center = physical_center(p.left_y, old_h);
    double right_center = physical_center(p.right_y, old_h);
    p.scale = scale;
    p.left_x = left_gap;
    p.right_x = VIEW_TEX_W - new_w - right_gap;
    p.left_y = y_from_physical_center(left_center, new_h);
    p.right_y = y_from_physical_center(right_center, new_h);
    clamp_side_positions(p);
}

static const Rect *slider_rect_for(const Controls &c, ControlId id) {
    switch (id) {
    case CTL_SLIDER_EDGE: return &c.slider_edge;
    case CTL_SLIDER_VERTICAL: return &c.slider_vertical;
    case CTL_SLIDER_SCALE: return &c.slider_scale;
    default: return nullptr;
    }
}

static int slider_value(const SidePositions &p, ControlId id) {
    switch (id) {
    case CTL_SLIDER_EDGE: return shared_edge_inset(p);
    case CTL_SLIDER_VERTICAL: return shared_vertical(p);
    case CTL_SLIDER_SCALE: return p.scale;
    default: return 0;
    }
}

static void slider_set_value(SidePositions &p, ControlId id, int value) {
    switch (id) {
    case CTL_SLIDER_EDGE: set_shared_edge_inset(p, value); break;
    case CTL_SLIDER_VERTICAL: set_shared_vertical(p, value); break;
    case CTL_SLIDER_SCALE: set_shared_scale(p, value); break;
    default: break;
    }
}

static void slider_range(const SidePositions &p, ControlId id, int &lo, int &hi) {
    if (id == CTL_SLIDER_EDGE) {
        lo = POS_EDGE_MIN;
        hi = preview_edge_max(p);
    } else if (id == CTL_SLIDER_VERTICAL) {
        lo = POS_Y_MIN;
        hi = preview_y_max(p);
    } else {
        lo = POS_SCALE_MIN;
        hi = POS_SCALE_MAX;
    }
}

static constexpr float SLIDER_LABEL_W = 128.0f;
static constexpr float SLIDER_VALUE_W = 58.0f;

static void slider_track_bounds(const Rect &r, float &x0, float &x1) {
    x0 = r.x + SLIDER_LABEL_W;
    x1 = r.x + r.w - SLIDER_VALUE_W;
}

static int slider_value_from_mouse(const Controls &c, const SidePositions &p, ControlId id, float mx) {
    const Rect *r = slider_rect_for(c, id);
    if (!r) return 0;
    float x0 = 0, x1 = 0;
    slider_track_bounds(*r, x0, x1);
    float t = (mx - x0) / std::max(1.0f, x1 - x0);
    t = std::max(0.0f, std::min(1.0f, t));
    int lo = 0, hi = 0;
    slider_range(p, id, lo, hi);
    return int(std::lround(lo + t * float(hi - lo)));
}

static int ir_value_from_mouse(const Rect &r, float mx) {
    float x0 = 0, x1 = 0;
    slider_track_bounds(r, x0, x1);
    float t = (mx - x0) / std::max(1.0f, x1 - x0);
    t = std::max(0.0f, std::min(1.0f, t));
    return int(std::lround(IR_MA_MIN + t * float(IR_MA_MAX - IR_MA_MIN)));
}

static int exposure_value_from_mouse(const Rect &r, float mx) {
    float x0 = 0, x1 = 0;
    slider_track_bounds(r, x0, x1);
    float t = (mx - x0) / std::max(1.0f, x1 - x0);
    t = std::max(0.0f, std::min(1.0f, t));
    int us = int(std::lround(EXPOSURE_MIN_US + t * double(EXPOSURE_MAX_US - EXPOSURE_MIN_US)));
    us = ((us + 5) / 10) * 10;
    return clamp_exposure_us(us);
}

static std::string format_exposure_ms(int us) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f ms", double(clamp_exposure_us(us)) / 1000.0);
    return buf;
}

static ControlId hit_control(const Controls &c, float x, float y) {
    if (c.nv.contains(x, y)) return CTL_NV;
    if (c.side.contains(x, y)) return CTL_SIDE;
    if (c.ir_floods.contains(x, y)) return CTL_IR_FLOODS;
    if (c.slider_ir.contains(x, y)) return CTL_SLIDER_IR;
    if (c.manual_exp.contains(x, y)) return CTL_MANUAL_EXP;
    if (c.slider_exposure.contains(x, y)) return CTL_SLIDER_EXPOSURE;
    if (c.reset_pos.contains(x, y)) return CTL_RESET_POS;
    if (c.slider_edge.contains(x, y)) return CTL_SLIDER_EDGE;
    if (c.slider_vertical.contains(x, y)) return CTL_SLIDER_VERTICAL;
    if (c.slider_scale.contains(x, y)) return CTL_SLIDER_SCALE;
    return CTL_NONE;
}

// OpenVR delivers overlay mouse coordinates in GL space (origin at bottom-left),
// while the canvas and Controls rects use a top-left origin.
static void mouse_event_to_ui(const vr::VREvent_t &ev, float &x, float &y) {
    x = ev.data.mouse.x;
    y = float(TEX_H) - ev.data.mouse.y;
}

enum StatusKind {
    STATUS_IDLE,
    STATUS_BUSY,
    STATUS_OK,
    STATUS_ERROR,
};

struct UiModel {
    bool nv = false;
    bool side = false;
    bool nv_busy = false;
    bool side_busy = false;
    SidePositions pos;
    int ir_raw = IR_RAW_DEFAULT;
    bool ir_floods = true;
    bool manual_exposure = false;
    int exposure_us = EXPOSURE_DEFAULT_US;
    bool busy = false;
    float phase = 0.0f;
    ControlId hover = CTL_NONE;
    ControlId pressed = CTL_NONE;
    StatusKind status_kind = STATUS_IDLE;
    std::string status_text = "Ready";
};

static void apply_ir_ma(UiModel &m, int ma, bool &dirty) {
    int raw = ir_ma_to_raw(ma);
    if (raw == m.ir_raw) return;
    if (!write_ir_raw(raw)) {
        log_msg("could not save IR brightness preference");
        return;
    }
    m.ir_raw = raw;
    dirty = true;
    if (!apply_ir_live(raw, m.nv, m.ir_floods)) {
        log_msg("IR brightness saved, live apply deferred/failed (raw=%d)", raw);
    }
}

static void apply_ir_floods_enabled(UiModel &m, bool enabled, bool &dirty) {
    if (m.ir_floods == enabled) return;
    if (!write_ir_floods_enabled(enabled)) {
        log_msg("could not save IR floods switch preference");
        return;
    }
    m.ir_floods = enabled;
    dirty = true;
    if (!apply_ir_live(m.ir_raw, m.nv, m.ir_floods)) {
        log_msg("IR floods switch %s saved, live apply deferred/failed",
                enabled ? "ON" : "OFF");
    }
}

static void apply_manual_exposure_value(UiModel &m, ExposureHookControl &ctl, int us, bool &dirty) {
    us = clamp_exposure_us(us);
    if (us == m.exposure_us) return;
    ManualExposureSetting setting{m.manual_exposure, us};
    if (!manual_exposure_save(ctl, m.nv, setting)) {
        log_msg("could not save manual exposure preference");
        return;
    }
    m.exposure_us = us;
    dirty = true;
}

static void apply_manual_exposure_enabled(UiModel &m, ExposureHookControl &ctl, bool enabled, bool &dirty) {
    if (m.manual_exposure == enabled) return;
    ManualExposureSetting setting{enabled, m.exposure_us};
    if (!manual_exposure_save(ctl, m.nv, setting)) {
        log_msg("could not save manual exposure preference");
        return;
    }
    m.manual_exposure = enabled;
    dirty = true;
}

static std::string upper_ascii(std::string s) {
    for (char &c : s)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return s;
}

static void draw_lens(Canvas &cv, float cx, float cy, float radius) {
    // Soft glow around the lens.
    cv.circle(cx, cy, radius * 1.48f, rgba(63, 224, 138, 0.045f));
    cv.circle(cx, cy, radius * 1.22f, rgba(63, 224, 138, 0.07f));
    // Outer lens ring.
    cv.circle(cx, cy, radius, rgba(11, 30, 21, 1.0f));
    cv.circle_stroke(cx, cy, radius * 0.94f, radius * 0.10f, rgba(68, 226, 139, 0.98f));
    // Iris.
    float inner = radius * 0.56f;
    cv.circle(cx, cy, inner, rgba(20, 70, 47, 1.0f));
    cv.circle_stroke(cx, cy, inner, radius * 0.065f, rgba(52, 190, 121, 0.95f));
    // Pupil.
    cv.circle(cx, cy, radius * 0.27f, rgba(4, 17, 10, 1.0f));
    // Catch light.
    cv.circle(cx - radius * 0.34f, cy - radius * 0.34f, radius * 0.105f, rgba(208, 255, 227, 0.92f));
    cv.circle(cx + radius * 0.33f, cy + radius * 0.37f, radius * 0.045f, rgba(146, 255, 192, 0.6f));
}

// Soft elliptical falloff used for the Splinter Cell-style green lens flares.
static void soft_glow_ellipse(Canvas &cv, float cx, float cy, float rx, float ry, const Color &c, float strength) {
    if (rx <= 0.0f || ry <= 0.0f || strength <= 0.0f) return;
    int x0 = std::max(0, int(std::floor(cx - rx)));
    int y0 = std::max(0, int(std::floor(cy - ry)));
    int x1 = std::min(cv.w, int(std::ceil(cx + rx)));
    int y1 = std::min(cv.h, int(std::ceil(cy + ry)));
    for (int py = y0; py < y1; py++) {
        float dy = (float(py) + 0.5f - cy) / ry;
        for (int pxx = x0; pxx < x1; pxx++) {
            float dx = (float(pxx) + 0.5f - cx) / rx;
            float d2 = dx * dx + dy * dy;
            if (d2 >= 1.0f) continue;
            float f = 1.0f - std::sqrt(d2);
            f = f * f * (3.0f - 2.0f * f);
            cv.blend(pxx, py, c, strength * f);
        }
    }
}

static void draw_spotlight_glow(Canvas &cv, float cx, float cy, float s) {
    // Wide anamorphic flare and vertical streak, then a tight green halo.
    soft_glow_ellipse(cv, cx, cy, 58.0f * s, 3.0f * s, rgba(22, 255, 82), 0.30f);
    soft_glow_ellipse(cv, cx, cy, 30.0f * s, 6.2f * s, rgba(44, 255, 104), 0.24f);
    soft_glow_ellipse(cv, cx, cy, 3.2f * s, 42.0f * s, rgba(22, 255, 82), 0.18f);
    soft_glow_ellipse(cv, cx, cy, 20.0f * s, 17.0f * s, rgba(26, 228, 82), 0.78f);
    soft_glow_ellipse(cv, cx, cy, 10.0f * s, 10.0f * s, rgba(92, 255, 140), 0.95f);
}

static void draw_spotlight_core(Canvas &cv, float cx, float cy, float s) {
    cv.circle_stroke(cx, cy, 11.4f * s, 1.0f * s, rgba(34, 186, 78, 0.58f));
    cv.circle_stroke(cx, cy, 8.5f * s, 1.6f * s, rgba(92, 255, 142, 0.98f));
    cv.circle(cx, cy, 4.9f * s, rgba(8, 84, 32, 1.0f));
    soft_glow_ellipse(cv, cx, cy, 4.5f * s, 4.5f * s, rgba(214, 255, 230), 1.0f);
    cv.circle(cx, cy, 2.1f * s, rgba(252, 255, 252, 1.0f));
}

// Stylized Steam Frame headset: black visor and halo strap with six green
// spotlight flares at the camera/IR sensor positions.
static void draw_frame_headset(Canvas &cv, float cx, float cy, float s) {
    soft_glow_ellipse(cv, cx, cy + 8.0f * s, 160.0f * s, 122.0f * s,
                      rgba(14, 190, 66), 0.16f);

    // Halo strap behind the visor.
    cv.round_rect(cx - 38.0f * s, cy - 82.0f * s, 76.0f * s, 60.0f * s, 27.0f * s,
                  rgba(7, 11, 9, 1.0f));
    cv.round_rect_stroke(cx - 38.0f * s, cy - 82.0f * s, 76.0f * s, 60.0f * s,
                         27.0f * s, 1.5f * s, rgba(24, 42, 31, 1.0f));

    // Side arms / hinges.
    cv.round_rect(cx - 113.0f * s, cy - 17.0f * s, 26.0f * s, 44.0f * s, 11.0f * s,
                  rgba(6, 9, 7, 1.0f));
    cv.round_rect(cx + 87.0f * s, cy - 17.0f * s, 26.0f * s, 44.0f * s, 11.0f * s,
                  rgba(6, 9, 7, 1.0f));
    cv.round_rect_stroke(cx - 113.0f * s, cy - 17.0f * s, 26.0f * s, 44.0f * s,
                         11.0f * s, 1.2f * s, rgba(19, 33, 25, 1.0f));
    cv.round_rect_stroke(cx + 87.0f * s, cy - 17.0f * s, 26.0f * s, 44.0f * s,
                         11.0f * s, 1.2f * s, rgba(19, 33, 25, 1.0f));

    // Curved front visor.
    cv.round_rect(cx - 99.0f * s, cy - 37.0f * s, 198.0f * s, 84.0f * s, 40.0f * s,
                  rgba(2, 4, 3, 1.0f));
    cv.round_rect_stroke(cx - 99.0f * s, cy - 37.0f * s, 198.0f * s, 84.0f * s,
                         40.0f * s, 2.2f * s, rgba(21, 41, 30, 1.0f));
    cv.round_rect_stroke(cx - 95.0f * s, cy - 34.0f * s, 190.0f * s, 78.0f * s,
                         37.0f * s, 1.0f * s, rgba(47, 80, 61, 0.72f));
    cv.round_rect(cx - 88.0f * s, cy - 28.0f * s, 176.0f * s, 66.0f * s, 30.0f * s,
                  rgba(0, 1, 1, 1.0f));

    // Green light spilling along the lower rim.
    soft_glow_ellipse(cv, cx, cy + 38.0f * s, 88.0f * s, 8.0f * s,
                      rgba(36, 240, 96), 0.16f);

    static const float lights[6][2] = {
        {-48.0f, -15.0f}, {48.0f, -15.0f}, {-72.0f, 9.0f},
        {72.0f, 9.0f},    {-38.0f, 28.0f}, {38.0f, 28.0f},
    };
    for (const auto &p : lights) {
        float lx = cx + p[0] * s, ly = cy + p[1] * s;
        cv.circle(lx, ly, 9.0f * s, rgba(0, 0, 0, 1.0f));
        draw_spotlight_glow(cv, lx, ly, s);
    }
    for (const auto &p : lights) {
        draw_spotlight_core(cv, cx + p[0] * s, cy + p[1] * s, s);
    }
}

static void draw_brand_text(TextRenderer &tr, Canvas &cv, float x, float y, const std::string &s, int px,
                            int face, int align) {
    // Subtle green bloom behind crisp white lettering.
    tr.draw(cv, x - 1.2f, y, s, px, rgba(32, 230, 92, 0.16f), face, align);
    tr.draw(cv, x + 1.2f, y, s, px, rgba(32, 230, 92, 0.16f), face, align);
    tr.draw(cv, x, y + 1.0f, s, px, rgba(32, 230, 92, 0.16f), face, align);
    tr.draw(cv, x, y, s, px, rgba(244, 255, 247, 1.0f), face, align);
}

static void mask_rounded_icon(Canvas &cv, float x, float y, float w, float h, float r) {
    for (int py = 0; py < cv.h; py++) {
        for (int pxx = 0; pxx < cv.w; pxx++) {
            float d = Canvas::sd_round_rect(float(pxx) + 0.5f, float(py) + 0.5f, x, y, w, h, r);
            float cov = std::max(0.0f, std::min(1.0f, 0.5f - d));
            uint8_t *p = &cv.px[(size_t(py) * size_t(cv.w) + size_t(pxx)) * 4];
            p[3] = uint8_t(std::lround(float(p[3]) * cov));
        }
    }
}

// Draw the Splinter Frame app icon at any square size. Used both for the real
// 256 px icon asset and for the oversized, faded tactical watermark that sits
// behind the dashboard UI.
static void draw_app_icon(Canvas &icon, float size) {
    float k = size / 256.0f;
    icon.clear(rgba(0, 0, 0, 0));
    icon.vertical_gradient(rgba(4, 10, 6, 1.0f), rgba(0, 0, 0, 1.0f));
    icon.round_rect(0, 0, size, size, 54.0f * k, rgba(2, 7, 4, 1.0f));
    draw_frame_headset(icon, size * 0.5f, size * 0.5f, k);
    icon.round_rect_stroke(1.5f * k, 1.5f * k, 253.0f * k, 253.0f * k, 53.0f * k, 2.5f * k,
                           rgba(38, 112, 64, 0.9f));
    mask_rounded_icon(icon, 0.0f, 0.0f, size, size, 54.0f * k);
}

static void draw_tactical_corner(Canvas &cv, float x, float y, float sx, float sy, float len, float thick,
                                 const Color &c) {
    float hx = sx > 0.0f ? x : x - len;
    float vy = sy > 0.0f ? y : y - len;
    cv.fill_rect(hx, sy > 0.0f ? y : y - thick, len, thick, c);
    cv.fill_rect(sx > 0.0f ? x : x - thick, vy, thick, len, c);
}

static void draw_background(Canvas &cv) {
    cv.vertical_gradient(rgba(8, 24, 16, 1.0f), rgba(2, 7, 5, 1.0f));

    // Deep green pool behind the watermark plus cool corner shadows.
    soft_glow_ellipse(cv, 400.0f, 344.0f, 370.0f, 330.0f, rgba(19, 176, 82), 0.14f);
    soft_glow_ellipse(cv, 60.0f, 40.0f, 260.0f, 200.0f, rgba(22, 120, 66), 0.07f);
    soft_glow_ellipse(cv, 760.0f, 654.0f, 300.0f, 230.0f, rgba(15, 104, 60), 0.07f);

    // Fine tactical grid with brighter major lines, like a Splinter Cell HUD.
    const int grid = 40;
    for (int x = grid; x < cv.w; x += grid) {
        bool major = (x % (grid * 4)) == 0;
        cv.fill_rect(float(x), 0.0f, 1.0f, float(cv.h),
                     major ? rgba(86, 205, 142, 0.065f) : rgba(72, 170, 118, 0.035f));
    }
    for (int y = grid; y < cv.h; y += grid) {
        bool major = (y % (grid * 4)) == 0;
        cv.fill_rect(0.0f, float(y), float(cv.w), 1.0f,
                     major ? rgba(86, 205, 142, 0.065f) : rgba(72, 170, 118, 0.035f));
    }

    // Reticle rings echo the circular IR/camera emitters on the headset.
    cv.circle_stroke(400.0f, 352.0f, 302.0f, 1.3f, rgba(62, 190, 122, 0.10f));
    cv.circle_stroke(400.0f, 352.0f, 286.0f, 1.0f, rgba(62, 190, 122, 0.055f));

    // Oversized, faded copy of the actual app icon behind the controls.
    static const Canvas watermark = [] {
        Canvas icon(520, 520);
        draw_app_icon(icon, 520.0f);
        return icon;
    }();
    const int icon_x = (int(cv.w) - watermark.w) / 2;
    const int icon_y = 104;
    cv.composite(watermark, icon_x, icon_y, 0.44f);

    // Vignette pulls focus toward the center and keeps the edges stealthy.
    for (int y = 0; y < cv.h; y++) {
        float ny = (float(y) + 0.5f - float(cv.h) * 0.5f) / (float(cv.h) * 0.5f);
        for (int x = 0; x < cv.w; x++) {
            float nx = (float(x) + 0.5f - float(cv.w) * 0.5f) / (float(cv.w) * 0.5f);
            float r = std::sqrt(nx * nx + ny * ny);
            float a = std::max(0.0f, std::min(0.40f, (r - 0.72f) * 0.62f));
            if (a > 0.0f) cv.blend(x, y, rgba(0, 3, 1, a), 1.0f);
        }
    }

    // Subtle HUD corner brackets.
    const Color bracket = rgba(74, 224, 146, 0.34f);
    draw_tactical_corner(cv, 12.0f, 12.0f, 1.0f, 1.0f, 22.0f, 2.0f, bracket);
    draw_tactical_corner(cv, float(cv.w) - 12.0f, 12.0f, -1.0f, 1.0f, 22.0f, 2.0f, bracket);
    draw_tactical_corner(cv, 12.0f, float(cv.h) - 12.0f, 1.0f, -1.0f, 22.0f, 2.0f, bracket);
    draw_tactical_corner(cv, float(cv.w) - 12.0f, float(cv.h) - 12.0f, -1.0f, -1.0f, 22.0f, 2.0f, bracket);
}

static void draw_card(Canvas &cv, float x, float y, float w, float h, bool active) {
    cv.round_rect(x, y + 4.0f, w, h, 18.0f, rgba(0, 0, 0, 0.30f));
    // Slightly translucent panels let the giant icon watermark read through.
    cv.round_rect(x, y, w, h, 18.0f, rgba(9, 25, 18, 0.76f));
    cv.round_rect_stroke(x, y, w, h, 18.0f, 1.2f, rgba(52, 104, 77, 0.95f));
    if (active) cv.round_rect(x + 0.5f, y + 24.0f, 4.0f, h - 48.0f, 2.0f, rgba(69, 224, 139, 0.95f));
}

static void draw_badge(Canvas &cv, TextRenderer &tr, float x, float cy, bool on) {
    const float w = 68.0f, h = 26.0f;
    float y = cy - h * 0.5f;
    if (on) {
        cv.round_rect(x, y, w, h, 13.0f, rgba(62, 224, 138, 1.0f));
        tr.draw(cv, x + w * 0.5f, cy, "ON", 12, rgba(4, 21, 12, 1.0f), 1, 1);
    } else {
        cv.round_rect(x, y, w, h, 13.0f, rgba(19, 38, 28, 1.0f));
        cv.round_rect_stroke(x, y, w, h, 13.0f, 1.2f, rgba(41, 68, 53, 1.0f));
        tr.draw(cv, x + w * 0.5f, cy, "OFF", 12, rgba(155, 179, 165, 1.0f), 1, 1);
    }
}

static void draw_action_button(Canvas &cv, TextRenderer &tr, const Rect &r, const std::string &label, bool feature_on,
                               bool hovered, bool pressed, bool enabled) {
    float x = r.x, y = r.y, w = r.w, h = r.h;
    float radius = 14.0f;
    if (!enabled) {
        cv.round_rect(x, y, w, h, radius, rgba(17, 34, 25, 1.0f));
        cv.round_rect_stroke(x, y, w, h, radius, 1.4f, rgba(32, 56, 43, 1.0f));
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 18, rgba(86, 116, 100, 1.0f), 1, 1);
        return;
    }
    if (!feature_on) {
        // Primary "Turn on" button.
        Color fill = pressed ? rgba(34, 166, 96, 1.0f) : (hovered ? rgba(70, 224, 144, 1.0f) : rgba(46, 201, 120, 1.0f));
        cv.round_rect(x, y, w, h, radius, fill);
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 18, rgba(4, 23, 12, 1.0f), 1, 1);
    } else {
        // Secondary "Turn off" button.
        Color fill = pressed ? rgba(19, 36, 27, 1.0f) : (hovered ? rgba(35, 62, 47, 1.0f) : rgba(26, 47, 36, 1.0f));
        Color border = hovered ? rgba(103, 174, 142, 1.0f) : rgba(82, 139, 113, 1.0f);
        cv.round_rect(x, y, w, h, radius, fill);
        cv.round_rect_stroke(x, y, w, h, radius, 1.5f, border);
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 18, rgba(233, 255, 242, 1.0f), 1, 1);
    }
}

static void draw_small_button(Canvas &cv, TextRenderer &tr, const Rect &r, const std::string &label, bool hovered,
                              bool pressed, bool enabled) {
    float x = r.x, y = r.y, w = r.w, h = r.h;
    float radius = 9.0f;
    Color fill = !enabled ? rgba(15, 29, 21, 1.0f)
                          : (pressed ? rgba(20, 52, 35, 1.0f)
                                     : (hovered ? rgba(25, 61, 42, 1.0f) : rgba(18, 38, 27, 1.0f)));
    Color border = !enabled ? rgba(27, 46, 36, 1.0f)
                            : (hovered ? rgba(76, 157, 113, 1.0f) : rgba(44, 83, 64, 1.0f));
    Color text = !enabled ? rgba(80, 106, 92, 1.0f) : rgba(196, 224, 208, 1.0f);
    cv.round_rect(x, y, w, h, radius, fill);
    cv.round_rect_stroke(x, y, w, h, radius, 1.2f, border);
    tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 12, text, 1, 1);
}

static void draw_toggle_button(Canvas &cv, TextRenderer &tr, const Rect &r, const std::string &label, bool on,
                               bool hovered, bool pressed, bool enabled) {
    float x = r.x, y = r.y, w = r.w, h = r.h;
    float radius = h * 0.5f;
    if (!enabled) {
        cv.round_rect(x, y, w, h, radius, rgba(15, 29, 21, 1.0f));
        cv.round_rect_stroke(x, y, w, h, radius, 1.2f, rgba(27, 46, 36, 1.0f));
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 11, rgba(80, 106, 92, 1.0f), 1, 1);
        return;
    }
    if (on) {
        Color fill = pressed ? rgba(34, 166, 96, 1.0f) : (hovered ? rgba(70, 224, 144, 1.0f) : rgba(46, 201, 120, 1.0f));
        cv.round_rect(x, y, w, h, radius, fill);
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 11, rgba(4, 23, 12, 1.0f), 1, 1);
    } else {
        Color fill = pressed ? rgba(20, 52, 35, 1.0f) : (hovered ? rgba(25, 61, 42, 1.0f) : rgba(18, 38, 27, 1.0f));
        Color border = hovered ? rgba(76, 157, 113, 1.0f) : rgba(44, 83, 64, 1.0f);
        cv.round_rect(x, y, w, h, radius, fill);
        cv.round_rect_stroke(x, y, w, h, radius, 1.2f, border);
        tr.draw(cv, x + w * 0.5f, y + h * 0.5f, label, 11, rgba(196, 224, 208, 1.0f), 1, 1);
    }
}

static void draw_slider_with_text(Canvas &cv, TextRenderer &tr, const Rect &r, const std::string &label, int value,
                                  int lo, int hi, const std::string &value_text, bool hovered, bool active,
                                  bool enabled) {
    float mid_y = r.y + r.h * 0.5f;
    tr.draw(cv, r.x, mid_y, label, 13, enabled ? rgba(162, 196, 176, 1.0f) : rgba(82, 108, 94, 1.0f), 1, 0);
    float x0 = 0, x1 = 0;
    slider_track_bounds(r, x0, x1);
    float track_w = std::max(1.0f, x1 - x0);
    float cov = 10.0f;
    cv.round_rect(x0, mid_y - 5.0f, track_w, cov, 5.0f, rgba(8, 20, 14, 1.0f));
    cv.round_rect_stroke(x0, mid_y - 5.0f, track_w, cov, 5.0f, 1.0f,
                         enabled ? rgba(33, 62, 47, 1.0f) : rgba(23, 40, 31, 1.0f));
    float t = float(std::max(0, std::min(hi - lo, value - lo))) / float(std::max(1, hi - lo));
    float fill_w = std::max(0.0f, track_w * t);
    if (fill_w > 0.0f) {
        cv.round_rect(x0, mid_y - 5.0f, fill_w, cov, 5.0f,
                      enabled ? rgba(42, 142, 95, hovered || active ? 1.0f : 0.88f) : rgba(28, 69, 50, 1.0f));
    }
    float knob_x = x0 + track_w * t;
    if (active)
        cv.circle(knob_x, mid_y, 10.5f, rgba(62, 224, 138, 0.16f));
    cv.circle(knob_x, mid_y, 7.2f, enabled ? (active ? rgba(112, 247, 169, 1.0f) : rgba(70, 229, 144, 1.0f))
                                           : rgba(64, 108, 86, 1.0f));
    cv.circle_stroke(knob_x, mid_y, 7.2f, 1.2f, enabled ? rgba(9, 28, 18, 1.0f) : rgba(26, 47, 36, 1.0f));
    tr.draw(cv, r.x + r.w, mid_y, value_text, 12,
            enabled ? rgba(190, 225, 204, 1.0f) : rgba(80, 105, 91, 1.0f), 1, 2);
}

static void draw_slider(Canvas &cv, TextRenderer &tr, const Rect &r, const std::string &label, int value, int lo,
                        int hi, const std::string &unit, bool hovered, bool active, bool enabled) {
    draw_slider_with_text(cv, tr, r, label, value, lo, hi, std::to_string(value) + unit, hovered, active, enabled);
}

static std::string truncate_for_footer(const std::string &s, int px);

static void render_ui(Canvas &cv, TextRenderer &tr, const UiModel &m) {
    Controls ctl;
    // The background is static; build it once and memcpy its pixels per redraw.
    static const Canvas background = [] {
        Canvas bg{int(TEX_W), int(TEX_H)};
        draw_background(bg);
        return bg;
    }();
    cv.px = background.px;

    // Header
    tr.draw(cv, 34, 28, "STEAM FRAME", 11, rgba(111, 159, 134, 1.0f), 1, 0);
    tr.draw(cv, 766, 28, "VR CONTROL PANEL", 11, rgba(79, 117, 100, 1.0f), 1, 2);
    tr.draw(cv, 34, 62, "Splinter Frame", 37, rgba(240, 255, 245, 1.0f), 1, 0);
    cv.fill_rect(32, 84, 736, 1.4f, rgba(27, 53, 40, 1.0f));

    // Card 1: Room View Night Vision + IR flood brightness + manual exposure
    draw_card(cv, 32, 98, 736, 156, m.nv);
    tr.draw(cv, 58, 124, "Room View Night Vision", 23, rgba(242, 255, 246, 1.0f), 1, 0);
    int nv_title_w = tr.width(1, 23, "Room View Night Vision");
    draw_badge(cv, tr, 58 + float(nv_title_w) + 14, 124, m.nv);
    tr.draw(cv, 58, 149, "Full-screen IR room view, hidden boundary and IR emitter", 14, rgba(143, 175, 159, 1.0f), 0, 0);
    draw_action_button(cv, tr, ctl.nv, m.nv ? "Turn off" : "Turn on", m.nv, m.hover == CTL_NV, m.pressed == CTL_NV,
                       !m.busy);
    bool nv_controls_enabled = m.nv && !m.busy;
    draw_toggle_button(cv, tr, ctl.ir_floods, m.ir_floods ? "FLOODS ON" : "FLOODS OFF", m.ir_floods,
                       m.hover == CTL_IR_FLOODS, m.pressed == CTL_IR_FLOODS, nv_controls_enabled);
    draw_slider(cv, tr, ctl.slider_ir, "IR brightness", ir_raw_to_ma(m.ir_raw), IR_MA_MIN, IR_MA_MAX, " mA",
                m.hover == CTL_SLIDER_IR, m.pressed == CTL_SLIDER_IR, nv_controls_enabled);
    draw_toggle_button(cv, tr, ctl.manual_exp, m.manual_exposure ? "MANUAL" : "AUTO", m.manual_exposure,
                       m.hover == CTL_MANUAL_EXP, m.pressed == CTL_MANUAL_EXP, nv_controls_enabled);
    bool exposure_enabled = nv_controls_enabled && m.manual_exposure;
    draw_slider_with_text(cv, tr, ctl.slider_exposure, "Exposure", m.exposure_us / 10,
                          EXPOSURE_MIN_US / 10, EXPOSURE_MAX_US / 10, format_exposure_ms(m.exposure_us),
                          m.hover == CTL_SLIDER_EXPOSURE, m.pressed == CTL_SLIDER_EXPOSURE, exposure_enabled);

    // Card 2: Side cameras
    draw_card(cv, 32, 264, 736, 112, m.side);
    tr.draw(cv, 58, 293, "Side Cameras", 23, rgba(242, 255, 246, 1.0f), 1, 0);
    int side_title_w = tr.width(1, 23, "Side Cameras");
    draw_badge(cv, tr, 58 + float(side_title_w) + 14, 293, m.side);
    tr.draw(cv, 58, 327, "Wide upper-left and upper-right tracking-camera view", 14, rgba(143, 175, 159, 1.0f), 0, 0);
    draw_action_button(cv, tr, ctl.side, m.side ? "Turn off" : "Turn on", m.side, m.hover == CTL_SIDE,
                       m.pressed == CTL_SIDE, !m.busy);

    // Card 3: Curved side-camera mirrors + preview positions
    draw_card(cv, 32, 386, 736, 232, false);
    tr.draw(cv, 58, 414, "Side-camera mirrors", 20, rgba(242, 255, 246, 1.0f), 1, 0);
    std::string mirror_label = m.side ? "NOW: MIRRORS" : "SIDE CAMERAS OFF";
    Color mirror_color = m.side ? rgba(114, 217, 157, 1.0f) : rgba(95, 122, 109, 1.0f);
    tr.draw(cv, 744, 414, mirror_label, 11, mirror_color, 1, 2);
    tr.draw(cv, 58, 444, "Mirrors angle to face the headset centre near screen edges", 13,
            rgba(125, 161, 142, 1.0f), 0, 0);

    cv.fill_rect(58, 464, 684, 1.2f, rgba(27, 53, 40, 1.0f));
    tr.draw(cv, 58, 478, "Mirror size & position", 14, rgba(184, 217, 198, 1.0f), 1, 0);
    draw_small_button(cv, tr, ctl.reset_pos, "Reset", m.hover == CTL_RESET_POS, m.pressed == CTL_RESET_POS,
                      !m.busy);

    bool pos_enabled = !m.busy;
    draw_slider(cv, tr, ctl.slider_edge, "Edge inset", shared_edge_inset(m.pos), POS_EDGE_MIN,
                preview_edge_max(m.pos), " px", m.hover == CTL_SLIDER_EDGE, m.pressed == CTL_SLIDER_EDGE,
                pos_enabled);
    draw_slider(cv, tr, ctl.slider_vertical, "Vertical", shared_vertical(m.pos), POS_Y_MIN,
                preview_y_max(m.pos), " px", m.hover == CTL_SLIDER_VERTICAL,
                m.pressed == CTL_SLIDER_VERTICAL, pos_enabled);
    draw_slider(cv, tr, ctl.slider_scale, "Scale", shared_scale(m.pos), POS_SCALE_MIN, POS_SCALE_MAX, "%",
                m.hover == CTL_SLIDER_SCALE, m.pressed == CTL_SLIDER_SCALE, pos_enabled);

    // Footer: individual Night Vision / side-camera indicators + action status.
    const std::string right_label = "STEAM FRAME";
    float fx = 38.0f;
    auto draw_camera_status = [&](const char *label, bool active, bool busy) {
        Color core, halo, stroke, label_col;
        if (busy) {
            float pulse = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(m.phase * 6.2831853f));
            core = rgba(255, 195, 107, pulse);
            halo = rgba(255, 195, 107, pulse * 0.20f);
            stroke = rgba(255, 195, 107, pulse * 0.85f);
            label_col = rgba(242, 220, 184, 1.0f);
        } else if (active) {
            core = rgba(69, 224, 139, 1.0f);
            halo = rgba(69, 224, 139, 0.20f);
            stroke = rgba(69, 224, 139, 0.65f);
            label_col = rgba(182, 235, 205, 1.0f);
        } else {
            core = rgba(47, 74, 60, 1.0f);
            halo = rgba(47, 74, 60, 0.22f);
            stroke = rgba(47, 74, 60, 0.0f);
            label_col = rgba(96, 128, 111, 1.0f);
        }
        cv.circle(fx, 654, 9.0f, halo);
        cv.circle(fx, 654, 4.6f, core);
        if (active || busy) cv.circle_stroke(fx, 654, 6.6f, 1.0f, stroke);
        fx += 14.0f;
        tr.draw(cv, fx, 654, label, 10, label_col, 1, 0);
        fx += float(tr.width(1, 10, label)) + 18.0f;
    };
    draw_camera_status("NIGHT VISION", m.nv, m.nv_busy);
    draw_camera_status("SIDE CAMERAS", m.side, m.side_busy);

    cv.fill_rect(fx - 8.0f, 645, 1.0f, 18.0f, rgba(27, 53, 40, 1.0f));
    const float status_x = fx + 2.0f;
    const int right_w = tr.width(1, 10, right_label);
    const int status_px = std::max(48, 768 - right_w - 22 - int(status_x));
    std::string status_text = truncate_for_footer(m.status_text, status_px);

    Color text_col = rgba(168, 201, 183, 1.0f);
    switch (m.status_kind) {
    case STATUS_BUSY: {
        float pulse = 0.62f + 0.38f * (0.5f + 0.5f * std::sin(m.phase * 6.2831853f));
        text_col = rgba(224, 232, 226, pulse);
        break;
    }
    case STATUS_OK:
        text_col = rgba(178, 238, 205, 1.0f);
        break;
    case STATUS_ERROR:
        text_col = rgba(255, 195, 165, 1.0f);
        break;
    default:
        break;
    }
    tr.draw(cv, status_x, 654, status_text, 13, text_col, 0, 0);
    tr.draw(cv, 768, 654, right_label, 10, rgba(86, 116, 102, 1.0f), 1, 2);
}

// ---------------------------------------------------------------------------
// Backend state + action runner
// ---------------------------------------------------------------------------

static std::string progress_label(const std::string &code) {
    if (code == "nv_on") return "Enabling Night Vision";
    if (code == "nv_off") return "Disabling Night Vision";
    if (code == "side_on") return "Enabling side cameras";
    if (code == "side_off") return "Disabling side cameras";
    return "Working";
}

static std::string success_message(const std::string &code) {
    if (code == "nv_on") return "Night Vision enabled.";
    if (code == "nv_off") return "Night Vision disabled.";
    if (code == "side_on") return "Side cameras enabled.";
    if (code == "side_off") return "Side cameras disabled.";
    return "Done.";
}

static std::vector<std::string> cli_args_for_action(const std::string &code) {
    if (code == "nv_on") return {"on"};
    if (code == "nv_off") return {"off"};
    if (code == "side_on") return {"side", "on"};
    if (code == "side_off") return {"side", "off"};
    return {};
}

static void write_action_state(const std::string &state, const std::string &code, const std::string &message,
                               long long started_at, long long finished_at) {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"state\": \"" << json_escape(state) << "\",\n";
    ss << "  \"action\": \"" << json_escape(code) << "\",\n";
    ss << "  \"message\": \"" << json_escape(message) << "\",\n";
    ss << "  \"pid\": " << getpid() << ",\n";
    ss << "  \"started_at\": " << started_at << ",\n";
    ss << "  \"updated_at\": " << (long long)time(nullptr) << ",\n";
    ss << "  \"finished_at\": " << finished_at << "\n";
    ss << "}\n";
    atomic_write(action_path(), ss.str());
}

static int run_backend_action(const std::string &code) {
    std::vector<std::string> args = cli_args_for_action(code);
    if (args.empty()) {
        std::fprintf(stderr, "unknown action: %s\n", code.c_str());
        return 2;
    }
    long long started = (long long)time(nullptr);
    write_action_state("running", code, progress_label(code), started, 0);

    std::string cli = cli_path();
    int pfd[2];
    if (pipe(pfd) != 0) {
        write_action_state("failed", code, "Could not create output pipe.", started, (long long)time(nullptr));
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        std::vector<std::string> owned;
        owned.push_back(cli);
        for (auto &a : args) owned.push_back(a);
        std::vector<char *> argv;
        for (auto &s : owned) argv.push_back(const_cast<char *>(s.c_str()));
        argv.push_back(nullptr);
        execv(cli.c_str(), argv.data());
        _exit(127);
    }
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        write_action_state("failed", code, "Could not start backend process.", started, (long long)time(nullptr));
        return 1;
    }
    close(pfd[1]);
    std::string output;
    char buf[4096];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) {
        output.append(buf, size_t(n));
        if (output.size() > 32768) output.erase(0, output.size() - 32768);
    }
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    std::string msg;
    if (ok) {
        msg = success_message(code);
    } else {
        msg = last_nonempty_line(output);
        if (msg.empty()) {
            if (WIFEXITED(status)) msg = "Action failed (exit " + std::to_string(WEXITSTATUS(status)) + ").";
            else msg = "Action failed.";
        }
    }
    write_action_state(ok ? "ok" : "failed", code, msg, started, (long long)time(nullptr));
    return ok ? 0 : 1;
}

static bool start_backend_action(const std::string &code) {
    if (cli_args_for_action(code).empty()) return false;
    long long now = (long long)time(nullptr);
    // Mark queued right away so the UI locks out a second click while systemd-run starts.
    write_action_state("queued", code, progress_label(code), now, 0);

    char self[4096] = {};
    ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (len <= 0) {
        write_action_state("failed", code, "Could not resolve application path.", now, now);
        return false;
    }
    self[len] = 0;

    std::string unit = "frame-nightvision-action-" + std::to_string(getpid()) + "-" +
                       std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
    std::vector<std::string> args = {
        "/usr/bin/systemd-run", "--user", "--collect", "--quiet", "--unit=" + unit,
        "--description=Night Vision dashboard action", "--setenv=HOME=" + g_home, std::string(self), "--run-action", code,
    };
    int pfd[2];
    if (pipe(pfd) != 0) {
        write_action_state("failed", code, "Could not create pipe for action launcher.", now, now);
        return false;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        std::vector<char *> argv;
        for (auto &s : args) argv.push_back(const_cast<char *>(s.c_str()));
        argv.push_back(nullptr);
        execv(args[0].c_str(), argv.data());
        _exit(127);
    }
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        write_action_state("failed", code, "Could not launch action helper.", now, now);
        return false;
    }
    close(pfd[1]);
    std::string err;
    char buf[1024];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) err.append(buf, size_t(n));
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        std::string msg = last_nonempty_line(err);
        if (msg.empty()) msg = "Could not start action helper.";
        write_action_state("failed", code, msg, now, (long long)time(nullptr));
    }
    return ok;
}

struct StateSnapshot {
    bool nv = false;
    bool side = false;
    SidePositions pos;
    int ir_raw = IR_RAW_DEFAULT;
    bool ir_floods = true;
    bool manual_exposure = false;
    int exposure_us = EXPOSURE_DEFAULT_US;
};

static StateSnapshot read_backend_state() {
    StateSnapshot s;
    std::string text;
    if (read_file(server_state_path(), text)) json_get_bool(text, "active", s.nv);
    if (read_file(side_state_path(), text)) {
        json_get_bool(text, "active", s.side);
    }
    s.pos = read_side_positions();
    s.ir_raw = read_ir_raw();
    s.ir_floods = read_ir_floods_enabled();
    ManualExposureSetting exp = read_manual_exposure_setting();
    s.manual_exposure = exp.enabled;
    s.exposure_us = exp.exposure_us;
    return s;
}

struct ActionSnapshot {
    bool exists = false;
    std::string state;
    std::string action;
    std::string message;
    long long started_at = 0;
    long long updated_at = 0;
    long long finished_at = 0;
};

static ActionSnapshot read_action_state() {
    ActionSnapshot a;
    std::string text;
    if (!read_file(action_path(), text)) return a;
    a.exists = true;
    json_get_string(text, "state", a.state);
    json_get_string(text, "action", a.action);
    json_get_string(text, "message", a.message);
    json_get_int(text, "started_at", a.started_at);
    json_get_int(text, "updated_at", a.updated_at);
    json_get_int(text, "finished_at", a.finished_at);
    return a;
}

// ---------------------------------------------------------------------------
// Operations: register, assets, screenshots
// ---------------------------------------------------------------------------

static bool write_asset_text(const std::string &path, const std::string &text) { return atomic_write(path, text); }

static bool generate_assets(const std::string &dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    TextRenderer tr;
    if (!tr.init()) {
        std::fprintf(stderr, "failed to initialize FreeType fonts\n");
        return false;
    }

    // 256x256 dashboard thumbnail / desktop icon: Steam Frame silhouette
    // with six green IR/camera spotlights in the style of Splinter Cell.
    {
        Canvas icon(256, 256);
        draw_app_icon(icon, 256.0f);
        if (!write_png(dir + "/icon.png", icon)) return false;
    }

    // 460x215 Steam library header.
    {
        Canvas hdr(460, 215);
        hdr.vertical_gradient(rgba(4, 10, 6, 1.0f), rgba(0, 0, 0, 1.0f));
        soft_glow_ellipse(hdr, 108.0f, 112.0f, 135.0f, 112.0f, rgba(14, 170, 62), 0.12f);
        draw_frame_headset(hdr, 108.0f, 110.0f, 0.68f);
        draw_brand_text(tr, hdr, 198.0f, 74.0f, "SPLINTERFRAME", 26, 1, 0);
        tr.draw(hdr, 199.0f, 107.0f, "NIGHT VISION + SIDE CAMERAS", 10, rgba(168, 210, 184, 1.0f), 0, 0);
        // feature pills
        const char *labels[] = {"IR ROOM VIEW", "SIDE MIRRORS"};
        float widths[] = {109, 104};
        float xx = 199.0f;
        for (int i = 0; i < 2; i++) {
            hdr.round_rect(xx, 135.0f, widths[i], 27.0f, 13.5f, rgba(7, 24, 14, 1.0f));
            hdr.round_rect_stroke(xx, 135.0f, widths[i], 27.0f, 13.5f, 1.2f, rgba(48, 150, 88, 0.95f));
            tr.draw(hdr, xx + widths[i] * 0.5f, 148.5f, labels[i], 9, rgba(180, 255, 207, 1.0f), 1, 1);
            xx += widths[i] + 9.0f;
        }
        tr.draw(hdr, 199.0f, 184.0f, "STEAM FRAME NIGHT-VISION GEAR", 8, rgba(86, 145, 108, 1.0f), 0, 0);
        if (!write_png(dir + "/header.png", hdr)) return false;
    }

    // 600x900 library capsule.
    {
        Canvas cap(600, 900);
        cap.vertical_gradient(rgba(4, 11, 6, 1.0f), rgba(0, 0, 0, 1.0f));
        soft_glow_ellipse(cap, 300.0f, 322.0f, 275.0f, 245.0f, rgba(14, 170, 62), 0.14f);
        draw_frame_headset(cap, 300.0f, 318.0f, 1.45f);
        draw_brand_text(tr, cap, 300.0f, 548.0f, "SPLINTERFRAME", 48, 1, 1);
        tr.draw(cap, 300.0f, 604.0f, "CHEAP NIGHT-VISION GEAR", 17, rgba(168, 210, 184, 1.0f), 0, 1);
        const char *pills[] = {"IR ROOM VIEW", "SIDE MIRRORS", "STEAM VR"};
        float widths[] = {129, 126, 112};
        float total = 0;
        for (float w : widths) total += w;
        total += 2 * 12;
        float xx = 300.0f - total * 0.5f;
        for (int i = 0; i < 3; i++) {
            cap.round_rect(xx, 670.0f, widths[i], 38.0f, 19.0f, rgba(7, 24, 14, 1.0f));
            cap.round_rect_stroke(xx, 670.0f, widths[i], 38.0f, 19.0f, 1.3f, rgba(48, 150, 88, 0.95f));
            tr.draw(cap, xx + widths[i] * 0.5f, 689.0f, pills[i], 11, rgba(180, 255, 207, 1.0f), 1, 1);
            xx += widths[i] + 12.0f;
        }
        cap.fill_rect(234.0f, 790.0f, 132.0f, 1.2f, rgba(31, 82, 50, 1.0f));
        tr.draw(cap, 300.0f, 822.0f, "VALVE STEAM FRAME", 12, rgba(95, 150, 112, 1.0f), 1, 1);
        if (!write_png(dir + "/capsule.png", cap)) return false;
    }
    return true;
}

static int register_app() {
    ensure_sidecam_preload(true);
    vr::EVRInitError err = vr::VRInitError_None;
    vr::VR_Init(&err, vr::VRApplication_Utility);
    if (err != vr::VRInitError_None) {
        std::fprintf(stderr, "VR_Init failed: %s\n", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        return 1;
    }
    auto apps = vr::VRApplications();
    if (!apps) {
        std::fprintf(stderr, "VRApplications unavailable\n");
        vr::VR_Shutdown();
        return 1;
    }
    std::string manifest = manifest_path();
    vr::EVRApplicationError ae = apps->AddApplicationManifest(manifest.c_str(), false);
    std::fprintf(stderr, "AddApplicationManifest(%s): %d (%s)\n", manifest.c_str(), int(ae),
                 apps->GetApplicationsErrorNameFromEnum(ae));
    vr::EVRApplicationError se = apps->SetApplicationAutoLaunch(APP_KEY, true);
    std::fprintf(stderr, "SetApplicationAutoLaunch(%s): %d (%s)\n", APP_KEY, int(se),
                 apps->GetApplicationsErrorNameFromEnum(se));
    vr::VR_Shutdown();
    return (ae == vr::VRApplicationError_None || ae == vr::VRApplicationError_UnknownApplication) ? 0 : 1;
}

static int unregister_app() {
    vr::EVRInitError err = vr::VRInitError_None;
    vr::VR_Init(&err, vr::VRApplication_Utility);
    if (err != vr::VRInitError_None) {
        std::fprintf(stderr, "VR_Init failed: %s\n", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        return 1;
    }
    auto apps = vr::VRApplications();
    if (!apps) {
        std::fprintf(stderr, "VRApplications unavailable\n");
        vr::VR_Shutdown();
        return 1;
    }
    std::string manifest = manifest_path();
    vr::EVRApplicationError se = apps->SetApplicationAutoLaunch(APP_KEY, false);
    std::fprintf(stderr, "SetApplicationAutoLaunch(%s, false): %d (%s)\n", APP_KEY, int(se),
                 apps->GetApplicationsErrorNameFromEnum(se));
    vr::EVRApplicationError re = apps->RemoveApplicationManifest(manifest.c_str());
    std::fprintf(stderr, "RemoveApplicationManifest(%s): %d (%s)\n", manifest.c_str(), int(re),
                 apps->GetApplicationsErrorNameFromEnum(re));
    vr::VR_Shutdown();
    auto acceptable = [](vr::EVRApplicationError e) {
        return e == vr::VRApplicationError_None || e == vr::VRApplicationError_UnknownApplication;
    };
    return (acceptable(se) && acceptable(re)) ? 0 : 1;
}

static bool send_show_request() {
    std::string path = show_socket_path();
    for (int attempt = 0; attempt < 20; attempt++) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
        if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
            const char *msg = "show\n";
            ssize_t n = write(fd, msg, strlen(msg));
            close(fd);
            return n == ssize_t(strlen(msg));
        }
        close(fd);
        usleep(50000);
    }
    return false;
}

static int acquire_instance_lock(int &lock_fd) {
    std::string p = "/tmp/frame-nightvision-panel.lock";
    lock_fd = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) return -1;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        lock_fd = -1;
        return -1;
    }
    ftruncate(lock_fd, 0);
    std::string pid = std::to_string(getpid()) + "\n";
    (void)!write(lock_fd, pid.data(), pid.size());
    return 0;
}

static int screenshot_mode(const std::string &out, const std::string &demo, const std::string &hover_name,
                           bool demo_busy, bool demo_error) {
    TextRenderer tr;
    if (!tr.init()) {
        std::fprintf(stderr, "failed to initialize FreeType fonts\n");
        return 1;
    }
    StateSnapshot snap = read_backend_state();
    UiModel m;
    if (!demo.empty()) {
        if (demo == "off") {
            snap.nv = false;
            snap.side = false;
        } else if (demo == "nv") {
            snap.nv = true;
            snap.side = false;
        } else if (demo == "side") {
            snap.nv = false;
            snap.side = true;
        } else if (demo == "both") {
            snap.nv = true;
            snap.side = true;
        } else if (demo == "manual") {
            snap.nv = true;
            snap.side = false;
            snap.manual_exposure = true;
        }
    }
    m.nv = snap.nv;
    m.side = snap.side;
    m.pos = snap.pos;
    m.ir_raw = snap.ir_raw;
    m.ir_floods = snap.ir_floods;
    m.manual_exposure = snap.manual_exposure;
    m.exposure_us = snap.exposure_us;
    if (hover_name == "nv") m.hover = CTL_NV;
    else if (hover_name == "floods") m.hover = CTL_IR_FLOODS;
    else if (hover_name == "ir") m.hover = CTL_SLIDER_IR;
    else if (hover_name == "manual") m.hover = CTL_MANUAL_EXP;
    else if (hover_name == "exposure") m.hover = CTL_SLIDER_EXPOSURE;
    else if (hover_name == "side") m.hover = CTL_SIDE;
    else if (hover_name == "reset") m.hover = CTL_RESET_POS;
    else if (hover_name == "edge" || hover_name == "lx") m.hover = CTL_SLIDER_EDGE;
    else if (hover_name == "vertical" || hover_name == "ly") m.hover = CTL_SLIDER_VERTICAL;
    else if (hover_name == "scale") m.hover = CTL_SLIDER_SCALE;
    if (demo_busy) {
        m.busy = true;
        m.side_busy = true;
        m.phase = 0.1f;
        m.status_kind = STATUS_BUSY;
        m.status_text = "Enabling side cameras...";
    } else if (demo_error) {
        m.status_kind = STATUS_ERROR;
        m.status_text = "Side-camera activation failed: hook did not initialize";
    }
    Canvas cv(TEX_W, TEX_H);
    render_ui(cv, tr, m);
    if (!write_png(out, cv)) {
        std::fprintf(stderr, "could not write %s\n", out.c_str());
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Overlay application
// ---------------------------------------------------------------------------

static std::string truncate_for_footer(const std::string &s, int px) {
    // Approximate width to avoid the footer colliding with the right label.
    size_t max_chars = size_t(std::max(12, px / 7));
    if (s.size() <= max_chars) return s;
    return s.substr(0, max_chars - 3) + "...";
}

// When the room is too dark for the IR tracking cameras, the HMD drops to a
// rotation-only IMU fallback and SteamVR's compositor stops updating its
// dashboard transform and scene-graph visibility. While either Night Vision
// or the side mirrors are active, keep a short lease alive in shared memory
// for the whole fallback; the preloaded vrcompositor hook sees that lease and
// lets SteamVR's own system-UI dashboard transform, normal relatch logic, and
// scene-graph visibility keep running. Keeping the lease active even while
// the dashboard is closed is intentional: the side mirrors must render on
// their own, and the compositor is already in the right state before the menu
// is opened/relatched. The lease expires if the panel dies, and normal
// world-locked dashboard behavior is restored as soon as tracking recovers or
// both camera features are turned off.
struct FallbackHookControl {
    NightvisionFallbackCtl *ctl = nullptr;
    void *map = nullptr;
    bool active = false;
    bool map_error_logged = false;
    bool observed = false;
    bool last_fallback = false;
    bool last_menu = false;
    std::chrono::steady_clock::time_point last_check{};
};

static uint32_t fallback_monotonic_ms32() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<uint32_t>(static_cast<uint64_t>(ts.tv_sec) * 1000ull +
                                 static_cast<uint64_t>(ts.tv_nsec) / 1000000ull);
}

static NightvisionFallbackCtl *fallback_ctl_ensure(FallbackHookControl &state) {
    if (state.ctl) return state.ctl;
    int fd = open(NIGHTVISION_FALLBACK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return nullptr;
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(NightvisionFallbackCtl))) {
        if (ftruncate(fd, static_cast<off_t>(sizeof(NightvisionFallbackCtl))) != 0) {
            close(fd);
            return nullptr;
        }
    }
    void *p = mmap(nullptr, sizeof(NightvisionFallbackCtl), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    auto *c = static_cast<NightvisionFallbackCtl *>(p);
    if (c->magic != NIGHTVISION_FALLBACK_MAGIC || c->version != NIGHTVISION_FALLBACK_VERSION) {
        c->heartbeat_ms = 0;
        c->pid = 0;
        c->version = NIGHTVISION_FALLBACK_VERSION;
        __atomic_store_n(&c->magic, NIGHTVISION_FALLBACK_MAGIC, __ATOMIC_RELEASE);
    }
    state.ctl = c;
    state.map = p;
    return c;
}

static void fallback_ctl_write(FallbackHookControl &state, bool active) {
    NightvisionFallbackCtl *c = fallback_ctl_ensure(state);
    if (!c) {
        if (!state.map_error_logged) {
            state.map_error_logged = true;
            log_msg("tracking fallback: could not open dashboard fallback control: %s",
                    std::strerror(errno));
        }
        return;
    }
    if (active) {
        __atomic_store_n(&c->pid, static_cast<uint32_t>(getpid()), __ATOMIC_RELAXED);
        __atomic_store_n(&c->heartbeat_ms, fallback_monotonic_ms32(), __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&c->heartbeat_ms, 0u, __ATOMIC_RELEASE);
    }
}

static bool hmd_in_rotation_only_fallback() {
    vr::TrackedDevicePose_t pose{};
    vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.0f, &pose, 1);
    return pose.eTrackingResult == vr::TrackingResult_Fallback_RotationOnly;
}

static void update_fallback_dashboard_lock(FallbackHookControl &state, bool nv, bool side) {
    auto now = std::chrono::steady_clock::now();
    if (state.last_check.time_since_epoch().count() != 0 &&
        now - state.last_check < std::chrono::milliseconds(25))
        return;
    state.last_check = now;
    bool fallback = hmd_in_rotation_only_fallback();
    bool menu_open = vr::VROverlay()->IsDashboardVisible();
    if (!state.observed || fallback != state.last_fallback || menu_open != state.last_menu) {
        log_msg("tracking fallback: rotation_only=%d menu_visible=%d nv=%d side=%d",
                fallback ? 1 : 0, menu_open ? 1 : 0, nv ? 1 : 0, side ? 1 : 0);
        state.observed = true;
        state.last_fallback = fallback;
        state.last_menu = menu_open;
    }
    bool want = fallback && (nv || side);
    fallback_ctl_write(state, want);
    if (want && !state.active) {
        log_msg("tracking fallback: enabling compositor fallback lease (menu=%d nv=%d side=%d)",
                menu_open ? 1 : 0, nv ? 1 : 0, side ? 1 : 0);
    } else if (!want && state.active) {
        log_msg("tracking fallback: restoring normal compositor behavior (fallback=%d menu=%d nv=%d side=%d)",
                fallback ? 1 : 0, menu_open ? 1 : 0, nv ? 1 : 0, side ? 1 : 0);
    }
    state.active = want;
}

static void stop_fallback_dashboard_hook(FallbackHookControl &state) {
    if (state.ctl) {
        __atomic_store_n(&state.ctl->heartbeat_ms, 0u, __ATOMIC_RELEASE);
    }
    if (state.active) {
        log_msg("tracking fallback: restoring normal compositor behavior (panel shutdown)");
        state.active = false;
    }
    if (state.map) {
        munmap(state.map, sizeof(NightvisionFallbackCtl));
        state.map = nullptr;
        state.ctl = nullptr;
    }
}

static void maybe_reassert_panel_ir(const StateSnapshot &st, bool busy) {
    if (busy || !st.nv) return;
    if (backend_command_running()) return;
    static auto last = std::chrono::steady_clock::time_point{};
    static auto last_mode = std::chrono::steady_clock::time_point{};
    static std::string last_fault;
    auto now = std::chrono::steady_clock::now();
    if (last.time_since_epoch().count() != 0 && now - last < std::chrono::seconds(1)) return;
    last = now;
    if (!apply_ir_live(st.ir_raw, true, st.ir_floods)) {
        // The backend watchdog or next slider change will retry; avoid log spam.
    }
    std::string fault;
    if (read_file(std::string(IR_LED_DIR) + "/led_fault", fault)) {
        fault = trim(fault);
        if (fault == "None") fault.clear();
        if (fault != last_fault) {
            if (!fault.empty()) log_msg("IR LED fault active: %s", fault.c_str());
            else if (!last_fault.empty()) log_msg("IR LED fault cleared");
            last_fault = fault;
        }
    }
    if (last_mode.time_since_epoch().count() == 0 || now - last_mode >= std::chrono::seconds(5)) {
        last_mode = now;
        reassert_panel_ir_emitter_mode();
    }
}

static void update_model(UiModel &m, bool &dirty, float &last_phase, bool &was_busy, int &last_status_code) {
    StateSnapshot st = read_backend_state();
    ActionSnapshot ac = read_action_state();
    long long now = (long long)time(nullptr);
    bool action_running = ac.exists && (ac.state == "queued" || ac.state == "running");
    bool busy = action_running;

    // Don't stay stuck on a leftover running state after a crash.
    if (busy && ac.started_at > 0 && now - ac.started_at > 120) busy = false;
    bool nv_busy = busy && (ac.action == "nv_on" || ac.action == "nv_off");
    bool side_busy = busy && (ac.action == "side_on" || ac.action == "side_off");

    if (st.nv != m.nv || st.side != m.side || nv_busy != m.nv_busy || side_busy != m.side_busy ||
        st.pos != m.pos || st.ir_raw != m.ir_raw || st.ir_floods != m.ir_floods ||
        st.manual_exposure != m.manual_exposure ||
        st.exposure_us != m.exposure_us || busy != m.busy)
        dirty = true;
    m.nv = st.nv;
    m.side = st.side;
    m.nv_busy = nv_busy;
    m.side_busy = side_busy;
    m.pos = st.pos;
    m.ir_raw = st.ir_raw;
    m.ir_floods = st.ir_floods;
    m.manual_exposure = st.manual_exposure;
    m.exposure_us = st.exposure_us;
    m.busy = busy;
    maybe_reassert_panel_ir(st, busy);

    std::string text;
    StatusKind kind = STATUS_IDLE;
    if (busy) {
        kind = STATUS_BUSY;
        std::string label = progress_label(ac.action);
        int dots = 1 + int(now % 3);
        text = label + std::string(size_t(dots), '.');
        float phase = float((now % 100000) / 100000.0);
        if (std::fabs(phase - last_phase) > 0.10f) {
            last_phase = phase;
            m.phase = phase;
            dirty = true;
        }
    } else if (ac.exists && (ac.state == "ok" || ac.state == "failed") && ac.finished_at > 0 &&
               now - ac.finished_at <= 20) {
        kind = (ac.state == "ok") ? STATUS_OK : STATUS_ERROR;
        text = ac.message.empty() ? (ac.state == "ok" ? "Done." : "Action failed.") : ac.message;
    } else if (ac.exists && ac.state == "queued") {
        // queued but not running yet
        kind = STATUS_BUSY;
        text = progress_label(ac.action) + "...";
    } else {
        text = "Ready";
    }
    text = truncate_for_footer(text, 575);
    if (text != m.status_text || kind != m.status_kind) dirty = true;
    m.status_kind = kind;
    m.status_text = text;
    if (was_busy != busy) {
        was_busy = busy;
        dirty = true;
    }
    (void)last_status_code;
}

static int run_panel(bool want_show, int lock_fd) {
    (void)lock_fd;
    log_init();
    log_msg("starting Night Vision panel (show=%d)", want_show ? 1 : 0);
    ensure_sidecam_preload(true);

    TextRenderer tr;
    if (!tr.init()) {
        log_msg("failed to initialize FreeType fonts");
        return 1;
    }

    vr::EVRInitError err = vr::VRInitError_None;
    vr::VR_Init(&err, vr::VRApplication_Overlay);
    if (err != vr::VRInitError_None) {
        log_msg("VR_Init failed: %s", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        return 1;
    }
    log_msg("VR_Init ok");

    VkUploader uploader;
    uploader.init(TEX_W, TEX_H);

    vr::VROverlayHandle_t overlay = vr::k_ulOverlayHandleInvalid;
    vr::VROverlayHandle_t thumb = vr::k_ulOverlayHandleInvalid;
    vr::EVROverlayError oe = vr::VROverlay()->CreateDashboardOverlay(OVERLAY_KEY, PANEL_NAME, &overlay, &thumb);
    if (oe != vr::VROverlayError_None) {
        log_msg("CreateDashboardOverlay failed: %s", vr::VROverlay()->GetOverlayErrorNameFromEnum(oe));
        vr::VR_Shutdown();
        return 1;
    }
    vr::VROverlay()->SetOverlayWidthInMeters(overlay, 1.0f);
    vr::HmdVector2_t mouse_scale{float(TEX_W), float(TEX_H)};
    vr::VROverlay()->SetOverlayMouseScale(overlay, &mouse_scale);
    vr::VROverlay()->SetOverlayInputMethod(overlay, vr::VROverlayInputMethod_Mouse);

    std::string icon = icon_path();
    vr::EVROverlayError te = vr::VROverlay()->SetOverlayFromFile(thumb, icon.c_str());
    if (te != vr::VROverlayError_None) log_msg("thumbnail SetOverlayFromFile failed: %s (%s)",
                                               vr::VROverlay()->GetOverlayErrorNameFromEnum(te), icon.c_str());
    else log_msg("thumbnail set from %s", icon.c_str());

    // Small local socket so the desktop launcher can ask this already-running
    // overlay process to open the dashboard without opening a second VR session.
    int listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd >= 0) {
        sockaddr_un saddr{};
        saddr.sun_family = AF_UNIX;
        std::string sock_path = show_socket_path();
        snprintf(saddr.sun_path, sizeof(saddr.sun_path), "%s", sock_path.c_str());
        unlink(sock_path.c_str());
        if (bind(listen_fd, reinterpret_cast<sockaddr *>(&saddr), sizeof(saddr)) != 0 || listen(listen_fd, 4) != 0) {
            log_msg("could not bind show socket: %s", strerror(errno));
            close(listen_fd);
            listen_fd = -1;
        }
    }

    Canvas cv(TEX_W, TEX_H);
    UiModel model;
    bool dirty = true;
    ControlId hover = CTL_NONE;
    ControlId pressed = CTL_NONE;
    float mouse_x = -1.0f, mouse_y = -1.0f;
    float last_phase = -1.0f;
    bool was_busy = false;
    int last_status_code = -1;
    const Controls controls;
    FallbackHookControl fallback_lock;
    ExposureHookControl exposure_lock;

    auto redraw = [&]() {
        model.hover = hover;
        model.pressed = pressed;
        render_ui(cv, tr, model);
        vr::EVROverlayError pe = uploader.present(overlay, cv.px.data());
        if (pe != vr::VROverlayError_None) log_msg("SetOverlayTexture failed: %s",
                                                   vr::VROverlay()->GetOverlayErrorNameFromEnum(pe));
        dirty = false;
    };

    update_model(model, dirty, last_phase, was_busy, last_status_code);
    manual_exposure_refresh(exposure_lock, model.nv && !model.nv_busy);
    redraw();
    if (want_show) {
        vr::VROverlay()->ShowDashboard(OVERLAY_KEY);
        log_msg("requested ShowDashboard");
    }

    auto last_poll = std::chrono::steady_clock::now();
    auto last_ensure = std::chrono::steady_clock::now();
    auto last_exposure_refresh = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    ControlId dragging = CTL_NONE;
    while (!g_stop) {
        vr::VREvent_t ev{};
        while (vr::VRSystem()->PollNextEvent(&ev, sizeof(ev))) {
            // Only VREvent_Quit (700) is addressed to this process. VREvent_ProcessQuit
            // (701) is broadcast when any other VR application exits.
            if (ev.eventType == vr::VREvent_Quit) {
                log_msg("received VR quit event");
                vr::VRSystem()->AcknowledgeQuit_Exiting();
                g_stop = true;
            }
        }
        if (listen_fd >= 0) {
            int cfd = accept(listen_fd, nullptr, nullptr);
            if (cfd >= 0) {
                char req[64] = {};
                ssize_t rn = read(cfd, req, sizeof(req) - 1);
                close(cfd);
                if (rn > 0 && std::string(req, size_t(rn)).find("show") != std::string::npos) {
                    log_msg("opening dashboard on request");
                    vr::VROverlay()->ShowDashboard(OVERLAY_KEY);
                    dirty = true;
                }
            }
        }
        while (!g_stop && vr::VROverlay()->PollNextOverlayEvent(overlay, &ev, sizeof(ev))) {
            switch (ev.eventType) {
            case vr::VREvent_MouseMove: {
                mouse_event_to_ui(ev, mouse_x, mouse_y);
                if (dragging != CTL_NONE) {
                    if (dragging == CTL_SLIDER_IR) {
                        if (!model.busy && (model.nv || model.side)) {
                            apply_ir_ma(model, ir_value_from_mouse(controls.slider_ir, mouse_x), dirty);
                        }
                    } else if (dragging == CTL_SLIDER_EXPOSURE) {
                        if (!model.busy && model.nv && model.manual_exposure) {
                            apply_manual_exposure_value(
                                model, exposure_lock,
                                exposure_value_from_mouse(controls.slider_exposure, mouse_x), dirty);
                        }
                    } else if (!model.busy) {
                        int v = slider_value_from_mouse(controls, model.pos, dragging, mouse_x);
                        SidePositions old = model.pos;
                        slider_set_value(model.pos, dragging, v);
                        if (model.pos != old) {
                            write_side_positions(model.pos);
                            dirty = true;
                        }
                    }
                    ControlId h = hit_control(controls, mouse_x, mouse_y);
                    if (h != hover) {
                        hover = h;
                        dirty = true;
                    }
                    break;
                }
                ControlId h = hit_control(controls, mouse_x, mouse_y);
                if (h != hover) {
                    hover = h;
                    dirty = true;
                }
                break;
            }
            case vr::VREvent_MouseButtonDown: {
                if (ev.data.mouse.button & vr::VRMouseButton_Left) {
                    mouse_event_to_ui(ev, mouse_x, mouse_y);
                    ControlId h = hit_control(controls, mouse_x, mouse_y);
                    hover = h;
                    if (h == CTL_SLIDER_IR) {
                        if (!model.busy && (model.nv || model.side)) {
                            dragging = h;
                            pressed = h;
                            apply_ir_ma(model, ir_value_from_mouse(controls.slider_ir, mouse_x), dirty);
                        }
                    } else if (h == CTL_SLIDER_EXPOSURE) {
                        if (!model.busy && model.nv && model.manual_exposure) {
                            dragging = h;
                            pressed = h;
                            apply_manual_exposure_value(
                                model, exposure_lock,
                                exposure_value_from_mouse(controls.slider_exposure, mouse_x), dirty);
                        }
                    } else if (is_slider_control(h)) {
                        if (!model.busy) {
                            dragging = h;
                            pressed = h;
                            int v = slider_value_from_mouse(controls, model.pos, h, mouse_x);
                            SidePositions old = model.pos;
                            slider_set_value(model.pos, h, v);
                            if (model.pos != old) write_side_positions(model.pos);
                        }
                    } else {
                        pressed = h;
                    }
                    dirty = true;
                }
                break;
            }
            case vr::VREvent_MouseButtonUp: {
                if (ev.data.mouse.button & vr::VRMouseButton_Left) {
                    mouse_event_to_ui(ev, mouse_x, mouse_y);
                    ControlId h = hit_control(controls, mouse_x, mouse_y);
                    hover = h;
                    if (dragging != CTL_NONE) {
                        if (dragging == CTL_SLIDER_IR) {
                            if (!model.busy && (model.nv || model.side)) {
                                apply_ir_ma(model, ir_value_from_mouse(controls.slider_ir, mouse_x), dirty);
                            }
                        } else if (dragging == CTL_SLIDER_EXPOSURE) {
                            if (!model.busy && model.nv && model.manual_exposure) {
                                apply_manual_exposure_value(
                                    model, exposure_lock,
                                    exposure_value_from_mouse(controls.slider_exposure, mouse_x), dirty);
                            }
                        } else if (!model.busy) {
                            int v = slider_value_from_mouse(controls, model.pos, dragging, mouse_x);
                            SidePositions old = model.pos;
                            slider_set_value(model.pos, dragging, v);
                            if (model.pos != old) write_side_positions(model.pos);
                        }
                        dragging = CTL_NONE;
                        pressed = CTL_NONE;
                        dirty = true;
                        break;
                    }
                    ControlId clicked = (pressed == h) ? h : CTL_NONE;
                    pressed = CTL_NONE;
                    dirty = true;
                    if (clicked == CTL_RESET_POS && !model.busy) {
                        model.pos = SidePositions{};
                        write_side_positions(model.pos);
                    } else if (clicked == CTL_IR_FLOODS && !model.busy && model.nv) {
                        apply_ir_floods_enabled(model, !model.ir_floods, dirty);
                    } else if (clicked == CTL_MANUAL_EXP && !model.busy && model.nv) {
                        apply_manual_exposure_enabled(model, exposure_lock, !model.manual_exposure, dirty);
                    } else if ((clicked == CTL_NV || clicked == CTL_SIDE) && !model.busy) {
                        std::string action;
                        if (clicked == CTL_NV) action = model.nv ? "nv_off" : "nv_on";
                        else if (clicked == CTL_SIDE) action = model.side ? "side_off" : "side_on";
                        if (!action.empty()) {
                            log_msg("clicked %s -> %s", clicked == CTL_NV ? "nv" : "side", action.c_str());
                            if (start_backend_action(action)) {
                                // Immediately show the busy state; the action writer updates the file soon.
                                update_model(model, dirty, last_phase, was_busy, last_status_code);
                            }
                        }
                    }
                }
                break;
            }
            case vr::VREvent_FocusLeave: {
                dragging = CTL_NONE;
                hover = CTL_NONE;
                pressed = CTL_NONE;
                dirty = true;
                break;
            }
            case vr::VREvent_OverlayShown:
                dirty = true;
                break;
            default:
                break;
            }
        }

        auto now_tp = std::chrono::steady_clock::now();
        if (now_tp - last_poll > std::chrono::milliseconds(150)) {
            last_poll = now_tp;
            update_model(model, dirty, last_phase, was_busy, last_status_code);
        }
        if (now_tp - last_exposure_refresh > std::chrono::milliseconds(100)) {
            last_exposure_refresh = now_tp;
            manual_exposure_refresh(exposure_lock, model.nv && !model.nv_busy);
        }
        if (now_tp - last_ensure > std::chrono::seconds(15)) {
            last_ensure = now_tp;
            ensure_sidecam_preload(true);
        }
        update_fallback_dashboard_lock(fallback_lock, model.nv, model.side);
        if (dirty) redraw();
        usleep(10000);
    }

    stop_fallback_dashboard_hook(fallback_lock);
    stop_exposure_hook(exposure_lock);
    log_msg("shutting down");
    if (listen_fd >= 0) {
        close(listen_fd);
        unlink(show_socket_path().c_str());
    }
    vr::VR_Shutdown();
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (const char *h = getenv("HOME")) {
        if (*h) g_home = h;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    bool want_show = false;
    bool want_register = false;
    bool want_unregister = false;
    std::string screenshot_out;
    std::string demo = "off";
    bool demo_given = false;
    std::string demo_hover;
    bool demo_busy = false;
    bool demo_error = false;
    std::string gen_assets_dir;
    std::string run_action;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--show") want_show = true;
        else if (a == "--register") want_register = true;
        else if (a == "--unregister") want_unregister = true;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_out = argv[++i];
        else if (a == "--demo" && i + 1 < argc) {
            demo = argv[++i];
            demo_given = true;
        } else if (a == "--demo-hover" && i + 1 < argc) demo_hover = argv[++i];
        else if (a == "--demo-busy") demo_busy = true;
        else if (a == "--demo-error") demo_error = true;
        else if (a == "--gen-assets" && i + 1 < argc) gen_assets_dir = argv[++i];
        else if (a == "--run-action" && i + 1 < argc) run_action = argv[++i];
    }

    if (!gen_assets_dir.empty()) {
        if (!generate_assets(gen_assets_dir)) return 1;
        return 0;
    }
    if (!screenshot_out.empty()) {
        return screenshot_mode(screenshot_out, demo_given ? demo : "", demo_hover, demo_busy, demo_error);
    }
    if (!run_action.empty()) {
        return run_backend_action(run_action);
    }
    if (want_register) {
        return register_app();
    }
    if (want_unregister) {
        return unregister_app();
    }

    int lock_fd = -1;
    if (acquire_instance_lock(lock_fd) != 0) {
        if (want_show) {
            if (!send_show_request()) {
                std::fprintf(stderr, "Night Vision panel is running but did not accept a show request\n");
                return 1;
            }
            return 0;
        }
        // Another instance is already running; nothing to do.
        return 0;
    }
    return run_panel(want_show, lock_fd);
}
