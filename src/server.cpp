#include "deckvox/server.hpp"

#include "deckvox/common.hpp"
#include "deckvox/config.hpp"
#include "deckvox/engine.hpp"
#include "httplib.h"
#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <mutex>
#include <poll.h>
#include <set>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace deckvox {
namespace {

using json = nlohmann::json;

const std::set<std::string> kSupportedFormats = {"json", "text", "verbose_json"};
constexpr size_t kBodyLimitOverhead = 1024 * 1024;

struct ServerConfig {
    fs::path models_dir;
    fs::path asr_path;
    std::string model_id;
    bool enable_asr = true;
    bool lazy_load = true;
    double idle_unload_seconds = 90.0;
    bool game_auto_unload = true;
    double game_unload_grace_seconds = 5.0;
    int num_threads = 4;
    size_t max_upload_bytes = 25ULL * 1024 * 1024;
    double ffmpeg_timeout = 30.0;
    double max_audio_seconds = 1800.0;
    std::string hotwords;
    std::string default_language;
    std::string host = "127.0.0.1";
    int port = 8765;
    std::string api_token;
};

struct ApiError {
    int status = 500;
    std::string message;
};

std::string error_type_for(int status) {
    if (status == 401) return "authentication_error";
    if (status == 403) return "permission_error";
    if (status == 404) return "not_found_error";
    if (status == 429) return "rate_limit_error";
    return status >= 500 ? "api_error" : "invalid_request_error";
}

void set_openai_error(httplib::Response& res, int status, const std::string& message,
                      const std::string& allow = "") {
    json body = {{"error", {{"message", message}, {"type", error_type_for(status)}, {"code", status}}}};
    res.status = status;
    res.set_content(body.dump(), "application/json");
    if (!allow.empty()) res.set_header("Allow", allow);
}

void set_audio_error(httplib::Response& res, const ApiError& err) {
    set_openai_error(res, err.status, err.message);
}

std::string format_seconds_zero(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.0f", v);
    return buf;
}

double round_to(double v, int decimals) {
    double mul = std::pow(10.0, decimals);
    return std::round(v * mul) / mul;
}

std::string header_ci(const httplib::Request& req, const std::string& name) {
    return req.get_header_value(name);
}

std::optional<std::string> authority_hostname(const std::string& auth) {
    std::string a = trim(auth);
    if (a.empty()) return std::nullopt;
    // Reject userinfo ('@') in Host and Origin authorities.
    if (a.find('@') != std::string::npos) return std::nullopt;
    std::string host;
    if (starts_with(a, "[")) {
        size_t end = a.find(']');
        if (end == std::string::npos) return std::nullopt;
        host = a.substr(1, end - 1);
        if (host.empty()) return std::nullopt;
        std::string rest = a.substr(end + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') return std::nullopt;
            if (rest.size() > 1) {
                for (size_t i = 1; i < rest.size(); ++i)
                    if (!std::isdigit(static_cast<unsigned char>(rest[i]))) return std::nullopt;
            }
        }
    } else {
        size_t colon = a.find(':');
        if (colon != std::string::npos) {
            if (a.find(':', colon + 1) != std::string::npos) return std::nullopt;
            std::string port = a.substr(colon + 1);
            for (char c : port) {
                if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
            }
            host = a.substr(0, colon);
        } else {
            host = a;
        }
        if (host.empty()) return std::nullopt;
    }
    std::string h = lower(host);
    // Reject characters that cannot appear in a hostname (prevents confusing errors).
    for (unsigned char c : h) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == ':' || c == '_')) return std::nullopt;
    }
    return h;
}

std::optional<std::string> origin_hostname(const std::string& origin) {
    std::string o = trim(origin);
    auto p = o.find("://");
    if (p == std::string::npos) return std::nullopt;
    std::string scheme = lower(o.substr(0, p));
    if (scheme != "http" && scheme != "https") return std::nullopt;
    std::string rest = o.substr(p + 3);
    auto slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    return authority_hostname(rest);
}

std::string query_param(const httplib::Request& req, const std::string& key, const std::string& def = "") {
    auto range = req.params.equal_range(key);
    if (range.first != range.second) return range.first->second;
    return def;
}

bool constant_time_equal(const std::string& a, const std::string& b) {
    size_t n = std::max(a.size(), b.size());
    size_t diff = a.size() ^ b.size();
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<size_t>(ca ^ cb);
    }
    return diff == 0;
}

void trim_malloc() {
    using TrimFn = int (*)(size_t);
    static TrimFn fn = reinterpret_cast<TrimFn>(dlsym(RTLD_DEFAULT, "malloc_trim"));
    if (fn) fn(0);
}

// Decode arbitrary upload via ffmpeg over a pipe, bounded in both bytes and time.
ApiError decode_audio_to_16k(const std::string& raw, size_t max_samples, double timeout_sec,
                             std::vector<float>* out) {
    out->clear();
    if (raw.empty()) return {400, "Empty audio upload"};
    auto ffmpeg = which("ffmpeg");
    if (!ffmpeg) {
        return {503, "Audio requires resampling/decoding, but 'ffmpeg' is not installed on PATH."};
    }
    if (max_samples > std::numeric_limits<size_t>::max() / sizeof(float)) {
        return {500, "Internal server error"};
    }
    const size_t max_bytes = max_samples * sizeof(float);
    std::vector<std::string> args = {
        *ffmpeg, "-hide_banner", "-loglevel", "error", "-protocol_whitelist", "pipe",
        "-i", "pipe:0", "-ac", "1", "-ar", "16000", "-f", "f32le", "pipe:1"};
    std::vector<char*> cargv;
    cargv.reserve(args.size() + 1);
    for (auto& a : args) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    int in_pipe[2], out_pipe[2], err_pipe[2];
    if (pipe(in_pipe) != 0) return {500, "Internal server error"};
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        return {500, "Internal server error"};
    }
    if (pipe(err_pipe) != 0) {
        close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
        return {500, "Internal server error"};
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        return {500, "Internal server error"};
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        execv(cargv[0], cargv.data());
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);
    // Feed input from a writer thread so a full stdin pipe cannot deadlock stdout reads.
    std::thread writer([fd = in_pipe[1], &raw]() {
        size_t off = 0;
        while (off < raw.size()) {
            ssize_t n = write(fd, raw.data() + off, raw.size() - off);
            if (n > 0) off += static_cast<size_t>(n);
            else if (n < 0 && errno == EINTR) continue;
            else break;
        }
        close(fd);
    });
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    std::vector<char> bytes;
    std::string stderr_text;
    bool out_open = true, err_open = true;
    bool timed_out = false;
    bool too_long = false;
    bool poll_error = false;
    int status = 0;
    bool reaped = false;
    double deadline = monotonic_seconds() + std::max(1.0, timeout_sec);
    while (out_open || err_open) {
        double remain = deadline - monotonic_seconds();
        if (remain <= 0) { timed_out = true; break; }
        struct pollfd fds[2];
        int nf = 0;
        if (out_open) fds[nf++] = {out_pipe[0], POLLIN, 0};
        if (err_open) fds[nf++] = {err_pipe[0], POLLIN, 0};
        int r = poll(fds, nf, static_cast<int>(std::min(remain, 0.2) * 1000));
        if (r < 0) {
            if (errno == EINTR) continue;
            poll_error = true;
            break;
        }
        for (int i = 0; i < nf; ++i) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            bool is_out = fds[i].fd == out_pipe[0];
            while (true) {
                char buf[65536];
                ssize_t n = read(fds[i].fd, buf, sizeof(buf));
                if (n > 0) {
                    if (is_out) {
                        bytes.insert(bytes.end(), buf, buf + n);
                        if (bytes.size() > max_bytes) { too_long = true; break; }
                    } else {
                        if (stderr_text.size() < 8192) {
                            size_t take = std::min<size_t>(static_cast<size_t>(n), 8192 - stderr_text.size());
                            stderr_text.append(buf, take);
                        }
                    }
                } else if (n == 0) {
                    if (is_out) out_open = false; else err_open = false;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    if (is_out) out_open = false; else err_open = false;
                    break;
                }
            }
            if (too_long) break;
        }
        if (too_long) break;
        if (!reaped && waitpid(pid, &status, WNOHANG) == pid) reaped = true;
        if (reaped && !out_open && !err_open) break;
    }
    if (!too_long && !timed_out && !poll_error) {
        if (!reaped) {
            int wstatus = 0;
            while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
            status = wstatus;
            reaped = true;
        }
        close(out_pipe[0]);
        close(err_pipe[0]);
        writer.join();
        std::string err = trim(stderr_text);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (!err.empty()) log_warn("ffmpeg decode failed: " + err.substr(0, 500));
            return {400, "Audio decoding failed; unsupported or corrupt audio."};
        }
        if (bytes.empty()) {
            if (!err.empty()) log_warn("ffmpeg decode failed: " + err.substr(0, 500));
            return {400, "Audio decoding failed; unsupported or corrupt audio."};
        }
        size_t usable = bytes.size() - (bytes.size() % sizeof(float));
        out->resize(usable / sizeof(float));
        if (usable) std::memcpy(out->data(), bytes.data(), usable);
        if (out->size() > max_samples) {
            out->clear();
            return {413, "Audio exceeds the maximum decoded duration (" +
                             format_seconds_zero(max_samples / 16000.0) + "s)."};
        }
        for (float& s : *out) {
            if (!std::isfinite(s)) s = 0.0f;
            else if (s > 1.0f) s = 1.0f;
            else if (s < -1.0f) s = -1.0f;
        }
        return {200, ""};
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    if (!reaped) {
        int wstatus = 0;
        while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    }
    close(out_pipe[0]);
    close(err_pipe[0]);
    writer.join();
    if (too_long) {
        return {413, "Audio exceeds the maximum decoded duration (" +
                        format_seconds_zero(max_samples / 16000.0) + "s)."};
    }
    if (timed_out) return {408, "ffmpeg audio decoding timed out"};
    return {400, "Audio decoding failed; unsupported or corrupt audio."};
}

std::optional<std::string> detect_running_game() {
    DIR* dir = opendir("/proc");
    if (!dir) return std::nullopt;
    std::optional<std::string> found;
    while (struct dirent* ent = readdir(dir)) {
        if (!ent->d_name[0] || !std::isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
        auto raw = read_file(fs::path("/proc") / ent->d_name / "cmdline");
        if (!raw) continue;
        std::string data = *raw;
        if (data.empty()) continue;
        if (data.find("SteamLaunch") != std::string::npos && data.find("AppId=") != std::string::npos) {
            size_t pos = 0;
            while (pos < data.size()) {
                size_t end = data.find('\0', pos);
                std::string part = data.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                if (starts_with(part, "AppId=")) {
                    found = "steam:" + part;
                    closedir(dir);
                    return found;
                }
                if (end == std::string::npos) break;
                pos = end + 1;
            }
            found = "steam:game";
            closedir(dir);
            return found;
        }
        if (data.find("wine64-preloader") != std::string::npos ||
            data.find("wine-preloader") != std::string::npos) {
            found = "proton/wine";
            closedir(dir);
            return found;
        }
    }
    closedir(dir);
    return std::nullopt;
}

class AsrServer {
public:
    explicit AsrServer(ServerConfig cfg)
        : cfg_(std::move(cfg)),
          engine_(cfg_.asr_path.string(), cfg_.num_threads, cfg_.default_language,
                  cfg_.hotwords) {
        double max_audio = std::isfinite(cfg_.max_audio_seconds)
                               ? std::clamp(cfg_.max_audio_seconds, 1.0, 86400.0)
                               : 1800.0;
        double samples_d = max_audio * 16000.0;
        size_t max_possible_samples = std::numeric_limits<size_t>::max() / sizeof(float);
        if (!std::isfinite(samples_d) || samples_d >= static_cast<double>(max_possible_samples)) {
            max_samples_ = max_possible_samples;
        } else {
            max_samples_ = static_cast<size_t>(samples_d);
        }
        if (cfg_.max_upload_bytes > std::numeric_limits<size_t>::max() - kBodyLimitOverhead) {
            max_body_ = std::numeric_limits<size_t>::max();
        } else {
            max_body_ = cfg_.max_upload_bytes + kBodyLimitOverhead;
        }
    }

    ~AsrServer() {
        stop_reaper();
        engine_.unload();
        trim_malloc();
    }

    int run() {
        if (!is_loopback_host(cfg_.host) && cfg_.api_token.empty()) {
            std::cerr << "Refusing to bind non-loopback host '" << cfg_.host
                      << "' without VOICE_API_TOKEN / server.api_token set; the ASR endpoints are "
                         "unauthenticated by default.\n";
            return 1;
        }
        if (cfg_.enable_asr && !cfg_.lazy_load) {
            std::string err;
            std::lock_guard<std::mutex> lock(op_mu_);
            if (!load_model(&err)) {
                log_error("Eager ASR load failed; continuing unloaded (lazy): " + err);
            }
        } else {
            log_info(std::string("Ready in low-RAM lazy mode | asr=") +
                     (cfg_.enable_asr ? cfg_.model_id : "disabled") + " | idle_unload=" +
                     format_seconds_zero(cfg_.idle_unload_seconds) + "s | threads=" +
                     std::to_string(cfg_.num_threads) + " | rss=" +
                     std::to_string(current_rss_mb()) + " MB");
        }

        httplib::Server svr;
        setup_routes(svr);
        stop_reaper();
        reaper_stop_ = false;
        reaper_thread_ = std::thread([this]() { reaper_loop(); });
        bool bound = svr.bind_to_port(cfg_.host, cfg_.port);
        if (!bound) {
            log_error("Failed to bind " + cfg_.host + ":" + std::to_string(cfg_.port));
            stop_reaper();
            return 1;
        }
        log_info("Deckvox local ASR server listening on http://" + cfg_.host + ":" +
                 std::to_string(cfg_.port) + " | model=" + cfg_.model_id);
        svr.listen_after_bind();
        stop_reaper();
        engine_.unload();
        trim_malloc();
        return 0;
    }

private:
    void load_vad_unused() {}

    // Caller must hold op_mu_ for the duration of load/transcribe/unload so
    // transcribe.cpp compute stays serialized across sessions.
    bool load_model(std::string* err) {
        if (!cfg_.enable_asr) {
            if (err) *err = "ASR engine is disabled";
            return false;
        }
        if (engine_.loaded()) {
            touch_used();
            return true;
        }
        {
            std::lock_guard<std::mutex> sl(state_mu_);
            loading_ = true;
        }
        bool ok = engine_.load(err);
        {
            std::lock_guard<std::mutex> sl(state_mu_);
            loading_ = false;
            if (ok) {
                last_load_seconds_ = engine_.last_load_seconds();
            }
        }
        if (ok) touch_used();
        return ok;
    }

    void touch_used() {
        std::lock_guard<std::mutex> sl(state_mu_);
        last_used_ = monotonic_seconds();
    }

    bool unload_model(const std::string& reason) {
        if (reason == "idle" && cfg_.idle_unload_seconds > 0) {
            std::lock_guard<std::mutex> sl(state_mu_);
            if (monotonic_seconds() - last_used_ < cfg_.idle_unload_seconds) return false;
        }
        double before = current_rss_mb();
        engine_.unload();
        trim_malloc();
        double after = current_rss_mb();
        log_info("Unloaded ASR (" + reason + ") | rss " + std::to_string(before).substr(0, 5) +
                 " MB -> " + std::to_string(after).substr(0, 5) + " MB");
        return true;
    }

    void stop_reaper() {
        reaper_stop_ = true;
        if (reaper_thread_.joinable()) reaper_thread_.join();
    }

    void reaper_loop() {
        while (!reaper_stop_) {
            double poll = cfg_.idle_unload_seconds > 0
                              ? std::min(10.0, std::max(1.0, cfg_.idle_unload_seconds / 4.0))
                              : 10.0;
            for (int i = 0; i < static_cast<int>(poll * 10) && !reaper_stop_; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (reaper_stop_) break;
            if (!engine_.loaded()) continue;
            double now = monotonic_seconds();
            double idle_for = 0.0;
            {
                std::lock_guard<std::mutex> sl(state_mu_);
                idle_for = now - last_used_;
            }
            if (cfg_.idle_unload_seconds > 0 && idle_for >= cfg_.idle_unload_seconds) {
                std::lock_guard<std::mutex> lock(op_mu_);
                if (engine_.loaded()) unload_model("idle");
            } else if (cfg_.game_auto_unload && idle_for >= cfg_.game_unload_grace_seconds) {
                auto game = detect_running_game();
                if (game) {
                    std::lock_guard<std::mutex> lock(op_mu_);
                    bool still_idle = false;
                    {
                        std::lock_guard<std::mutex> sl(state_mu_);
                        still_idle = (monotonic_seconds() - last_used_) >= cfg_.game_unload_grace_seconds;
                    }
                    if (still_idle && engine_.loaded()) unload_model("game:" + *game);
                }
            }
        }
    }

    bool guard(const httplib::Request& req, httplib::Response& res) {
        std::string host_header = header_ci(req, "Host");
        auto hostname = authority_hostname(host_header);
        if (!hostname) {
            set_openai_error(res, 403, "Missing Host header");
            return false;
        }
        std::string bind_host = lower(strip_brackets(cfg_.host));
        bool wildcard = bind_host == "0.0.0.0" || bind_host == "::" || bind_host.empty();
        std::set<std::string> allowed;
        if (!wildcard && !is_loopback_host(cfg_.host)) {
            allowed.insert(bind_host);
        }
        if (!wildcard && !is_loopback_host(*hostname) && !allowed.count(*hostname)) {
            set_openai_error(res, 403, "Host '" + *hostname + "' is not allowed");
            return false;
        }
        std::string origin = header_ci(req, "Origin");
        if (!origin.empty()) {
            auto origin_host = origin_hostname(origin);
            if (!origin_host ||
                !(is_loopback_host(*origin_host) || allowed.count(*origin_host) || wildcard)) {
                set_openai_error(res, 403, "Cross-origin requests are not allowed");
                return false;
            }
        }
        if (!cfg_.api_token.empty()) {
            std::string auth = header_ci(req, "Authorization");
            std::string provided;
            if (auth.size() >= 7 && lower(std::string_view(auth).substr(0, 7)) == "bearer ") {
                provided = trim(auth.substr(7));
            }
            if (provided.empty() || !constant_time_equal(provided, cfg_.api_token)) {
                set_openai_error(res, 401, "Missing or invalid API token");
                return false;
            }
        }
        std::string cl = trim(header_ci(req, "Content-Length"));
        if (!cl.empty() && std::all_of(cl.begin(), cl.end(), [](unsigned char c) { return std::isdigit(c); })) {
            size_t nz = cl.find_first_not_of('0');
            std::string norm = (nz == std::string::npos) ? "0" : cl.substr(nz);
            errno = 0;
            unsigned long long len = std::strtoull(norm.c_str(), nullptr, 10);
            if (errno == ERANGE || len > max_body_) {
                set_openai_error(res, 413, "Request body exceeds maximum allowed size (" +
                                              std::to_string(cfg_.max_upload_bytes / (1024 * 1024)) + " MB).");
                return false;
            }
        }
        return true;
    }

    std::string effective_language(const std::string& language) const {
        std::string l = trim(language);
        if (l.empty()) l = cfg_.default_language;
        return l;
    }

    void handle_health(const httplib::Request&, httplib::Response& res) {
        bool loaded = engine_.loaded();
        bool loading = false;
        double last_used = 0.0;
        double last_load = 0.0;
        {
            std::lock_guard<std::mutex> sl(state_mu_);
            loading = loading_;
            last_used = last_used_;
            last_load = last_load_seconds_;
        }
        json body;
        body["status"] = "ok";
        body["version"] = kVersion;
        body["asr_enabled"] = cfg_.enable_asr;
        body["asr_loaded"] = loaded;
        body["asr_loading"] = loading;
        if (cfg_.enable_asr) body["asr_model"] = cfg_.model_id;
        else body["asr_model"] = nullptr;
        body["lazy_load"] = cfg_.lazy_load;
        body["idle_unload_seconds"] = cfg_.idle_unload_seconds;
        body["game_auto_unload"] = cfg_.game_auto_unload;
        if (loaded) body["idle_seconds"] = round_to(std::max(0.0, monotonic_seconds() - last_used), 1);
        else body["idle_seconds"] = nullptr;
        if (last_load > 0.0) body["last_load_seconds"] = round_to(last_load, 3);
        else body["last_load_seconds"] = nullptr;
        body["num_threads"] = cfg_.num_threads;
        if (!cfg_.default_language.empty()) body["language"] = cfg_.default_language;
        else body["language"] = nullptr;
        body["current_rss_mb"] = round_to(current_rss_mb(), 1);
        body["peak_rss_mb"] = round_to(peak_rss_mb(), 1);
        res.set_content(body.dump(), "application/json");
    }

    void handle_models(const httplib::Request&, httplib::Response& res) {
        json body = {{"object", "list"},
                     {"data", json::array({{{"id", cfg_.model_id},
                                            {"object", "model"},
                                            {"created", 0},
                                            {"owned_by", "deckvox"}}})}};
        res.set_content(body.dump(), "application/json");
    }

    void handle_load(const httplib::Request&, httplib::Response& res) {
        if (!cfg_.enable_asr) {
            set_audio_error(res, {503, "ASR engine is disabled"});
            return;
        }
        bool already = false;
        double load_sec = 0.0;
        std::string err;
        {
            std::lock_guard<std::mutex> lock(op_mu_);
            already = engine_.loaded();
            if (!load_model(&err)) {
                log_error("ASR model load failed: " + err);
                set_audio_error(res, {503, err.empty() ? "ASR model failed to load; see server logs" : err});
                return;
            }
            std::lock_guard<std::mutex> sl(state_mu_);
            load_sec = last_load_seconds_;
        }
        json body = {{"status", "ready"},
                     {"loaded", true},
                     {"already_loaded", already},
                     {"asr_model", cfg_.model_id},
                     {"load_seconds", already ? 0.0 : round_to(load_sec, 3)},
                     {"current_rss_mb", round_to(current_rss_mb(), 1)}};
        res.set_content(body.dump(), "application/json");
    }

    void handle_unload(const httplib::Request&, httplib::Response& res) {
        bool unloaded = false;
        {
            std::lock_guard<std::mutex> lock(op_mu_);
            if (engine_.loaded()) unloaded = unload_model("manual");
        }
        json body = {{"status", "unloaded"},
                     {"loaded", false},
                     {"unloaded", unloaded},
                     {"current_rss_mb", round_to(current_rss_mb(), 1)}};
        res.set_content(body.dump(), "application/json");
    }

    bool transcribe_samples(std::vector<float>& samples, const std::string& model_name,
                            const std::string& response_format, const std::string& language,
                            httplib::Response& res) {
        if (!cfg_.enable_asr) {
            set_audio_error(res, {503, "ASR engine is disabled"});
            return false;
        }
        if (!kSupportedFormats.count(response_format)) {
            set_audio_error(res, {400, "Unsupported response_format '" + response_format +
                                           "'; supported: ['json', 'text', 'verbose_json']"});
            return false;
        }
        std::string eff_lang = effective_language(language);
        if (samples.empty()) {
            if (response_format == "text") {
                res.set_content("", "text/plain");
            } else if (response_format == "verbose_json") {
                json body = {{"task", "transcribe"},
                             {"language", eff_lang.empty() ? "en" : eff_lang},
                             {"duration", 0.0},
                             {"text", ""},
                             {"words", json::array()},
                             {"segments", json::array()}};
                res.set_content(body.dump(), "application/json");
            } else {
                json body = {{"text", ""}, {"model", model_name}, {"audio_seconds", 0.0},
                             {"latency_ms", 0.0}, {"rtf", 0.0}};
                res.set_content(body.dump(), "application/json");
            }
            return true;
        }
        if (samples.size() > max_samples_) {
            set_audio_error(res, {413, "Audio exceeds the maximum decoded duration (" +
                                           format_seconds_zero(cfg_.max_audio_seconds) + "s)."});
            return false;
        }
        for (float& s : samples) {
            if (!std::isfinite(s)) s = 0.0f;
            else if (s > 1.0f) s = 1.0f;
            else if (s < -1.0f) s = -1.0f;
        }
        double audio_dur = samples.size() / 16000.0;
        std::lock_guard<std::mutex> lock(op_mu_);
        std::string load_err;
        if (!load_model(&load_err)) {
            set_audio_error(res, {503, load_err.empty() ? "ASR model failed to load; see server logs" : load_err});
            return false;
        }
        std::string text;
        std::string decode_err;
        double elapsed = 0.0;
        bool ok = engine_.transcribe(samples, eff_lang, &text, &decode_err, &elapsed);
        touch_used();
        if (!ok) {
            log_error("ASR decode failed: " + decode_err);
            set_audio_error(res, {503, "ASR engine failed to decode audio; see server logs"});
            return false;
        }
        double rtf = audio_dur > 0 ? round_to(elapsed / audio_dur, 3) : 0.0;
        if (response_format == "text") {
            res.set_content(text, "text/plain");
        } else if (response_format == "verbose_json") {
            json body = {{"task", "transcribe"},
                         {"language", eff_lang.empty() ? "en" : eff_lang},
                         {"duration", round_to(audio_dur, 3)},
                         {"text", text},
                         {"words", json::array()},
                         {"segments", json::array()}};
            res.set_content(body.dump(), "application/json");
        } else {
            json body = {{"text", text},
                         {"model", model_name},
                         {"audio_seconds", round_to(audio_dur, 3)},
                         {"latency_ms", round_to(elapsed * 1000.0, 1)},
                         {"rtf", rtf}};
            res.set_content(body.dump(), "application/json");
        }
        return true;
    }

    void handle_transcriptions(const httplib::Request& req, httplib::Response& res) {
        if (!cfg_.enable_asr) {
            set_audio_error(res, {503, "ASR engine is disabled"});
            return;
        }
        const httplib::MultipartFormData* file_part = nullptr;
        std::string model = cfg_.model_id;
        std::string response_format = "json";
        std::string language;
        for (const auto& [name, part] : req.files) {
            if (name == "file" && file_part == nullptr) file_part = &part;
            else if (name == "model") model = part.content;
            else if (name == "response_format") response_format = part.content;
            else if (name == "language") language = part.content;
        }
        if (!file_part) {
            if (!kSupportedFormats.count(response_format)) {
                set_audio_error(res, {400, "Unsupported response_format '" + response_format +
                                               "'; supported: ['json', 'text', 'verbose_json']"});
                return;
            }
            set_audio_error(res, {422, "Request validation failed: file field is required"});
            return;
        }
        if (!kSupportedFormats.count(response_format)) {
            set_audio_error(res, {400, "Unsupported response_format '" + response_format +
                                           "'; supported: ['json', 'text', 'verbose_json']"});
            return;
        }
        if (file_part->content.size() > cfg_.max_upload_bytes) {
            set_audio_error(res, {413, "Audio upload exceeds maximum allowed size (" +
                                           std::to_string(cfg_.max_upload_bytes / (1024 * 1024)) + " MB)."});
            return;
        }
        if (file_part->content.empty()) {
            set_audio_error(res, {400, "Empty audio upload"});
            return;
        }
        std::vector<float> samples;
        ApiError err = decode_audio_to_16k(file_part->content, max_samples_, cfg_.ffmpeg_timeout, &samples);
        if (err.status != 200) {
            set_audio_error(res, err);
            return;
        }
        transcribe_samples(samples, model, response_format, language, res);
    }

    void handle_pcm16(const httplib::Request& req, httplib::Response& res) {
        if (!cfg_.enable_asr) {
            set_audio_error(res, {503, "ASR engine is disabled"});
            return;
        }
        std::string response_format = query_param(req, "response_format", "json");
        std::string language = query_param(req, "language", "");
        if (!kSupportedFormats.count(response_format)) {
            set_audio_error(res, {400, "Unsupported response_format '" + response_format +
                                           "'; supported: ['json', 'text', 'verbose_json']"});
            return;
        }
        if (req.body.size() > cfg_.max_upload_bytes) {
            set_audio_error(res, {413, "PCM payload exceeds maximum allowed size (" +
                                           std::to_string(cfg_.max_upload_bytes / (1024 * 1024)) + " MB)."});
            return;
        }
        if (req.body.size() < 2) {
            set_audio_error(res, {400, "Empty PCM payload"});
            return;
        }
        size_t usable = req.body.size() - (req.body.size() % 2);
        size_t n_samples = usable / 2;
        if (n_samples > max_samples_) {
            set_audio_error(res, {413, "Audio exceeds the maximum decoded duration (" +
                                           format_seconds_zero(cfg_.max_audio_seconds) + "s)."});
            return;
        }
        std::vector<float> samples;
        samples.reserve(n_samples);
        for (size_t i = 0; i + 1 < usable; i += 2) {
            int16_t v = static_cast<int16_t>(static_cast<unsigned char>(req.body[i]) |
                                             (static_cast<unsigned char>(req.body[i + 1]) << 8));
            samples.push_back(static_cast<float>(v) / 32768.0f);
        }
        transcribe_samples(samples, cfg_.model_id, response_format, language, res);
    }

    void setup_routes(httplib::Server& svr) {
        svr.set_payload_max_length(max_body_);
        svr.set_read_timeout(30, 0);
        svr.set_write_timeout(120, 0);
        svr.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            if (!guard(req, res)) return httplib::Server::HandlerResponse::Handled;
            return httplib::Server::HandlerResponse::Unhandled;
        });
        svr.set_error_handler([this](const httplib::Request& req, httplib::Response& res) {
            // Transform framework errors (404/405/413 etc.) into the OpenAI envelope.
            if (res.status == 404) {
                static const std::set<std::string> get_paths = {"/health", "/v1/models"};
                static const std::set<std::string> post_paths = {
                    "/v1/models/load", "/v1/models/unload", "/v1/audio/transcriptions",
                    "/v1/audio/transcriptions/pcm16"};
                if (get_paths.count(req.path) && req.method == "POST") {
                    set_openai_error(res, 405, "Method Not Allowed", "GET, HEAD");
                    return httplib::Server::HandlerResponse::Handled;
                }
                if (post_paths.count(req.path) && (req.method == "GET" || req.method == "HEAD")) {
                    set_openai_error(res, 405, "Method Not Allowed", "POST");
                    return httplib::Server::HandlerResponse::Handled;
                }
                set_openai_error(res, 404, "Not found");
                return httplib::Server::HandlerResponse::Handled;
            }
            // If this is already an envelope from our handlers, keep it.
            if (!res.body.empty() && res.body.find("\"error\"") != std::string::npos &&
                res.body.find("\"code\"") != std::string::npos) {
                return httplib::Server::HandlerResponse::Unhandled;
            }
            int status = res.status;
            std::string msg;
            if (status == 413) {
                msg = "Request body exceeds maximum allowed size (" +
                      std::to_string(cfg_.max_upload_bytes / (1024 * 1024)) + " MB).";
            } else if (status == 400) {
                msg = "Bad request";
            } else if (status == 405) {
                msg = "Method Not Allowed";
            } else if (status == 404) {
                msg = "Not found";
            } else if (status >= 500) {
                msg = "Internal server error";
            } else {
                msg = res.reason.empty() ? "Request error" : res.reason;
            }
            std::string allow = res.get_header_value("Allow");
            set_openai_error(res, status, msg, allow);
            return httplib::Server::HandlerResponse::Handled;
        });
        svr.Get("/health", [this](const httplib::Request& req, httplib::Response& res) {
            handle_health(req, res);
        });
        svr.Get("/v1/models", [this](const httplib::Request& req, httplib::Response& res) {
            handle_models(req, res);
        });
        svr.Post("/v1/models/load", [this](const httplib::Request& req, httplib::Response& res) {
            handle_load(req, res);
        });
        svr.Post("/v1/models/unload", [this](const httplib::Request& req, httplib::Response& res) {
            handle_unload(req, res);
        });
        svr.Post("/v1/audio/transcriptions",
                 [this](const httplib::Request& req, httplib::Response& res) {
                     handle_transcriptions(req, res);
                 });
        svr.Post("/v1/audio/transcriptions/pcm16",
                 [this](const httplib::Request& req, httplib::Response& res) {
                     handle_pcm16(req, res);
                 });
    }

    ServerConfig cfg_;
    Engine engine_;
    size_t max_samples_ = 16000 * 1800;
    size_t max_body_ = 26 * 1024 * 1024;
    std::mutex op_mu_;
    std::mutex state_mu_;
    bool loading_ = false;
    double last_used_ = 0.0;
    double last_load_seconds_ = 0.0;
    std::atomic<bool> reaper_stop_{false};
    std::thread reaper_thread_;
};

}  // namespace

int run_server() {
    init_logging("VOICE_LOG_LEVEL");
    std::signal(SIGPIPE, SIG_IGN);
    ParsedToml parsed = parse_toml_file(config_path());
    if (!parsed.ok) {
        log_warn("Ignoring invalid config file " + config_path().string() + ": " + parsed.error);
    }
    const ConfigTable* server_cfg = section_dict(parsed.data, "server");
    const ConfigTable* dictation = section_dict(parsed.data, "dictation");

    ServerConfig cfg;
    cfg.models_dir = resolve_models_dir(*dictation, *server_cfg);
    cfg.asr_path = resolve_asr_model_path(*dictation, *server_cfg);
    cfg.model_id = engine_model_id(cfg.asr_path);
    cfg.enable_asr = cfg_bool(*server_cfg, "VOICE_ENABLE_ASR", "enable_asr", true);
    cfg.lazy_load = cfg_bool(*server_cfg, "VOICE_LAZY_LOAD", "lazy_load", true);
    cfg.idle_unload_seconds = std::max(0.0, cfg_float(*server_cfg, "VOICE_IDLE_UNLOAD_SECONDS", "idle_unload_seconds", 90.0));
    cfg.game_auto_unload = cfg_bool(*server_cfg, "VOICE_GAME_AUTO_UNLOAD", "game_auto_unload", true);
    cfg.game_unload_grace_seconds = std::max(0.0, cfg_float(*server_cfg, "VOICE_GAME_UNLOAD_GRACE_SECONDS", "game_unload_grace_seconds", 5.0));
    cfg.num_threads = static_cast<int>(std::max<int64_t>(1, cfg_int(*server_cfg, "VOICE_NUM_THREADS", "num_threads", 4)));
    double upload_mb = cfg_float(*server_cfg, "VOICE_MAX_UPLOAD_MB", "max_upload_mb", 25.0);
    if (!std::isfinite(upload_mb)) upload_mb = 25.0;
    upload_mb = std::clamp(upload_mb, 0.1, 1024.0);
    cfg.max_upload_bytes = static_cast<size_t>(upload_mb * 1024.0 * 1024.0);
    cfg.ffmpeg_timeout = std::max(1.0, cfg_float(*server_cfg, "VOICE_FFMPEG_TIMEOUT", "ffmpeg_timeout", 30.0));
    double max_audio = cfg_float(*server_cfg, "VOICE_MAX_AUDIO_SECONDS", "max_audio_seconds", 1800.0);
    if (!std::isfinite(max_audio)) max_audio = 1800.0;
    cfg.max_audio_seconds = std::clamp(max_audio, 1.0, 86400.0);
    cfg.hotwords = cfg_str(*server_cfg, "VOICE_HOTWORDS", "hotwords", "");
    cfg.default_language = trim(cfg_str(*server_cfg, "VOICE_LANGUAGE", "language", ""));
    cfg.host = strip_brackets(cfg_str(*server_cfg, "VOICE_HOST", "host", "127.0.0.1"));
    if (cfg.host.empty()) cfg.host = "127.0.0.1";
    cfg.port = static_cast<int>(cfg_int(*server_cfg, "VOICE_PORT", "port", 8765));
    if (cfg.port < 1 || cfg.port > 65535) {
        log_error("Invalid port " + std::to_string(cfg.port));
        return 1;
    }
    if (auto ev = env_value("VOICE_API_TOKEN"); ev && trim(*ev).empty()) {
        auto it = server_cfg->find("api_token");
        if (it != server_cfg->end() && it->second.is_string() && !trim(it->second.s).empty()) {
            log_warn("VOICE_API_TOKEN is set but empty; overriding non-empty [server].api_token and disabling auth");
        }
    }
    cfg.api_token = cfg_str(*server_cfg, "VOICE_API_TOKEN", "api_token", "");

    AsrServer app(std::move(cfg));
    return app.run();
}

}  // namespace deckvox
