#include "deckvox/daemon_helpers.hpp"

#include "deckvox/common.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace deckvox {

namespace {

std::vector<std::string> build_env_strings(const std::map<std::string, std::string>& overrides) {
    std::vector<std::string> out;
    if (environ) {
        for (char** p = environ; *p; ++p) {
            std::string entry(*p);
            size_t eq = entry.find('=');
            if (eq != std::string::npos) {
                std::string key = entry.substr(0, eq);
                if (overrides.count(key)) continue;
            }
            out.push_back(std::move(entry));
        }
    }
    for (const auto& [k, v] : overrides) {
        if (!k.empty()) out.push_back(k + "=" + v);
    }
    return out;
}

bool has_nonempty_env(const std::map<std::string, std::string>& m, const char* key) {
    auto it = m.find(key);
    return it != m.end() && !it->second.empty();
}

double cfg_double_clamped(const ConfigTable& t, const std::string& env, const std::string& key,
                          double def, double minv) {
    return std::max(minv, cfg_float(t, env, key, def));
}

std::string strip_trailing_slashes(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool is_socket_path(const fs::path& p) {
    struct stat st{};
    if (stat(p.c_str(), &st) != 0) return false;
    return S_ISSOCK(st.st_mode);
}

std::string trim_quotes(std::string s) {
    while (!s.empty() && (s.front() == '"' || s.front() == '\'')) s.erase(s.begin());
    while (!s.empty() && (s.back() == '"' || s.back() == '\'')) s.pop_back();
    return s;
}

std::vector<std::string> split_tokens(const std::string& s, const std::string& delims) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < s.size()) {
        while (start < s.size() && delims.find(s[start]) != std::string::npos) ++start;
        if (start >= s.size()) break;
        size_t end = start;
        while (end < s.size() && delims.find(s[end]) == std::string::npos) ++end;
        out.push_back(s.substr(start, end - start));
        start = end;
    }
    return out;
}

}  // namespace

// ---- configuration -------------------------------------------------------

std::pair<fs::path, bool> get_runtime_dir() {
    std::string xdg = trim(env_or("XDG_RUNTIME_DIR", ""));
    if (!xdg.empty()) {
        std::error_code ec;
        if (fs::is_directory(xdg, ec)) {
            fs::path rt = fs::path(xdg) / "deckvox";
            if (mkdir_private(rt)) return {rt, false};
        }
    }
    fs::path user_rt = fs::path("/run/user") / std::to_string(getuid());
    std::error_code ec;
    if (fs::is_directory(user_rt, ec)) {
        fs::path rt = user_rt / "deckvox";
        if (mkdir_private(rt)) return {rt, false};
    }
    std::string base = trim(env_or("TMPDIR", ""));
    if (base.empty()) base = "/tmp";
    std::string tmpl = base + "/deckvox-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* made = mkdtemp(buf.data());
    if (made) {
        chmod(made, 0700);
        return {fs::path(made), true};
    }
    fs::path fallback = fs::path(base) / ("deckvox-" + std::to_string(getpid()));
    if (!mkdir_private(fallback)) {
        log_error("Failed to create private runtime directory: " + fallback.string());
        throw std::runtime_error("cannot create private runtime directory: " + fallback.string());
    }
    return {fallback, true};
}

DaemonConfig load_daemon_config() {
    DaemonConfig cfg;
    cfg.config_file = config_path();
    ParsedToml parsed = parse_toml_file(cfg.config_file);
    if (auto it = parsed.data.find("dictation"); it != parsed.data.end() && it->second.is_table()) {
        cfg.dictation = it->second.table;
    } else if (parsed.data.find("dictation") == parsed.data.end()) {
        // Legacy flat config: top-level keys act as dictation keys.
        cfg.dictation = parsed.data;
    }
    if (auto it = parsed.data.find("server"); it != parsed.data.end() && it->second.is_table()) {
        cfg.server = it->second.table;
    }
    if (auto it = parsed.data.find("vocabulary"); it != parsed.data.end() && it->second.is_table()) {
        for (const auto& [k, v] : it->second.table) {
            std::string ks = trim(k);
            if (!ks.empty() && v.is_string()) cfg.vocabulary[ks] = v.s;
        }
    }
    const ConfigTable& d = cfg.dictation;
    auto cs = [&](const char* env, const char* key, const std::string& def) {
        return trim(cfg_str(d, env, key, def));
    };
    auto cb = [&](const char* env, const char* key, bool def) {
        return cfg_bool(d, env, key, def);
    };
    auto cf = [&](const char* env, const char* key, double def, double minv = 0.0) {
        return cfg_double_clamped(d, env, key, def, minv);
    };
    auto ci = [&](const char* env, const char* key, int64_t def, int64_t minv = 1) {
        return static_cast<int>(std::max<int64_t>(minv, cfg_int(d, env, key, def)));
    };

    auto rt = get_runtime_dir();
    cfg.runtime_dir = rt.first;
    cfg.owns_runtime_dir = rt.second;
    cfg.pid_file = cfg.runtime_dir / "dictation.pid";
    cfg.cli_cmd_prefix = cfg.runtime_dir / "cli_command";
    cfg.history_file = cfg.runtime_dir / "history.json";
    cfg.last_transcript_file = cfg.runtime_dir / "last_transcript.txt";
    cfg.hud_state_path = cfg.runtime_dir / "hud_state.json";
    cfg.chime_on = cfg.runtime_dir / "chime-on.wav";
    cfg.chime_off = cfg.runtime_dir / "chime-off.wav";

    cfg.vad_model_path = resolve_vad_model_path(cfg.dictation, cfg.server);
    cfg.asr_model_path = resolve_asr_model_path(cfg.dictation, cfg.server);
    cfg.speaker_model_path = resolve_speaker_model_path(cfg.dictation, cfg.server);
    {
        std::string vp = cs("DICTATION_VOICE_PROFILE", "voice_profile", "");
        std::string vpl = lower(trim(vp));
        if (vpl == "none" || vpl == "off" || vpl == "0" || vpl == "false" || vpl == "disabled") {
            cfg.voice_profile_path.clear();
        } else if (vpl.empty()) {
            cfg.voice_profile_path = default_speaker_profile_path();
        } else {
            fs::path p = expand_user(trim(vp));
            if (!p.is_absolute() && !cfg.config_file.parent_path().empty())
                p = cfg.config_file.parent_path() / p;
            cfg.voice_profile_path = p;
        }
        cfg.voice_profile_threshold = cfg_float(
            cfg.dictation, "DICTATION_VOICE_PROFILE_THRESHOLD", "voice_profile_threshold", -1.0);
    }

    cfg.server_url = strip_trailing_slashes(cs("VOICE_SERVER_URL", "server_url", "http://127.0.0.1:8765"));
    cfg.api_token = trim(cfg_str(cfg.server, "VOICE_API_TOKEN", "api_token", ""));
    cfg.button = upper(cs("DICTATION_BUTTON", "button", "L4"));
    cfg.preload_button = upper(cs("DICTATION_PRELOAD_BUTTON", "preload_button", "NONE"));
    cfg.cancel_button = upper(cs("DICTATION_CANCEL_BUTTON", "cancel_button", "R4"));
    cfg.mode = lower(cs("DICTATION_MODE", "mode", "hybrid"));
    cfg.paste_shortcut = lower(cs("DICTATION_PASTE_SHORTCUT", "paste_shortcut", "auto"));
    cfg.chinese_variant = lower(cs("DICTATION_CHINESE_VARIANT", "chinese_variant", "none"));
    std::string raw_pos = lower(cs("DICTATION_HUD_POSITION", "hud_position", "top"));
    cfg.hud_position = raw_pos == "bottom" ? "bottom" : "top";
    cfg.language = cs("DICTATION_LANGUAGE", "language", "");
    cfg.debug_dump_dir = cs("DICTATION_DEBUG_DUMP_DIR", "debug_dump_dir", "");

    cfg.hud_enabled = cb("DICTATION_HUD", "hud", true);
    cfg.live_preview = cb("DICTATION_LIVE_PREVIEW", "live_preview", false);
    cfg.voice_commands = cb("DICTATION_VOICE_COMMANDS", "voice_commands", true);
    cfg.log_transcripts = cb("DICTATION_LOG_TRANSCRIPTS", "log_transcripts", false);
    cfg.warm_mic = cb("DICTATION_WARM_MIC", "warm_mic", true);
    cfg.restore_clipboard = cb("DICTATION_RESTORE_CLIPBOARD", "restore_clipboard", true);
    cfg.paste_with_shift = cb("DICTATION_PASTE_SHIFT", "paste_with_shift", false);
    cfg.chimes = cb("DICTATION_CHIMES", "chimes", true);
    cfg.haptics = cb("DICTATION_HAPTICS", "haptics", true);
    cfg.notify = cb("DICTATION_NOTIFY", "notify", true);
    cfg.stitch_segments = cb("DICTATION_STITCH_SEGMENTS", "stitch_segments", true);
    cfg.stitch_punctuation = cb("DICTATION_STITCH_PUNCTUATION", "stitch_punctuation", true);
    cfg.stitch_lowercase_continuation =
        cb("DICTATION_STITCH_LOWERCASE", "stitch_lowercase_continuation", true);

    cfg.hud_idle_close_sec = cf("DICTATION_HUD_IDLE_CLOSE", "hud_idle_close_seconds", 60.0);
    cfg.hud_commit_hold_sec = cf("DICTATION_HUD_COMMIT_HOLD", "hud_commit_hold_seconds", 4.0, 0.5);
    cfg.hybrid_hold_sec = cf("DICTATION_HYBRID_HOLD_SEC", "hybrid_hold_seconds", 0.25, 0.10);
    cfg.idle_mic_close_sec = cf("DICTATION_IDLE_MIC_CLOSE", "idle_mic_close_seconds", 45.0);
    cfg.auto_stop_silence_sec = cf("DICTATION_AUTO_STOP_SILENCE", "auto_stop_silence_seconds", 60.0);
    cfg.dead_mic_warn_sec = cf("DICTATION_DEAD_MIC_WARN_SEC", "dead_mic_warn_seconds", 2.0);
    cfg.min_silence_sec = cf("DICTATION_MIN_SILENCE", "min_silence", 0.70);
    cfg.min_speech_sec = cf("DICTATION_MIN_SPEECH", "min_speech", 0.15);
    cfg.vad_threshold = cfg_float(d, "DICTATION_VAD_THRESHOLD", "vad_threshold", 0.45);
    cfg.min_segment_sec = cf("DICTATION_MIN_SEGMENT_SEC", "min_segment_sec", 0.10);
    cfg.stitch_merge_wait_sec = cf("DICTATION_STITCH_MERGE_WAIT", "stitch_merge_wait_seconds", 0.35);
    cfg.stitch_short_cmd_max_sec =
        cf("DICTATION_STITCH_SHORT_MAX_SEC", "stitch_short_command_max_seconds", 1.40);
    cfg.stitch_short_merge_wait_sec =
        cf("DICTATION_STITCH_SHORT_WAIT", "stitch_short_merge_wait_seconds", 0.10);
    cfg.stitch_max_gap_sec = cf("DICTATION_STITCH_MAX_GAP", "stitch_max_gap_seconds", 1.20);
    cfg.stitch_max_duration_sec =
        cf("DICTATION_STITCH_MAX_DURATION", "stitch_max_duration_seconds", 12.0, 1.0);
    cfg.stitch_sentence_pause_sec =
        cf("DICTATION_STITCH_SENTENCE_PAUSE", "stitch_sentence_pause_seconds", 1.50);
    cfg.preroll_frames = ci("DICTATION_PREROLL_FRAMES", "preroll_frames", 15, 1);
    cfg.segment_pad_ms = ci("DICTATION_SEGMENT_PAD_MS", "segment_pad_ms", 160, 0);
    cfg.history_max_items = ci("DICTATION_HISTORY_SIZE", "history_size", 10, 1);
    return cfg;
}

void apply_config_cli_overrides(DaemonConfig& cfg, const std::map<std::string, std::string>& overrides) {
    for (const auto& [k, v] : overrides) {
        if (k == "button") cfg.button = upper(v);
        else if (k == "preload_button") cfg.preload_button = upper(v);
        else if (k == "cancel_button") cfg.cancel_button = upper(v);
        else if (k == "mode") cfg.mode = lower(v);
        else if (k == "server_url") cfg.server_url = strip_trailing_slashes(v);
        else if (k == "vad_model") cfg.vad_model_path = fs::path(v);
        else if (k == "warm_mic") cfg.warm_mic = !(v == "0" || lower(v) == "false");
    }
}

// ---- display / window detection -----------------------------------------

std::map<std::string, std::string> detect_display_env() {
    std::map<std::string, std::string> found;
    std::string xdg = trim(env_or("XDG_RUNTIME_DIR", ""));
    std::string effective_rt = xdg.empty() ? ("/run/user/" + std::to_string(getuid())) : xdg;

    std::string wl = trim(env_or("WAYLAND_DISPLAY", ""));
    if (!wl.empty()) {
        fs::path sock = fs::path(wl).is_absolute() ? fs::path(wl) : fs::path(effective_rt) / wl;
        std::error_code ec;
        if (fs::exists(sock, ec)) found["WAYLAND_DISPLAY"] = wl;
    }
    if (!found.count("WAYLAND_DISPLAY")) {
        std::error_code ec;
        std::vector<fs::path> candidates;
        if (fs::is_directory(effective_rt, ec)) {
            for (const auto& e : fs::directory_iterator(effective_rt, ec)) {
                std::string name = e.path().filename().string();
                if (starts_with(name, "wayland-") && !ends_with(name, ".lock")) {
                    if (is_socket_path(e.path())) candidates.push_back(e.path());
                }
            }
        }
        std::sort(candidates.begin(), candidates.end());
        if (!candidates.empty()) found["WAYLAND_DISPLAY"] = candidates.front().filename().string();
    }

    std::string disp = trim(env_or("DISPLAY", ""));
    if (!disp.empty()) {
        found["DISPLAY"] = disp;
    } else {
        std::error_code ec;
        if (fs::is_directory("/tmp/.X11-unix", ec)) {
            std::vector<std::string> xs;
            for (const auto& e : fs::directory_iterator("/tmp/.X11-unix", ec)) {
                std::string name = e.path().filename().string();
                if (name.size() > 1 && name[0] == 'X' &&
                    std::all_of(name.begin() + 1, name.end(), [](unsigned char c) { return std::isdigit(c); })) {
                    xs.push_back(":" + name.substr(1));
                }
            }
            std::sort(xs.begin(), xs.end());
            if (!xs.empty()) found["DISPLAY"] = xs.front();
        }
    }
    if (xdg.empty() && fs::is_directory(effective_rt)) found["XDG_RUNTIME_DIR"] = effective_rt;
    return found;
}

std::map<std::string, std::string> dbus_env() {
    std::map<std::string, std::string> env;
    for (const auto& [k, v] : detect_display_env()) {
        if (!k.empty()) env[k] = v;
    }
    if (trim(env_or("DBUS_SESSION_BUS_ADDRESS", "")).empty()) {
        std::string xdg = trim(env_or("XDG_RUNTIME_DIR", ""));
        if (xdg.empty()) xdg = "/run/user/" + std::to_string(getuid());
        fs::path bus = fs::path(xdg) / "bus";
        std::error_code ec;
        if (fs::exists(bus, ec)) env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + bus.string();
    }
    return env;
}

namespace {

std::optional<std::string> x11_active_wm_class(const std::string& display) {
    void* h = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!h) return std::nullopt;
    using XOpenDisplayFn = void* (*)(const char*);
    using XCloseDisplayFn = int (*)(void*);
    using XDefaultRootWindowFn = unsigned long (*)(void*);
    using XInternAtomFn = unsigned long (*)(void*, const char*, int);
    using XGetWindowPropertyFn = int (*)(void*, unsigned long, unsigned long, long, long, int, unsigned long,
                                         unsigned long*, int*, unsigned long*, unsigned long*,
                                         unsigned char**);
    using XFreeFn = int (*)(void*);
    auto x_open = reinterpret_cast<XOpenDisplayFn>(dlsym(h, "XOpenDisplay"));
    auto x_close = reinterpret_cast<XCloseDisplayFn>(dlsym(h, "XCloseDisplay"));
    auto x_root = reinterpret_cast<XDefaultRootWindowFn>(dlsym(h, "XDefaultRootWindow"));
    auto x_atom = reinterpret_cast<XInternAtomFn>(dlsym(h, "XInternAtom"));
    auto x_prop = reinterpret_cast<XGetWindowPropertyFn>(dlsym(h, "XGetWindowProperty"));
    auto x_free = reinterpret_cast<XFreeFn>(dlsym(h, "XFree"));
    std::optional<std::string> out;
    if (!x_open || !x_close || !x_root || !x_atom || !x_prop || !x_free) {
        dlclose(h);
        return out;
    }
    void* dpy = x_open(display.c_str());
    if (!dpy) {
        dlclose(h);
        return out;
    }
    unsigned long root = x_root(dpy);
    unsigned long net_active = x_atom(dpy, "_NET_ACTIVE_WINDOW", 1);
    unsigned long wm_class = x_atom(dpy, "WM_CLASS", 1);
    if (net_active && wm_class) {
        unsigned long actual_type = 0;
        int actual_fmt = 0;
        unsigned long nitems = 0, bytes_after = 0;
        unsigned char* prop = nullptr;
        int rc = x_prop(dpy, root, net_active, 0, 1, 0, 0, &actual_type, &actual_fmt, &nitems,
                        &bytes_after, &prop);
        if (rc == 0 && prop && actual_fmt == 32 && nitems >= 1) {
            unsigned long win_id = 0;
            std::memcpy(&win_id, prop, sizeof(win_id));
            x_free(prop);
            if (win_id) {
                unsigned char* prop2 = nullptr;
                nitems = 0;
                bytes_after = 0;
                actual_type = 0;
                actual_fmt = 0;
                rc = x_prop(dpy, win_id, wm_class, 0, 64, 0, 0, &actual_type, &actual_fmt, &nitems,
                            &bytes_after, &prop2);
                if (rc == 0 && prop2 && actual_fmt == 8 && nitems > 0) {
                    std::string raw(reinterpret_cast<char*>(prop2), nitems);
                    x_free(prop2);
                    std::vector<std::string> parts;
                    size_t start = 0;
                    while (start < raw.size()) {
                        size_t end = raw.find('\0', start);
                        if (end == std::string::npos) end = raw.size();
                        std::string part = trim(raw.substr(start, end - start));
                        if (!part.empty()) parts.push_back(part);
                        start = end + 1;
                    }
                    if (!parts.empty()) out = join(parts, " ");
                } else if (prop2) {
                    x_free(prop2);
                }
            }
        } else if (prop) {
            x_free(prop);
        }
    }
    x_close(dpy);
    dlclose(h);
    return out;
}

std::optional<std::string> kwin_scripting_active_window_class(const std::string& qdbus,
                                                             const std::map<std::string, std::string>& env) {
    auto journalctl = which("journalctl");
    if (!journalctl) return std::nullopt;
    std::string tok = std::to_string(getpid()) + "_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::string plugin = "deckvox_winprobe_" + tok;
    std::string marker = "DECKVOX_WIN:" + tok + ":";
    std::string js = "var w = (typeof workspace.activeWindow !== \"undefined\") "
                     "? workspace.activeWindow : workspace.activeClient;\n"
                     "var cls = w ? (w.resourceClass || w.resourceName || \"\") : \"\";\n"
                     "print(\"" + marker + "\" + cls);\n";
    char tmpl[] = "/tmp/deckvox_kwin_XXXXXX";
    int tfd = mkostemp(tmpl, O_CLOEXEC);
    if (tfd < 0) return std::nullopt;
    std::string js_path = tmpl;
    {
        ssize_t ignored = ::write(tfd, js.data(), js.size());
        (void)ignored;
        close(tfd);
    }
    bool loaded = false;
    std::optional<std::string> result;
    auto r_load = run_helper_command(
        {qdbus, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting.loadScript", js_path, plugin}, {}, env,
        0.30);
    std::string sid = trim(std::string(r_load.out.begin(), r_load.out.end()));
    if (r_load.status == 0 && !sid.empty() &&
        std::all_of(sid.begin(), sid.end(), [](unsigned char c) { return std::isdigit(c); })) {
        loaded = true;
        auto r_run = run_helper_command(
            {qdbus, "org.kde.KWin", "/Scripting/Script" + sid, "org.kde.kwin.Script.run"}, {}, env, 0.30);
        if (r_run.status == 0) {
            for (int attempt = 0; attempt < 2 && !result; ++attempt) {
                auto r_log = run_helper_command(
                    {*journalctl, "--user", "_COMM=kwin_wayland", "-n", "15", "--no-pager", "-o", "cat"}, {}, env,
                    0.30);
                if (r_log.status == 0 && !r_log.out.empty()) {
                    std::string text(r_log.out.begin(), r_log.out.end());
                    std::vector<std::string> lines = split(text, '\n');
                    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
                        size_t pos = it->find(marker);
                        if (pos != std::string::npos) {
                            std::string cls = trim(it->substr(pos + marker.size()));
                            if (!cls.empty()) result = cls;
                            break;
                        }
                    }
                }
                if (attempt == 0 && !result)
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
    }
    if (loaded) {
        run_helper_command({qdbus, "org.kde.KWin", "/Scripting", "org.kde.kwin.Scripting.unloadScript", plugin},
                           {}, env, 0.25);
    }
    unlink(js_path.c_str());
    return result;
}

}  // namespace

std::optional<std::string> detect_active_window_class() {
    auto disp_env = detect_display_env();
    bool has_wl = disp_env.count("WAYLAND_DISPLAY") > 0;
    bool has_x = disp_env.count("DISPLAY") > 0;
    auto merged_env = [&]() {
        auto env = dbus_env();
        for (const auto& [k, v] : disp_env) env[k] = v;
        return env;
    };

    if (auto kdotool = which("kdotool"); kdotool && (has_wl || has_x)) {
        auto r = run_helper_command({*kdotool, "getactivewindow", "getwindowclassname"}, {}, merged_env(), 0.25);
        if (r.status == 0) {
            std::string s = trim(std::string(r.out.begin(), r.out.end()));
            if (!s.empty()) return s;
        }
    }
    if (has_x) {
        auto cls = x11_active_wm_class(disp_env["DISPLAY"]);
        if (cls && !cls->empty()) return cls;
    }
    std::optional<std::string> qdbus = which("qdbus6");
    if (!qdbus) qdbus = which("qdbus");
    if (qdbus && has_wl) {
        auto env = merged_env();
        if (auto cls = kwin_scripting_active_window_class(*qdbus, env); cls && !cls->empty()) return cls;
        auto r = run_helper_command(
            {*qdbus, "org.kde.KWin", "/KWin", "org.kde.KWin.supportInformation"}, {}, env, 0.30);
        if (r.status == 0 && !r.out.empty()) {
            std::string text(r.out.begin(), r.out.end());
            std::string cur_cls;
            for (const auto& line : split(text, '\n')) {
                std::string s = trim(line);
                if (starts_with(s, "resourceClass:")) {
                    cur_cls = trim(s.substr(std::strlen("resourceClass:")));
                } else if (starts_with(s, "active:")) {
                    std::string val = lower(trim(s.substr(std::strlen("active:"))));
                    if ((val == "true" || val == "1") && !cur_cls.empty()) return cur_cls;
                }
            }
        }
    }
    return std::nullopt;
}

bool is_terminal_window_class(const std::optional<std::string>& wm_class) {
    if (!wm_class || wm_class->empty()) return false;
    static const std::set<std::string> terminals = {
        "konsole", "org.kde.konsole", "yakuake", "org.kde.yakuake", "kitty", "alacritty",
        "ghostty", "com.mitchellh.ghostty", "wezterm", "org.wezfurlong.wezterm", "foot",
        "footclient", "xterm", "uxterm", "gnome-terminal", "gnome-terminal-server",
        "org.gnome.terminal", "org.gnome.console", "kgx", "xfce4-terminal", "tilix",
        "terminator", "sakura", "lxterminal", "qterminal", "rio", "warp", "tabby",
    };
    for (auto tok : split_tokens(*wm_class, ",; \t\r\n")) {
        tok = lower(trim_quotes(trim(tok)));
        if (tok.empty()) continue;
        if (terminals.count(tok)) return true;
        size_t dot = tok.rfind('.');
        if (dot != std::string::npos && terminals.count(tok.substr(dot + 1))) return true;
    }
    return false;
}

// ---- audio / VAD helpers -------------------------------------------------

std::pair<int, bool> compute_rms_level(const float* samples, size_t n) {
    if (!samples || n == 0) return {0, true};
    double peak = 0.0;
    for (size_t i = 0; i < n; ++i) peak = std::max(peak, std::fabs(static_cast<double>(samples[i])));
    if (peak < 1e-6) return {0, true};
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double v = samples[i];
        sum += v * v;
    }
    double rms = std::sqrt(sum / static_cast<double>(n));
    if (rms <= 1e-5) return {0, false};
    double db = 20.0 * std::log10(rms);
    double norm = (db - (-50.0)) / 38.0;
    if (norm <= 0.0) return {1, false};
    int level = static_cast<int>(std::lround(1.0 + norm * 7.0));
    return {std::min(8, std::max(1, level)), false};
}

namespace {
void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}
}  // namespace

fs::path write_pcm16_wav(const fs::path& path, const float* samples, size_t n, int sample_rate) {
    if (n > (static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - 36) / 2) {
        return {};
    }
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    std::vector<uint8_t> bytes;
    size_t data_bytes = n * 2;
    bytes.reserve(44 + data_bytes);
    bytes.insert(bytes.end(), {'R', 'I', 'F', 'F'});
    put_u32(bytes, static_cast<uint32_t>(36 + data_bytes));
    bytes.insert(bytes.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put_u32(bytes, 16);
    put_u16(bytes, 1);
    put_u16(bytes, 1);
    put_u32(bytes, static_cast<uint32_t>(sample_rate));
    put_u32(bytes, static_cast<uint32_t>(sample_rate * 2));
    put_u16(bytes, 2);
    put_u16(bytes, 16);
    bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
    put_u32(bytes, static_cast<uint32_t>(data_bytes));
    for (size_t i = 0; i < n; ++i) {
        double v = std::max(-1.0, std::min(1.0, static_cast<double>(samples[i])));
        int16_t s = static_cast<int16_t>(std::lround(v * 32767.0));
        put_u16(bytes, static_cast<uint16_t>(s));
    }
    int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return {};
    size_t off = 0;
    while (off < bytes.size()) {
        ssize_t w = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return {};
        }
        off += static_cast<size_t>(w);
    }
    if (::close(fd) != 0) return {};
    return path;
}

bool read_wav_mono_16k(const fs::path& path, std::vector<float>* out, std::string* error) {
    constexpr size_t kMaxWavBytes = 256ULL * 1024 * 1024;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error) *error = "cannot open WAV: " + path.string();
        return false;
    }
    std::vector<uint8_t> data;
    {
        char buf[65536];
        while (in) {
            in.read(buf, sizeof(buf));
            std::streamsize got = in.gcount();
            if (got <= 0) break;
            if (static_cast<size_t>(got) > kMaxWavBytes - data.size()) {
                if (error) *error = "WAV file exceeds maximum size (256 MB)";
                return false;
            }
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(buf),
                        reinterpret_cast<const uint8_t*>(buf) + got);
        }
    }
    if (data.size() < 44 || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WAVE", 4) != 0) {
        if (error) *error = "not a RIFF/WAVE file";
        return false;
    }
    auto rd16 = [&](size_t p) -> uint16_t { return static_cast<uint16_t>(data[p] | (data[p + 1] << 8)); };
    auto rd32 = [&](size_t p) -> uint32_t {
        return static_cast<uint32_t>(data[p]) | (static_cast<uint32_t>(data[p + 1]) << 8) |
               (static_cast<uint32_t>(data[p + 2]) << 16) | (static_cast<uint32_t>(data[p + 3]) << 24);
    };
    uint16_t format = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    size_t pos = 12;
    size_t data_off = 0, data_len = 0;
    bool have_fmt = false, have_data = false;
    while (pos <= data.size() && data.size() - pos >= 8) {
        size_t chunk_len = static_cast<size_t>(rd32(pos + 4));
        size_t payload_off = pos + 8;
        size_t avail = data.size() - payload_off;
        if (chunk_len > avail) break;
        if (std::memcmp(data.data() + pos, "fmt ", 4) == 0) {
            if (chunk_len < 16) {
                if (error) *error = "invalid WAV fmt chunk size";
                return false;
            }
            format = rd16(payload_off);
            channels = rd16(payload_off + 2);
            rate = rd32(payload_off + 4);
            bits = rd16(payload_off + 14);
            have_fmt = true;
        } else if (std::memcmp(data.data() + pos, "data", 4) == 0) {
            data_off = payload_off;
            data_len = chunk_len;
            have_data = true;
        }
        if (have_fmt && have_data) break;
        size_t pad = chunk_len & 1;
        if (chunk_len > avail - pad) break;
        size_t step = 8 + chunk_len + pad;
        if (step > data.size() - pos) break;
        pos += step;
    }
    if (!have_fmt || !have_data || !channels || !rate) {
        if (error) *error = "missing WAV fmt/data chunk";
        return false;
    }
    if (rate != 16000) {
        if (error) *error = "expected 16000 Hz WAV, got " + std::to_string(rate) + " Hz";
        return false;
    }
    out->clear();
    if (format == 1 && bits == 16) {
        size_t frames = data_len / (static_cast<size_t>(channels) * 2);
        out->reserve(frames);
        const uint8_t* p = data.data() + data_off;
        for (size_t i = 0; i < frames; ++i) {
            double sum = 0.0;
            for (uint16_t c = 0; c < channels; ++c) {
                int16_t s = static_cast<int16_t>(p[0] | (p[1] << 8));
                sum += static_cast<double>(s) / 32768.0;
                p += 2;
            }
            out->push_back(static_cast<float>(sum / channels));
        }
        return true;
    }
    if (format == 3 && bits == 32) {
        size_t frames = data_len / (static_cast<size_t>(channels) * 4);
        out->reserve(frames);
        const uint8_t* p = data.data() + data_off;
        for (size_t i = 0; i < frames; ++i) {
            double sum = 0.0;
            for (uint16_t c = 0; c < channels; ++c) {
                float f = 0.0f;
                std::memcpy(&f, p, sizeof(float));
                if (!std::isfinite(f)) {
                    if (error) *error = "WAV contains non-finite float sample";
                    return false;
                }
                sum += f;
                p += 4;
            }
            out->push_back(static_cast<float>(sum / channels));
        }
        return true;
    }
    if (error) *error = "unsupported WAV encoding (format=" + std::to_string(format) +
                        ", bits=" + std::to_string(bits) + ")";
    return false;
}

std::optional<CapturedSegment> merge_audio_segments(const CapturedSegment& prev, const CapturedSegment& nxt,
                                                    double max_gap_sec, double max_duration_sec,
                                                    int sample_rate) {
    if (prev.utterance_gen && nxt.utterance_gen && prev.utterance_gen != nxt.utterance_gen) return std::nullopt;
    if (!nxt.gap_sec || *nxt.gap_sec > max_gap_sec) return std::nullopt;
    double silence_sec = std::min(std::max(0.0, *nxt.gap_sec), 0.35);
    size_t silence_len = static_cast<size_t>(std::lround(silence_sec * sample_rate));
    size_t total = prev.samples.size() + silence_len + nxt.samples.size();
    if (static_cast<double>(total) / sample_rate > max_duration_sec) return std::nullopt;
    CapturedSegment merged;
    merged.samples.reserve(total);
    merged.samples.insert(merged.samples.end(), prev.samples.begin(), prev.samples.end());
    merged.samples.insert(merged.samples.end(), silence_len, 0.0f);
    merged.samples.insert(merged.samples.end(), nxt.samples.begin(), nxt.samples.end());
    merged.gap_sec = prev.gap_sec;
    merged.start_sample = prev.start_sample;
    merged.utterance_gen = prev.utterance_gen ? prev.utterance_gen : nxt.utterance_gen;
    merged.counted = true;
    return merged;
}

std::pair<std::string, std::string> stitch_transcript_pair(const std::string& prev_text,
                                                           const std::string& next_text,
                                                           std::optional<double> gap_sec,
                                                           double sentence_pause_sec,
                                                           bool lowercase_continuation) {
    if (prev_text.empty() || next_text.empty()) return {prev_text, next_text};
    if (!gap_sec || *gap_sec >= sentence_pause_sec) return {prev_text, next_text};
    if (ends_with(prev_text, ".") && !ends_with(prev_text, "..")) {
        std::string new_prev = prev_text.substr(0, prev_text.size() - 1);
        // Preserve leading spacing semantics of rstrip only.
        while (!new_prev.empty() && (new_prev.back() == ' ' || new_prev.back() == '\t' ||
                                     new_prev.back() == '\r' || new_prev.back() == '\n' ||
                                     new_prev.back() == '\f' || new_prev.back() == '\v')) {
            new_prev.pop_back();
        }
        std::string new_next = lowercase_continuation ? utf8_lower_first_word(next_text) : next_text;
        return {new_prev, new_next};
    }
    return {prev_text, next_text};
}

std::string join_stitched_transcripts(
    const std::vector<std::pair<std::string, std::optional<double>>>& items, double sentence_pause_sec,
    bool lowercase_continuation) {
    std::vector<std::pair<std::string, std::optional<double>>> cleaned;
    for (const auto& [text, gap] : items) {
        std::string t = trim(text);
        if (!t.empty()) cleaned.push_back({t, gap});
    }
    if (cleaned.empty()) return "";
    std::vector<std::string> out_parts{cleaned[0].first};
    for (size_t i = 1; i < cleaned.size(); ++i) {
        auto [prev_stitched, next_stitched] = stitch_transcript_pair(
            out_parts.back(), cleaned[i].first, cleaned[i].second, sentence_pause_sec, lowercase_continuation);
        out_parts.back() = prev_stitched;
        out_parts.push_back(next_stitched);
    }
    std::string result = out_parts[0];
    for (size_t i = 1; i < out_parts.size(); ++i) {
        std::string sep = needs_trailing_space(result) ? " " : "";
        result += sep + out_parts[i];
    }
    return result;
}

std::string format_preview_text(const std::string& raw, int max_chars) {
    // Collapse all whitespace runs like " ".join(raw.strip().split()).
    std::vector<std::string> words;
    std::string cur;
    for (char c : raw) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!cur.empty()) {
                words.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) words.push_back(cur);
    std::string text = join(words, " ");
    if (text.empty()) return "";
    bool has_upper = false, has_lower = false;
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') has_upper = true;
        if (c >= 'a' && c <= 'z') has_lower = true;
    }
    if (has_upper && !has_lower) text = lower(text);
    if (max_chars > 0) {
        auto cps = utf8_codepoints(text);
        if (static_cast<int>(cps.size()) > max_chars) {
            if (max_chars <= 1) return "…";
            std::string tail;
            for (size_t i = cps.size() - static_cast<size_t>(max_chars - 1); i < cps.size(); ++i)
                append_utf8(tail, cps[i]);
            return "…" + tail;
        }
    }
    return text;
}

std::string apply_vocabulary_aliases(const std::string& text,
                                     const std::map<std::string, std::string>& vocab) {
    if (text.empty() || vocab.empty()) return text;
    auto ascii_lower = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
    };
    auto is_ascii_word_char = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    auto is_ascii_alnum = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    struct AliasEntry {
        std::string src;
        std::string dst;
        bool ascii_word;
    };
    std::vector<AliasEntry> entries;
    entries.reserve(vocab.size());
    for (const auto& [k, v] : vocab) {
        if (k.empty()) continue;
        bool all_ascii = true;
        for (unsigned char c : k) {
            if (c >= 128) {
                all_ascii = false;
                break;
            }
        }
        bool ascii_word = all_ascii &&
                          (is_ascii_alnum(static_cast<unsigned char>(k.front())) ||
                           is_ascii_alnum(static_cast<unsigned char>(k.back())));
        entries.push_back({k, v, ascii_word});
    }
    if (entries.empty()) return text;
    std::stable_sort(entries.begin(), entries.end(),
                     [](const AliasEntry& a, const AliasEntry& b) { return a.src.size() > b.src.size(); });
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const AliasEntry* matched = nullptr;
        for (const auto& entry : entries) {
            if (i + entry.src.size() > text.size()) continue;
            bool ok = true;
            for (size_t j = 0; j < entry.src.size(); ++j) {
                if (ascii_lower(static_cast<unsigned char>(text[i + j])) !=
                    ascii_lower(static_cast<unsigned char>(entry.src[j]))) {
                    ok = false;
                    break;
                }
            }
            if (ok && entry.ascii_word) {
                if (i > 0 && is_ascii_word_char(static_cast<unsigned char>(text[i - 1]))) ok = false;
                size_t after = i + entry.src.size();
                if (after < text.size() && is_ascii_word_char(static_cast<unsigned char>(text[after])))
                    ok = false;
            }
            if (ok) {
                matched = &entry;
                break;
            }
        }
        if (matched) {
            out += matched->dst;
            i += matched->src.size();
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

// ---- Steam Deck HID / haptics --------------------------------------------

const std::map<std::string, std::pair<int, uint8_t>>& deck_button_map() {
    static const std::map<std::string, std::pair<int, uint8_t>> m = {
        {"R1", {8, 1 << 2}},   {"L1", {8, 1 << 3}},   {"L4", {13, 1 << 1}},
        {"R4", {13, 1 << 2}},  {"L5", {9, 1 << 7}},   {"R5", {10, 1 << 0}},
        {"DPAD_UP", {9, 1 << 0}}, {"DPAD_RIGHT", {9, 1 << 1}}, {"DPAD_LEFT", {9, 1 << 2}},
        {"DPAD_DOWN", {9, 1 << 3}},
    };
    return m;
}

std::optional<bool> decode_deck_button(const uint8_t* pkt, size_t len, const std::string& button) {
    if (!pkt || len < 16 || pkt[2] != 0x09 || pkt[3] != 0x40) return std::nullopt;
    const auto& m = deck_button_map();
    auto it = m.find(upper(button));
    if (it == m.end()) return std::nullopt;
    return (pkt[it->second.first] & it->second.second) != 0;
}

std::array<uint8_t, 65> build_haptic_feature_report(int pad, int amplitude, int period_us, int count) {
    std::array<uint8_t, 65> buf{};
    buf[0] = 0x00;
    buf[1] = kIdTriggerHapticPulse;
    buf[2] = 0x07;
    buf[3] = static_cast<uint8_t>(pad & 0xFF);
    uint16_t amp = static_cast<uint16_t>(amplitude & 0xFFFF);
    uint16_t period = static_cast<uint16_t>(period_us & 0xFFFF);
    uint16_t cnt = static_cast<uint16_t>(count & 0xFFFF);
    buf[4] = amp & 0xFF;
    buf[5] = (amp >> 8) & 0xFF;
    buf[6] = period & 0xFF;
    buf[7] = (period >> 8) & 0xFF;
    buf[8] = cnt & 0xFF;
    buf[9] = (cnt >> 8) & 0xFF;
    return buf;
}

bool trigger_deck_haptic(int fd, const std::string& kind, bool enabled) {
    if (!enabled || fd < 0) return false;
    std::array<uint8_t, 65> report;
    if (kind == "cancel") report = build_haptic_feature_report(0, 2200, 18000, 2);
    else if (kind == "command") report = build_haptic_feature_report(0, 1700, 9000, 2);
    else report = build_haptic_feature_report(0, 1500, 10000, 1);
    return ioctl(fd, kHidiocsfeature65, report.data()) == 0;
}

std::optional<std::string> find_deck_hidraw() {
    std::error_code ec;
    fs::path hidraw_dir = "/sys/class/hidraw";
    if (fs::is_directory(hidraw_dir, ec)) {
        std::vector<fs::path> uevents;
        for (const auto& e : fs::directory_iterator(hidraw_dir, ec)) {
            fs::path ue = e.path() / "device" / "uevent";
            if (fs::exists(ue, ec)) uevents.push_back(ue);
        }
        std::sort(uevents.begin(), uevents.end());
        for (const auto& ue : uevents) {
            auto raw = read_file(ue);
            if (!raw) continue;
            std::string hid_id, hid_phys;
            for (const auto& line : split(*raw, '\n')) {
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string k = line.substr(0, eq);
                std::string v = line.substr(eq + 1);
                if (k == "HID_ID") hid_id = upper(v);
                else if (k == "HID_PHYS") hid_phys = v;
            }
            if (hid_id == upper(kSteamDeckHidId) && ends_with(hid_phys, "/input2")) {
                std::string dev_name = ue.parent_path().parent_path().filename().string();
                fs::path dev_path = fs::path("/dev") / dev_name;
                if (fs::exists(dev_path, ec)) return dev_path.string();
            }
        }
    }
    fs::path by_id = "/dev/input/by-id";
    if (fs::is_directory(by_id, ec)) {
        std::vector<fs::path> links;
        for (const auto& e : fs::directory_iterator(by_id, ec)) {
            std::string name = e.path().filename().string();
            if (starts_with(name, "usb-Valve_Software_Steam_Controller_") && ends_with(name, "-if02-hidraw"))
                links.push_back(e.path());
        }
        std::sort(links.begin(), links.end());
        for (const auto& link : links) {
            std::error_code lec;
            fs::path real = fs::canonical(link, lec);
            if (!lec && fs::exists(real, lec)) return real.string();
        }
    }
    return std::nullopt;
}

// ---- uinput virtual keyboard ---------------------------------------------

namespace {
const std::map<std::string, uint16_t>& key_name_map() {
    static const std::map<std::string, uint16_t> m = {
        {"esc", 1},     {"backspace", 14}, {"tab", 15},     {"enter", 28}, {"a", 30},
        {"s", 31},      {"f", 33},         {"z", 44},       {"x", 45},     {"c", 46},
        {"v", 47},      {"space", 57},     {"home", 102},   {"up", 103},   {"pageup", 104},
        {"left", 105},  {"right", 106},    {"end", 107},    {"down", 108}, {"pagedown", 109},
        {"delete", 111},
    };
    return m;
}
constexpr uint16_t kKeyLeftCtrl = 29;
constexpr uint16_t kKeyLeftShift = 42;
constexpr uint16_t kEvSyn = 0x00;
constexpr uint16_t kEvKey = 0x01;
constexpr unsigned long kUiSetEvbit = 0x40045564UL;
constexpr unsigned long kUiSetKeybit = 0x40045565UL;
constexpr unsigned long kUiDevSetup = 0x405C5503UL;
constexpr unsigned long kUiDevCreate = 0x5501UL;
constexpr unsigned long kUiDevDestroy = 0x5502UL;

struct input_event_t {
    long tv_sec;
    long tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
}  // namespace

UInputPasteKeyboard::~UInputPasteKeyboard() { close(); }

bool UInputPasteKeyboard::open() {
    if (fd_ >= 0) return true;
    int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        available_ = false;
        log_warn(std::string("/dev/uinput init failed (") + std::strerror(errno) + "); clipboard-only mode");
        return false;
    }
    auto fail = [&](const char* what) {
        log_warn(std::string("/dev/uinput init failed (") + what + "); clipboard-only mode");
        ::close(fd);
        fd_ = -1;
        available_ = false;
        return false;
    };
    if (ioctl(fd, kUiSetEvbit, kEvKey) != 0) return fail(std::strerror(errno));
    std::set<uint16_t> keys{kKeyLeftCtrl, kKeyLeftShift};
    for (const auto& [_, code] : key_name_map()) keys.insert(code);
    for (uint16_t key : keys) {
        if (ioctl(fd, kUiSetKeybit, static_cast<unsigned long>(key)) != 0)
            return fail(std::strerror(errno));
    }
    // struct uinput_setup: input_id (bustype, vendor, product, version) + name[80] + ff_effects_max
    uint8_t setup[92] = {0};
    auto put16 = [&](size_t off, uint16_t v) {
        setup[off] = v & 0xFF;
        setup[off + 1] = (v >> 8) & 0xFF;
    };
    auto put32 = [&](size_t off, uint32_t v) {
        setup[off] = v & 0xFF;
        setup[off + 1] = (v >> 8) & 0xFF;
        setup[off + 2] = (v >> 16) & 0xFF;
        setup[off + 3] = (v >> 24) & 0xFF;
    };
    put16(0, 0x06);  // BUS_VIRTUAL
    put16(2, 0x1234);
    put16(4, 0x5678);
    put16(6, 1);
    std::memcpy(setup + 8, "Deckvox-Kbd", 11);
    put32(88, 0);
    if (ioctl(fd, kUiDevSetup, setup) != 0) return fail(std::strerror(errno));
    if (ioctl(fd, kUiDevCreate) != 0) return fail(std::strerror(errno));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    fd_ = fd;
    available_ = true;
    return true;
}

void UInputPasteKeyboard::close() {
    std::lock_guard<std::mutex> lock(io_lock_);
    available_ = false;
    if (fd_ >= 0) {
        ioctl(fd_, kUiDevDestroy, 0);
        ::close(fd_);
        fd_ = -1;
    }
}

void UInputPasteKeyboard::emit(uint16_t type, uint16_t code, int32_t value) {
    if (fd_ < 0) return;
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto usec = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    input_event_t ev{};
    ev.tv_sec = static_cast<long>(usec / 1000000);
    ev.tv_usec = static_cast<long>(usec % 1000000);
    ev.type = type;
    ev.code = code;
    ev.value = value;
    ssize_t n = ::write(fd_, &ev, sizeof(ev));
    (void)n;
}

void UInputPasteKeyboard::send_key(const std::string& key_name, bool ctrl, bool shift, int repeat) {
    auto it = key_name_map().find(lower(key_name));
    if (it == key_name_map().end()) return;
    uint16_t keycode = it->second;
    std::lock_guard<std::mutex> lock(io_lock_);
    if (!available_ || fd_ < 0) return;
    for (int r = 0; r < std::max(1, repeat); ++r) {
        bool ctrl_held = false, shift_held = false;
        try {
            if (ctrl) {
                emit(kEvKey, kKeyLeftCtrl, 1);
                ctrl_held = true;
            }
            if (shift) {
                emit(kEvKey, kKeyLeftShift, 1);
                shift_held = true;
            }
            if (ctrl || shift) {
                emit(kEvSyn, 0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
            emit(kEvKey, keycode, 1);
            emit(kEvSyn, 0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
            emit(kEvKey, keycode, 0);
            if (shift) {
                emit(kEvKey, kKeyLeftShift, 0);
                shift_held = false;
            }
            if (ctrl) {
                emit(kEvKey, kKeyLeftCtrl, 0);
                ctrl_held = false;
            }
            emit(kEvSyn, 0, 0);
        } catch (...) {
        }
        if (shift_held) emit(kEvKey, kKeyLeftShift, 0);
        if (ctrl_held) emit(kEvKey, kKeyLeftCtrl, 0);
        if (ctrl_held || shift_held) emit(kEvSyn, 0, 0);
        if (repeat > 1) std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

// ---- helper subprocess with stdin/stdout ---------------------------------

CommandResult run_helper_command(const std::vector<std::string>& argv, const std::vector<uint8_t>& input,
                                 const std::map<std::string, std::string>& env, double timeout_sec,
                                 bool capture_stdout) {
    CommandResult res;
    if (argv.empty()) return res;
    std::string exec_path = argv[0];
    if (exec_path.find('/') == std::string::npos) {
        auto resolved = which(exec_path);
        if (!resolved) return res;
        exec_path = *resolved;
    }
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    std::vector<std::string> env_storage = build_env_strings(env);
    std::vector<char*> cenvp;
    cenvp.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) cenvp.push_back(s.data());
    cenvp.push_back(nullptr);
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe2(in_pipe, O_CLOEXEC) != 0) return res;
    if (capture_stdout && pipe2(out_pipe, O_CLOEXEC) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return res;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        if (capture_stdout) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        return res;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        if (capture_stdout) {
            dup2(out_pipe[1], STDOUT_FILENO);
        } else {
            int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
        int devnull_err = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull_err >= 0) {
            dup2(devnull_err, STDERR_FILENO);
            close(devnull_err);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        if (capture_stdout) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        execve(exec_path.c_str(), cargv.data(), cenvp.data());
        _exit(127);
    }
    res.ran = true;
    close(in_pipe[0]);
    if (capture_stdout) close(out_pipe[1]);
    int in_wr = in_pipe[1];
    int out_rd = capture_stdout ? out_pipe[0] : -1;
    if (in_wr >= 0) fcntl(in_wr, F_SETFL, fcntl(in_wr, F_GETFL, 0) | O_NONBLOCK);
    if (out_rd >= 0) fcntl(out_rd, F_SETFL, fcntl(out_rd, F_GETFL, 0) | O_NONBLOCK);
    if (input.empty() && in_wr >= 0) {
        close(in_wr);
        in_wr = -1;
    }
    size_t written = 0;
    bool child_exited = false;
    int status = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                         std::chrono::duration<double>(std::max(0.01, timeout_sec)));
    bool timed_out = false;
    while (in_wr >= 0 || out_rd >= 0 || !child_exited) {
        if (std::chrono::steady_clock::now() >= deadline && !child_exited) {
            timed_out = true;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
        }
        struct pollfd fds[2];
        int nfds = 0;
        int idx_in = -1, idx_out = -1;
        if (in_wr >= 0) {
            idx_in = nfds;
            fds[nfds].fd = in_wr;
            fds[nfds].events = POLLOUT;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (out_rd >= 0) {
            idx_out = nfds;
            fds[nfds].fd = out_rd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (nfds > 0) {
            int pr = poll(fds, static_cast<nfds_t>(nfds), 50);
            if (pr > 0) {
                if (idx_in >= 0 && (fds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
                    ssize_t n = write(in_wr, input.data() + written, input.size() - written);
                    if (n > 0) {
                        written += static_cast<size_t>(n);
                        if (written >= input.size()) {
                            close(in_wr);
                            in_wr = -1;
                        }
                    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        close(in_wr);
                        in_wr = -1;
                    }
                }
                if (idx_out >= 0 && (fds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
                    uint8_t buf[8192];
                    ssize_t n = read(out_rd, buf, sizeof(buf));
                    if (n > 0) {
                        if (res.out.size() < 16 * 1024 * 1024)
                            res.out.insert(res.out.end(), buf, buf + n);
                    } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                        close(out_rd);
                        out_rd = -1;
                    }
                }
            }
        } else if (!child_exited) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!child_exited) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) child_exited = true;
        } else if (out_rd >= 0) {
            // Drain any remaining data until EOF.
        }
        if (child_exited && out_rd < 0) break;
        if (timed_out && child_exited) {
            // allow drain loop to exit naturally
        }
        if (timed_out && child_exited && out_rd < 0) break;
        if (timed_out && std::chrono::steady_clock::now() >= deadline + std::chrono::seconds(1)) {
            if (out_rd >= 0) close(out_rd);
            break;
        }
    }
    if (in_wr >= 0) close(in_wr);
    if (out_rd >= 0) close(out_rd);
    if (!child_exited) {
        waitpid(pid, &status, 0);
        child_exited = true;
    }
    if (timed_out) res.status = -1;
    else if (WIFEXITED(status)) res.status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) res.status = 128 + WTERMSIG(status);
    else res.status = -1;
    return res;
}

// ---- clipboard -----------------------------------------------------------

ClipboardBackend::ClipboardBackend() {
    wl_copy_ = which("wl-copy");
    wl_paste_ = which("wl-paste");
    dbus_send_ = which("dbus-send");
    qdbus_ = which("qdbus6");
    if (!qdbus_) qdbus_ = which("qdbus");
    xclip_ = which("xclip");
    xsel_ = which("xsel");
}

std::map<std::string, std::string> ClipboardBackend::env() const {
    auto e = detect_display_env();
    if (trim(env_or("DBUS_SESSION_BUS_ADDRESS", "")).empty()) {
        for (const auto& [k, v] : dbus_env())
            if (k == "DBUS_SESSION_BUS_ADDRESS") e[k] = v;
    }
    return e;
}

std::optional<ClipboardSnapshot> ClipboardBackend::snapshot() {
    static const std::vector<std::string> binary_mimes = {"image/png", "image/jpeg", "image/webp",
                                                          "image/bmp", "text/uri-list"};
    constexpr size_t kMaxBinaryClipBytes = 8 * 1024 * 1024;
    auto envd = env();
    if (wl_paste_ && has_nonempty_env(envd, "WAYLAND_DISPLAY")) {
        auto types_proc = run_helper_command({*wl_paste_, "--list-types"}, {}, envd);
        if (types_proc.status == 0) {
            std::string stdout_text(types_proc.out.begin(), types_proc.out.end());
            std::set<std::string> types;
            for (const auto& line : split(stdout_text, '\n')) types.insert(line);
            std::vector<std::string> candidates;
            for (const auto& m : binary_mimes)
                if (types.count(m)) candidates.push_back(m);
            for (const auto& t : types) {
                if (starts_with(t, "image/") &&
                    std::find(candidates.begin(), candidates.end(), t) == candidates.end())
                    candidates.push_back(t);
            }
            for (const auto& mime : candidates) {
                auto raw_proc = run_helper_command({*wl_paste_, "--type", mime}, {}, envd);
                if (raw_proc.status == 0 && !raw_proc.out.empty() && raw_proc.out.size() <= kMaxBinaryClipBytes) {
                    ClipboardSnapshot snap;
                    snap.mime = mime;
                    snap.data = std::move(raw_proc.out);
                    snap.is_text = false;
                    return snap;
                }
                log_warn("Could not snapshot binary clipboard " + mime + "; falling back to text snapshot");
            }
            auto val = run_helper_command({*wl_paste_, "--no-newline"}, {}, envd);
            if (val.status == 0) {
                ClipboardSnapshot snap;
                snap.mime = "text/plain";
                snap.data.assign(val.out.begin(), val.out.end());
                snap.is_text = true;
                return snap;
            }
        }
    }
    if (xclip_ && has_nonempty_env(envd, "DISPLAY")) {
        auto tgt = run_helper_command({*xclip_, "-selection", "clipboard", "-t", "TARGETS", "-o"}, {}, envd);
        if (tgt.status == 0) {
            std::set<std::string> targets;
            for (const auto& line : split(std::string(tgt.out.begin(), tgt.out.end()), '\n'))
                targets.insert(line);
            for (const auto& mime : binary_mimes) {
                if (!targets.count(mime)) continue;
                auto raw_proc =
                    run_helper_command({*xclip_, "-selection", "clipboard", "-t", mime, "-o"}, {}, envd);
                if (raw_proc.status == 0 && !raw_proc.out.empty() && raw_proc.out.size() <= kMaxBinaryClipBytes) {
                    ClipboardSnapshot snap;
                    snap.mime = mime;
                    snap.data = std::move(raw_proc.out);
                    snap.is_text = false;
                    return snap;
                }
                log_warn("Could not snapshot X11 clipboard " + mime + "; falling back to text snapshot");
            }
        }
    }
    if (auto plain = get_text_if_plain()) {
        ClipboardSnapshot snap;
        snap.mime = "text/plain";
        snap.data.assign(plain->begin(), plain->end());
        snap.is_text = true;
        return snap;
    }
    return std::nullopt;
}

bool ClipboardBackend::restore(const std::optional<ClipboardSnapshot>& snap) {
    if (!snap) return false;
    if (snap->is_text || snap->mime == "text/plain") {
        return set_text(std::string(snap->data.begin(), snap->data.end()));
    }
    return set_binary(snap->mime, snap->data);
}

bool ClipboardBackend::set_binary(const std::string& mime, const std::vector<uint8_t>& data) {
    if (data.empty()) return false;
    auto envd = env();
    if (wl_copy_ && has_nonempty_env(envd, "WAYLAND_DISPLAY")) {
        auto r = run_helper_command({*wl_copy_, "--type", mime}, data, envd, 2.0, false);
        if (r.status == 0) return true;
    }
    if (xclip_ && has_nonempty_env(envd, "DISPLAY")) {
        auto r = run_helper_command({*xclip_, "-selection", "clipboard", "-t", mime, "-i"}, data, envd, 2.0,
                                    false);
        if (r.status == 0) return true;
    }
    return false;
}

std::optional<std::string> ClipboardBackend::get_text_if_plain() {
    auto envd = env();
    if (wl_paste_ && has_nonempty_env(envd, "WAYLAND_DISPLAY")) {
        auto types_proc = run_helper_command({*wl_paste_, "--list-types"}, {}, envd);
        if (types_proc.status == 0) {
            std::string stdout_text(types_proc.out.begin(), types_proc.out.end());
            for (const auto& t : split(stdout_text, '\n')) {
                if (starts_with(t, "image/") || t == "text/uri-list") return std::nullopt;
            }
            auto val = run_helper_command({*wl_paste_, "--no-newline"}, {}, envd);
            if (val.status == 0) return std::string(val.out.begin(), val.out.end());
            return std::nullopt;
        }
    }
    if (qdbus_) {
        auto proc = run_helper_command(
            {*qdbus_, "org.kde.klipper", "/klipper", "getClipboardContents"}, {}, dbus_env());
        if (proc.status == 0) {
            std::string text(proc.out.begin(), proc.out.end());
            if (!text.empty() && text.back() == '\n') text.pop_back();
            if (!text.empty()) return text;  // Treat empty clipboard text as unavailable.
        }
    }
    if (xclip_ && has_nonempty_env(envd, "DISPLAY")) {
        auto proc = run_helper_command({*xclip_, "-selection", "clipboard", "-o"}, {}, envd);
        if (proc.status == 0 && !proc.out.empty()) return std::string(proc.out.begin(), proc.out.end());
    }
    if (xsel_ && has_nonempty_env(envd, "DISPLAY")) {
        auto proc = run_helper_command({*xsel_, "--clipboard", "--output"}, {}, envd);
        if (proc.status == 0 && !proc.out.empty()) return std::string(proc.out.begin(), proc.out.end());
    }
    return std::nullopt;
}

bool ClipboardBackend::set_text(const std::string& text) {
    auto envd = env();
    std::vector<uint8_t> bytes(text.begin(), text.end());
    if (wl_copy_ && has_nonempty_env(envd, "WAYLAND_DISPLAY")) {
        auto r = run_helper_command({*wl_copy_, "--"}, bytes, envd, 2.0, false);
        if (r.status == 0) return true;
    }
    if (dbus_send_) {
        auto r = run_helper_command(
            {*dbus_send_, "--session", "--type=method_call", "--print-reply", "--dest=org.kde.klipper",
             "/klipper", "org.kde.klipper.klipper.setClipboardContents", "string:" + text},
            {}, dbus_env(), 2.0, false);
        if (r.status == 0) return true;
    }
    if (qdbus_ && !starts_with(text, "-")) {
        auto r = run_helper_command({*qdbus_, "org.kde.klipper", "/klipper", "setClipboardContents", text}, {},
                                    dbus_env(), 2.0, false);
        if (r.status == 0) return true;
    }
    if (xclip_ && has_nonempty_env(envd, "DISPLAY")) {
        auto r = run_helper_command({*xclip_, "-selection", "clipboard", "-i"}, bytes, envd, 2.0, false);
        if (r.status == 0) return true;
    }
    if (xsel_ && has_nonempty_env(envd, "DISPLAY")) {
        auto r = run_helper_command({*xsel_, "--clipboard", "--input"}, bytes, envd, 2.0, false);
        if (r.status == 0) return true;
    }
    return false;
}

// ---- desktop integration -------------------------------------------------

void notify_desktop(const std::string& title, const std::string& body, bool enabled) {
    if (!enabled) return;
    auto bin = which("notify-send");
    if (!bin) return;
    spawn_detached({*bin, "-a", "Deckvox", "-t", "1600", "-h",
                    "string:x-canonical-private-synchronous:deckvox", "--", title, body},
                   dbus_env());
}

void prepare_chimes(const DaemonConfig& cfg) {
    const int sr = 24000;
    for (bool rising : {true, false}) {
        const fs::path& path = rising ? cfg.chime_on : cfg.chime_off;
        std::vector<float> samples;
        std::vector<double> freqs = rising ? std::vector<double>{740.0, 1046.5}
                                           : std::vector<double>{880.0, 587.3};
        for (double f : freqs) {
            int n = static_cast<int>(sr * 0.055);
            for (int i = 0; i < n; ++i) {
                double t = static_cast<double>(i) / sr;
                double env = std::min(1.0, std::min(t * 100.0, (0.055 - t) * 100.0));
                samples.push_back(static_cast<float>(0.16 * env * std::sin(2.0 * M_PI * f * t)));
            }
        }
        write_pcm16_wav(path, samples.data(), samples.size(), sr);
    }
}

void play_chime(const DaemonConfig& cfg, bool rising) {
    if (!cfg.chimes) return;
    const fs::path& path = rising ? cfg.chime_on : cfg.chime_off;
    std::error_code ec;
    if (!fs::exists(path, ec)) return;
    auto player = which("pw-play");
    if (!player) player = which("aplay");
    if (!player) return;
    spawn_detached({*player, path.string()}, {{"PIPEWIRE_LATENCY", "256/24000"}});
}

std::string iso_time_seconds() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    return buf;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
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
        }
    }
    return out;
}

}  // namespace deckvox
