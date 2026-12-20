#pragma once

#include "deckvox/common.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace deckvox {

class HudBridge {
public:
    struct Payload {
        bool visible = false;
        std::string state = "idle";
        std::string text;
        std::string hint;
        bool can_clear = false;
        bool can_repaste = false;
        int rms = -1;

        bool operator==(const Payload& o) const {
            return visible == o.visible && state == o.state && text == o.text && hint == o.hint &&
                   can_clear == o.can_clear && can_repaste == o.can_repaste && rms == o.rms;
        }
        bool operator!=(const Payload& o) const { return !(*this == o); }
    };

    HudBridge(fs::path runtime_dir, bool enabled, double idle_close_sec, std::string position,
              std::function<void(const std::string&)> on_action);
    ~HudBridge();

    HudBridge(const HudBridge&) = delete;
    HudBridge& operator=(const HudBridge&) = delete;

    void start();
    void update(bool visible, const std::string& state, const std::string& text = "",
                const std::string& hint = "", double auto_clear_sec = 0.0,
                std::optional<bool> can_clear = std::nullopt,
                std::optional<bool> can_repaste = std::nullopt,
                std::optional<int> rms = std::nullopt);
    void close();

    bool enabled() const { return enabled_.load(); }
    const fs::path& state_path() const { return state_path_; }

private:
    using Clock = std::chrono::steady_clock;

    fs::path state_path_;
    std::atomic<bool> enabled_{true};
    double idle_close_sec_ = 60.0;
    std::string position_ = "top";
    std::function<void(const std::string&)> on_action_;
    std::string hud_bin_;
    bool can_spawn_ = false;
    bool closing_ = false;
    bool wrote_state_file_ = false;
    bool reader_exited_ = false;
    bool spawn_requested_ = false;
    int signal_respawns_ = 0;
    Clock::time_point last_spawn_ts_{};
    std::optional<Clock::time_point> respawn_not_before_;
    int spawn_count_ = 0;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread timer_thread_;
    std::thread reader_thread_;
    bool threads_started_ = false;

    pid_t proc_pid_ = 0;
    int in_fd_ = -1;
    std::optional<Payload> last_payload_;
    int hide_gen_ = 0;
    std::optional<Clock::time_point> hide_deadline_;
    int idle_gen_ = 0;
    std::optional<Clock::time_point> idle_deadline_;
    std::vector<pid_t> expected_exits_;

    std::string write_state_json_locked(const Payload& payload);
    void push_stdin_locked(const std::string& raw_json);
    void spawn_locked();
    void terminate_current_locked();
    void dispatch_action_line(const std::string& line);
    void reader_loop(pid_t pid, int fd);
    void timer_loop();
    std::string spawn_binary() const;
};

}  // namespace deckvox
