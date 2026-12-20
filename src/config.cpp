#include "deckvox/config.hpp"

#include "deckvox/common.hpp"
#include "toml.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <set>
#include <sstream>

namespace deckvox {

namespace {

ConfigValue from_toml(const toml::node& node) {
    ConfigValue out;
    if (node.is_table()) {
        out.type = ConfigValue::Type::Table;
        const auto& t = *node.as_table();
        for (const auto& [k, v] : t) {
            out.table[std::string(k.str())] = from_toml(v);
        }
    } else if (node.is_array()) {
        out.type = ConfigValue::Type::Array;
        for (const auto& v : *node.as_array()) out.array.push_back(from_toml(v));
    } else if (node.is_string()) {
        out.type = ConfigValue::Type::String;
        out.s = std::string(node.as_string()->get());
    } else if (node.is_boolean()) {
        out.type = ConfigValue::Type::Bool;
        out.b = node.as_boolean()->get();
    } else if (node.is_integer()) {
        out.type = ConfigValue::Type::Int;
        out.i = node.as_integer()->get();
        out.f = static_cast<double>(out.i);
    } else if (node.is_floating_point()) {
        out.type = ConfigValue::Type::Float;
        out.f = node.as_floating_point()->get();
    } else {
        // Dates/times are represented as strings for diagnostics.
        out.type = ConfigValue::Type::String;
        std::ostringstream ss;
        node.visit([&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, toml::value<std::string>>) ss << n.get();
            else if constexpr (std::is_same_v<T, toml::value<int64_t>>) ss << n.get();
            else if constexpr (std::is_same_v<T, toml::value<double>>) ss << n.get();
            else if constexpr (std::is_same_v<T, toml::value<bool>>) ss << (n.get() ? "true" : "false");
            else ss << "value";
        });
        out.s = ss.str();
    }
    return out;
}

std::string value_repr(const ConfigValue& v) {
    switch (v.type) {
        case ConfigValue::Type::Null: return "None";
        case ConfigValue::Type::Bool: return v.b ? "True" : "False";
        case ConfigValue::Type::Int: return std::to_string(v.i);
        case ConfigValue::Type::Float: {
            std::ostringstream ss;
            ss << v.f;
            return ss.str();
        }
        case ConfigValue::Type::String: return "'" + v.s + "'";
        case ConfigValue::Type::Array: return "[...]";
        case ConfigValue::Type::Table: return "{...}";
    }
    return "None";
}

std::string py_lower_trim(std::string s) {
    s = trim(s);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool is_valid_bool_string(const std::string& raw) {
    std::string v = py_lower_trim(raw);
    return v == "true" || v == "false" || v == "1" || v == "0" ||
           v == "yes" || v == "no" || v == "on" || v == "off";
}

bool parse_bool_string(const std::string& raw) {
    std::string v = py_lower_trim(raw);
    return !(v == "0" || v == "false" || v == "no" || v == "off" || v.empty());
}

bool parse_double_string(const std::string& raw, double* out) {
    std::string s = trim(raw);
    if (s.empty()) return false;
    // Accept decimal/exponent syntax including inf/nan, which the caller then
    // rejects as non-finite.
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !end) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return false;
    *out = v;
    return true;
}

bool parse_int_string(const std::string& raw, int64_t* out) {
    std::string s = trim(raw);
    if (s.empty()) return false;
    bool is_float_syntax = s.find_first_of(".eE") != std::string::npos;
    if (!is_float_syntax) {
        char* end = nullptr;
        errno = 0;
        long long v = std::strtoll(s.c_str(), &end, 10);
        if (end == s.c_str() || !end || errno == ERANGE) return false;
        while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
        if (*end != '\0') return false;
        *out = static_cast<int64_t>(v);
        return true;
    }
    // Decimal/exponent syntax: runtime coercion uses int(float(raw)).
    char* end = nullptr;
    errno = 0;
    double d = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !end || errno == ERANGE) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0' || !std::isfinite(d) || d < -9.22e18 || d > 9.22e18) return false;
    *out = static_cast<int64_t>(d);
    return true;
}

const std::set<std::string>& known_server_keys() {
    static const std::set<std::string> keys = {
        "host", "port", "api_token", "models_dir", "asr_model", "enable_asr",
        "max_upload_mb", "max_audio_seconds", "ffmpeg_timeout", "lazy_load",
        "idle_unload_seconds", "game_auto_unload", "game_unload_grace_seconds",
        "num_threads", "hotwords", "language",
    };
    return keys;
}

const std::set<std::string>& known_dictation_keys() {
    static const std::set<std::string> keys = {
        "button", "cancel_button", "preload_button", "mode", "hybrid_hold_seconds",
        "haptics", "live_preview", "hud", "hud_position", "hud_idle_close_seconds",
        "hud_commit_hold_seconds", "warm_mic", "idle_mic_close_seconds",
        "auto_stop_silence_seconds", "dead_mic_warn_seconds", "min_silence",
        "min_speech", "vad_threshold", "min_segment_sec", "preroll_frames",
        "segment_pad_ms", "language", "stitch_segments", "stitch_merge_wait_seconds",
        "stitch_short_command_max_seconds", "stitch_short_merge_wait_seconds",
        "stitch_max_gap_seconds", "stitch_max_duration_seconds", "stitch_punctuation",
        "stitch_sentence_pause_seconds", "stitch_lowercase_continuation", "history_size",
        "restore_clipboard", "paste_shortcut", "chinese_variant", "debug_dump_dir",
        "server_url", "vad_model", "preview_model", "preview_threads", "paste_with_shift",
        "chimes", "notify", "voice_commands", "log_transcripts", "speaker_model",
        "voice_profile", "voice_profile_threshold",
    };
    return keys;
}

void check_bool(const std::string& section, const ConfigTable& data, const std::string& key,
                std::vector<ConfigIssue>& issues) {
    auto it = data.find(key);
    if (it == data.end()) return;
    auto t = it->second.type;
    if (t == ConfigValue::Type::Bool || t == ConfigValue::Type::Int) return;
    if (t == ConfigValue::Type::String && is_valid_bool_string(it->second.s)) return;
    issues.push_back({"error", section, key, "expected a boolean, got " + value_repr(it->second)});
}

void check_number(const std::string& section, const ConfigTable& data, const std::string& key,
                  std::vector<ConfigIssue>& issues, bool integer = false,
                  std::optional<double> minimum = std::nullopt,
                  std::optional<double> maximum = std::nullopt) {
    auto it = data.find(key);
    if (it == data.end()) return;
    const auto& raw = it->second;
    if (raw.type == ConfigValue::Type::Bool) {
        issues.push_back({"error", section, key, "expected a number, got a boolean"});
        return;
    }
    double value = 0.0;
    bool ok = false;
    if (raw.type == ConfigValue::Type::Int) {
        value = static_cast<double>(raw.i);
        ok = true;
    } else if (raw.type == ConfigValue::Type::Float) {
        value = raw.f;
        ok = true;
    } else if (raw.type == ConfigValue::Type::String) {
        ok = parse_double_string(raw.s, &value);
    }
    if (!ok) {
        issues.push_back({"error", section, key,
                          std::string("expected ") + (integer ? "an integer" : "a number") +
                              ", got " + value_repr(raw)});
        return;
    }
    if (!std::isfinite(value)) {
        issues.push_back({"error", section, key, "must be finite"});
        return;
    }
    if (integer && std::floor(value) != value) {
        issues.push_back({"error", section, key,
                          "expected an integer, got " + value_repr(raw)});
        return;
    }
    if (minimum && value < *minimum) {
        std::ostringstream ss;
        ss << "must be >= " << *minimum << " (got " << value_repr(raw) << ")";
        issues.push_back({"error", section, key, ss.str()});
    }
    if (maximum && value > *maximum) {
        std::ostringstream ss;
        ss << "must be <= " << *maximum << " (got " << value_repr(raw) << ")";
        issues.push_back({"error", section, key, ss.str()});
    }
}

void check_str_choice(const std::string& section, const ConfigTable& data, const std::string& key,
                      const std::vector<std::string>& choices, std::vector<ConfigIssue>& issues) {
    auto it = data.find(key);
    if (it == data.end()) return;
    if (it->second.type != ConfigValue::Type::String) {
        issues.push_back({"error", section, key, "expected a string, got " + value_repr(it->second)});
        return;
    }
    std::string v = py_lower_trim(it->second.s);
    for (const auto& c : choices) {
        if (v == py_lower_trim(c)) return;
    }
    issues.push_back({"error", section, key,
                      "must be one of " + join(choices, ", ") + " (got '" + it->second.s + "')"});
}

void check_str(const std::string& section, const ConfigTable& data, const std::string& key,
               std::vector<ConfigIssue>& issues) {
    auto it = data.find(key);
    if (it != data.end() && it->second.type != ConfigValue::Type::String) {
        issues.push_back({"error", section, key, "expected a string, got " + value_repr(it->second)});
    }
}

}  // namespace

std::string ConfigIssue::format() const {
    std::string where = key.empty() ? "[" + section + "]" : "[" + section + "] " + key;
    std::string lvl = upper(level);
    if (lvl.size() < 7) lvl.append(7 - lvl.size(), ' ');
    return lvl + " " + where + ": " + message;
}

ParsedToml parse_toml_string(std::string_view text) {
    ParsedToml out;
    out.present = true;
    try {
        toml::table tbl = toml::parse(std::string(text));
        out.data = from_toml(tbl).table;
        out.ok = true;
    } catch (const toml::parse_error& e) {
        out.ok = false;
        out.error = std::string(e.description());
    } catch (const std::exception& e) {
        out.ok = false;
        out.error = e.what();
    }
    return out;
}

ParsedToml parse_toml_file(const fs::path& path) {
    ParsedToml out;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        out.present = false;
        out.ok = true;
        return out;
    }
    out.present = true;
    auto raw = read_file(path);
    if (!raw) {
        out.ok = false;
        out.error = "cannot read " + path.string();
        return out;
    }
    return parse_toml_string(*raw);
}

std::string cfg_str(const ConfigTable& cfg, const std::string& env_key,
                    const std::string& toml_key, const std::string& def) {
    if (auto ev = env_value(env_key)) {
        std::string v = trim(*ev);
        return v.empty() ? def : v;
    }
    auto it = cfg.find(toml_key);
    if (it == cfg.end()) return def;
    const auto& val = it->second;
    std::string text;
    switch (val.type) {
        case ConfigValue::Type::String: text = val.s; break;
        case ConfigValue::Type::Bool: text = val.b ? "True" : "False"; break;
        case ConfigValue::Type::Int: text = std::to_string(val.i); break;
        case ConfigValue::Type::Float: {
            std::ostringstream ss;
            ss << val.f;
            text = ss.str();
            break;
        }
        default: text = "";
            break;
    }
    text = trim(text);
    if (!text.empty() || def.empty()) return text;
    return def;
}

bool cfg_bool(const ConfigTable& cfg, const std::string& env_key,
              const std::string& toml_key, bool def) {
    if (auto ev = env_value(env_key)) {
        if (trim(*ev).empty()) return def;
        return parse_bool_string(*ev);
    }
    auto it = cfg.find(toml_key);
    if (it == cfg.end()) return def;
    const auto& val = it->second;
    if (val.type == ConfigValue::Type::Bool) return val.b;
    if (val.type == ConfigValue::Type::String) return parse_bool_string(val.s);
    if (val.type == ConfigValue::Type::Int) return val.i != 0;
    return def;
}

double cfg_float(const ConfigTable& cfg, const std::string& env_key,
                 const std::string& toml_key, double def) {
    const ConfigValue* raw = nullptr;
    if (auto ev = env_value(env_key)) {
        ConfigValue tmp;
        tmp.type = ConfigValue::Type::String;
        tmp.s = *ev;
        raw = &tmp;
        // Parse immediately to avoid dangling pointer.
        double v = 0.0;
        if (!parse_double_string(tmp.s, &v) || !std::isfinite(v)) {
            log_warn("Invalid numeric value for " + env_key + "='" + trim(tmp.s) +
                     "'; using default " + std::to_string(def));
            return def;
        }
        return v;
    }
    auto it = cfg.find(toml_key);
    if (it == cfg.end()) return def;
    raw = &it->second;
    if (raw->type == ConfigValue::Type::Bool) return def;
    double v = 0.0;
    bool ok = false;
    if (raw->type == ConfigValue::Type::Int) { v = static_cast<double>(raw->i); ok = true; }
    else if (raw->type == ConfigValue::Type::Float) { v = raw->f; ok = true; }
    else if (raw->type == ConfigValue::Type::String) { ok = parse_double_string(raw->s, &v); }
    if (!ok) {
        log_warn("Invalid numeric value for " + toml_key + "=" + value_repr(*raw) +
                 "; using default " + std::to_string(def));
        return def;
    }
    if (!std::isfinite(v)) {
        log_warn("Non-finite numeric value for " + toml_key + "=" + value_repr(*raw) +
                 "; using default " + std::to_string(def));
        return def;
    }
    return v;
}

int64_t cfg_int(const ConfigTable& cfg, const std::string& env_key,
                const std::string& toml_key, int64_t def) {
    if (auto ev = env_value(env_key)) {
        int64_t v = 0;
        if (!parse_int_string(*ev, &v)) {
            log_warn("Invalid integer value for " + env_key + "='" + trim(*ev) +
                     "'; using default " + std::to_string(def));
            return def;
        }
        return v;
    }
    auto it = cfg.find(toml_key);
    if (it == cfg.end()) return def;
    const auto& raw = it->second;
    if (raw.type == ConfigValue::Type::Bool) return def;
    int64_t v = 0;
    bool ok = false;
    if (raw.type == ConfigValue::Type::Int) { v = raw.i; ok = true; }
    else if (raw.type == ConfigValue::Type::Float) {
        if (std::isfinite(raw.f) && raw.f >= -9.22e18 && raw.f <= 9.22e18) {
            v = static_cast<int64_t>(raw.f);
            ok = true;
        }
    } else if (raw.type == ConfigValue::Type::String) {
        ok = parse_int_string(raw.s, &v);
    }
    if (!ok) {
        log_warn("Invalid integer value for " + toml_key + "=" + value_repr(raw) +
                 "; using default " + std::to_string(def));
        return def;
    }
    return v;
}

const ConfigTable* section_dict(const ConfigTable& data, const std::string& name) {
    auto it = data.find(name);
    if (it != data.end() && it->second.is_table()) return &it->second.table;
    static const ConfigTable empty;
    return &empty;
}

const std::vector<std::string>& valid_buttons() {
    static const std::vector<std::string> v = {
        "L4", "L5", "R4", "R5", "L1", "R1", "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT",
        "DPAD_RIGHT", "NONE"};
    return v;
}
const std::vector<std::string>& valid_modes() {
    static const std::vector<std::string> v = {"hybrid", "toggle", "hold"};
    return v;
}
const std::vector<std::string>& valid_paste_shortcuts() {
    static const std::vector<std::string> v = {"auto", "ctrl_v", "ctrl_shift_v"};
    return v;
}
const std::vector<std::string>& valid_chinese_variants() {
    static const std::vector<std::string> v = {"none", "s2t", "s2tw", "s2twp", "s2hk", "t2s"};
    return v;
}
const std::vector<std::string>& valid_hud_positions() {
    static const std::vector<std::string> v = {"top", "bottom"};
    return v;
}

std::vector<ConfigIssue> validate_config_data(const ConfigTable& data) {
    std::vector<ConfigIssue> issues;
    for (const char* known : {"server", "dictation", "vocabulary"}) {
        auto it = data.find(known);
        if (it != data.end() && !it->second.is_table()) {
            issues.push_back({"error", known, "", "must be a table"});
        }
    }
    for (const auto& [name, val] : data) {
        if (name != "server" && name != "dictation" && name != "vocabulary") {
            issues.push_back({"warning", name, "", "unknown config section (ignored)"});
        }
    }

    const ConfigTable* server = section_dict(data, "server");
    for (const auto& [key, _] : *server) {
        if (!known_server_keys().count(key)) {
            issues.push_back({"warning", "server", key, "unknown key (ignored; check spelling)"});
        }
    }
    check_str("server", *server, "host", issues);
    check_str("server", *server, "api_token", issues);
    check_str("server", *server, "models_dir", issues);
    check_str("server", *server, "asr_model", issues);
    check_str("server", *server, "hotwords", issues);
    check_str("server", *server, "language", issues);
    check_number("server", *server, "port", issues, true, 1, 65535);
    check_number("server", *server, "max_upload_mb", issues, false, 0.1, 1024.0);
    check_number("server", *server, "max_audio_seconds", issues, false, 1, 86400.0);
    check_number("server", *server, "ffmpeg_timeout", issues, false, 1);
    check_number("server", *server, "idle_unload_seconds", issues, false, 0);
    check_number("server", *server, "game_unload_grace_seconds", issues, false, 0);
    check_number("server", *server, "num_threads", issues, true, 1);
    for (const char* key : {"enable_asr", "lazy_load", "game_auto_unload"}) {
        check_bool("server", *server, key, issues);
    }

    const ConfigTable* dictation = section_dict(data, "dictation");
    for (const auto& [key, _] : *dictation) {
        if (!known_dictation_keys().count(key)) {
            issues.push_back({"warning", "dictation", key, "unknown key (ignored; check spelling)"});
        }
    }
    for (const char* key : {"language", "debug_dump_dir", "server_url", "vad_model", "preview_model",
                            "speaker_model", "voice_profile"}) {
        check_str("dictation", *dictation, key, issues);
    }
    check_str_choice("dictation", *dictation, "button", valid_buttons(), issues);
    check_str_choice("dictation", *dictation, "cancel_button", valid_buttons(), issues);
    check_str_choice("dictation", *dictation, "preload_button", valid_buttons(), issues);
    check_str_choice("dictation", *dictation, "mode", valid_modes(), issues);
    check_str_choice("dictation", *dictation, "paste_shortcut", valid_paste_shortcuts(), issues);
    check_str_choice("dictation", *dictation, "chinese_variant", valid_chinese_variants(), issues);
    check_str_choice("dictation", *dictation, "hud_position", valid_hud_positions(), issues);
    for (const char* key : {"hybrid_hold_seconds", "hud_idle_close_seconds", "hud_commit_hold_seconds",
                            "idle_mic_close_seconds", "auto_stop_silence_seconds", "dead_mic_warn_seconds",
                            "min_silence", "min_speech", "min_segment_sec", "stitch_merge_wait_seconds",
                            "stitch_short_command_max_seconds", "stitch_short_merge_wait_seconds",
                            "stitch_max_gap_seconds", "stitch_sentence_pause_seconds"}) {
        check_number("dictation", *dictation, key, issues, false, 0);
    }
    check_number("dictation", *dictation, "stitch_max_duration_seconds", issues, false, 1);
    check_number("dictation", *dictation, "vad_threshold", issues, false, 0, 1);
    check_number("dictation", *dictation, "preroll_frames", issues, true, 1);
    check_number("dictation", *dictation, "segment_pad_ms", issues, true, 0);
    check_number("dictation", *dictation, "history_size", issues, true, 1);
    check_number("dictation", *dictation, "preview_threads", issues, true, 1);
    check_number("dictation", *dictation, "voice_profile_threshold", issues, false, 0, 1);
    for (const char* key : {"haptics", "live_preview", "hud", "warm_mic", "stitch_segments",
                            "stitch_punctuation", "stitch_lowercase_continuation", "restore_clipboard",
                            "paste_with_shift", "chimes", "notify", "voice_commands", "log_transcripts"}) {
        check_bool("dictation", *dictation, key, issues);
    }

    const ConfigTable* vocab = section_dict(data, "vocabulary");
    for (const auto& [key, value] : *vocab) {
        if (trim(key).empty()) {
            issues.push_back({"error", "vocabulary", key, "alias key must be a non-empty string"});
        } else if (value.type != ConfigValue::Type::String) {
            issues.push_back({"error", "vocabulary", key,
                              "alias value must be a string, got " + value_repr(value)});
        }
    }
    return issues;
}

std::vector<ConfigIssue> validate_config_file(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return {};
    auto parsed = parse_toml_file(path);
    if (!parsed.ok) {
        return {{"error", "", "", "invalid TOML in " + path.string() + ": " + parsed.error}};
    }
    return validate_config_data(parsed.data);
}

}  // namespace deckvox
