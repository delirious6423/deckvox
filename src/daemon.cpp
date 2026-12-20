#include "deckvox/daemon.hpp"
#include "deckvox/hud_bridge.hpp"

#include "deckvox/commands.hpp"
#include "deckvox/common.hpp"
#include "deckvox/config.hpp"
#include "httplib.h"
#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace deckvox {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

std::atomic<int> g_signal_pipe_wr{-1};
static_assert(std::atomic<int>::is_always_lock_free, "atomic<int> must be lock-free for signal handler");
volatile sig_atomic_t g_sig_quit = 0;
volatile sig_atomic_t g_sig_toggle = 0;
volatile sig_atomic_t g_sig_stop = 0;
volatile sig_atomic_t g_sig_cli = 0;

void daemon_signal_handler(int signum) {
    int saved_errno = errno;
    if (signum == SIGUSR1) g_sig_toggle = 1;
    else if (signum == SIGUSR2) g_sig_stop = 1;
#ifdef SIGURG
    else if (signum == SIGURG) g_sig_cli = 1;
#endif
    else if (signum == SIGTERM || signum == SIGINT) g_sig_quit = 1;
    else {
        errno = saved_errno;
        return;
    }
    int fd = g_signal_pipe_wr.load(std::memory_order_relaxed);
    if (fd >= 0) {
        char c = '!';
        ssize_t ignored = ::write(fd, &c, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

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

double now_sec() {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

double round3(double v) { return std::round(v * 1000.0) / 1000.0; }

bool is_pure_punctuation(const std::string& text) {
    if (text.empty()) return false;
    for (char32_t cp : utf8_codepoints(text)) {
        if (cp == '\n' || cp == '\r' || cp == '\t') continue;
        if (cp < 0x80) {
            if (!std::ispunct(static_cast<unsigned char>(cp))) return false;
            continue;
        }
        if ((cp >= 0x2000 && cp <= 0x206F) || (cp >= 0x3000 && cp <= 0x303F) ||
            (cp >= 0xFE10 && cp <= 0xFE1F) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
            (cp >= 0xFF01 && cp <= 0xFF0F) || (cp >= 0xFF1A && cp <= 0xFF20) ||
            (cp >= 0xFF3B && cp <= 0xFF40) || (cp >= 0xFF5B && cp <= 0xFF65) ||
            (cp >= 0x00A1 && cp <= 0x00BF) || (cp >= 0x0600 && cp <= 0x060F) ||
            (cp >= 0x1F000 && cp <= 0x1FAFF)) {
            continue;
        }
        return false;
    }
    return true;
}

bool is_valid_button(const std::string& b) {
    if (b == "NONE") return true;
    return deck_button_map().count(b) > 0 || std::find(valid_buttons().begin(), valid_buttons().end(), b) != valid_buttons().end();
}

bool is_valid_mode(const std::string& m) {
    return std::find(valid_modes().begin(), valid_modes().end(), m) != valid_modes().end();
}

struct Endpoint {
    std::string host;
    int port = 80;
    std::string prefix;
};

bool parse_endpoint(const std::string& raw, Endpoint* out, std::string* error) {
    std::string url = trim(raw);
    while (url.size() > 1 && url.back() == '/') url.pop_back();
    if (starts_with(url, "https://")) {
        if (error) *error = "https server URLs are not supported by this build";
        return false;
    }
    size_t sep = url.find("://");
    if (sep == std::string::npos) {
        if (error) *error = "missing scheme";
        return false;
    }
    std::string scheme = lower(url.substr(0, sep));
    if (scheme != "http") {
        if (error) *error = "unsupported URL scheme '" + scheme + "'";
        return false;
    }
    std::string rest = url.substr(sep + 3);
    std::string hostport = rest;
    std::string prefix;
    size_t slash = rest.find('/');
    if (slash != std::string::npos) {
        hostport = rest.substr(0, slash);
        prefix = rest.substr(slash);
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
            if (error) *error = "unterminated IPv6 address";
            return false;
        }
        host = hostport.substr(1, close - 1);
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':') {
                if (error) *error = "malformed host";
                return false;
            }
            port_str = hostport.substr(close + 2);
        }
    } else {
        size_t colon = hostport.rfind(':');
        if (colon != std::string::npos) {
            if (hostport.find(':') != colon) {
                if (error) *error = "malformed host";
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
        unsigned int p = 0;
        const char* begin = port_str.data();
        const char* end = begin + port_str.size();
        auto [ptr, ec] = std::from_chars(begin, end, p);
        if (ec != std::errc{} || ptr != end || p < 1 || p > 65535) {
            if (error) *error = "invalid port";
            return false;
        }
        port = static_cast<int>(p);
    }
    if (out) {
        out->host = host;
        out->port = port;
        out->prefix = prefix;
    }
    return true;
}

std::string url_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

std::string build_wav_bytes(const float* samples, size_t n, int sample_rate) {
    std::vector<uint8_t> b;
    auto u16 = [&](uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto u32 = [&](uint32_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };
    if (n > (static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - 36) / 2) {
        return {};
    }
    uint32_t data_bytes = static_cast<uint32_t>(n * 2);
    b.insert(b.end(), {'R', 'I', 'F', 'F'});
    u32(36 + data_bytes);
    b.insert(b.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    u32(16);
    u16(1);
    u16(1);
    u32(static_cast<uint32_t>(sample_rate));
    u32(static_cast<uint32_t>(sample_rate * 2));
    u16(2);
    u16(16);
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    u32(data_bytes);
    for (size_t i = 0; i < n; ++i) {
        double v = std::max(-1.0, std::min(1.0, static_cast<double>(samples[i])));
        int16_t s = static_cast<int16_t>(static_cast<int>(v * 32767.0));
        u16(static_cast<uint16_t>(s));
    }
    return std::string(b.begin(), b.end());
}

// Streaming Silero VAD segment extractor on top of transcribe.cpp's VAD
// probability stream. Produces speech segments using threshold/min_speech/
// min_silence/max_speech semantics equivalent to the original daemon state machine.
class StreamingVad {
public:
    StreamingVad(VadEngine* engine, const DaemonConfig* cfg)
        : engine_(engine), cfg_(cfg) {
        frame_samples_ = engine_ ? std::max(1, engine_->frame_samples()) : kWindowSize;
        if (frame_samples_ != kWindowSize) frame_samples_ = kWindowSize;
    }

    void reset() {
        if (engine_) engine_->reset_stream();
        pcm_.clear();
        ready_.clear();
        base_sample_ = 0;
        total_fed_ = 0;
        frames_judged_ = 0;
        speech_start_frame_ = 0;
        last_speech_frame_ = 0;
        silence_frames_ = 0;
        in_speech_ = false;
    }

    bool speech_detected() const { return in_speech_; }

    std::vector<CapturedSegment> take_segments() {
        std::vector<CapturedSegment> out;
        out.swap(ready_);
        return out;
    }

    bool feed(const float* samples, int n_samples, std::string* error) {
        if (!engine_) {
            if (error) *error = "VAD is not loaded";
            return false;
        }
        if (n_samples <= 0) return true;
        if (!samples) {
            if (error) *error = "null audio samples";
            return false;
        }
        std::vector<float> probs;
        if (!engine_->feed(samples, n_samples, &probs, error)) return false;
        pcm_.insert(pcm_.end(), samples, samples + n_samples);
        total_fed_ += n_samples;
        process_probs(probs);
        trim_buffer();
        return true;
    }

    bool flush(std::string* error) {
        if (!engine_) {
            if (error) *error = "VAD is not loaded";
            return false;
        }
        std::vector<float> probs;
        if (!engine_->flush(&probs, error)) return false;
        process_probs(probs);
        if (in_speech_) {
            int64_t end_frame = std::max<int64_t>(frames_judged_, last_speech_frame_ + 1);
            emit_segment(speech_start_frame_, end_frame);
            in_speech_ = false;
            silence_frames_ = 0;
        }
        trim_buffer();
        return true;
    }

private:
    VadEngine* engine_ = nullptr;
    const DaemonConfig* cfg_ = nullptr;
    int frame_samples_ = kWindowSize;
    std::vector<float> pcm_;
    std::vector<CapturedSegment> ready_;
    int64_t base_sample_ = 0;
    int64_t total_fed_ = 0;
    int64_t frames_judged_ = 0;
    bool in_speech_ = false;
    int64_t speech_start_frame_ = 0;
    int64_t last_speech_frame_ = 0;
    int silence_frames_ = 0;

    int64_t min_silence_frames() const {
        double f = cfg_->min_silence_sec * static_cast<double>(kSampleRate) / static_cast<double>(frame_samples_);
        return std::max<int64_t>(1, static_cast<int64_t>(std::lround(f)));
    }
    int64_t min_speech_frames() const {
        double f = cfg_->min_speech_sec * static_cast<double>(kSampleRate) / static_cast<double>(frame_samples_);
        return std::max<int64_t>(1, static_cast<int64_t>(std::lround(f)));
    }
    int64_t max_speech_frames() const {
        double f = 20.0 * static_cast<double>(kSampleRate) / static_cast<double>(frame_samples_);
        return std::max<int64_t>(1, static_cast<int64_t>(std::lround(f)));
    }

    void emit_segment(int64_t start_frame, int64_t end_frame) {
        start_frame = std::max<int64_t>(0, start_frame);
        end_frame = std::min<int64_t>(end_frame, total_fed_ / frame_samples_);
        if (end_frame <= start_frame) return;
        if (end_frame - start_frame < min_speech_frames()) return;
        int64_t start_sample = start_frame * frame_samples_;
        int64_t end_sample = end_frame * frame_samples_;
        if (start_sample < base_sample_) start_sample = base_sample_;
        if (end_sample > base_sample_ + static_cast<int64_t>(pcm_.size()))
            end_sample = base_sample_ + static_cast<int64_t>(pcm_.size());
        if (end_sample <= start_sample) return;
        size_t rel_start = static_cast<size_t>(start_sample - base_sample_);
        size_t rel_end = static_cast<size_t>(end_sample - base_sample_);
        CapturedSegment seg;
        seg.samples.assign(pcm_.begin() + static_cast<std::ptrdiff_t>(rel_start),
                           pcm_.begin() + static_cast<std::ptrdiff_t>(rel_end));
        seg.start_sample = start_sample;
        seg.counted = true;
        ready_.push_back(std::move(seg));
    }

    void finish_current_speech(int64_t end_frame) {
        emit_segment(speech_start_frame_, end_frame);
        in_speech_ = false;
        silence_frames_ = 0;
    }

    void process_probs(const std::vector<float>& probs) {
        double threshold = cfg_->vad_threshold;
        double neg_threshold = std::max(threshold - 0.15, 0.01);
        int64_t need_silence = min_silence_frames();
        int64_t max_frames = max_speech_frames();
        for (float p : probs) {
            int64_t fi = frames_judged_++;
            if (!in_speech_) {
                if (p >= threshold) {
                    in_speech_ = true;
                    speech_start_frame_ = fi;
                    last_speech_frame_ = fi;
                    silence_frames_ = 0;
                }
            } else {
                if (p >= neg_threshold) {
                    last_speech_frame_ = fi;
                    silence_frames_ = 0;
                } else {
                    ++silence_frames_;
                    if (silence_frames_ >= need_silence) {
                        int64_t end_frame = last_speech_frame_ + 1;
                        finish_current_speech(end_frame);
                        continue;
                    }
                }
                if (fi - speech_start_frame_ + 1 >= max_frames) {
                    int64_t end_frame = fi + 1;
                    finish_current_speech(end_frame);
                    // If the split frame itself is still speech-like, start a fresh segment.
                    if (p >= threshold) {
                        in_speech_ = true;
                        speech_start_frame_ = fi + 1;
                        last_speech_frame_ = fi + 1;
                        silence_frames_ = 0;
                    }
                }
            }
        }
    }

    void trim_buffer() {
        const size_t keep_samples = static_cast<size_t>(kSampleRate) * 2;
        if (!in_speech_ && pcm_.size() > keep_samples) {
            size_t drop = pcm_.size() - keep_samples;
            pcm_.erase(pcm_.begin(), pcm_.begin() + static_cast<std::ptrdiff_t>(drop));
            base_sample_ += static_cast<int64_t>(drop);
        } else if (in_speech_) {
            // Keep a small tail before the active speech start but avoid unbounded growth.
            int64_t speech_start_sample = speech_start_frame_ * frame_samples_;
            int64_t keep_from = std::max<int64_t>(base_sample_, speech_start_sample - kSampleRate);
            if (keep_from > base_sample_ && pcm_.size() > keep_samples * 4) {
                size_t drop = static_cast<size_t>(keep_from - base_sample_);
                if (drop > 0 && drop < pcm_.size()) {
                    pcm_.erase(pcm_.begin(), pcm_.begin() + static_cast<std::ptrdiff_t>(drop));
                    base_sample_ += static_cast<int64_t>(drop);
                }
            }
        }
    }
};

struct SegItem {
    bool sentinel = false;
    CapturedSegment seg;
};

class Daemon {
public:
    explicit Daemon(DaemonConfig cfg)
        : cfg_(std::move(cfg)),
          svad_(&vad_, &cfg_),
          hud_(cfg_.runtime_dir, cfg_.hud_enabled, cfg_.hud_idle_close_sec, cfg_.hud_position,
               [this](const std::string& action) { enqueue_command(action); }) {
        if (cfg_.button == "NONE" && cfg_.preload_button == cfg_.button) cfg_.preload_button = "NONE";
        if (cfg_.preload_button == cfg_.button) cfg_.preload_button = "NONE";
        if (cfg_.cancel_button == cfg_.button || cfg_.cancel_button == cfg_.preload_button)
            cfg_.cancel_button = "NONE";
    }

    ~Daemon() { shutdown(); }

    int run() {
        if (!is_valid_button(cfg_.button)) {
            log_error("Unsupported button '" + cfg_.button + "'");
            return 1;
        }
        if (!is_valid_button(cfg_.preload_button)) {
            log_error("Unsupported preload_button '" + cfg_.preload_button + "'");
            return 1;
        }
        if (!is_valid_button(cfg_.cancel_button)) {
            log_error("Unsupported cancel_button '" + cfg_.cancel_button + "'");
            return 1;
        }
        if (!is_valid_mode(cfg_.mode)) {
            log_error("Unsupported mode '" + cfg_.mode + "'");
            return 1;
        }

        if (pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
            log_error(std::string("pipe failed: ") + std::strerror(errno));
            return 1;
        }

        int lock_fd = ::open((cfg_.runtime_dir / "daemon.lock").c_str(),
                             O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
            log_error(std::string("Another Deckvox daemon instance is already running (") +
                      std::strerror(errno) + "); exiting");
            if (lock_fd >= 0) ::close(lock_fd);
            return 0;
        }
        lock_fd_ = lock_fd;
        instance_owned_ = true;

        std::string vad_err;
        if (!vad_.load(cfg_.vad_model_path.string(), &vad_err)) {
            log_error("Failed to initialize Silero VAD: " + vad_err);
            return 1;
        }
        svad_.reset();
        prepare_chimes(cfg_);
        if (cfg_.chinese_variant != "none" && !cfg_.chinese_variant.empty()) {
            (void)convert_chinese_variant("", cfg_.chinese_variant);
        }
        init_speaker_gate();
        if (cfg_.live_preview) {
            log_warn("live_preview is not available in the native build; using final ASR only");
            cfg_.live_preview = false;
        }
        refresh_history_from_memory();

        // Sweep stale per-invocation CLI command files from a previous instance.
        {
            std::error_code ec;
            if (fs::is_directory(cfg_.runtime_dir, ec)) {
                for (const auto& e : fs::directory_iterator(cfg_.runtime_dir, ec)) {
                    std::string n = e.path().filename().string();
                    if (starts_with(n, "cli_command")) {
                        std::error_code ec2;
                        fs::remove(e.path(), ec2);
                    }
                }
            }
        }
        // Install signal handlers before publishing the PID file so a CLI action
        // issued immediately after startup can never race with handler setup.
        g_sig_quit = 0;
        g_sig_toggle = 0;
        g_sig_stop = 0;
        g_sig_cli = 0;
        g_signal_pipe_wr.store(wake_pipe_[1], std::memory_order_release);
        struct sigaction sa {};
        sa.sa_handler = daemon_signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGUSR1, &sa, nullptr);
        sigaction(SIGUSR2, &sa, nullptr);
#ifdef SIGURG
        sigaction(SIGURG, &sa, nullptr);
#endif
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGINT, &sa, nullptr);
        std::signal(SIGPIPE, SIG_IGN);
        {
            sigset_t unblock;
            sigemptyset(&unblock);
            sigaddset(&unblock, SIGUSR1);
            sigaddset(&unblock, SIGUSR2);
#ifdef SIGURG
            sigaddset(&unblock, SIGURG);
#endif
            sigaddset(&unblock, SIGTERM);
            sigaddset(&unblock, SIGINT);
            pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
        }

        write_file_private(cfg_.pid_file, std::to_string(getpid()) + "\n", true);

        if (kbd_.open()) {
            log_info("Virtual /dev/uinput paste keyboard ready");
        }

        hud_.start();

        if (cfg_.warm_mic) {
            audio_thread_ = std::thread([this]() { warm_audio_reader_loop(); });
        }
        worker_thread_ = std::thread([this]() { transcribe_worker(); });
        hid_thread_ = std::thread([this]() { hid_watcher_loop(); });

        log_info("Ready | trigger=" + cfg_.button + " (" + cfg_.mode + ", cancel=" + cfg_.cancel_button +
                 ") + SIGUSR1 | warm_mic=" + (cfg_.warm_mic ? "True" : "False") +
                 " | server=" + cfg_.server_url + " | pid=" + cfg_.pid_file.string());

        while (!stop_event_.load()) {
            struct pollfd pfd {};
            pfd.fd = wake_pipe_[0];
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                char buf[256];
                for (;;) {
                    ssize_t n = ::read(wake_pipe_[0], buf, sizeof(buf));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                }
            }
            if (g_sig_quit) {
                g_sig_quit = 0;
                enqueue_command("quit");
            }
            if (g_sig_toggle) {
                g_sig_toggle = 0;
                enqueue_command("toggle");
            }
            if (g_sig_stop) {
                g_sig_stop = 0;
                enqueue_command("stop");
            }
            if (g_sig_cli) {
                g_sig_cli = 0;
                enqueue_command("cli_cmd");
            }
            // Drain and process queued commands.
            for (;;) {
                std::string cmd;
                {
                    std::lock_guard<std::mutex> lock(cmd_mu_);
                    if (cmd_queue_.empty()) break;
                    cmd = std::move(cmd_queue_.front());
                    cmd_queue_.pop_front();
                }
                try {
                    if (cmd == "toggle") toggle_dictation();
                    else if (cmd == "start") start_dictation();
                    else if (cmd == "stop") stop_dictation();
                    else if (cmd == "cancel") cancel_dictation();
                    else if (cmd == "preload") trigger_model_warmup(true);
                    else if (cmd == "clear_last") clear_last_segment();
                    else if (cmd == "paste_last") paste_last_transcript();
                    else if (cmd == "cli_cmd") dispatch_cli_command_file();
                    else if (cmd == "quit") {
                        stop_event_.store(true);
                        break;
                    }
                } catch (const std::exception& e) {
                    log_error(std::string("Daemon command '") + cmd + "' failed: " + e.what());
                    hud_.update(true, "error", "Command failed", "", 2.0, false, false, -1);
                } catch (...) {
                    log_error("Daemon command failed; continuing");
                }
            }
            check_clipboard_restore();
            try {
                check_auto_stop_silence();
            } catch (const std::exception& e) {
                log_error(std::string("Auto-stop-silence check failed: ") + e.what());
            }
        }
        shutdown();
        return 0;
    }

private:
    DaemonConfig cfg_;
    VadEngine vad_;
    StreamingVad svad_;
    HudBridge hud_;
    UInputPasteKeyboard kbd_;
    ClipboardBackend clipboard_;

    int wake_pipe_[2] = {-1, -1};
    int lock_fd_ = -1;
    bool instance_owned_ = false;
    std::atomic<bool> stop_event_{false};

    std::mutex cmd_mu_;
    std::deque<std::string> cmd_queue_;

    // Main daemon state (recursive to keep helper calls simple/safe).
    std::recursive_mutex mu_;
    std::condition_variable_any seg_cv_;
    bool active_ = false;
    bool in_speech_ = false;
    int pending_segments_ = 0;
    int utterance_gen_ = 0;
    bool segment_flush_event_ = false;
    bool hybrid_hold_active_ = false;
    bool flush_requested_ = false;
    std::atomic<bool> mic_reader_alive_{false};
    std::atomic<bool> mic_ready_{false};
    double last_dictation_end_ = 0.0;
    double last_speech_ts_ = 0.0;
    std::optional<int64_t> last_vad_end_sample_;
    std::atomic<double> can_clear_until_{0.0};
    int last_rms_level_ = -1;
    double last_rms_push_ts_ = 0.0;
    int zero_audio_frames_ = 0;
    bool dead_mic_warned_ = false;
    std::deque<std::vector<float>> preroll_;
    std::deque<std::vector<float>> speech_preroll_;
    std::deque<json> transcript_history_;
    std::string session_last_text_;
    std::deque<SegItem> segment_queue_;

    std::atomic<bool> ondemand_stop_{false};
    std::thread ondemand_thread_;

    // Clipboard state.
    std::mutex clip_mu_;
    std::optional<ClipboardSnapshot> saved_clip_;
    bool restore_scheduled_ = false;
    double restore_deadline_ = 0.0;
    bool restore_in_progress_ = false;
    int last_pasted_len_ = 0;
    bool last_pasted_in_terminal_ = false;
    std::string last_paste_window_class_;

    // Warmup state.
    std::mutex warmup_mu_;
    bool warmup_in_flight_ = false;
    std::thread warmup_thread_;

    std::mutex hid_mu_;
    int hid_fd_ = -1;
    std::thread audio_thread_;
    std::thread worker_thread_;
    std::thread hid_thread_;

    std::mutex debug_mu_;
    int debug_seq_ = 0;

    // Personalized voice-profile gate (lazy neural speaker embedding model).
    std::optional<SpeakerProfile> speaker_profile_;
    std::unique_ptr<SpeakerEmbeddingExtractor> speaker_extractor_;
    std::mutex speaker_mu_;
    bool speaker_gate_warned_ = false;

    void init_speaker_gate() {
        if (cfg_.voice_profile_path.empty()) return;
        std::error_code ec;
        if (!fs::is_regular_file(cfg_.voice_profile_path, ec)) {
            log_debug("No voice profile at " + cfg_.voice_profile_path.string() +
                      "; speaker gate disabled");
            return;
        }
        SpeakerProfile profile;
        std::string err;
        if (!profile.load(cfg_.voice_profile_path, &err)) {
            log_warn("Voice profile disabled: " + err);
            return;
        }
        if (cfg_.voice_profile_threshold >= 0.0) {
            profile.threshold = std::clamp(cfg_.voice_profile_threshold, 0.0, 1.0);
        }
        speaker_profile_ = std::move(profile);
        log_info("Voice profile loaded: " + speaker_profile_->name + " (" +
                 std::to_string(speaker_profile_->dim) + " dims, threshold " +
                 std::to_string(speaker_profile_->threshold) +
                 "); speaker model loads lazily on first speech segment");
    }

    // Returns 1 = match, 0 = reject, -1 = unavailable/fail-open.
    int check_speaker_gate(const std::vector<float>& samples, float* similarity) {
        std::lock_guard<std::mutex> lock(speaker_mu_);
        if (!speaker_profile_) return -1;
        if (!speaker_extractor_) {
            auto extractor = std::make_unique<SpeakerEmbeddingExtractor>();
            std::string err;
            if (!extractor->load(cfg_.speaker_model_path, &err)) {
                if (!speaker_gate_warned_) {
                    log_warn("Voice profile disabled: " + err);
                    speaker_gate_warned_ = true;
                }
                speaker_profile_.reset();
                return -1;
            }
            if (extractor->dim() != speaker_profile_->dim) {
                if (!speaker_gate_warned_) {
                    log_warn("Voice profile disabled: embedding dimension mismatch (profile=" +
                             std::to_string(speaker_profile_->dim) + ", model=" +
                             std::to_string(extractor->dim()) +
                             "); re-run `deckvox voice enroll`");
                    speaker_gate_warned_ = true;
                }
                speaker_profile_.reset();
                return -1;
            }
            log_info("Speaker verification model loaded: " +
                     fs::path(cfg_.speaker_model_path).filename().string() + " (dim=" +
                     std::to_string(extractor->dim()) + ", lib=" + extractor->library_path() + ")");
            speaker_extractor_ = std::move(extractor);
        }
        std::vector<float> emb;
        std::string err;
        if (!speaker_extractor_->extract(samples, &emb, &err)) {
            log_debug("Speaker verification skipped: " + err);
            return -1;
        }
        float sim = cosine_similarity(emb, speaker_profile_->embedding);
        if (similarity) *similarity = sim;
        return sim >= speaker_profile_->threshold ? 1 : 0;
    }

    void enqueue_command(const std::string& cmd) {
        {
            std::lock_guard<std::mutex> lock(cmd_mu_);
            cmd_queue_.push_back(cmd);
        }
        if (wake_pipe_[1] >= 0) {
            char c = '!';
            ssize_t ignored = ::write(wake_pipe_[1], &c, 1);
            (void)ignored;
        }
    }

    void refresh_history_from_memory() {
        std::error_code ec;
        if (!fs::is_regular_file(cfg_.history_file, ec)) return;
        auto raw = read_file(cfg_.history_file);
        if (!raw) return;
        try {
            json arr = json::parse(*raw);
            if (!arr.is_array()) return;
            std::lock_guard<std::recursive_mutex> lock(mu_);
            for (const auto& entry : arr) {
                if (!entry.is_object() && !entry.is_string()) continue;
                transcript_history_.push_back(entry);
                while (static_cast<int>(transcript_history_.size()) > cfg_.history_max_items)
                    transcript_history_.pop_front();
            }
            log_debug("Loaded " + std::to_string(transcript_history_.size()) +
                      " transcript history entries from runtime state");
        } catch (...) {
            log_debug("Ignoring invalid runtime transcript history file");
        }
    }

    std::string listening_hint() {
        if (hybrid_hold_active_ && cfg_.button != "NONE") {
            return "Hold to speak — release " + cfg_.button + " to send";
        }
        if (cfg_.button != "NONE" && cfg_.cancel_button != "NONE") {
            return "Listening... (" + cfg_.button + " stop · " + cfg_.cancel_button + " cancel)";
        }
        if (cfg_.button != "NONE") return "Listening... (" + cfg_.button + " to stop)";
        return "Listening...";
    }

    void emit_haptic(const std::string& kind) {
        std::lock_guard<std::mutex> lock(hid_mu_);
        trigger_deck_haptic(hid_fd_, kind, cfg_.haptics);
    }

    bool is_terminal_focused() {
        try {
            return is_terminal_window_class(detect_active_window_class());
        } catch (...) {
            return false;
        }
    }

    bool resolve_paste_shift(bool is_terminal) {
        if (cfg_.paste_with_shift || cfg_.paste_shortcut == "ctrl_shift_v" ||
            cfg_.paste_shortcut == "shift" || cfg_.paste_shortcut == "true" || cfg_.paste_shortcut == "1") {
            return true;
        }
        if (cfg_.paste_shortcut == "ctrl_v" || cfg_.paste_shortcut == "false" || cfg_.paste_shortcut == "0") {
            return false;
        }
        return is_terminal;
    }

    void record_transcript_history(const std::string& text) {
        std::string clean = trim(text);
        if (clean.empty()) return;
        json entries = json::array();
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            json entry;
            entry["ts"] = iso_time_seconds();
            entry["text"] = clean;
            transcript_history_.push_back(entry);
            while (static_cast<int>(transcript_history_.size()) > cfg_.history_max_items)
                transcript_history_.pop_front();
            for (const auto& e : transcript_history_) entries.push_back(e);
        }
        std::error_code ec;
        if (!fs::is_directory(cfg_.runtime_dir, ec)) return;
        try {
            write_file_private(cfg_.history_file, entries.dump(), true);
            write_file_private(cfg_.last_transcript_file, clean, true);
        } catch (const std::exception& e) {
            log_debug(std::string("Could not persist runtime transcript history: ") + e.what());
        }
    }

    void safe_flush_vad_locked() {
        try {
            std::string err;
            if (!svad_.flush(&err) && !err.empty()) log_error("VAD flush failed: " + err);
            drain_vad_segments_locked();
        } catch (const std::exception& e) {
            log_error(std::string("VAD flush failed; continuing capture: ") + e.what());
        }
    }

    void decrement_pending_locked(CapturedSegment* seg) {
        if (seg) {
            if (!seg->counted) return;
            seg->counted = false;
            if (seg->utterance_gen != utterance_gen_) return;
        }
        pending_segments_ = std::max(0, pending_segments_ - 1);
    }

    int enqueue_segment_locked(SegItem item) {
        int evicted = 0;
        while (segment_queue_.size() >= 16) {
            segment_queue_.pop_front();
            ++evicted;
            log_warn("ASR queue full; evicted oldest pending segment");
        }
        segment_queue_.push_back(std::move(item));
        seg_cv_.notify_all();
        return evicted;
    }

    SegItem make_seg_item(const CapturedSegment& seg) {
        SegItem it;
        it.sentinel = false;
        it.seg = seg;
        return it;
    }

    void dump_debug_segment(const std::vector<float>& samples, double duration_sec,
                            std::optional<double> gap_sec, bool discarded,
                            std::optional<std::string> raw_text, std::optional<std::string> final_text,
                            std::optional<double> latency_ms, std::optional<double> rtf) {
        if (cfg_.debug_dump_dir.empty()) return;
        std::lock_guard<std::mutex> lock(debug_mu_);
        try {
            std::error_code ec;
            fs::path dir = fs::path(expand_user(cfg_.debug_dump_dir));
            fs::create_directories(dir, ec);
            int seq = ++debug_seq_;
            std::time_t t = std::time(nullptr);
            std::tm tm{};
            localtime_r(&t, &tm);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count() %
                      1000;
            char ts[64];
            std::snprintf(ts, sizeof(ts), "%04d%02d%02d_%02d%02d%02d_%03lld", tm.tm_year + 1900,
                          tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                          static_cast<long long>(ms));
            char seq4[16];
            std::snprintf(seq4, sizeof(seq4), "%04d", seq);
            std::string suffix = discarded ? "_discarded" : "";
            std::string wav_name = std::string("seg_") + ts + "_" + seq4 + suffix + ".wav";
            write_pcm16_wav(dir / wav_name, samples.data(), samples.size(), kSampleRate);
            json rec;
            rec["ts"] = ts;
            rec["seq"] = seq;
            rec["wav"] = wav_name;
            rec["duration_sec"] = round3(duration_sec);
            if (gap_sec) rec["gap_sec"] = round3(*gap_sec);
            else rec["gap_sec"] = nullptr;
            rec["discarded"] = discarded;
            if (raw_text) rec["raw_text"] = *raw_text;
            else rec["raw_text"] = nullptr;
            if (final_text) rec["final_text"] = *final_text;
            else rec["final_text"] = nullptr;
            if (latency_ms) rec["latency_ms"] = *latency_ms;
            else rec["latency_ms"] = nullptr;
            if (rtf) rec["rtf"] = *rtf;
            else rec["rtf"] = nullptr;
            std::ofstream fh(dir / "segments.jsonl", std::ios::binary | std::ios::app);
            if (fh) fh << rec.dump() << "\n";
            log_info("Debug dump: " + wav_name + " | dur=" + std::to_string(duration_sec) +
                     "s | discarded=" + (discarded ? "True" : "False"));
        } catch (const std::exception& e) {
            log_warn(std::string("Debug dump failed: ") + e.what());
        }
    }

    void drain_vad_segments_locked() {
        size_t min_samples =
            static_cast<size_t>(std::max<int64_t>(0, std::llround(kSampleRate * cfg_.min_segment_sec)));
        int cur_gen = utterance_gen_;
        for (CapturedSegment& seg : svad_.take_segments()) {
            double dur_sec = static_cast<double>(seg.samples.size()) / static_cast<double>(kSampleRate);
            std::optional<double> gap_sec;
            if (seg.start_sample) {
                if (last_vad_end_sample_ && *seg.start_sample >= *last_vad_end_sample_) {
                    gap_sec = round3(static_cast<double>(*seg.start_sample - *last_vad_end_sample_) /
                                     static_cast<double>(kSampleRate));
                }
                last_vad_end_sample_ =
                    *seg.start_sample + static_cast<int64_t>(seg.samples.size());
            }
            seg.gap_sec = gap_sec;
            if (seg.samples.size() >= min_samples) {
                in_speech_ = false;
                speech_preroll_.clear();
                seg.utterance_gen = cur_gen;
                seg.counted = true;
                SegItem item = make_seg_item(seg);
                int evicted = enqueue_segment_locked(std::move(item));
                pending_segments_ = std::max(0, pending_segments_ - evicted) + 1;
                hud_.update(true, "polishing", "Transcribing...", "", 0.0, std::nullopt, std::nullopt, -1);
            } else {
                log_debug("Discarded short VAD segment");
                dump_debug_segment(seg.samples, dur_sec, gap_sec, true, std::nullopt, std::nullopt,
                                   std::nullopt, std::nullopt);
            }
        }
    }

    void feed_active_frame_locked(const std::vector<float>& samples) {
        auto [rms_lvl, is_zero] = compute_rms_level(samples.data(), samples.size());
        if (is_zero) {
            ++zero_audio_frames_;
        } else {
            zero_audio_frames_ = 0;
            dead_mic_warned_ = false;
        }
        std::string err;
        bool ok = svad_.feed(samples.data(), static_cast<int>(samples.size()), &err);
        if (!ok) {
            log_warn("VAD feed failed: " + err);
        }
        bool speech_now = svad_.speech_detected();
        bool was_in_speech = in_speech_;
        double now_ts = now_sec();
        if (speech_now) {
            last_speech_ts_ = now_ts;
            if (!was_in_speech) {
                in_speech_ = true;
                last_rms_level_ = rms_lvl;
                last_rms_push_ts_ = now_ts;
                hud_.update(true, "speaking", "", "Hearing you...", 0.0, std::nullopt, std::nullopt, rms_lvl);
            } else if (rms_lvl != last_rms_level_ && (now_ts - last_rms_push_ts_) >= 0.08) {
                last_rms_level_ = rms_lvl;
                last_rms_push_ts_ = now_ts;
                hud_.update(true, "speaking", "", "Hearing you...", 0.0, std::nullopt, std::nullopt, rms_lvl);
            }
        } else {
            in_speech_ = false;
        }
        drain_vad_segments_locked();
        if (pending_segments_ == 0 && !speech_now) {
            int dead_frames_thresh =
                cfg_.dead_mic_warn_sec > 0
                    ? static_cast<int>(std::lround((cfg_.dead_mic_warn_sec * kSampleRate) / kWindowSize))
                    : 0;
            if (dead_frames_thresh > 0 && zero_audio_frames_ >= dead_frames_thresh && !dead_mic_warned_) {
                dead_mic_warned_ = true;
                last_rms_level_ = 0;
                last_rms_push_ts_ = now_ts;
                hud_.update(true, "listening", "", "Mic muted? (0 dB — check PipeWire input)", 0.0,
                            std::nullopt, std::nullopt, 0);
            } else if (was_in_speech) {
                last_rms_level_ = rms_lvl;
                last_rms_push_ts_ = now_ts;
                hud_.update(true, "listening", "", listening_hint(), 0.0, std::nullopt, std::nullopt,
                            rms_lvl);
            } else if (!dead_mic_warned_ && rms_lvl != last_rms_level_ &&
                       (now_ts - last_rms_push_ts_) >= 0.08) {
                last_rms_level_ = rms_lvl;
                last_rms_push_ts_ = now_ts;
                hud_.update(true, "listening", "", listening_hint(), 0.0, std::nullopt, std::nullopt,
                            rms_lvl);
            }
        }
    }

    // ---- HTTP -------------------------------------------------------------
    bool server_endpoint(Endpoint* ep) {
        std::string err;
        if (!parse_endpoint(cfg_.server_url, ep, &err)) {
            log_warn("Invalid server URL '" + cfg_.server_url + "': " + err);
            return false;
        }
        return true;
    }

    bool post_json_request(const std::string& path, int timeout_sec, std::string* body,
                           std::string* error) {
        Endpoint ep;
        if (!server_endpoint(&ep)) {
            if (error) *error = "invalid server URL";
            return false;
        }
        httplib::Client cli(ep.host, ep.port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(timeout_sec, 0);
        cli.set_write_timeout(timeout_sec, 0);
        cli.set_keep_alive(false);
        httplib::Headers headers;
        if (!cfg_.api_token.empty()) headers.emplace("Authorization", "Bearer " + cfg_.api_token);
        auto res = cli.Post(ep.prefix + path, headers);
        if (!res) {
            if (error) *error = httplib::to_string(res.error());
            return false;
        }
        if (res->status < 200 || res->status >= 300) {
            if (error) *error = "HTTP " + std::to_string(res->status) + ": " + res->body;
            return false;
        }
        if (body) *body = res->body;
        return true;
    }

    bool post_pcm16(const std::vector<float>& asr_samples, std::string* response_body,
                    std::string* error) {
        Endpoint ep;
        if (!server_endpoint(&ep)) {
            if (error) *error = "invalid server URL";
            return false;
        }
        std::vector<uint8_t> pcm;
        pcm.reserve(asr_samples.size() * 2);
        for (float f : asr_samples) {
            double v = std::max(-1.0, std::min(1.0, static_cast<double>(f)));
            int16_t s = static_cast<int16_t>(static_cast<int>(v * 32767.0));
            pcm.push_back(static_cast<uint8_t>(s & 0xFF));
            pcm.push_back(static_cast<uint8_t>((static_cast<uint16_t>(s) >> 8) & 0xFF));
        }
        httplib::Client cli(ep.host, ep.port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(60, 0);
        cli.set_write_timeout(60, 0);
        cli.set_keep_alive(false);
        httplib::Headers headers;
        if (!cfg_.api_token.empty()) headers.emplace("Authorization", "Bearer " + cfg_.api_token);
        std::string path = ep.prefix + "/v1/audio/transcriptions/pcm16";
        if (!cfg_.language.empty()) path += "?language=" + url_encode(cfg_.language);
        std::string body(pcm.begin(), pcm.end());
        auto res = cli.Post(path, headers, body, "application/octet-stream");
        if (!res) {
            if (error) *error = httplib::to_string(res.error());
            return false;
        }
        if (res->status < 200 || res->status >= 300) {
            std::string detail = res->body;
            try {
                json j = json::parse(res->body);
                if (j.contains("error") && j["error"].is_object() && j["error"].contains("message"))
                    detail = j["error"]["message"].get<std::string>();
            } catch (...) {
            }
            if (error) *error = "HTTP " + std::to_string(res->status) + ": " + detail;
            return false;
        }
        if (response_body) *response_body = res->body;
        return true;
    }

    // ---- model warmup -----------------------------------------------------
    void trigger_model_warmup(bool show_ready_toast) {
        {
            std::lock_guard<std::mutex> lock(warmup_mu_);
            if (warmup_in_flight_) return;
            warmup_in_flight_ = true;
        }
        if (warmup_thread_.joinable()) warmup_thread_.join();
        warmup_thread_ = std::thread([this, show_ready_toast]() {
            std::atomic<bool> done{false};
            std::atomic<bool> shown_loading{false};
            std::thread loading_timer([this, &done, &shown_loading, show_ready_toast]() {
                for (int i = 0; i < 7; ++i) {
                    if (done.load() || stop_event_.load()) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (done.load() || stop_event_.load()) return;
                bool still_active = false, in_speech = false;
                int pending = 0;
                {
                    std::lock_guard<std::recursive_mutex> lk(mu_);
                    still_active = active_;
                    in_speech = in_speech_;
                    pending = pending_segments_;
                }
                if (in_speech || pending > 0) return;
                if (!show_ready_toast && !still_active) return;
                shown_loading.store(true);
                hud_.update(true, "loading", "",
                            still_active ? "Loading ASR model... (speak anytime)" : "Loading ASR model...");
            });

            std::string body, err;
            bool ok = post_json_request("/v1/models/load", 120, &body, &err);
            done.store(true);
            if (loading_timer.joinable()) loading_timer.join();

            bool was_shown = shown_loading.load();
            {
                std::lock_guard<std::mutex> lock(warmup_mu_);
                warmup_in_flight_ = false;
            }
            if (ok) {
                bool already = false;
                std::string load_seconds = "0";
                try {
                    json data = json::parse(body);
                    already = data.value("already_loaded", false);
                    if (data.contains("load_seconds")) load_seconds = data["load_seconds"].dump();
                    if (!already) {
                        log_info("ASR model hot-loaded in " + load_seconds + "s (rss=" +
                                 (data.contains("current_rss_mb") ? data["current_rss_mb"].dump() : "?") +
                                 " MB)");
                    }
                } catch (...) {
                }
                bool still_active = false, in_speech = false;
                int pending = 0;
                std::string hint;
                {
                    std::lock_guard<std::recursive_mutex> lk(mu_);
                    still_active = active_;
                    in_speech = in_speech_;
                    pending = pending_segments_;
                    if (still_active && was_shown && !in_speech && pending == 0) hint = listening_hint();
                }
                if (still_active && was_shown && !in_speech && pending == 0) {
                    hud_.update(true, "listening", "", hint);
                } else if (show_ready_toast && !still_active && !in_speech && pending == 0) {
                    std::string label = already ? "ASR ready" : "ASR ready (" + load_seconds + "s)";
                    hud_.update(true, "committed", label, "", 1.2);
                } else if (was_shown && !still_active && !in_speech && pending == 0) {
                    hud_.update(false, "idle", "", "");
                }
            } else {
                log_warn("ASR model hot-load failed: " + err);
                bool still_active = false, in_speech = false;
                int pending = 0;
                {
                    std::lock_guard<std::recursive_mutex> lk(mu_);
                    still_active = active_;
                    in_speech = in_speech_;
                    pending = pending_segments_;
                }
                (void)still_active;
                if ((was_shown || show_ready_toast) && !in_speech && pending == 0) {
                    hud_.update(true, "error", "ASR load failed", "", 2.5);
                }
                if (show_ready_toast && !hud_.enabled()) {
                    notify_desktop("Deckvox", "ASR load failed: " + err, cfg_.notify);
                }
            }
        });
    }

    // ---- dictation state transitions -------------------------------------
    bool consume_abort_command_locked_cmd() {
        std::lock_guard<std::mutex> lock(cmd_mu_);
        for (auto it = cmd_queue_.begin(); it != cmd_queue_.end(); ++it) {
            if (*it == "stop" || *it == "cancel" || *it == "toggle") {
                cmd_queue_.erase(it);
                return true;
            }
        }
        return false;
    }

    void start_dictation() {
        bool changed = false;
        std::vector<std::vector<float>> pre_frames;
        std::thread old_ondemand;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (!active_) {
                svad_.reset();
                in_speech_ = false;
                speech_preroll_.clear();
                last_speech_ts_ = now_sec();
                last_vad_end_sample_.reset();
                session_last_text_.clear();
                pending_segments_ = 0;
                if (utterance_gen_ == 0) utterance_gen_ = 1;
                zero_audio_frames_ = 0;
                dead_mic_warned_ = false;
                last_rms_level_ = -1;
                can_clear_until_.store(0.0);
                segment_flush_event_ = false;
                flush_requested_ = false;
                active_ = true;
                if (cfg_.warm_mic) {
                    for (const auto& f : preroll_) pre_frames.push_back(f);
                    preroll_.clear();
                } else if (ondemand_thread_.joinable()) {
                    ondemand_stop_.store(true);
                    old_ondemand = std::move(ondemand_thread_);
                }
                changed = true;
            }
        }
        if (old_ondemand.joinable()) old_ondemand.join();
        if (!changed) return;
        if (cfg_.warm_mic) {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            for (const auto& f : pre_frames) feed_active_frame_locked(f);
        } else {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (!active_) return;
            ondemand_stop_.store(false);
            ondemand_thread_ = std::thread([this]() { ondemand_capture_loop(); });
        }
        log_info("Dictation ON");
        emit_haptic("start");
        trigger_model_warmup(false);
        if (cfg_.warm_mic && mic_reader_alive_.load() && !mic_ready_.load()) {
            hud_.update(true, "loading", "", "Waking microphone...", 0.0, false);
            auto deadline = Clock::now() + std::chrono::milliseconds(1500);
            bool rollback = false;
            while (Clock::now() < deadline) {
                if (mic_ready_.load()) break;
                if (stop_event_.load()) return;
                if (consume_abort_command_locked_cmd()) {
                    rollback = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            if (stop_event_.load()) return;
            if (rollback) {
                std::lock_guard<std::recursive_mutex> lock(mu_);
                active_ = false;
                in_speech_ = false;
                speech_preroll_.clear();
                pending_segments_ = 0;
                ++utterance_gen_;
                session_last_text_.clear();
                svad_.reset();
                segment_queue_.clear();
                segment_flush_event_ = true;
                seg_cv_.notify_all();
                hud_.update(false, "idle", "", "");
                return;
            }
            if (!mic_ready_.load()) {
                log_warn("Timed out waiting for PipeWire mic stream to deliver first audio frame");
            }
        }
        std::string hint;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (!active_) return;
            hint = listening_hint();
        }
        play_chime(cfg_, true);
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            last_pasted_len_ = 0;
        }
        hud_.update(true, "listening", "", hint, 0.0, false, false);
        if (!hud_.enabled()) notify_desktop("Dictation ON", hint, cfg_.notify);
    }

    void stop_dictation(const std::string& reason = "manual") {
        bool changed = false;
        std::thread to_join;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            hybrid_hold_active_ = false;
            if (active_) {
                active_ = false;
                in_speech_ = false;
                speech_preroll_.clear();
                last_dictation_end_ = now_sec();
                segment_flush_event_ = true;
                if (cfg_.warm_mic) {
                    safe_flush_vad_locked();
                    flush_requested_ = false;
                } else {
                    ondemand_stop_.store(true);
                    if (ondemand_thread_.joinable()) to_join = std::move(ondemand_thread_);
                }
                seg_cv_.notify_all();
                changed = true;
            }
        }
        if (to_join.joinable()) to_join.join();
        if (!changed) return;
        log_info("Dictation OFF (" + reason + ")");
        play_chime(cfg_, false);
        bool has_pending = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            has_pending = pending_segments_ > 0 || !segment_queue_.empty();
        }
        if (!has_pending) {
            if (reason == "auto_silence") {
                hud_.update(true, "command", "⏸ Paused (idle silence)", "", 1.5);
            } else {
                hud_.update(false, "idle", "", "");
            }
        }
        if (!hud_.enabled()) {
            notify_desktop("Dictation OFF", reason == "auto_silence" ? "Paused (idle silence)" : "Paused",
                           cfg_.notify);
        }
    }

    void cancel_dictation() {
        std::thread to_join;
        bool was_busy = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            hybrid_hold_active_ = false;
            ++utterance_gen_;
            was_busy = active_ || pending_segments_ > 0 || !segment_queue_.empty();
            active_ = false;
            in_speech_ = false;
            speech_preroll_.clear();
            session_last_text_.clear();
            pending_segments_ = 0;
            last_dictation_end_ = now_sec();
            segment_flush_event_ = true;
            svad_.reset();
            segment_queue_.clear();
            seg_cv_.notify_all();
            if (!cfg_.warm_mic && ondemand_thread_.joinable()) {
                ondemand_stop_.store(true);
                to_join = std::move(ondemand_thread_);
            }
        }
        if (to_join.joinable()) to_join.join();
        if (was_busy) {
            log_info("Dictation CANCELLED (dropped audio buffer & pending ASR)");
            emit_haptic("cancel");
            hud_.update(true, "error", "✕ Cancelled", "", 0.9, false, false, -1);
        }
    }

    void toggle_dictation() {
        bool is_active;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            is_active = active_;
        }
        if (is_active) stop_dictation();
        else start_dictation();
    }

    bool delete_pasted_chars(int pasted_len) {
        if (pasted_len <= 0 || !kbd_.available()) return false;
        int remaining = pasted_len;
        while (remaining > 0) {
            int batch = std::min(remaining, 1000);
            kbd_.send_key("backspace", false, false, batch);
            remaining -= batch;
        }
        return true;
    }

    void clear_last_segment() {
        bool deleted = false;
        int pasted_len = 0;
        bool in_term = false;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            pasted_len = last_pasted_len_;
            in_term = last_pasted_in_terminal_;
            last_pasted_len_ = 0;
        }
        can_clear_until_.store(0.0);
        if (pasted_len > 0) {
            if (kbd_.available()) {
                bool eff_terminal = in_term || is_terminal_focused();
                (void)eff_terminal;
                deleted = delete_pasted_chars(pasted_len);
            } else {
                log_warn("Cannot clear last segment without /dev/uinput");
            }
        }
        bool still_active = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            still_active = active_;
            session_last_text_.clear();
            svad_.reset();
            in_speech_ = false;
            speech_preroll_.clear();
            last_vad_end_sample_.reset();
            last_speech_ts_ = now_sec();
        }
        if (deleted) {
            emit_haptic("cancel");
            log_info("HUD Clear pill: deleted last pasted segment");
        }
        if (still_active) {
            hud_.update(true, "listening", "", "Cleared — speak again", 0.0, false, false);
        } else {
            hud_.update(true, "command", "Cleared last segment", "", 1.0, false, false);
        }
    }

    bool paste_last_transcript() {
        std::string last_text;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (!transcript_history_.empty()) {
                const auto& last_entry = transcript_history_.back();
                if (last_entry.is_object() && last_entry.contains("text") && last_entry["text"].is_string())
                    last_text = last_entry["text"].get<std::string>();
                else if (last_entry.is_string())
                    last_text = last_entry.get<std::string>();
            }
        }
        if (last_text.empty()) {
            std::error_code ec;
            if (fs::is_regular_file(cfg_.last_transcript_file, ec)) {
                if (auto raw = read_file(cfg_.last_transcript_file)) last_text = trim(*raw);
            }
        }
        if (last_text.empty()) {
            log_debug("Paste-last requested without a recent transcript");
            hud_.update(true, "error", "No recent transcript to paste", "", 1.4, false, false);
            return false;
        }
        bool pasted_ok = paste_text(last_text, false, 0);
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            session_last_text_.clear();
        }
        if (!pasted_ok) {
            hud_.update(true, "error", "Paste failed", "", 1.4, false, false);
            return false;
        }
        emit_haptic("command");
        bool still_active = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            still_active = active_;
        }
        int pasted_len = 0;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            pasted_len = last_pasted_len_;
        }
        bool can_clear = pasted_len > 0;
        if (can_clear && !still_active) can_clear_until_.store(now_sec() + cfg_.hud_commit_hold_sec);
        double auto_clear = still_active ? 0.0 : (can_clear ? cfg_.hud_commit_hold_sec : 1.4);
        hud_.update(true, "committed", last_text, "", auto_clear, can_clear, true);
        return true;
    }

    // ---- clipboard --------------------------------------------------------
    void schedule_clip_restore() {
        if (!cfg_.restore_clipboard) return;
        std::lock_guard<std::mutex> lock(clip_mu_);
        if (saved_clip_.has_value() && !restore_scheduled_ && !restore_in_progress_) {
            restore_scheduled_ = true;
            restore_deadline_ = now_sec() + 0.35;
        }
    }

    void check_clipboard_restore() {
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            if (restore_scheduled_ && now_sec() >= restore_deadline_) due = true;
        }
        if (due) restore_clipboard_later();
    }

    void restore_clipboard_later() {
        std::optional<ClipboardSnapshot> snap;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            snap = saved_clip_;
            restore_scheduled_ = false;
            if (!snap) {
                restore_in_progress_ = false;
                return;
            }
            restore_in_progress_ = true;
        }
        try {
            clipboard_.restore(snap);
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            restore_in_progress_ = false;
            saved_clip_.reset();
        }
    }

    bool paste_text(const std::string& text, bool record_history, int leading_backspaces) {
        std::string out_text = is_pure_punctuation(text)
                                   ? text
                                   : text + (needs_trailing_space(text) ? " " : "");
        std::optional<std::string> win_class = detect_active_window_class();
        bool is_term = is_terminal_window_class(win_class);
        bool use_shift = resolve_paste_shift(is_term);

        double grace = now_sec() + 2.0;
        for (;;) {
            bool in_progress;
            {
                std::lock_guard<std::mutex> lock(clip_mu_);
                in_progress = restore_in_progress_;
            }
            if (!in_progress || now_sec() >= grace) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        bool need_snap = false;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            last_pasted_len_ = 0;
            last_pasted_in_terminal_ = is_term;
            if (restore_scheduled_) {
                restore_scheduled_ = false;
            } else if (cfg_.restore_clipboard) {
                need_snap = true;
            }
        }
        if (need_snap) {
            auto snap = clipboard_.snapshot();
            std::lock_guard<std::mutex> lock(clip_mu_);
            if (!restore_scheduled_) {
                saved_clip_ = std::move(snap);
            }
        }

        if (!clipboard_.set_text(out_text)) {
            if (cfg_.log_transcripts)
                log_warn("No clipboard backend available; transcript: " + out_text);
            else
                log_warn("No clipboard backend available; transcript (" + std::to_string(utf8_length(out_text)) +
                         " chars) not copied");
            schedule_clip_restore();
            return false;
        }

        if (!kbd_.available()) {
            if (cfg_.log_transcripts)
                log_info("Transcript copied to clipboard (uinput disabled): " + out_text);
            else
                log_info("Transcript (" + std::to_string(utf8_length(out_text)) +
                         " chars) copied to clipboard (uinput disabled)");
            if (record_history) record_transcript_history(text);
            std::lock_guard<std::mutex> lock(clip_mu_);
            saved_clip_.reset();
            return true;
        }

        if (leading_backspaces > 0) {
            kbd_.send_key("backspace", false, false, leading_backspaces);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        try {
            kbd_.send_paste(use_shift);
        } catch (const std::exception& e) {
            log_warn(std::string("uinput paste failed: ") + e.what());
            schedule_clip_restore();
            return false;
        }

        if (record_history) record_transcript_history(text);
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            last_pasted_len_ = static_cast<int>(utf8_length(out_text));
            last_pasted_in_terminal_ = is_term;
            last_paste_window_class_ = trim(win_class.value_or(""));
        }
        schedule_clip_restore();
        return true;
    }

    // ---- voice commands ---------------------------------------------------
    bool run_single_voice_action(const VoiceAction& action, bool* keep_hud = nullptr) {
        if (action.kind == "stop_dictation") {
            enqueue_command("stop");
            return true;
        }
        if (action.kind == "cancel_dictation") {
            enqueue_command("cancel");
            return true;
        }
        if (action.kind == "paste_last") {
            if (paste_last_transcript()) {
                if (keep_hud) *keep_hud = true;
                return false;
            }
            return true;
        }
        if (!kbd_.available()) {
            log_warn("Cannot execute voice command '" + action.label + "' without /dev/uinput");
            return false;
        }
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            session_last_text_.clear();
        }
        if (action.kind == "key") {
            if (action.ctrl && (action.key == "c" || action.key == "x")) {
                std::lock_guard<std::mutex> lock(clip_mu_);
                restore_scheduled_ = false;
                saved_clip_.reset();
            }
            kbd_.send_key(action.key, action.ctrl, action.shift, action.repeat);
            std::lock_guard<std::mutex> lock(clip_mu_);
            if (action.key == "backspace" && !action.ctrl) {
                last_pasted_len_ = std::max(0, last_pasted_len_ - action.repeat);
            } else {
                last_pasted_len_ = 0;
            }
        } else if (action.kind == "delete_last") {
            int pasted_len;
            bool in_term;
            {
                std::lock_guard<std::mutex> lock(clip_mu_);
                pasted_len = last_pasted_len_;
                in_term = last_pasted_in_terminal_;
                last_pasted_len_ = 0;
            }
            if (pasted_len > 0) {
                bool eff = in_term || is_terminal_focused();
                (void)eff;
                delete_pasted_chars(pasted_len);
            }
        } else if (action.kind == "clear_all") {
            kbd_.send_key("a", true);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            kbd_.send_key("backspace");
            std::lock_guard<std::mutex> lock(clip_mu_);
            last_pasted_len_ = 0;
        } else if (action.kind == "copy_all") {
            {
                std::lock_guard<std::mutex> lock(clip_mu_);
                restore_scheduled_ = false;
                saved_clip_.reset();
            }
            kbd_.send_key("a", true);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            kbd_.send_key("c", true);
        } else if (action.kind == "delete_line") {
            kbd_.send_key("end");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            kbd_.send_key("home", false, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            kbd_.send_key("backspace");
            std::lock_guard<std::mutex> lock(clip_mu_);
            last_pasted_len_ = 0;
        }
        return false;
    }

    void execute_voice_actions(const std::vector<VoiceAction>& actions) {
        std::vector<std::string> labels;
        for (const auto& a : actions) labels.push_back(convert_chinese_variant(a.label, cfg_.chinese_variant));
        std::string summary = join(labels, " → ");
        log_info("Voice command: " + summary);
        emit_haptic("command");
        bool stopped = false;
        bool keep_hud = false;
        for (size_t i = 0; i < actions.size(); ++i) {
            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(45));
            if (run_single_voice_action(actions[i], &keep_hud)) {
                stopped = true;
                break;
            }
        }
        if (stopped || keep_hud) return;
        bool still_active = false, in_speech = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            still_active = active_;
            in_speech = in_speech_;
        }
        if (!in_speech) {
            int pasted_len;
            {
                std::lock_guard<std::mutex> lock(clip_mu_);
                pasted_len = last_pasted_len_;
            }
            hud_.update(true, "command", summary, "", still_active ? 0.0 : 1.2, pasted_len > 0);
        }
    }

    // ---- transcription worker --------------------------------------------
    CapturedSegment coalesce_segments_locked(CapturedSegment seg,
                                             std::unique_lock<std::recursive_mutex>& lk,
                                             std::optional<SegItem>* deferred,
                                             bool* saw_sentinel) {
        *deferred = std::nullopt;
        *saw_sentinel = false;
        if (!cfg_.stitch_segments) return seg;
        while (static_cast<double>(seg.samples.size()) / kSampleRate < cfg_.stitch_max_duration_sec) {
            SegItem next_item;
            bool got_next = false;
            if (!segment_queue_.empty()) {
                next_item = std::move(segment_queue_.front());
                segment_queue_.pop_front();
                got_next = true;
            } else {
                double cur_dur = static_cast<double>(seg.samples.size()) / kSampleRate;
                double wait_budget = cur_dur <= cfg_.stitch_short_cmd_max_sec
                                         ? std::min(cfg_.stitch_merge_wait_sec, cfg_.stitch_short_merge_wait_sec)
                                         : cfg_.stitch_merge_wait_sec;
                if (wait_budget > 0 && !stop_event_.load()) {
                    auto deadline = Clock::now() +
                                    std::chrono::duration_cast<Clock::duration>(
                                        std::chrono::duration<double>(wait_budget));
                    while (!stop_event_.load()) {
                        if (!active_ || segment_flush_event_) break;
                        auto now = Clock::now();
                        if (now >= deadline) break;
                        auto remaining = deadline - now;
                        auto step = std::min(std::chrono::milliseconds(50),
                                             std::chrono::duration_cast<std::chrono::milliseconds>(remaining));
                        if (step.count() <= 0) break;
                        seg_cv_.wait_for(lk, step);
                        if (!segment_queue_.empty()) {
                            next_item = std::move(segment_queue_.front());
                            segment_queue_.pop_front();
                            got_next = true;
                            break;
                        }
                    }
                }
            }
            if (!got_next) return seg;
            if (next_item.sentinel) {
                *saw_sentinel = true;
                return seg;
            }
            CapturedSegment nxt = next_item.seg;
            std::optional<CapturedSegment> merged =
                merge_audio_segments(seg, nxt, cfg_.stitch_max_gap_sec, cfg_.stitch_max_duration_sec);
            if (!merged) {
                *deferred = next_item;
                return seg;
            }
            decrement_pending_locked(&nxt);
            seg = *merged;
        }
        return seg;
    }

    void transcribe_worker() {
        std::optional<SegItem> deferred_item;
        bool shutdown_after = false;
        while (!stop_event_.load()) {
            SegItem item;
            CapturedSegment seg;
            bool have_seg = false;
            {
                std::unique_lock<std::recursive_mutex> lk(mu_);
                if (deferred_item) {
                    item = std::move(*deferred_item);
                    deferred_item.reset();
                } else if (shutdown_after) {
                    break;
                } else {
                    seg_cv_.wait_for(lk, std::chrono::milliseconds(250),
                                     [this]() { return !segment_queue_.empty() || stop_event_.load(); });
                    if (stop_event_.load()) break;
                    if (segment_queue_.empty()) continue;
                    item = std::move(segment_queue_.front());
                    segment_queue_.pop_front();
                }
                if (item.sentinel) break;
                seg = item.seg;
                if (seg.utterance_gen != utterance_gen_) {
                    decrement_pending_locked(&seg);
                    continue;
                }
                try {
                    seg = coalesce_segments_locked(seg, lk, &deferred_item, &shutdown_after);
                } catch (const std::exception& e) {
                    log_error(std::string("Segment coalescing failed; dropping segment: ") + e.what());
                    decrement_pending_locked(&seg);
                    continue;
                }
                if (seg.utterance_gen != utterance_gen_) {
                    decrement_pending_locked(&seg);
                    continue;
                }
                have_seg = true;
            }
            if (!have_seg) continue;

            const std::vector<float>& samples = seg.samples;
            double dur_sec = static_cast<double>(samples.size()) / kSampleRate;
            {
                float similarity = 0.0f;
                if (check_speaker_gate(samples, &similarity) == 0) {
                    double threshold = 0.0;
                    {
                        std::lock_guard<std::mutex> lock(speaker_mu_);
                        if (speaker_profile_) threshold = speaker_profile_->threshold;
                    }
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "%.2f (threshold %.2f)", similarity, threshold);
                    log_info(std::string("Ignored background/non-profile speech segment: voice match ") + buf);
                    bool still_active = false, in_speech = false;
                    int pending = 0;
                    std::string hint;
                    {
                        std::lock_guard<std::recursive_mutex> lock(mu_);
                        decrement_pending_locked(&seg);
                        still_active = active_;
                        in_speech = in_speech_;
                        pending = pending_segments_;
                        if (!in_speech && pending == 0 && still_active) hint = listening_hint();
                    }
                    if (!in_speech && pending == 0) {
                        if (still_active) hud_.update(true, "listening", "", hint);
                        else hud_.update(false, "idle", "", "");
                    }
                    continue;
                }
            }
            std::vector<float> asr_samples;
            if (cfg_.segment_pad_ms > 0) {
                size_t pad_len = static_cast<size_t>(
                    std::max<int64_t>(0, std::llround(kSampleRate * (cfg_.segment_pad_ms / 1000.0))));
                asr_samples.reserve(pad_len * 2 + samples.size());
                asr_samples.insert(asr_samples.end(), pad_len, 0.0f);
                asr_samples.insert(asr_samples.end(), samples.begin(), samples.end());
                asr_samples.insert(asr_samples.end(), pad_len, 0.0f);
            } else {
                asr_samples = samples;
            }

            std::string resp_body, http_err;
            bool ok = post_pcm16(asr_samples, &resp_body, &http_err);
            if (!ok) {
                log_error("ASR request error: " + http_err);
                {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    decrement_pending_locked(&seg);
                }
                std::string msg = "ASR error: " + http_err;
                if (msg.size() > 120) msg = msg.substr(0, 120) + "…";
                hud_.update(true, "error", msg, "", 2.5);
                if (!hud_.enabled()) {
                    notify_desktop("Dictation Error", "Voice server error: " + http_err, cfg_.notify);
                }
                continue;
            }
            {
                std::lock_guard<std::recursive_mutex> lock(mu_);
                if (stop_event_.load() || seg.utterance_gen != utterance_gen_) {
                    decrement_pending_locked(&seg);
                    continue;
                }
            }
            json data;
            try {
                data = json::parse(resp_body);
            } catch (...) {
                data = json::object();
            }
            std::string raw_text = trim(data.contains("text") && data["text"].is_string()
                                            ? data["text"].get<std::string>()
                                            : "");
            std::optional<double> latency_ms, rtf;
            if (data.contains("latency_ms") && data["latency_ms"].is_number())
                latency_ms = data["latency_ms"].get<double>();
            if (data.contains("rtf") && data["rtf"].is_number()) rtf = data["rtf"].get<double>();

            if (!raw_text.empty()) {
                if (cfg_.voice_commands) {
                    auto actions = parse_voice_commands(raw_text);
                    if (actions.empty() && cfg_.chinese_variant != "none" && !cfg_.chinese_variant.empty()) {
                        std::string converted = convert_chinese_variant(raw_text, cfg_.chinese_variant);
                        if (converted != raw_text) actions = parse_voice_commands(converted);
                    }
                    if (!actions.empty()) {
                        dump_debug_segment(samples, dur_sec, seg.gap_sec, false, raw_text,
                                           "<command:" + raw_text + ">", latency_ms, rtf);
                        {
                            std::lock_guard<std::recursive_mutex> lock(mu_);
                            last_speech_ts_ = now_sec();
                            decrement_pending_locked(&seg);
                        }
                        if (stop_event_.load()) continue;
                        execute_voice_actions(actions);
                        continue;
                    }
                }
                std::string text;
                if (cfg_.voice_commands) {
                    text = convert_chinese_variant(apply_spoken_punctuation(raw_text), cfg_.chinese_variant);
                } else {
                    text = convert_chinese_variant(raw_text, cfg_.chinese_variant);
                }
                text = apply_vocabulary_aliases(text, cfg_.vocabulary);

                int leading_bs = 0;
                std::string paste_payload = text;
                std::string prev_chunk;
                {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    prev_chunk = session_last_text_;
                }
                if (cfg_.stitch_punctuation && !prev_chunk.empty() && seg.gap_sec.has_value() &&
                    kbd_.available()) {
                    auto [new_prev, new_next] =
                        stitch_transcript_pair(prev_chunk, text, seg.gap_sec, cfg_.stitch_sentence_pause_sec,
                                               cfg_.stitch_lowercase_continuation);
                    if (new_prev != prev_chunk) {
                        std::optional<std::string> cur_opt;
                        try {
                            cur_opt = detect_active_window_class();
                        } catch (...) {
                        }
                        std::string cur_win = trim(cur_opt.value_or(""));
                        std::string prev_win;
                        {
                            std::lock_guard<std::mutex> lock(clip_mu_);
                            prev_win = trim(last_paste_window_class_);
                        }
                        if (prev_win.empty() || cur_win.empty() || prev_win != cur_win) {
                            log_warn("Focus changed during stitch ('" + prev_win + "' -> '" + cur_win +
                                     "'); skipping stitch backspaces");
                        } else {
                            bool had_space = !is_pure_punctuation(prev_chunk) &&
                                             needs_trailing_space(prev_chunk);
                            leading_bs = static_cast<int>(utf8_length(prev_chunk) - utf8_length(new_prev)) +
                                         (had_space ? 1 : 0);
                            std::string sep = needs_trailing_space(new_prev) ? " " : "";
                            paste_payload = sep + new_next;
                        }
                    }
                }
                dump_debug_segment(samples, dur_sec, seg.gap_sec, false, raw_text, text, latency_ms, rtf);
                if (cfg_.log_transcripts) {
                    log_info("ASR: " + text);
                } else {
                    log_info("ASR: " + std::to_string(utf8_length(text)) + " chars");
                }
                if (stop_event_.load()) {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    decrement_pending_locked(&seg);
                    continue;
                }
                bool paste_ok = false;
                if (leading_bs > 0) {
                    paste_ok = paste_text(paste_payload, false, leading_bs);
                    if (paste_ok) record_transcript_history(text);
                } else {
                    paste_ok = paste_text(text, true, 0);
                }
                {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    session_last_text_ = paste_ok ? text : "";
                }
                bool still_active = false, in_speech = false;
                {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    decrement_pending_locked(&seg);
                    last_speech_ts_ = now_sec();
                    still_active = active_;
                    in_speech = in_speech_;
                }
                if (!in_speech && !paste_ok) {
                    hud_.update(true, "error", "Paste failed", "", 2.0, false, false);
                } else if (!in_speech) {
                    int pasted_len;
                    bool has_hist;
                    {
                        std::lock_guard<std::mutex> lock(clip_mu_);
                        pasted_len = last_pasted_len_;
                    }
                    {
                        std::lock_guard<std::recursive_mutex> lock(mu_);
                        has_hist = !transcript_history_.empty();
                    }
                    bool can_clear = pasted_len > 0;
                    if (still_active) {
                        can_clear_until_.store(can_clear ? now_sec() + 30.0 : 0.0);
                        hud_.update(true, "committed", text, "", 0.0, can_clear, has_hist);
                    } else {
                        double hold_sec = (can_clear || has_hist) ? cfg_.hud_commit_hold_sec : 1.2;
                        can_clear_until_.store(can_clear ? now_sec() + hold_sec : 0.0);
                        hud_.update(true, "committed", text, "", hold_sec, can_clear, has_hist);
                    }
                }
            } else {
                dump_debug_segment(samples, dur_sec, seg.gap_sec, false, "", "", latency_ms, rtf);
                bool still_active = false, in_speech = false;
                int pending = 0;
                std::string hint;
                {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    decrement_pending_locked(&seg);
                    still_active = active_;
                    in_speech = in_speech_;
                    pending = pending_segments_;
                    if (!in_speech && pending == 0 && still_active) hint = listening_hint();
                }
                if (!in_speech && pending == 0) {
                    if (still_active) hud_.update(true, "listening", "", hint);
                    else hud_.update(false, "idle", "", "");
                }
            }
        }
    }

    void on_cancel_button_press() {
        bool is_busy = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            is_busy = active_ || pending_segments_ > 0 || !segment_queue_.empty();
        }
        if (is_busy) {
            enqueue_command("cancel");
            return;
        }
        int pasted_len;
        {
            std::lock_guard<std::mutex> lock(clip_mu_);
            pasted_len = last_pasted_len_;
        }
        if (pasted_len > 0 && now_sec() <= can_clear_until_.load()) enqueue_command("clear_last");
    }

    void hid_watcher_loop() {
        std::string cancel_btn = cfg_.cancel_button;
        if (cfg_.button == "NONE" && cfg_.preload_button == "NONE" && cancel_btn == "NONE") {
            log_info("Hardware HID trigger disabled (--button none); listening for SIGUSR1/SIGUSR2/SIGURG");
            return;
        }
        bool was_pressed = false, preload_was_pressed = false, cancel_was_pressed = false;
        double last_toggle_ts = 0.0, last_preload_ts = 0.0, last_cancel_ts = 0.0;
        std::optional<double> hybrid_press_ts;
        bool hybrid_started_from_idle = false, hybrid_hint_promoted = false;

        while (!stop_event_.load()) {
            auto dev_path = find_deck_hidraw();
            if (!dev_path) {
                for (int i = 0; i < 20 && !stop_event_.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            int fd = ::open(dev_path->c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) fd = ::open(dev_path->c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                log_warn("Cannot open " + *dev_path + ": " + std::strerror(errno));
                for (int i = 0; i < 20 && !stop_event_.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(hid_mu_);
                hid_fd_ = fd;
            }
            std::vector<std::string> extras;
            if (cancel_btn != "NONE") extras.push_back("cancel=" + cancel_btn);
            if (cfg_.preload_button != "NONE") extras.push_back("preload=" + cfg_.preload_button);
            std::string extra_str;
            if (!extras.empty()) extra_str = " + " + join(extras, ", ");
            log_info("Watching Steam Deck " + cfg_.button + " on " + *dev_path + " (mode=" + cfg_.mode +
                     extra_str + ")");
            try {
                while (!stop_event_.load()) {
                    struct pollfd pfd {};
                    pfd.fd = fd;
                    pfd.events = POLLIN;
                    int timeout = hybrid_press_ts.has_value() ? 50 : 250;
                    int pr = poll(&pfd, 1, timeout);
                    double now = now_sec();
                    if (cfg_.mode == "hybrid" && hybrid_press_ts.has_value() && hybrid_started_from_idle &&
                        !hybrid_hint_promoted &&
                        (now - *hybrid_press_ts) >= cfg_.hybrid_hold_sec) {
                        hybrid_hint_promoted = true;
                        bool can_update_hint = false;
                        {
                            std::lock_guard<std::recursive_mutex> lock(mu_);
                            hybrid_hold_active_ = true;
                            can_update_hint =
                                active_ && !in_speech_ && pending_segments_ == 0;
                        }
                        if (can_update_hint) {
                            std::string hint;
                            {
                                std::lock_guard<std::recursive_mutex> lock(mu_);
                                hint = listening_hint();
                            }
                            hud_.update(true, "listening", "", hint);
                        }
                    }
                    if (pr <= 0) continue;
                    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
                    if (!(pfd.revents & POLLIN)) continue;
                    uint8_t pkt[64];
                    ssize_t n = ::read(fd, pkt, sizeof(pkt));
                    if (n <= 0) {
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                        break;
                    }
                    now = now_sec();
                    if (cfg_.button != "NONE") {
                        auto pressed = decode_deck_button(pkt, static_cast<size_t>(n), cfg_.button);
                        if (pressed.has_value()) {
                            if (cfg_.mode == "toggle") {
                                if (*pressed && !was_pressed && (now - last_toggle_ts) > 0.35) {
                                    last_toggle_ts = now;
                                    enqueue_command("toggle");
                                }
                            } else if (cfg_.mode == "hold") {
                                if (*pressed && !was_pressed) enqueue_command("start");
                                else if (!*pressed && was_pressed) enqueue_command("stop");
                            } else {
                                if (*pressed && !was_pressed) {
                                    bool currently_active;
                                    {
                                        std::lock_guard<std::recursive_mutex> lock(mu_);
                                        currently_active = active_;
                                    }
                                    if (!currently_active && (now - last_toggle_ts) > 0.20) {
                                        hybrid_press_ts = now;
                                        hybrid_started_from_idle = true;
                                        hybrid_hint_promoted = false;
                                        enqueue_command("start");
                                    } else if (currently_active && (now - last_toggle_ts) > 0.20) {
                                        last_toggle_ts = now;
                                        hybrid_press_ts.reset();
                                        hybrid_started_from_idle = false;
                                        hybrid_hint_promoted = false;
                                        enqueue_command("stop");
                                    }
                                } else if (!*pressed && was_pressed) {
                                    if (hybrid_started_from_idle && hybrid_press_ts.has_value()) {
                                        double held_for = now - *hybrid_press_ts;
                                        if (held_for >= cfg_.hybrid_hold_sec) {
                                            last_toggle_ts = now;
                                            enqueue_command("stop");
                                        }
                                    }
                                    hybrid_press_ts.reset();
                                    hybrid_started_from_idle = false;
                                    hybrid_hint_promoted = false;
                                }
                            }
                            was_pressed = *pressed;
                        }
                    }
                    if (cancel_btn != "NONE") {
                        auto c_pressed = decode_deck_button(pkt, static_cast<size_t>(n), cancel_btn);
                        if (c_pressed.has_value()) {
                            if (*c_pressed && !cancel_was_pressed && (now - last_cancel_ts) > 0.25) {
                                last_cancel_ts = now;
                                hybrid_press_ts.reset();
                                hybrid_started_from_idle = false;
                                hybrid_hint_promoted = false;
                                on_cancel_button_press();
                            }
                            cancel_was_pressed = *c_pressed;
                        }
                    }
                    if (cfg_.preload_button != "NONE") {
                        auto p_pressed = decode_deck_button(pkt, static_cast<size_t>(n), cfg_.preload_button);
                        if (p_pressed.has_value()) {
                            if (*p_pressed && !preload_was_pressed && (now - last_preload_ts) > 0.5) {
                                last_preload_ts = now;
                                enqueue_command("preload");
                            }
                            preload_was_pressed = *p_pressed;
                        }
                    }
                }
            } catch (const std::exception& e) {
                log_warn(std::string("HID read error (") + e.what() + "); reconnecting...");
            }
            {
                std::lock_guard<std::mutex> lock(hid_mu_);
                hid_fd_ = -1;
                ::close(fd);
            }
            if ((cfg_.mode == "hold" && was_pressed) ||
                (cfg_.mode == "hybrid" && was_pressed && hybrid_hint_promoted)) {
                enqueue_command("stop");
            }
            was_pressed = preload_was_pressed = cancel_was_pressed = false;
            hybrid_press_ts.reset();
            hybrid_started_from_idle = hybrid_hint_promoted = false;
            if (!stop_event_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // ---- PipeWire capture -------------------------------------------------
    struct CaptureProc {
        pid_t pid = -1;
        int fd = -1;
    };

    CaptureProc spawn_pw_record() {
        CaptureProc out;
        auto bin = which("pw-record");
        if (!bin) {
            log_error("'pw-record' not found on PATH; cannot capture microphone audio");
            return out;
        }
        std::string latency = std::to_string(kWindowSize) + "/" + std::to_string(kSampleRate);
        std::vector<std::string> env_storage = build_env_strings({{"PIPEWIRE_LATENCY", latency}});
        std::vector<char*> cenvp;
        cenvp.reserve(env_storage.size() + 1);
        for (auto& s : env_storage) cenvp.push_back(s.data());
        cenvp.push_back(nullptr);
        char arg_rate[] = "--rate=16000";
        char arg_chan[] = "--channels=1";
        char arg_fmt[] = "--format=s16";
        char arg_dash[] = "-";
        char* cargv[] = {const_cast<char*>(bin->c_str()), arg_rate, arg_chan, arg_fmt, arg_dash, nullptr};
        int pipefd[2] = {-1, -1};
        if (pipe2(pipefd, O_CLOEXEC) != 0) return out;
        pid_t pid = fork();
        if (pid < 0) {
            ::close(pipefd[0]);
            ::close(pipefd[1]);
            return out;
        }
        if (pid == 0) {
            setsid();
            dup2(pipefd[1], STDOUT_FILENO);
            int devnull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                ::close(devnull);
            }
            ::close(pipefd[0]);
            ::close(pipefd[1]);
            execve(cargv[0], cargv, cenvp.data());
            _exit(127);
        }
        ::close(pipefd[1]);
        out.pid = pid;
        out.fd = pipefd[0];
        return out;
    }

    void terminate_capture(CaptureProc& p) {
        if (p.fd >= 0) {
            ::close(p.fd);
            p.fd = -1;
        }
        if (p.pid > 0) {
            kill(p.pid, SIGTERM);
            int status = 0;
            bool reaped = false;
            for (int i = 0; i < 20; ++i) {
                pid_t w = waitpid(p.pid, &status, WNOHANG);
                if (w == p.pid) {
                    reaped = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!reaped) {
                kill(p.pid, SIGKILL);
                waitpid(p.pid, &status, 0);
            }
            p.pid = -1;
        }
    }

    void feed_capture_bytes(std::vector<uint8_t>& buf, const uint8_t* data, size_t len,
                            bool& closed_for_idle, bool active_only) {
        buf.insert(buf.end(), data, data + len);
        const size_t bytes_per_window = static_cast<size_t>(kWindowSize) * 2;
        while (buf.size() >= bytes_per_window) {
            std::vector<float> frame(kWindowSize);
            for (int i = 0; i < kWindowSize; ++i) {
                int16_t v = static_cast<int16_t>(static_cast<uint16_t>(buf[i * 2]) |
                                                 (static_cast<uint16_t>(buf[i * 2 + 1]) << 8));
                frame[i] = static_cast<float>(v) / 32768.0f;
            }
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(bytes_per_window));
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (active_) {
                try {
                    feed_active_frame_locked(frame);
                } catch (const std::exception& e) {
                    log_error(std::string("Error processing mic frame; continuing: ") + e.what());
                }
            } else if (active_only) {
                closed_for_idle = false;
                break;
            } else {
                if (flush_requested_) {
                    flush_requested_ = false;
                    safe_flush_vad_locked();
                } else if (cfg_.idle_mic_close_sec > 0 && last_dictation_end_ > 0 &&
                           (now_sec() - last_dictation_end_) >= cfg_.idle_mic_close_sec) {
                    preroll_.clear();
                    closed_for_idle = true;
                    break;
                }
                preroll_.push_back(std::move(frame));
                while (static_cast<int>(preroll_.size()) > cfg_.preroll_frames) preroll_.pop_front();
            }
        }
        if (closed_for_idle) {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            preroll_.clear();
        }
    }

    void ondemand_capture_loop() {
        CaptureProc proc = spawn_pw_record();
        if (proc.pid <= 0 || proc.fd < 0) return;
        std::vector<uint8_t> buf;
        bool flush_on_exit = true;
        for (;;) {
            if (ondemand_stop_.load() || stop_event_.load()) break;
            struct pollfd pfd {};
            pfd.fd = proc.fd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 100);
            if (pr <= 0) continue;
            uint8_t chunk[4096];
            ssize_t n = ::read(proc.fd, chunk, sizeof(chunk));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            bool active_now;
            {
                std::lock_guard<std::recursive_mutex> lock(mu_);
                active_now = active_;
            }
            if (!active_now) {
                flush_on_exit = false;
                break;
            }
            bool closed_for_idle = false;
            feed_capture_bytes(buf, chunk, static_cast<size_t>(n), closed_for_idle, true);
            if (closed_for_idle) break;
        }
        terminate_capture(proc);
        if (flush_on_exit) {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            safe_flush_vad_locked();
        }
    }

    void warm_audio_reader_loop() {
        mic_reader_alive_.store(true);
        if (cfg_.idle_mic_close_sec > 0) {
            log_info("Warm PipeWire mic stream in lazy idle-close mode (auto-close after " +
                     std::to_string(static_cast<int>(cfg_.idle_mic_close_sec)) + "s idle)");
        }
        while (!stop_event_.load()) {
            mic_ready_.store(false);
            if (cfg_.idle_mic_close_sec > 0) {
                while (!stop_event_.load()) {
                    bool active_now;
                    {
                        std::lock_guard<std::recursive_mutex> lock(mu_);
                        active_now = active_;
                    }
                    if (active_now) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (stop_event_.load()) break;
            }
            CaptureProc proc = spawn_pw_record();
            if (proc.pid <= 0 || proc.fd < 0) {
                for (int i = 0; i < 20 && !stop_event_.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            std::vector<uint8_t> buf;
            log_info("Warm low-latency PipeWire mic stream ready (" +
                     std::to_string(cfg_.preroll_frames * 32) + " ms pre-roll)");
            bool closed_for_idle = false;
            while (!stop_event_.load()) {
                struct pollfd pfd {};
                pfd.fd = proc.fd;
                pfd.events = POLLIN;
                int pr = poll(&pfd, 1, 100);
                if (pr <= 0) {
                    std::lock_guard<std::recursive_mutex> lock(mu_);
                    if (flush_requested_) {
                        flush_requested_ = false;
                        safe_flush_vad_locked();
                    } else if (!active_ && cfg_.idle_mic_close_sec > 0 && last_dictation_end_ > 0 &&
                               (now_sec() - last_dictation_end_) >= cfg_.idle_mic_close_sec) {
                        preroll_.clear();
                        closed_for_idle = true;
                        break;
                    }
                    continue;
                }
                if (!(pfd.revents & POLLIN)) {
                    if (pfd.revents & (POLLHUP | POLLERR)) break;
                    continue;
                }
                uint8_t chunk[4096];
                ssize_t n = ::read(proc.fd, chunk, sizeof(chunk));
                if (n <= 0) {
                    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    if (n < 0) log_warn(std::string("Mic stream read failed (") + std::strerror(errno) +
                                        "); restarting capture");
                    break;
                }
                if (!mic_ready_.load()) mic_ready_.store(true);
                feed_capture_bytes(buf, chunk, static_cast<size_t>(n), closed_for_idle, false);
                if (closed_for_idle) break;
            }
            mic_ready_.store(false);
            terminate_capture(proc);
            if (closed_for_idle) {
                log_info("Closed idle PipeWire mic stream (Bluetooth A2DP & power saved)");
            } else if (!stop_event_.load()) {
                for (int i = 0; i < 10 && !stop_event_.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        mic_reader_alive_.store(false);
        mic_ready_.store(false);
    }

    // ---- CLI command files / auto-stop -----------------------------------
    void dispatch_cli_command_file() {
        fs::path base = cfg_.cli_cmd_prefix;
        std::vector<fs::path> candidates;
        std::error_code ec;
        if (fs::is_regular_file(base, ec)) candidates.push_back(base);
        fs::path parent = base.parent_path();
        std::string prefix_name = base.filename().string() + ".";
        if (fs::is_directory(parent, ec)) {
            std::vector<fs::path> extra;
            for (const auto& e : fs::directory_iterator(parent, ec)) {
                std::string n = e.path().filename().string();
                if (starts_with(n, prefix_name) && e.path().filename() != base.filename() &&
                    fs::is_regular_file(e.path(), ec)) {
                    extra.push_back(e.path());
                }
            }
            std::sort(extra.begin(), extra.end());
            for (auto& p : extra) candidates.push_back(std::move(p));
        }
        for (const auto& path : candidates) {
            std::string action;
            try {
                auto raw = read_file(path);
                if (raw) action = lower(trim(*raw));
            } catch (...) {
            }
            std::error_code ec2;
            fs::remove(path, ec2);
            if (action.empty()) continue;
            log_debug("CLI command action: " + action);
            try {
                if (action == "paste_last" || action == "paste-last" || action == "repaste") {
                    paste_last_transcript();
                } else if (action == "cancel") {
                    cancel_dictation();
                } else if (action == "clear_last") {
                    clear_last_segment();
                } else if (action == "toggle" || action == "start" || action == "stop" || action == "preload") {
                    enqueue_command(action);
                }
            } catch (const std::exception& e) {
                log_error("CLI command file action failed: " + std::string(e.what()));
            }
        }
    }

    void check_auto_stop_silence() {
        if (cfg_.auto_stop_silence_sec <= 0 || (cfg_.mode != "toggle" && cfg_.mode != "hybrid")) return;
        bool should_stop = false;
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            if (hybrid_hold_active_) return;
            if (active_ && !in_speech_ && pending_segments_ == 0 && last_speech_ts_ > 0 &&
                (now_sec() - last_speech_ts_) >= cfg_.auto_stop_silence_sec) {
                should_stop = true;
            }
        }
        if (should_stop) stop_dictation("auto_silence");
    }

    void shutdown() {
        if (shutdown_done_) return;
        shutdown_done_ = true;
        g_signal_pipe_wr.store(-1, std::memory_order_release);
        stop_event_.store(true);
        {
            std::lock_guard<std::recursive_mutex> lock(mu_);
            seg_cv_.notify_all();
        }
        try {
            stop_dictation();
        } catch (...) {
        }
        if (audio_thread_.joinable()) audio_thread_.join();
        if (hid_thread_.joinable()) hid_thread_.join();
        if (worker_thread_.joinable()) worker_thread_.join();
        if (ondemand_thread_.joinable()) ondemand_thread_.join();
        if (warmup_thread_.joinable()) warmup_thread_.join();
        // Restore any pending clipboard snapshot on shutdown.
        {
            std::optional<ClipboardSnapshot> snap;
            {
                std::lock_guard<std::mutex> lock(clip_mu_);
                restore_scheduled_ = false;
                snap = saved_clip_;
                saved_clip_.reset();
            }
            if (snap) {
                try {
                    clipboard_.restore(snap);
                } catch (...) {
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(speaker_mu_);
            speaker_extractor_.reset();
            speaker_profile_.reset();
        }
        hud_.close();
        kbd_.close();
        std::error_code ec;
        if (instance_owned_) {
            fs::remove(cfg_.pid_file, ec);
            if (fs::is_directory(cfg_.runtime_dir, ec)) {
                std::error_code it_ec;
                for (fs::directory_iterator it(cfg_.runtime_dir, it_ec), end; !it_ec && it != end;
                     it.increment(it_ec)) {
                    std::string n = it->path().filename().string();
                    if (starts_with(n, "cli_command")) {
                        std::error_code ec2;
                        fs::remove(it->path(), ec2);
                    }
                }
            }
        }
        if (lock_fd_ >= 0) {
            if (instance_owned_ && cfg_.owns_runtime_dir) {
                std::error_code ec2;
                fs::remove_all(cfg_.runtime_dir, ec2);
            }
            ::close(lock_fd_);
            lock_fd_ = -1;
        }
        if (wake_pipe_[0] >= 0) {
            ::close(wake_pipe_[0]);
            wake_pipe_[0] = -1;
        }
        if (wake_pipe_[1] >= 0) {
            ::close(wake_pipe_[1]);
            wake_pipe_[1] = -1;
        }
    }
    bool shutdown_done_ = false;
};

}  // namespace

int run_daemon(DaemonConfig cfg) {
    Daemon daemon(std::move(cfg));
    return daemon.run();
}

int daemon_test_buttons(double seconds) {
    auto dev = find_deck_hidraw();
    if (!dev) {
        std::cerr << "No Steam Deck HID input2 device found (VID:PID 28DE:1205).\n";
        return 1;
    }
    std::cout << "Monitoring " << *dev << " for " << static_cast<int>(seconds)
              << "s — press R1/L1/L4/R4/L5/R5/DPAD..." << std::endl;
    int fd = ::open(dev->c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        std::cerr << "Cannot open " << *dev << ": " << std::strerror(errno) << "\n";
        return 1;
    }
    std::map<std::string, bool> prev;
    for (const auto& [name, _] : deck_button_map()) prev[name] = false;
    auto end = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                  std::chrono::duration<double>(std::max(0.0, seconds)));
    while (Clock::now() < end) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0 || !(pfd.revents & POLLIN)) continue;
        uint8_t pkt[64];
        ssize_t n = ::read(fd, pkt, sizeof(pkt));
        if (n <= 0) continue;
        for (const auto& [name, _] : deck_button_map()) {
            auto cur = decode_deck_button(pkt, static_cast<size_t>(n), name);
            if (cur.has_value() && *cur != prev[name]) {
                std::cout << name << ": " << (*cur ? "PRESSED" : "RELEASED") << std::endl;
                prev[name] = *cur;
            }
        }
    }
    ::close(fd);
    return 0;
}

int daemon_test_vad_wav(const fs::path& wav_path, const std::string& server_url_arg,
                        const fs::path& vad_model_arg) {
    DaemonConfig cfg = load_daemon_config();
    if (!server_url_arg.empty()) {
        std::string u = server_url_arg;
        while (!u.empty() && u.back() == '/') u.pop_back();
        cfg.server_url = u;
    }
    if (!vad_model_arg.empty()) cfg.vad_model_path = vad_model_arg;
    std::vector<float> samples;
    std::string err;
    if (!read_wav_mono_16k(wav_path, &samples, &err)) {
        std::cerr << err << "\n";
        return 1;
    }
    VadEngine vad(1);
    if (!vad.load(cfg.vad_model_path.string(), &err)) {
        std::cerr << "Failed to load VAD model: " << err << "\n";
        return 1;
    }
    std::vector<float> padded = samples;
    padded.insert(padded.end(), kSampleRate, 0.0f);
    std::vector<VadSegment> vad_segments;
    if (!vad.run(padded, cfg.vad_threshold, cfg.min_silence_sec, cfg.min_speech_sec, 0.03, 20.0,
                 &vad_segments, &err)) {
        std::cerr << "VAD failed: " << err << "\n";
        return 1;
    }
    size_t min_samples =
        static_cast<size_t>(std::max<int64_t>(0, std::llround(kSampleRate * cfg.min_segment_sec)));
    std::vector<CapturedSegment> segments;
    int discarded = 0;
    std::optional<int64_t> last_end;
    for (const auto& vs : vad_segments) {
        int64_t start = static_cast<int64_t>(std::llround(vs.start_sec * kSampleRate));
        int64_t end = static_cast<int64_t>(std::llround(vs.end_sec * kSampleRate));
        start = std::max<int64_t>(0, std::min<int64_t>(start, static_cast<int64_t>(samples.size())));
        end = std::max<int64_t>(0, std::min<int64_t>(end, static_cast<int64_t>(samples.size())));
        if (end <= start) continue;
        CapturedSegment seg;
        seg.samples.assign(samples.begin() + start, samples.begin() + end);
        seg.start_sample = start;
        if (last_end && start >= *last_end) seg.gap_sec = round3(static_cast<double>(start - *last_end) / kSampleRate);
        last_end = start + static_cast<int64_t>(seg.samples.size());
        if (seg.samples.size() < min_samples) {
            ++discarded;
            continue;
        }
        segments.push_back(std::move(seg));
    }
    std::cout << "Silero VAD detected " << segments.size() << " speech segment(s) in " << wav_path.filename().string();
    if (discarded > 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.2f", cfg.min_segment_sec);
        std::cout << " (" << discarded << " discarded < " << buf << "s)";
    }
    std::cout << "\n";

    Endpoint ep;
    if (!parse_endpoint(cfg.server_url, &ep, &err)) {
        std::cerr << "Invalid server URL: " << err << "\n";
        return 1;
    }
    std::vector<std::pair<std::string, std::optional<double>>> transcripts;
    int idx = 0;
    for (const auto& seg : segments) {
        ++idx;
        std::string wav = build_wav_bytes(seg.samples.data(), seg.samples.size(), kSampleRate);
        if (wav.empty()) {
            std::cerr << "Segment " << idx << " too large for WAV encoding\n";
            return 1;
        }
        httplib::Client cli(ep.host, ep.port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(60, 0);
        cli.set_write_timeout(60, 0);
        httplib::Headers headers;
        if (!cfg.api_token.empty()) headers.emplace("Authorization", "Bearer " + cfg.api_token);
        httplib::MultipartFormDataItems items;
        httplib::MultipartFormData fp;
        fp.name = "file";
        fp.filename = "seg" + std::to_string(idx) + ".wav";
        fp.content = wav;
        fp.content_type = "audio/wav";
        items.push_back(fp);
        if (!cfg.language.empty()) {
            httplib::MultipartFormData lp;
            lp.name = "language";
            lp.content = cfg.language;
            items.push_back(lp);
        }
        auto res = cli.Post(ep.prefix + "/v1/audio/transcriptions", headers, items);
        if (!res || res->status < 200 || res->status >= 300) {
            std::cerr << "ASR request failed";
            if (!res) std::cerr << ": " << httplib::to_string(res.error());
            else std::cerr << ": HTTP " << res->status << " " << res->body;
            std::cerr << "\n";
            return 1;
        }
        json d;
        try {
            d = json::parse(res->body);
        } catch (...) {
            std::cerr << "Invalid JSON from server\n";
            return 1;
        }
        std::string text = d.value("text", "");
        std::string gap_label;
        if (seg.gap_sec) {
            char gb[64];
            std::snprintf(gb, sizeof(gb), ", gap=%.3fs", *seg.gap_sec);
            gap_label = gb;
        }
        std::string audio_secs = d.contains("audio_seconds") ? d["audio_seconds"].dump() : "?";
        std::string latency = d.contains("latency_ms") ? d["latency_ms"].dump() : "?";
        std::string rtf = d.contains("rtf") ? d["rtf"].dump() : "?";
        std::cout << "  Segment " << idx << " (" << audio_secs << "s" << gap_label << " -> " << latency
                  << "ms, RTF " << rtf << "): '" << text << "'\n";
        transcripts.push_back({text, seg.gap_sec});
    }
    if (cfg.stitch_punctuation && transcripts.size() > 1) {
        std::string stitched = join_stitched_transcripts(transcripts, cfg.stitch_sentence_pause_sec,
                                                         cfg.stitch_lowercase_continuation);
        std::cout << "Stitched transcript: '" << stitched << "'\n";
    }
    return 0;
}

}  // namespace deckvox
