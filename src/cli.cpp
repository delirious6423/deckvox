#include "deckvox/cli.hpp"

#include "deckvox/common.hpp"
#include "deckvox/config.hpp"
#include "deckvox/daemon_helpers.hpp"
#include "deckvox/engine.hpp"
#include "deckvox/speaker_profile.hpp"

#include "httplib.h"
#include "json.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace deckvox {
namespace {

using json = nlohmann::json;

// ---- URL / HTTP helpers ---------------------------------------------------

struct BaseUrl {
    std::string scheme;
    std::string host;
    int port = 80;
    std::string prefix;
};

bool parse_base_url(const std::string& raw, BaseUrl* out, std::string* error) {
    std::string url = trim(raw);
    while (url.size() > 1 && url.back() == '/') url.pop_back();
    if (url.empty()) {
        if (error) *error = "empty URL";
        return false;
    }
    size_t sep = url.find("://");
    if (sep == std::string::npos) {
        if (error) *error = "missing scheme (expected http://host:port)";
        return false;
    }
    std::string scheme = lower(url.substr(0, sep));
    if (scheme != "http" && scheme != "https") {
        if (error) *error = "unsupported URL scheme '" + scheme + "'";
        return false;
    }
    if (scheme == "https") {
        if (error) *error = "https is not supported by this build (use an http:// loopback URL)";
        return false;
    }
    std::string rest = url.substr(sep + 3);
    if (rest.empty()) {
        if (error) *error = "missing host";
        return false;
    }
    for (char c : rest) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (error) *error = "URL contains whitespace";
            return false;
        }
    }
    std::string hostport = rest;
    std::string prefix;
    size_t slash = rest.find('/');
    if (slash != std::string::npos) {
        hostport = rest.substr(0, slash);
        prefix = rest.substr(slash);
        while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
    }
    if (hostport.empty()) {
        if (error) *error = "missing host";
        return false;
    }
    std::string host;
    std::string port_str;
    if (hostport.front() == '[') {
        size_t close = hostport.find(']');
        if (close == std::string::npos) {
            if (error) *error = "unterminated IPv6 bracket";
            return false;
        }
        host = hostport.substr(1, close - 1);
        if (host.empty()) {
            if (error) *error = "empty IPv6 host";
            return false;
        }
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':') {
                if (error) *error = "unexpected characters after IPv6 host";
                return false;
            }
            port_str = hostport.substr(close + 2);
        }
    } else {
        size_t colon = hostport.rfind(':');
        if (colon != std::string::npos) {
            if (hostport.find(':') != colon) {
                if (error) *error = "malformed host (bracket IPv6 addresses with [])";
                return false;
            }
            host = hostport.substr(0, colon);
            port_str = hostport.substr(colon + 1);
        } else {
            host = hostport;
        }
    }
    if (host.empty()) {
        if (error) *error = "missing host";
        return false;
    }
    int port = 80;
    if (!port_str.empty()) {
        for (char c : port_str) {
            if (c < '0' || c > '9') {
                if (error) *error = "invalid port '" + port_str + "'";
                return false;
            }
        }
        if (port_str.size() > 5) {
            if (error) *error = "invalid port '" + port_str + "'";
            return false;
        }
        port = std::atoi(port_str.c_str());
        if (port < 1 || port > 65535) {
            if (error) *error = "invalid port '" + port_str + "'";
            return false;
        }
    }
    if (out) {
        out->scheme = scheme;
        out->host = host;
        out->port = port;
        out->prefix = prefix;
    }
    return true;
}

enum class HttpError { None, Connect, Timeout, Other };

struct HttpResult {
    bool ok = false;
    int status = 0;
    std::string body;
    HttpError error = HttpError::None;
    std::string message;
};

std::string auth_header_value() {
    if (auto ev = env_value("VOICE_API_TOKEN")) {
        std::string token = trim(*ev);
        return token.empty() ? "" : ("Bearer " + token);
    }
    ParsedToml parsed = parse_toml_file(config_path());
    if (!parsed.ok) return "";
    const ConfigTable* server_cfg = section_dict(parsed.data, "server");
    std::string token = trim(cfg_str(*server_cfg, "VOICE_API_TOKEN", "api_token", ""));
    return token.empty() ? "" : ("Bearer " + token);
}

HttpResult http_request(const std::string& base_url, const std::string& method, const std::string& path,
                        double timeout_sec, const std::string& content_type = "",
                        const std::string& body = "", bool multipart = false,
                        const httplib::MultipartFormDataItems& items = {}) {
    HttpResult out;
    BaseUrl base;
    std::string parse_err;
    if (!parse_base_url(base_url, &base, &parse_err)) {
        out.error = HttpError::Other;
        out.message = parse_err;
        return out;
    }
    httplib::Client cli(base.host, base.port);
    cli.set_connection_timeout(static_cast<time_t>(std::min(10.0, std::max(1.0, timeout_sec))), 0);
    cli.set_read_timeout(static_cast<time_t>(std::max(1.0, timeout_sec)), 0);
    cli.set_write_timeout(static_cast<time_t>(std::max(1.0, timeout_sec)), 0);
    cli.set_follow_location(false);
    cli.set_keep_alive(false);
    httplib::Headers headers;
    std::string auth = auth_header_value();
    if (!auth.empty()) headers.emplace("Authorization", auth);
    std::string full_path = base.prefix + path;
    httplib::Result res(nullptr, httplib::Error::Unknown);
    if (method == "GET") {
        res = cli.Get(full_path, headers);
    } else if (multipart) {
        res = cli.Post(full_path, headers, items);
    } else if (!content_type.empty()) {
        res = cli.Post(full_path, headers, body, content_type);
    } else {
        res = cli.Post(full_path, headers);
    }
    if (!res) {
        std::string err_str = httplib::to_string(res.error());
        if (res.error() == httplib::Error::ConnectionTimeout) {
            out.error = HttpError::Timeout;
            out.message = err_str;
        } else if (res.error() == httplib::Error::Read || res.error() == httplib::Error::Write) {
            out.error = HttpError::Other;
            out.message = "HTTP request failed during I/O (" + err_str + ")";
        } else {
            out.error = HttpError::Connect;
            out.message = err_str;
        }
        return out;
    }
    out.status = res->status;
    out.body = res->body;
    out.ok = res->status >= 200 && res->status < 300;
    if (!out.ok) {
        out.error = HttpError::Other;
        out.message = "Server returned HTTP " + std::to_string(res->status) + ": " + res->body;
    }
    return out;
}

std::string default_server_url() {
    std::string u = trim(env_or("VOICE_SERVER_URL", ""));
    return u.empty() ? "http://127.0.0.1:8765" : u;
}

bool valid_utf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        size_t n = 0;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1Fu;
            n = 2;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0Fu;
            n = 3;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07u;
            n = 4;
        } else {
            return false;
        }
        if (i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (n == 2 && cp < 0x80) return false;
        if (n == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return false;
        if (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += n;
    }
    return true;
}

std::string make_token_hex(size_t bytes) {
    std::random_device rd;
    std::mt19937_64 gen(rd() ^ static_cast<uint64_t>(getpid()));
    std::ostringstream ss;
    for (size_t i = 0; i < bytes; ++i) {
        ss << std::hex << std::setw(2) << std::setfill('0') << (gen() & 0xFF);
    }
    return ss.str();
}

// ---- daemon IPC -----------------------------------------------------------

fs::path cli_runtime_dir() {
    std::string xdg = trim(env_or("XDG_RUNTIME_DIR", ""));
    if (xdg.empty()) xdg = "/run/user/" + std::to_string(getuid());
    return fs::path(xdg) / "deckvox";
}

bool pid_looks_like_daemon_impl(int pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    if (!in) return false;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < data.size()) {
        size_t end = data.find('\0', start);
        if (end == std::string::npos) end = data.size();
        if (end > start) parts.push_back(data.substr(start, end - start));
        start = end + 1;
    }
    if (parts.empty()) return false;
    auto base = [](const std::string& p) {
        size_t slash = p.rfind('/');
        return slash == std::string::npos ? p : p.substr(slash + 1);
    };
    std::string b0 = base(parts[0]);
    if (b0 == "deckvox-daemon" || b0 == "dictation_daemon.py") {
        return true;
    }
    if (parts.size() >= 2) {
        std::string b1 = base(parts[1]);
        bool py = b0.rfind("python", 0) == 0;
        if (py) {
            for (size_t i = 6; i < b0.size(); ++i) {
                if (!((b0[i] >= '0' && b0[i] <= '9') || b0[i] == '.')) {
                    py = false;
                    break;
                }
            }
        }
        if (py && b1 == "dictation_daemon.py") return true;
    }
    return false;
}

bool send_daemon_signal(const std::string& sig_name, int sig_num) {
    if (auto systemctl = which("systemctl")) {
        int rc = run_command({*systemctl, "--user", "is-active", "--quiet", "deckvox-daemon.service"},
                             nullptr, nullptr, 5.0);
        if (rc == 0) {
            int krc = run_command(
                {*systemctl, "--user", "kill", "--kill-who=main", "-s", sig_name,
                 "deckvox-daemon.service"},
                nullptr, nullptr, 5.0);
            if (krc == 0) return true;
        }
    }
    fs::path pid_file = cli_runtime_dir() / "dictation.pid";
    std::error_code ec;
    if (!fs::is_regular_file(pid_file, ec)) return false;
    std::ifstream in(pid_file, std::ios::binary);
    if (!in) return false;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string s = trim(content);
    if (s.empty() || s.size() > 10) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    long long pid = std::atoll(s.c_str());
    if (pid < 2 || pid > 4194304) return false;
    if (!pid_looks_like_daemon_impl(static_cast<int>(pid))) return false;
    if (kill(static_cast<pid_t>(pid), sig_num) != 0) return false;
    return true;
}

bool send_daemon_action(const std::string& action) {
    fs::path rt = cli_runtime_dir();
    std::error_code ec;
    fs::create_directories(rt, ec);
    if (ec) return false;
    chmod(rt.c_str(), 0700);
    long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
    std::string token = make_token_hex(4);
    fs::path cmd_file = rt / ("cli_command." + std::to_string(ns) + "." + std::to_string(getpid()) + "." + token);
    fs::path tmp_file = rt / (".cli_tmp." + std::to_string(getpid()) + "." + make_token_hex(4));
    {
        std::ofstream out(tmp_file, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << action << "\n";
        if (!out) {
            out.close();
            fs::remove(tmp_file, ec);
            return false;
        }
    }
    chmod(tmp_file.c_str(), 0600);
    fs::rename(tmp_file, cmd_file, ec);
    if (ec) {
        fs::remove(tmp_file, ec);
        return false;
    }
    bool sent = false;
#ifdef SIGURG
    sent = send_daemon_signal("SIGURG", SIGURG);
#else
    sent = send_daemon_signal("SIGUSR1", SIGUSR1);
#endif
    if (!sent) {
        std::error_code ec2;
        fs::remove(cmd_file, ec2);
    }
    return sent;
}

// ---- HTTP commands --------------------------------------------------------

int report_http_error(const HttpResult& r, const std::string& url) {
    if (r.error == HttpError::Connect) {
        std::cerr << "Could not connect to voice server at " << url;
        if (!r.message.empty()) std::cerr << " (" << r.message << ")";
        std::cerr << ". Start it with: systemctl --user start deckvox-server.service\n";
    } else if (r.error == HttpError::Timeout) {
        std::cerr << "Request to voice server at " << url << " timed out";
        if (!r.message.empty()) std::cerr << " (" << r.message << ")";
        std::cerr << ".\n";
    } else {
        std::cerr << (r.message.empty() ? ("HTTP request to " + url + " failed.") : r.message) << "\n";
    }
    return 1;
}

bool parse_json_or_error(const std::string& body, json* out, const std::string& url) {
    (void)url;
    try {
        *out = json::parse(body);
        return true;
    } catch (const std::exception& e) {
        std::cerr << "Server returned an invalid response: " << e.what() << "\n";
        return false;
    }
}

int cmd_health(const std::string& url) {
    HttpResult r = http_request(url, "GET", "/health", 30.0);
    if (!r.ok) return report_http_error(r, url);
    json j;
    if (!parse_json_or_error(r.body, &j, url)) return 1;
    std::cout << j.dump() << "\n";
    return 0;
}

int cmd_load(const std::string& url) {
    HttpResult r = http_request(url, "POST", "/v1/models/load", 120.0);
    if (!r.ok) return report_http_error(r, url);
    json j;
    if (!parse_json_or_error(r.body, &j, url)) return 1;
    std::cout << j.dump() << "\n";
    return 0;
}

int cmd_unload(const std::string& url) {
    HttpResult r = http_request(url, "POST", "/v1/models/unload", 30.0);
    if (!r.ok) return report_http_error(r, url);
    json j;
    if (!parse_json_or_error(r.body, &j, url)) return 1;
    std::cout << j.dump() << "\n";
    return 0;
}

int cmd_toggle() {
    if (send_daemon_signal("SIGUSR1", SIGUSR1)) {
        std::cout << "Toggled deckvox-daemon.service\n";
        return 0;
    }
    std::cerr << "Deckvox daemon is not running. "
                 "Start it with: systemctl --user start deckvox-daemon.service\n";
    return 1;
}

int cmd_cancel() {
    if (send_daemon_action("cancel")) {
        std::cout << "Cancelled active dictation\n";
        return 0;
    }
    std::cerr << "Deckvox daemon is not running.\n";
    return 1;
}

int cmd_paste_last() {
    if (send_daemon_action("paste_last")) {
        std::cout << "Re-pasted last transcript via Deckvox daemon\n";
        return 0;
    }
    std::error_code ec;
    fs::path last_file = cli_runtime_dir() / "last_transcript.txt";
    if (fs::is_regular_file(last_file, ec)) {
        if (auto text = read_file(last_file)) {
            if (valid_utf8(*text)) {
                std::cout << *text << "\n";
                return 0;
            }
        }
    }
    std::cerr << "No recent transcript available (and Deckvox daemon is not running).\n";
    return 1;
}

int cmd_history(bool json_mode) {
    std::error_code ec;
    fs::path hist_file = cli_runtime_dir() / "history.json";
    if (!fs::is_regular_file(hist_file, ec)) {
        std::cout << "[]\n";
        return 0;
    }
    std::ifstream in(hist_file, std::ios::binary);
    if (!in) {
        std::cerr << "History file is corrupt or unreadable.\n";
        return 1;
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!valid_utf8(raw)) {
        std::cerr << "History file is corrupt or unreadable.\n";
        return 1;
    }
    if (json_mode) {
        std::cout << raw;
        if (raw.empty() || raw.back() != '\n') std::cout << "\n";
        return 0;
    }
    json parsed;
    try {
        parsed = json::parse(raw);
    } catch (const std::exception&) {
        std::cerr << "History file is corrupt (invalid JSON).\n";
        return 1;
    }
    if (!parsed.is_array()) {
        std::cerr << "History file is corrupt (expected a JSON array).\n";
        return 1;
    }
    int idx = 0;
    for (const auto& entry : parsed) {
        ++idx;
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%2d. ", idx);
        if (entry.is_object()) {
            std::string ts = entry.contains("ts") && entry["ts"].is_string() ? entry["ts"].get<std::string>() : "";
            std::string text =
                entry.contains("text") && entry["text"].is_string() ? entry["text"].get<std::string>() : "";
            std::cout << buf << "[" << ts << "] " << text << "\n";
        } else {
            std::cout << buf << entry.dump() << "\n";
        }
    }
    return 0;
}

std::string mime_for_path(const fs::path& p) {
    std::string ext = lower(p.extension().string());
    if (ext == ".wav") return "audio/wav";
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".flac") return "audio/flac";
    if (ext == ".ogg" || ext == ".oga") return "audio/ogg";
    if (ext == ".m4a" || ext == ".mp4") return "audio/mp4";
    if (ext == ".webm") return "audio/webm";
    return "application/octet-stream";
}

std::string read_file_bytes(const fs::path& p, bool* ok) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        *ok = false;
        return "";
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    *ok = static_cast<bool>(in) || in.eof();
    return data;
}

int cmd_transcribe(const std::string& url, const std::string& audio_path) {
    fs::path path(audio_path);
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        std::cerr << "Audio file not found: " << path.string() << "\n";
        return 1;
    }
    bool ok = false;
    std::string bytes = read_file_bytes(path, &ok);
    if (!ok) {
        std::cerr << "Cannot read audio file " << path.string() << ": " << std::strerror(errno) << "\n";
        return 1;
    }
    httplib::MultipartFormDataItems items;
    httplib::MultipartFormData file_part;
    file_part.name = "file";
    file_part.filename = path.filename().string();
    file_part.content = bytes;
    file_part.content_type = mime_for_path(path);
    items.push_back(file_part);
    std::string lang = trim(env_or("VOICE_LANGUAGE", ""));
    if (!lang.empty()) {
        httplib::MultipartFormData lp;
        lp.name = "language";
        lp.content = lang;
        items.push_back(lp);
    }
    HttpResult r = http_request(url, "POST", "/v1/audio/transcriptions", 120.0, "", "", true, items);
    if (!r.ok) return report_http_error(r, url);
    json data;
    if (!parse_json_or_error(r.body, &data, url)) return 1;
    if (!data.is_object()) {
        std::cerr << "Server returned an unexpected transcription response.\n";
        return 1;
    }
    auto field = [&](const char* k) -> std::string {
        if (!data.contains(k)) return "?";
        const auto& v = data[k];
        if (v.is_string()) return v.get<std::string>();
        if (v.is_number()) return v.dump();
        if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
        return "?";
    };
    std::cout << "Transcript: " << (data.contains("text") && data["text"].is_string()
                                        ? data["text"].get<std::string>()
                                        : "")
              << "\n";
    std::cout << "Stats: audio=" << field("audio_seconds") << "s | latency=" << field("latency_ms")
              << "ms | RTF=" << field("rtf") << "\n";
    return 0;
}

std::string make_silence_wav_bytes() {
    const int sr = 16000;
    const int n = 16000;
    std::vector<uint8_t> b;
    auto u16 = [&](uint16_t v) {
        b.push_back(v & 0xFF);
        b.push_back((v >> 8) & 0xFF);
    };
    auto u32 = [&](uint32_t v) {
        b.push_back(v & 0xFF);
        b.push_back((v >> 8) & 0xFF);
        b.push_back((v >> 16) & 0xFF);
        b.push_back((v >> 24) & 0xFF);
    };
    uint32_t data_bytes = static_cast<uint32_t>(n * 2);
    b.insert(b.end(), {'R', 'I', 'F', 'F'});
    u32(36 + data_bytes);
    b.insert(b.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    u32(16);
    u16(1);
    u16(1);
    u32(sr);
    u32(sr * 2);
    u16(2);
    u16(16);
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    u32(data_bytes);
    b.resize(b.size() + data_bytes, 0);
    return std::string(b.begin(), b.end());
}

int cmd_selftest(const std::string& url) {
    HttpResult h = http_request(url, "GET", "/health", 30.0);
    if (!h.ok) return report_http_error(h, url);
    {
        json j;
        if (!parse_json_or_error(h.body, &j, url)) return 1;
        std::cout << "Health (before): " << j.dump() << "\n";
    }
    bool asr_failed = false;
    int rc = 0;
    try {
        HttpResult load = http_request(url, "POST", "/v1/models/load", 120.0);
        if (!load.ok) {
            report_http_error(load, url);
            asr_failed = true;
            rc = 1;
            throw std::runtime_error("load failed");
        }
        json lj;
        if (!parse_json_or_error(load.body, &lj, url)) {
            asr_failed = true;
            rc = 1;
            throw std::runtime_error("bad load json");
        }
        std::cout << "Hot-load       : " << lj.dump() << "\n";
        httplib::MultipartFormDataItems items;
        httplib::MultipartFormData fp;
        fp.name = "file";
        fp.filename = "silence.wav";
        fp.content = make_silence_wav_bytes();
        fp.content_type = "audio/wav";
        items.push_back(fp);
        HttpResult asr = http_request(url, "POST", "/v1/audio/transcriptions", 120.0, "", "", true, items);
        if (!asr.ok) {
            asr_failed = true;
            rc = report_http_error(asr, url);
            throw std::runtime_error("asr failed");
        }
        json aj;
        if (!parse_json_or_error(asr.body, &aj, url)) {
            asr_failed = true;
            rc = 1;
            throw std::runtime_error("bad asr json");
        }
        std::cout << "ASR smoke test : " << aj.dump() << "\n";
    } catch (const std::exception&) {
        if (!asr_failed) {
            asr_failed = true;
            rc = 1;
        }
    }
    // Always unload what we loaded.
    HttpResult un = http_request(url, "POST", "/v1/models/unload", 30.0);
    if (un.ok) {
        json uj;
        if (parse_json_or_error(un.body, &uj, url)) {
            std::cout << "Unload         : " << uj.dump() << "\n";
        }
    } else {
        if (asr_failed) {
            std::cerr << "Unload attempt failed: " << un.message << "\n";
        } else {
            rc = report_http_error(un, url);
        }
    }
    return rc;
}

// ---- personalized voice profile -------------------------------------------

bool capture_mic_samples(double seconds, std::vector<float>* out, std::string* error) {
    auto pw = which("pw-record");
    if (!pw) {
        if (error) *error = "'pw-record' not found on PATH";
        return false;
    }
    std::string raw, err;
    int rc = run_command({*pw, "--rate=16000", "--channels=1", "--format=s16", "--raw", "-"}, &raw, &err,
                         std::clamp(seconds, 1.0, 60.0));
    // run_command returns 124 after intentionally ending the recording.
    if (rc != 0 && rc != 124) {
        if (error) *error = "pw-record failed (" + std::to_string(rc) + "): " + trim(err);
        return false;
    }
    if (raw.size() < 32000) {
        if (error) *error = "recorded audio is too short (need at least ~1 second)";
        return false;
    }
    size_t usable = raw.size() - (raw.size() % 2);
    out->clear();
    out->reserve(usable / 2);
    for (size_t i = 0; i + 1 < usable; i += 2) {
        int16_t v = static_cast<int16_t>(static_cast<unsigned char>(raw[i]) |
                                         (static_cast<unsigned char>(raw[i + 1]) << 8));
        out->push_back(static_cast<float>(v) / 32768.0f);
    }
    return true;
}

int cmd_voice(const std::string& action, const fs::path& profile_path, const fs::path& model_path,
              const std::string& name, std::optional<double> threshold,
              std::optional<double> record_sec, const std::vector<fs::path>& files) {
    if (action == "status") {
        std::error_code ec;
        std::cout << "Profile : " << profile_path.string()
                  << (fs::is_regular_file(profile_path, ec) ? " (present)" : " (missing)") << "\n";
        std::cout << "Model   : " << model_path.string()
                  << (fs::is_regular_file(model_path, ec) ? " (present)" : " (missing)") << "\n";
        SpeakerProfile p;
        std::string err;
        if (fs::is_regular_file(profile_path, ec)) {
            if (p.load(profile_path, &err)) {
                std::cout << "Name    : " << p.name << "\n"
                          << "Dims    : " << p.dim << "\n"
                          << "Threshold: " << p.threshold
                          << (threshold ? " (config override " + std::to_string(*threshold) + ")"
                                        : "")
                          << "\n"
                          << "Samples : " << p.sample_count << "\n";
            } else {
                std::cerr << "ERROR: " << err << "\n";
                return 1;
            }
        }
        return 0;
    }
    if (action != "enroll" && action != "test") {
        std::cerr << "error: unknown voice action '" << action << "' (expected enroll, test, status)\n";
        return 2;
    }
    if (action == "enroll" && files.empty() && !record_sec) {
        std::cerr << "error: voice enroll requires WAV file(s) or --record SECONDS\n";
        return 2;
    }
    if (action == "test" && files.empty() && !record_sec) {
        std::cerr << "error: voice test requires a WAV file or --record SECONDS\n";
        return 2;
    }
    SpeakerEmbeddingExtractor extractor;
    std::string err;
    if (!extractor.load(model_path, &err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    std::vector<std::vector<float>> clips;
    for (const auto& f : files) {
        std::vector<float> samples;
        if (!read_wav_mono_16k(f, &samples, &err)) {
            std::cerr << "error: " << f.string() << ": " << err << "\n";
            return 1;
        }
        clips.push_back(std::move(samples));
    }
    if (record_sec) {
        std::vector<float> samples;
        double clamped_sec = std::clamp(*record_sec, 1.0, 60.0);
        std::cerr << "Recording " << clamped_sec << "s from default PipeWire source...\n";
        if (!capture_mic_samples(clamped_sec, &samples, &err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        clips.push_back(std::move(samples));
    }
    if (action == "enroll") {
        if (threshold && (!std::isfinite(*threshold) || *threshold < 0.0 || *threshold > 1.0)) {
            std::cerr << "error: --threshold must be between 0.0 and 1.0\n";
            return 2;
        }
        constexpr size_t kMaxSpeakerSamples = 16000 * 60;
        std::vector<double> sum;
        long long total_samples = 0;
        int used_clips = 0;
        for (size_t i = 0; i < clips.size(); ++i) {
            std::vector<float> emb;
            if (!extractor.extract(clips[i], &emb, &err)) {
                std::cerr << "warning: clip " << (i + 1) << " skipped: " << err << "\n";
                continue;
            }
            if (sum.empty()) sum.assign(emb.size(), 0.0);
            if (sum.size() != emb.size()) {
                std::cerr << "error: embedding dimension mismatch within enrollment\n";
                return 1;
            }
            size_t effective_samples =
                std::min<size_t>(std::max<size_t>(1, clips[i].size()), kMaxSpeakerSamples);
            double weight = static_cast<double>(effective_samples);
            for (size_t j = 0; j < emb.size(); ++j)
                sum[j] += static_cast<double>(emb[j]) * weight;
            total_samples += static_cast<long long>(std::min<size_t>(clips[i].size(), kMaxSpeakerSamples));
            ++used_clips;
        }
        if (used_clips == 0) {
            std::cerr << "error: no usable speech clips for enrollment (" << err << ")\n";
            return 1;
        }
        std::vector<float> avg;
        avg.reserve(sum.size());
        double norm_sq = 0.0;
        for (double d : sum) norm_sq += d * d;
        double norm = std::isfinite(norm_sq) ? std::sqrt(norm_sq) : 0.0;
        if (std::isfinite(norm) && norm > 1e-12) {
            for (double d : sum) avg.push_back(static_cast<float>(d / norm));
        } else {
            avg.assign(sum.size(), 0.0f);
        }
        SpeakerProfile profile;
        profile.name = name;
        profile.model = model_path.filename().string();
        profile.dim = extractor.dim();
        profile.threshold = threshold.value_or(kDefaultSpeakerThreshold);
        profile.sample_count = static_cast<int>(std::min<long long>(total_samples, INT32_MAX));
        profile.embedding = normalize_embedding(std::move(avg));
        if (!profile.save(profile_path, &err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << "Enrolled voice profile '" << profile.name << "' from " << used_clips
                  << " clip(s) (" << (static_cast<double>(total_samples) / kSampleRate)
                  << "s speech), dim=" << profile.dim << ", threshold=" << profile.threshold
                  << "\nSaved: " << profile_path.string() << "\n";
        return 0;
    }
    // test
    SpeakerProfile profile;
    if (!profile.load(profile_path, &err)) {
        std::cerr << "error: " << err << "\nRun `deckvox voice enroll --record 10` first.\n";
        return 1;
    }
    double thr = threshold.value_or(profile.threshold);
    bool all_ok = true;
    for (size_t i = 0; i < clips.size(); ++i) {
        std::vector<float> emb;
        if (!extractor.extract(clips[i], &emb, &err)) {
            std::cerr << "Clip " << (i + 1) << ": ERROR: " << err << "\n";
            all_ok = false;
            continue;
        }
        if (emb.size() != profile.embedding.size()) {
            std::cerr << "Clip " << (i + 1) << ": ERROR: profile dimension mismatch; re-enroll\n";
            all_ok = false;
            continue;
        }
        float sim = cosine_similarity(emb, profile.embedding);
        bool match = sim >= thr;
        std::cout << "Clip " << (i + 1) << ": similarity=" << std::fixed << std::setprecision(3)
                  << sim << " threshold=" << thr << " -> " << (match ? "MATCH" : "NO MATCH")
                  << "\n";
        if (!match) all_ok = false;
    }
    return all_ok ? 0 : 1;
}

int cmd_config() {
    fs::path path = config_path();
    std::error_code ec;
    std::cout << "Config: " << path.string()
              << (fs::is_regular_file(path, ec) ? "" : " (not present; using built-in defaults)") << "\n";
    auto issues = validate_config_file(path);
    int errors = 0;
    for (const auto& issue : issues) {
        std::cout << "  " << issue.format() << "\n";
        if (issue.level == "error") ++errors;
    }
    if (errors > 0) {
        std::cout << errors << " error(s) found.\n";
        return 1;
    }
    std::cout << (issues.empty() ? "Config OK (no issues).\n" : "Config OK.\n");
    return 0;
}

// ---- doctor ---------------------------------------------------------------

struct DoctorState {
    int total = 0;
    int failed = 0;
    int warned = 0;

    void result(const std::string& status, const std::string& name, const std::string& detail) {
        ++total;
        if (status == "FAIL") ++failed;
        else if (status == "WARN") ++warned;
        std::cout << "  [" << status << "] " << name << ": " << detail << "\n";
    }
};

bool file_writable(const fs::path& p) { return access(p.c_str(), W_OK) == 0; }
bool file_readable(const fs::path& p) { return access(p.c_str(), R_OK) == 0; }

int cmd_doctor(const std::string& url_arg) {
    DoctorState st;
    std::cout << "Deckvox doctor\n";
    fs::path cfg_path = config_path();
    auto issues = validate_config_file(cfg_path);
    int errs = 0, warns = 0;
    for (const auto& i : issues) {
        if (i.level == "error") ++errs;
        else if (i.level == "warning") ++warns;
    }
    if (errs > 0) st.result("FAIL", "config", cfg_path.string() + " has " + std::to_string(errs) + " invalid value(s)");
    else if (warns > 0)
        st.result("WARN", "config", cfg_path.string() + " has " + std::to_string(warns) + " unknown key(s)/section(s)");
    else {
        std::error_code ec;
        st.result("PASS", "config",
                  fs::is_regular_file(cfg_path, ec) ? cfg_path.string() : "no config file (built-in defaults)");
    }
    for (const auto& i : issues) std::cout << "         " << i.format() << "\n";

    ParsedToml parsed = parse_toml_file(cfg_path);
    const ConfigTable* server_cfg = section_dict(parsed.data, "server");
    const ConfigTable* dict_cfg = section_dict(parsed.data, "dictation");

    fs::path models_dir = resolve_models_dir(*dict_cfg, *server_cfg);
    fs::path asr_path = resolve_asr_model_path(*dict_cfg, *server_cfg);
    fs::path vad_path = resolve_vad_model_path(*dict_cfg, *server_cfg);
    std::error_code ec;
    if (fs::is_regular_file(asr_path, ec)) st.result("PASS", "ASR model", asr_path.string());
    else st.result("FAIL", "ASR model", "missing " + asr_path.string() + " (run: bash scripts/setup.sh)");
    if (fs::is_regular_file(vad_path, ec)) st.result("PASS", "VAD model", vad_path.string());
    else st.result("FAIL", "VAD model", "missing " + vad_path.string() + " (run: bash scripts/setup.sh)");
    if (auto lib = resolve_transcribe_library()) st.result("PASS", "transcribe.cpp", lib->string());
    else
        st.result("FAIL", "transcribe.cpp",
                  "runtime library not found in " + models_dir.string() + " (run: bash scripts/setup.sh)");

    std::string url = trim(url_arg);
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.empty()) url = default_server_url();
    HttpResult h = http_request(url, "GET", "/health", 4.0);
    if (h.error == HttpError::Connect) {
        st.result("FAIL", "server", "unreachable at " + url + " (systemctl --user start deckvox-server.service)");
    } else if (h.error == HttpError::Timeout) {
        st.result("FAIL", "server", "timed out at " + url);
    } else if (h.status == 401) {
        st.result("FAIL", "server", "401 unauthorized (set VOICE_API_TOKEN for the CLI)");
    } else if (h.status >= 400) {
        st.result("FAIL", "server", "HTTP " + std::to_string(h.status) + " from " + url + "/health");
    } else if (!h.ok) {
        st.result("FAIL", "server", h.message.empty() ? ("request failed at " + url) : h.message);
    } else {
        try {
            json body = json::parse(h.body);
            bool loaded = body.value("asr_loaded", false);
            std::string ver = "?";
            if (body.contains("version")) {
                const auto& v = body["version"];
                ver = v.is_string() ? v.get<std::string>() : v.dump();
            }
            std::string rss = body.contains("current_rss_mb") ? body["current_rss_mb"].dump() : "?";
            st.result("PASS", "server", url + " v" + ver + ", ASR " +
                                    (loaded ? "loaded" : "unloaded (lazy)") + ", RSS " + rss + " MB");
        } catch (const std::exception&) {
            st.result("FAIL", "server", "invalid JSON from " + url + "/health");
        }
    }

    std::string host = trim(env_or("VOICE_HOST", ""));
    if (host.empty()) host = cfg_str(*server_cfg, "VOICE_HOST", "host", "127.0.0.1");
    std::string token = trim(env_or("VOICE_API_TOKEN", ""));
    if (token.empty()) token = cfg_str(*server_cfg, "VOICE_API_TOKEN", "api_token", "");
    bool loopback = is_loopback_host(host);
    if (!loopback && token.empty()) {
        st.result("FAIL", "auth", "host '" + host + "' is non-loopback but no api_token/VOICE_API_TOKEN is set");
    } else {
        st.result("PASS", "auth", loopback ? "loopback bind" : "token set for non-loopback bind");
    }

    struct ToolCheck {
        const char* tool;
        bool required;
        const char* hint;
    };
    const ToolCheck tools[] = {
        {"pw-record", true, "install PipeWire utilities"},
        {"pw-play", false, "chimes disabled without it"},
        {"systemctl", false, "service control unavailable"},
    };
    for (const auto& t : tools) {
        auto found = which(t.tool);
        st.result(found ? "PASS" : (t.required ? "FAIL" : "WARN"), t.tool, found ? *found : t.hint);
    }
    std::optional<std::string> clip;
    for (const char* c : {"wl-copy", "xclip", "xsel"}) {
        clip = which(c);
        if (clip) break;
    }
    if (clip) st.result("PASS", "clipboard", *clip);
    else if (which("qdbus6") || which("qdbus")) st.result("PASS", "clipboard", "KDE D-Bus clipboard");
    else st.result("FAIL", "clipboard", "no wl-copy/xclip/xsel/qdbus6 found");

    fs::path uinput("/dev/uinput");
    if (fs::exists(uinput, ec) && file_writable(uinput)) {
        st.result("PASS", "/dev/uinput", "writable (auto-paste enabled)");
    } else {
        st.result("WARN", "/dev/uinput", "not writable (clipboard-only mode)");
    }

    std::optional<fs::path> deck_hid;
    fs::path sys_hidraw("/sys/class/hidraw");
    if (fs::is_directory(sys_hidraw, ec)) {
        std::vector<fs::path> entries;
        for (const auto& e : fs::directory_iterator(sys_hidraw, ec)) entries.push_back(e.path());
        std::sort(entries.begin(), entries.end());
        for (const auto& e : entries) {
            auto raw = read_file(e / "device" / "uevent");
            if (!raw) continue;
            if (upper(*raw).find("HID_ID=0003:000028DE:00001205") != std::string::npos) {
                fs::path dev = fs::path("/dev") / e.filename();
                if (fs::exists(dev, ec)) {
                    deck_hid = dev;
                    break;
                }
            }
        }
    }
    if (deck_hid) {
        bool readable = file_readable(*deck_hid);
        st.result(readable ? "PASS" : "WARN", "Steam Deck HID",
                  deck_hid->string() + (readable ? " (readable)" : " (not readable)"));
    } else {
        st.result("WARN", "Steam Deck HID", "no 28DE:1205 hidraw device (use --button none or signals)");
    }

    std::string wayland = trim(env_or("WAYLAND_DISPLAY", ""));
    std::string runtime = trim(env_or("XDG_RUNTIME_DIR", ""));
    if (runtime.empty()) runtime = "/run/user/" + std::to_string(getuid());
    fs::path wl_sock = fs::path(wayland).is_absolute()
                           ? fs::path(wayland)
                           : fs::path(runtime) / (wayland.empty() ? "wayland-0" : wayland);
    if (!wayland.empty() && fs::exists(wl_sock, ec)) {
        st.result("PASS", "Wayland", wayland + " (" + wl_sock.string() + ")");
    } else {
        st.result("WARN", "Wayland",
                  "WAYLAND_DISPLAY not set/socket missing (HUD disabled; notifications used instead)");
    }

    std::string xdg_cfg = trim(env_or("XDG_CONFIG_HOME", ""));
    fs::path unit_dir = (xdg_cfg.empty() ? (home_dir() / ".config") : fs::path(xdg_cfg)) / "systemd" / "user";
    std::vector<std::string> missing_units;
    for (const char* u : {"deckvox-server.service", "deckvox-daemon.service"}) {
        if (!fs::is_regular_file(unit_dir / u, ec)) missing_units.push_back(u);
    }
    if (!missing_units.empty()) {
        st.result("WARN", "systemd units",
                  "missing " + join(missing_units, ", ") + " (run: bash scripts/install-user-service.sh)");
    } else {
        st.result("PASS", "systemd units", unit_dir.string());
    }
    int stale = 0;
    fs::path wants = unit_dir / "default.target.wants";
    if (fs::is_directory(wants, ec)) {
        for (const auto& e : fs::directory_iterator(wants, ec)) {
            std::string n = e.path().filename().string();
            if (starts_with(n, "deckvox-") && ends_with(n, ".service")) ++stale;
        }
    }
    if (stale > 0) {
        st.result("WARN", "systemd stale links",
                  std::to_string(stale) + " default.target.wants link(s); re-run scripts/install-user-service.sh to remove");
    }

    bool daemon_running = false;
    if (auto systemctl = which("systemctl")) {
        daemon_running =
            run_command({*systemctl, "--user", "is-active", "--quiet", "deckvox-daemon.service"}, nullptr, nullptr,
                        5.0) == 0;
    }
    if (!daemon_running) {
        fs::path pid_file = cli_runtime_dir() / "dictation.pid";
        auto raw = read_file(pid_file);
        if (raw) {
            std::string s = trim(*raw);
            if (!s.empty() && s.size() <= 10 &&
                std::all_of(s.begin(), s.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                int pid = std::atoi(s.c_str());
                daemon_running = pid >= 2 && pid_looks_like_daemon_impl(pid);
            }
        }
    }
    st.result(daemon_running ? "PASS" : "WARN", "daemon",
              daemon_running ? "running" : "not running (systemctl --user start deckvox-daemon.service)");

    std::cout << "Summary: " << (st.total - st.failed - st.warned) << " passed, " << st.warned
              << " warning(s), " << st.failed << " failure(s)\n";
    return st.failed > 0 ? 1 : 0;
}

// ---- push to talk ---------------------------------------------------------

int cmd_ptt(const std::string& url, const std::string& chat_url, const std::string& chat_model,
            const std::string& api_key) {
    auto recorder = which("pw-record");
    if (!recorder) {
        std::cerr << "'pw-record' not found on PATH.\n";
        return 1;
    }
    BaseUrl cb;
    bool has_chat = !chat_url.empty();
    if (has_chat) {
        std::string err;
        if (!parse_base_url(chat_url, &cb, &err)) {
            std::cerr << "Invalid chat URL '" << chat_url << "': " << err << "\n";
            return 1;
        }
    }
    fs::path rt = cli_runtime_dir();
    std::error_code ec;
    fs::create_directories(rt, ec);
    if (ec) {
        std::cerr << "Cannot create runtime directory " << rt.string() << ": " << ec.message() << "\n";
        return 1;
    }
    chmod(rt.c_str(), 0700);
    auto read_enter = []() -> bool {
        std::string line;
        if (!std::getline(std::cin, line)) return false;
        return true;
    };
    std::cout << "Press ENTER to start recording (Ctrl+C to quit)...\n";
    while (true) {
        if (!read_enter()) return 0;
        std::string tmpl = (rt / "ptt-XXXXXX.wav").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        int fd = mkostemps(buf.data(), 4, O_CLOEXEC);
        if (fd < 0) {
            std::cerr << "Cannot create temporary file: " << std::strerror(errno) << "\n";
            return 1;
        }
        close(fd);
        std::string wav_name = buf.data();
        std::cout << "Recording via PipeWire... press ENTER to stop.\n";
        pid_t pid = fork();
        if (pid < 0) {
            std::cerr << "Failed to start pw-record: " << std::strerror(errno) << "\n";
            fs::remove(wav_name, ec);
            continue;
        }
        if (pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            execlp(recorder->c_str(), recorder->c_str(), "--rate=16000", "--channels=1", "--format=s16",
                   wav_name.c_str(), nullptr);
            _exit(127);
        }
        bool stop_ok = read_enter();
        kill(pid, SIGINT);
        int status = 0;
        bool reaped = false;
        for (int i = 0; i < 50; ++i) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
        if (!stop_ok) {
            fs::remove(wav_name, ec);
            return 0;
        }
        bool ok = false;
        std::string bytes = read_file_bytes(wav_name, &ok);
        fs::remove(wav_name, ec);
        if (!ok || bytes.empty()) {
            std::cerr << "Recording failed or produced an empty file.\n";
            continue;
        }
        httplib::MultipartFormDataItems items;
        httplib::MultipartFormData fp;
        fp.name = "file";
        fp.filename = "ptt.wav";
        fp.content = bytes;
        fp.content_type = "audio/wav";
        items.push_back(fp);
        HttpResult r = http_request(url, "POST", "/v1/audio/transcriptions", 120.0, "", "", true, items);
        if (!r.ok) {
            report_http_error(r, url);
            continue;
        }
        json asr;
        if (!parse_json_or_error(r.body, &asr, url) || !asr.is_object()) continue;
        std::string text = asr.contains("text") && asr["text"].is_string() ? asr["text"].get<std::string>() : "";
        std::string lat = asr.contains("latency_ms") ? asr["latency_ms"].dump() : "?";
        std::string rtf = asr.contains("rtf") ? asr["rtf"].dump() : "?";
        std::cout << "[You] (" << lat << "ms, RTF " << rtf << "): " << text << "\n";
        if (!text.empty() && has_chat) {
            std::string path = cb.prefix.empty() ? "/" : cb.prefix;
            httplib::Client cli(cb.host, cb.port);
            cli.set_connection_timeout(10, 0);
            cli.set_read_timeout(120, 0);
            cli.set_write_timeout(120, 0);
            cli.set_follow_location(false);
            httplib::Headers headers;
            if (!api_key.empty()) headers.emplace("Authorization", "Bearer " + api_key);
            json payload = {{"model", chat_model},
                            {"messages", json::array({{{"role", "user"}, {"content", text}}})}};
            auto cr = cli.Post(path, headers, payload.dump(), "application/json");
            if (!cr) {
                std::cerr << "Chat request to " << chat_url << " failed: "
                          << httplib::to_string(cr.error()) << "\n";
            } else if (cr->status < 200 || cr->status >= 300) {
                std::cerr << "Chat request to " << chat_url << " failed: HTTP " << cr->status << "\n";
            } else {
                try {
                    json resp = json::parse(cr->body);
                    std::string reply = resp.at("choices").at(0).at("message").at("content").get<std::string>();
                    while (!reply.empty() && (reply.back() == ' ' || reply.back() == '\n' || reply.back() == '\r'))
                        reply.pop_back();
                    std::cout << "[AI]: " << reply << "\n";
                } catch (const std::exception&) {
                    std::cerr << "[AI]: <unexpected chat response shape>\n";
                }
            }
        }
        std::cout << "\nPress ENTER to record again (Ctrl+C to quit)...\n";
    }
}

void print_usage() {
    std::cout << "Usage: deckvox [--version] [--url URL] <command> [options]\n"
                 "Commands: health, load, unload, toggle, cancel, paste-last, history [--json],\n"
                 "          transcribe <audio>, ptt, selftest, voice <enroll|test|status>,\n"
                 "          config [check], doctor\n";
}

}  // namespace

int run_cli(int argc, char** argv) {
    init_logging("VOICE_LOG_LEVEL");
    std::string url = default_server_url();
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    // Parse global options before subcommand.
    size_t pos = 0;
    while (pos < args.size()) {
        const std::string& a = args[pos];
        if (a == "--version" || a == "-V") {
            std::cout << "deckvox " << version_string() << "\n";
            return 0;
        }
        if (a == "--help" || a == "-h") {
            print_usage();
            return 0;
        }
        if (a == "--url") {
            if (pos + 1 >= args.size()) {
                std::cerr << "error: --url requires a value\n";
                return 2;
            }
            url = trim(args[pos + 1]);
            pos += 2;
            continue;
        }
        if (starts_with(a, "--url=")) {
            url = trim(a.substr(6));
            ++pos;
            continue;
        }
        if (!a.empty() && a[0] == '-') {
            std::cerr << "error: unknown option " << a << "\n";
            return 2;
        }
        break;
    }
    if (pos >= args.size()) {
        print_usage();
        return 2;
    }
    std::string cmd = args[pos++];
    if (url.empty()) url = default_server_url();
    // Validate URL for network commands and provide clean errors.
    auto requires_url = [&]() -> bool {
        return cmd == "health" || cmd == "load" || cmd == "unload" || cmd == "transcribe" ||
               cmd == "selftest" || cmd == "ptt" || cmd == "doctor";
    };
    if (requires_url()) {
        BaseUrl parsed;
        std::string err;
        if (!parse_base_url(url, &parsed, &err)) {
            std::cerr << "Invalid server URL '" << url << "': " << err << "\n";
            return 1;
        }
    }
    if (cmd == "health" || cmd == "load" || cmd == "unload" || cmd == "toggle" || cmd == "cancel" ||
        cmd == "paste-last" || cmd == "selftest" || cmd == "config" || cmd == "doctor") {
        if (pos < args.size() && !(cmd == "config" && pos + 1 == args.size() && args[pos] == "check")) {
            std::cerr << "error: unexpected argument '" << args[pos] << "'\n";
            return 2;
        }
        if (cmd == "config" && pos < args.size() && args[pos] != "check") {
            std::cerr << "error: invalid config action '" << args[pos] << "' (expected: check)\n";
            return 2;
        }
    }
    if (cmd == "voice") {
        if (pos >= args.size()) {
            std::cerr << "error: voice requires an action (enroll, test, status)\n";
            return 2;
        }
        std::string action = args[pos++];
        ParsedToml parsed_cfg = parse_toml_file(config_path());
        const ConfigTable* server_cfg = section_dict(parsed_cfg.data, "server");
        const ConfigTable* dict_cfg = section_dict(parsed_cfg.data, "dictation");
        if (auto it = parsed_cfg.data.find("dictation");
            it == parsed_cfg.data.end()) {
            dict_cfg = &parsed_cfg.data;
        }
        fs::path profile = default_speaker_profile_path();
        fs::path model = resolve_speaker_model_path(*dict_cfg, *server_cfg);
        std::string name = "default";
        std::optional<double> threshold;
        std::optional<double> record_sec;
        std::vector<fs::path> files;
        while (pos < args.size()) {
            const std::string& a = args[pos];
            auto need = [&](const std::string& opt) -> std::optional<std::string> {
                if (pos + 1 >= args.size()) {
                    std::cerr << "error: " << opt << " requires a value\n";
                    return std::nullopt;
                }
                return args[++pos];
            };
            if (a == "--profile") {
                auto v = need(a);
                if (!v) return 2;
                profile = fs::path(expand_user(*v));
            } else if (a == "--model") {
                auto v = need(a);
                if (!v) return 2;
                model = fs::path(expand_user(*v));
            } else if (a == "--name") {
                auto v = need(a);
                if (!v) return 2;
                name = *v;
            } else if (a == "--threshold") {
                auto v = need(a);
                if (!v) return 2;
                try {
                    size_t used = 0;
                    double val = std::stod(*v, &used);
                    if (used != v->size() || !std::isfinite(val) || val < 0.0 || val > 1.0)
                        throw std::invalid_argument("bad");
                    threshold = val;
                } catch (...) {
                    std::cerr << "error: --threshold must be a finite number between 0.0 and 1.0\n";
                    return 2;
                }
            } else if (a == "--record") {
                auto v = need(a);
                if (!v) return 2;
                try {
                    size_t used = 0;
                    double val = std::stod(*v, &used);
                    if (used != v->size() || !std::isfinite(val) || val <= 0.0)
                        throw std::invalid_argument("bad");
                    record_sec = val;
                } catch (...) {
                    std::cerr << "error: invalid --record seconds: " << *v << "\n";
                    return 2;
                }
            } else if (!a.empty() && a[0] == '-') {
                std::cerr << "error: unknown voice option '" << a << "'\n";
                return 2;
            } else {
                files.emplace_back(expand_user(a));
            }
            ++pos;
        }
        return cmd_voice(action, profile, model, name, threshold, record_sec, files);
    }
    if (cmd == "health") return cmd_health(url);
    if (cmd == "load") return cmd_load(url);
    if (cmd == "unload") return cmd_unload(url);
    if (cmd == "toggle") return cmd_toggle();
    if (cmd == "cancel") return cmd_cancel();
    if (cmd == "paste-last") return cmd_paste_last();
    if (cmd == "selftest") return cmd_selftest(url);
    if (cmd == "config") return cmd_config();
    if (cmd == "doctor") return cmd_doctor(url);
    if (cmd == "history") {
        bool json_mode = false;
        while (pos < args.size()) {
            if (args[pos] == "--json") json_mode = true;
            else {
                std::cerr << "error: unknown history option '" << args[pos] << "'\n";
                return 2;
            }
            ++pos;
        }
        return cmd_history(json_mode);
    }
    if (cmd == "transcribe") {
        if (pos >= args.size()) {
            std::cerr << "error: transcribe requires an audio file path\n";
            return 2;
        }
        if (pos + 1 < args.size()) {
            std::cerr << "error: unexpected argument '" << args[pos + 1] << "'\n";
            return 2;
        }
        return cmd_transcribe(url, args[pos]);
    }
    if (cmd == "ptt") {
        std::string chat_url = trim(env_or("VOICE_CHAT_URL", ""));
        std::string chat_model = env_or("VOICE_CHAT_MODEL", "local");
        std::string api_key = env_or("VOICE_CHAT_API_KEY", "");
        while (pos < args.size()) {
            auto need = [&](const std::string& opt) -> std::optional<std::string> {
                if (pos + 1 >= args.size()) {
                    std::cerr << "error: " << opt << " requires a value\n";
                    return std::nullopt;
                }
                return args[++pos];
            };
            if (args[pos] == "--chat-url") {
                auto v = need("--chat-url");
                if (!v) return 2;
                chat_url = trim(*v);
            } else if (args[pos] == "--chat-model") {
                auto v = need("--chat-model");
                if (!v) return 2;
                chat_model = *v;
            } else if (args[pos] == "--api-key") {
                auto v = need("--api-key");
                if (!v) return 2;
                api_key = *v;
            } else {
                std::cerr << "error: unknown ptt option '" << args[pos] << "'\n";
                return 2;
            }
            ++pos;
        }
        return cmd_ptt(url, chat_url, chat_model, api_key);
    }
    std::cerr << "error: unknown command '" << cmd << "'\n";
    print_usage();
    return 2;
}

}  // namespace deckvox
