#include "deckvox/hud_bridge.hpp"

#include "deckvox/daemon_helpers.hpp"

#include "json.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace deckvox {
namespace {
using json = nlohmann::json;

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
}

HudBridge::HudBridge(fs::path runtime_dir, bool enabled, double idle_close_sec, std::string position,
                     std::function<void(const std::string&)> on_action)
    : state_path_(std::move(runtime_dir) / "hud_state.json"),
      enabled_(enabled),
      idle_close_sec_(std::max(0.0, idle_close_sec)),
      position_(position == "bottom" ? "bottom" : "top"),
      on_action_(std::move(on_action)) {}

HudBridge::~HudBridge() { close(); }

std::string HudBridge::spawn_binary() const {
    std::error_code ec;
    fs::path exe_dir = base_dir();
    std::vector<fs::path> candidates = {
        exe_dir / "deckvox-hud",
        exe_dir.parent_path() / "deckvox-hud",
    };
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c, ec) && access(c.c_str(), X_OK) == 0) return c.string();
    }
    if (auto p = which("deckvox-hud")) return *p;
    return "";
}

void HudBridge::start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!enabled_ || closing_) return;
    hud_bin_ = spawn_binary();
    if (hud_bin_.empty()) {
        log_info("HUD disabled (deckvox-hud binary not found)");
        enabled_ = false;
        return;
    }
    auto disp = detect_display_env();
    if (!disp.count("WAYLAND_DISPLAY")) {
        log_warn("Wayland unavailable; HUD disabled (using desktop notifications instead)");
        enabled_ = false;
        return;
    }
    can_spawn_ = true;
    if (!threads_started_) {
        threads_started_ = true;
        timer_thread_ = std::thread([this]() { timer_loop(); });
    }
    // Write the initial hidden state and optionally spawn immediately when idle-close is disabled.
    Payload initial;
    std::string raw = write_state_json_locked(initial);
    last_payload_ = initial;
    (void)raw;
    if (idle_close_sec_ <= 0) {
        spawn_requested_ = true;
        cv_.notify_all();
    } else {
        log_info(std::string("Floating HUD ready in lazy low-RAM mode (backend=wayland, pos=") +
                 position_ + ", idle close=" +
                 std::to_string(static_cast<int>(idle_close_sec_)) + "s)");
    }
}

std::string HudBridge::write_state_json_locked(const Payload& payload) {
    json obj;
    obj["visible"] = payload.visible;
    obj["state"] = payload.state;
    obj["text"] = payload.text;
    obj["hint"] = payload.hint;
    obj["can_clear"] = payload.can_clear;
    obj["can_repaste"] = payload.can_repaste;
    obj["position"] = position_;
    if (payload.rms >= 0) obj["rms"] = payload.rms;
    std::string raw = obj.dump(-1, ' ', false, json::error_handler_t::replace);
    write_file_private(state_path_, raw, true);
    wrote_state_file_ = true;
    return raw;
}

void HudBridge::push_stdin_locked(const std::string& raw_json) {
    if (proc_pid_ <= 0 || in_fd_ < 0) return;
    std::string line = raw_json + "\n";
    size_t off = 0;
    auto deadline = Clock::now() + std::chrono::milliseconds(50);
    while (off < line.size()) {
        ssize_t n = ::write(in_fd_, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (Clock::now() >= deadline) {
                    log_debug("HUD stdin write timed out; dropping frame update");
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            break;
        }
        off += static_cast<size_t>(n);
    }
}

void HudBridge::spawn_locked() {
    if (!can_spawn_ || closing_ || proc_pid_ > 0 || reader_thread_.joinable()) return;
    auto disp_env = detect_display_env();
    if (!disp_env.count("WAYLAND_DISPLAY")) {
        log_warn("Wayland unavailable; HUD disabled (using desktop notifications instead)");
        enabled_ = false;
        can_spawn_ = false;
        return;
    }
    if (hud_bin_.empty()) hud_bin_ = spawn_binary();
    if (hud_bin_.empty()) {
        enabled_ = false;
        return;
    }
    std::map<std::string, std::string> child_env = disp_env;
    child_env["DICTATION_HUD_POSITION"] = position_;
    std::vector<std::string> env_storage = build_env_strings(child_env);
    std::vector<char*> cenvp;
    cenvp.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) cenvp.push_back(s.data());
    cenvp.push_back(nullptr);
    char* cargv[2] = {const_cast<char*>(hud_bin_.c_str()), nullptr};
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe2(in_pipe, O_CLOEXEC) != 0) {
        log_warn(std::string("Failed to start HUD overlay: pipe: ") + std::strerror(errno));
        enabled_ = false;
        return;
    }
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        log_warn(std::string("Failed to start HUD overlay: pipe: ") + std::strerror(errno));
        enabled_ = false;
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        log_warn(std::string("Failed to start HUD overlay: fork: ") + std::strerror(errno));
        enabled_ = false;
        return;
    }
    if (pid == 0) {
        setsid();
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        // Reset signal dispositions to defaults for the child.
        for (int sig : {SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGPIPE}) std::signal(sig, SIG_DFL);
#ifdef SIGURG
        std::signal(SIGURG, SIG_DFL);
#endif
        execve(cargv[0], cargv, cenvp.data());
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    proc_pid_ = pid;
    last_spawn_ts_ = Clock::now();
    respawn_not_before_.reset();
    in_fd_ = in_pipe[1];
    fcntl(in_fd_, F_SETFL, fcntl(in_fd_, F_GETFL, 0) | O_NONBLOCK);
    int out_fd = out_pipe[0];
    ++spawn_count_;
    reader_thread_ = std::thread([this, pid, out_fd]() { reader_loop(pid, out_fd); });
    if (last_payload_) {
        json obj;
        obj["visible"] = last_payload_->visible;
        obj["state"] = last_payload_->state;
        obj["text"] = last_payload_->text;
        obj["hint"] = last_payload_->hint;
        obj["can_clear"] = last_payload_->can_clear;
        obj["can_repaste"] = last_payload_->can_repaste;
        obj["position"] = position_;
        if (last_payload_->rms >= 0) obj["rms"] = last_payload_->rms;
        push_stdin_locked(obj.dump(-1, ' ', false, json::error_handler_t::replace));
    }
    log_info("Native Wayland LayerShell HUD started (pid=" + std::to_string(pid) + ", display=" +
             disp_env["WAYLAND_DISPLAY"] + ", pos=" + position_ + ", zero-polling)");
}

void HudBridge::dispatch_action_line(const std::string& line) {
    std::string action;
    if (!line.empty() && line[0] == '{') {
        try {
            json parsed = json::parse(line);
            if (parsed.is_object() && parsed.contains("action") && parsed["action"].is_string()) {
                action = trim(parsed["action"].get<std::string>());
            }
        } catch (const std::exception&) {
        }
    } else {
        size_t pos = line.find("DECKVOX_ACTION:");
        if (pos != std::string::npos) action = trim(line.substr(pos + std::strlen("DECKVOX_ACTION:")));
    }
    if (action.empty()) {
        log_debug("HUD: " + line);
        return;
    }
    if (action != "clear_last" && action != "paste_last") {
        log_warn("Ignoring disallowed HUD action: " + action);
        return;
    }
    if (on_action_) {
        try {
            on_action_(action);
        } catch (const std::exception& e) {
            log_warn(std::string("HUD action callback failed (") + action + "): " + e.what());
        }
    }
}

void HudBridge::reader_loop(pid_t pid, int fd) {
    constexpr size_t kMaxHudLineBytes = 64 * 1024;
    std::string buffer;
    bool discarding_line = false;
    char chunk[4096];
    bool eof = false;
    while (!eof) {
        ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            size_t start = 0;
            const size_t nbytes = static_cast<size_t>(n);
            for (size_t i = 0; i < nbytes; ++i) {
                if (chunk[i] == '\n') {
                    if (discarding_line) {
                        discarding_line = false;
                    } else {
                        size_t seg_len = i - start;
                        if (buffer.size() + seg_len <= kMaxHudLineBytes) {
                            buffer.append(chunk + start, seg_len);
                            std::string line = trim(buffer);
                            if (!line.empty()) dispatch_action_line(line);
                        } else {
                            log_warn("Dropping oversized HUD stdout line");
                        }
                        buffer.clear();
                    }
                    start = i + 1;
                }
            }
            if (!discarding_line && start < nbytes) {
                size_t rem = nbytes - start;
                if (buffer.size() + rem > kMaxHudLineBytes) {
                    log_warn("Dropping oversized HUD stdout line");
                    buffer.clear();
                    discarding_line = true;
                } else {
                    buffer.append(chunk + start, rem);
                }
            }
        } else if (n == 0) {
            eof = true;
        } else if (errno == EINTR) {
            continue;
        } else {
            eof = true;
        }
    }
    if (!discarding_line && !trim(buffer).empty()) dispatch_action_line(trim(buffer));
    ::close(fd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    int rc = -1;
    if (WIFEXITED(status)) rc = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) rc = -WTERMSIG(status);
    std::lock_guard<std::mutex> lock(mu_);
    bool expected = std::find(expected_exits_.begin(), expected_exits_.end(), pid) != expected_exits_.end();
    if (expected) expected_exits_.erase(std::remove(expected_exits_.begin(), expected_exits_.end(), pid),
                                        expected_exits_.end());
    if (proc_pid_ == pid) {
        proc_pid_ = 0;
        if (in_fd_ >= 0) {
            ::close(in_fd_);
            in_fd_ = -1;
        }
    }
    reader_exited_ = true;
    if (!closing_ && !expected) {
        if (last_spawn_ts_.time_since_epoch().count() > 0 &&
            (Clock::now() - last_spawn_ts_) >= std::chrono::seconds(5)) {
            signal_respawns_ = 0;
        }
        if ((rc == -SIGUSR1 || rc == -SIGUSR2
#ifdef SIGURG
             || rc == -SIGURG
#endif
             ) &&
            signal_respawns_ < 5) {
            signal_respawns_++;
            log_warn("Floating HUD interrupted by signal (rc=" + std::to_string(rc) +
                     "); respawning if visible");
            if (last_payload_ && last_payload_->visible && can_spawn_) {
                spawn_requested_ = true;
                respawn_not_before_ = Clock::now() + std::chrono::milliseconds(100);
            }
        } else {
            log_warn("Floating HUD exited unexpectedly (rc=" + std::to_string(rc) +
                     "); falling back to desktop notifications");
            enabled_ = false;
        }
    }
    cv_.notify_all();
}

void HudBridge::terminate_current_locked() {
    if (proc_pid_ <= 0) return;
    pid_t pid = proc_pid_;
    expected_exits_.push_back(pid);
    if (in_fd_ >= 0) {
        ::close(in_fd_);
        in_fd_ = -1;
    }
    kill(pid, SIGTERM);
    proc_pid_ = 0;
}

void HudBridge::timer_loop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!closing_) {
        // The reader thread never respawns itself. Reap it here (outside the lock)
        // before allowing a new HUD process to be launched.
        if (reader_exited_ && reader_thread_.joinable()) {
            std::thread old_reader = std::move(reader_thread_);
            reader_exited_ = false;
            lock.unlock();
            old_reader.join();
            lock.lock();
            continue;
        }
        if (spawn_requested_) {
            if (closing_ || !can_spawn_ || proc_pid_ > 0) {
                spawn_requested_ = false;
                respawn_not_before_.reset();
            } else if (!reader_thread_.joinable()) {
                if (respawn_not_before_ && Clock::now() < *respawn_not_before_) {
                    cv_.wait_until(lock, *respawn_not_before_);
                    continue;
                }
                spawn_requested_ = false;
                respawn_not_before_.reset();
                spawn_locked();
                continue;
            }
        }
        auto now = Clock::now();
        std::optional<Clock::time_point> next;
        if (hide_deadline_ && (!next || *hide_deadline_ < *next)) next = hide_deadline_;
        if (idle_deadline_ && (!next || *idle_deadline_ < *next)) next = idle_deadline_;
        if (next) {
            if (*next > now) {
                cv_.wait_until(lock, *next);
                continue;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(20));
            if (closing_) break;
            now = Clock::now();
        } else {
            cv_.wait_for(lock, std::chrono::milliseconds(500));
            continue;
        }
        if (hide_deadline_ && Clock::now() >= *hide_deadline_) {
            hide_deadline_.reset();
            if (!closing_ && enabled_) {
                Payload hidden;
                if (!last_payload_ || *last_payload_ != hidden) {
                    std::string raw = write_state_json_locked(hidden);
                    last_payload_ = hidden;
                    push_stdin_locked(raw);
                }
                if (can_spawn_ && idle_close_sec_ > 0 && proc_pid_ > 0) {
                    idle_gen_++;
                    idle_deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                                          std::chrono::duration<double>(idle_close_sec_));
                }
            }
        }
        if (idle_deadline_ && Clock::now() >= *idle_deadline_) {
            idle_deadline_.reset();
            if (!closing_ && proc_pid_ > 0 && (!last_payload_ || !last_payload_->visible)) {
                terminate_current_locked();
                log_info("Closed idle HUD overlay to reclaim RAM");
            }
        }
    }
}

void HudBridge::update(bool visible, const std::string& state, const std::string& text,
                       const std::string& hint, double auto_clear_sec,
                       std::optional<bool> can_clear, std::optional<bool> can_repaste,
                       std::optional<int> rms) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!enabled_ || closing_) return;
    bool eff_can_clear;
    if (can_clear.has_value()) {
        eff_can_clear = *can_clear && visible;
    } else {
        eff_can_clear = visible && state != "idle" && last_payload_ && last_payload_->can_clear;
    }
    bool eff_can_repaste;
    if (can_repaste.has_value()) {
        eff_can_repaste = *can_repaste && visible;
    } else {
        eff_can_repaste = visible && state == "committed" && last_payload_ && last_payload_->can_repaste;
    }
    int eff_rms;
    if (rms.has_value()) {
        eff_rms = (visible && *rms >= 0) ? *rms : -1;
    } else {
        eff_rms = (visible && (state == "listening" || state == "speaking") && last_payload_ &&
                   last_payload_->rms >= 0)
                      ? last_payload_->rms
                      : -1;
    }
    Payload payload{visible, state, text, hint, eff_can_clear, eff_can_repaste, eff_rms};
    hide_gen_++;
    hide_deadline_.reset();
    if (visible) {
        idle_gen_++;
        idle_deadline_.reset();
    }
    std::optional<std::string> raw_json;
    if (!last_payload_ || payload != *last_payload_) {
        raw_json = write_state_json_locked(payload);
        last_payload_ = payload;
    }
    if (visible && can_spawn_ && proc_pid_ <= 0) {
        spawn_requested_ = true;
    } else if (raw_json) {
        push_stdin_locked(*raw_json);
    }
    if (!visible && can_spawn_ && idle_close_sec_ > 0 && proc_pid_ > 0) {
        idle_gen_++;
        idle_deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                              std::chrono::duration<double>(idle_close_sec_));
    }
    if (auto_clear_sec > 0) {
        hide_deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                             std::chrono::duration<double>(auto_clear_sec));
    }
    cv_.notify_all();
}

void HudBridge::close() {
    std::thread reader_to_join;
    std::thread timer_to_join;
    pid_t stopped_pid = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closing_) return;
        closing_ = true;
        spawn_requested_ = false;
        hide_deadline_.reset();
        idle_deadline_.reset();
        if (proc_pid_ > 0) {
            stopped_pid = proc_pid_;
            expected_exits_.push_back(proc_pid_);
            if (in_fd_ >= 0) {
                ::close(in_fd_);
                in_fd_ = -1;
            }
            proc_pid_ = 0;
            kill(stopped_pid, SIGTERM);
        }
        cv_.notify_all();
        if (reader_thread_.joinable() && reader_thread_.get_id() != std::this_thread::get_id()) {
            reader_to_join = std::move(reader_thread_);
        }
        if (timer_thread_.joinable() && timer_thread_.get_id() != std::this_thread::get_id()) {
            timer_to_join = std::move(timer_thread_);
        }
    }
    if (timer_to_join.joinable()) timer_to_join.join();
    if (reader_to_join.joinable()) reader_to_join.join();
    if (stopped_pid > 0) {
        int status = 0;
        bool reaped = false;
        // Give the child a moment to exit cleanly, then force it.
        for (int i = 0; i < 20; ++i) {
            pid_t w = waitpid(stopped_pid, &status, WNOHANG);
            if (w == stopped_pid || (w < 0 && errno != EINTR)) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        if (!reaped) {
            kill(stopped_pid, SIGKILL);
            while (waitpid(stopped_pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }
    std::error_code ec;
    if (wrote_state_file_) fs::remove(state_path_, ec);
}

}  // namespace deckvox
