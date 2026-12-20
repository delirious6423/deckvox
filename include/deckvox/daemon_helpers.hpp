#pragma once

#include "deckvox/chinese.hpp"
#include "deckvox/config.hpp"
#include "deckvox/engine.hpp"
#include "deckvox/speaker_profile.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace deckvox {

namespace fs = std::filesystem;

// ---- configuration -------------------------------------------------------
struct DaemonConfig {
    fs::path config_file;
    ConfigTable dictation;   // [dictation] table (or root fallback for legacy flat configs)
    ConfigTable server;      // [server] table
    std::map<std::string, std::string> vocabulary;

    fs::path runtime_dir;
    bool owns_runtime_dir = false;
    fs::path pid_file;
    fs::path cli_cmd_prefix;
    fs::path history_file;
    fs::path last_transcript_file;
    fs::path hud_state_path;
    fs::path chime_on;
    fs::path chime_off;
    fs::path vad_model_path;
    fs::path asr_model_path;
    fs::path speaker_model_path;
    fs::path voice_profile_path;

    std::string server_url = "http://127.0.0.1:8765";
    std::string api_token;
    std::string button = "L4";
    std::string preload_button = "NONE";
    std::string cancel_button = "R4";
    std::string mode = "hybrid";
    std::string paste_shortcut = "auto";
    std::string chinese_variant = "none";
    std::string hud_position = "top";
    std::string language;
    std::string debug_dump_dir;
    std::string model_preview_dir;

    double voice_profile_threshold = -1.0;  // <0 = use profile's stored threshold

    bool hud_enabled = true;
    bool live_preview = false;
    bool voice_commands = true;
    bool log_transcripts = false;
    bool warm_mic = true;
    bool restore_clipboard = true;
    bool paste_with_shift = false;
    bool chimes = true;
    bool haptics = true;
    bool notify = true;
    bool stitch_segments = true;
    bool stitch_punctuation = true;
    bool stitch_lowercase_continuation = true;

    double hud_idle_close_sec = 60.0;
    double hud_commit_hold_sec = 4.0;
    double hybrid_hold_sec = 0.25;
    double idle_mic_close_sec = 45.0;
    double auto_stop_silence_sec = 60.0;
    double dead_mic_warn_sec = 2.0;
    double min_silence_sec = 0.70;
    double min_speech_sec = 0.15;
    double vad_threshold = 0.45;
    double min_segment_sec = 0.10;
    double stitch_merge_wait_sec = 0.35;
    double stitch_short_cmd_max_sec = 1.40;
    double stitch_short_merge_wait_sec = 0.10;
    double stitch_max_gap_sec = 1.20;
    double stitch_max_duration_sec = 12.0;
    double stitch_sentence_pause_sec = 1.50;
    int preroll_frames = 15;
    int segment_pad_ms = 160;
    int history_max_items = 10;
};

DaemonConfig load_daemon_config();
void apply_config_cli_overrides(DaemonConfig& cfg, const std::map<std::string, std::string>& overrides);

// Resolve runtime directory (`$XDG_RUNTIME_DIR/deckvox`, 0700) with fallbacks.
std::pair<fs::path, bool> get_runtime_dir();
std::map<std::string, std::string> detect_display_env();
std::map<std::string, std::string> dbus_env();
std::optional<std::string> detect_active_window_class();
bool is_terminal_window_class(const std::optional<std::string>& wm_class);

// ---- audio / VAD helpers -------------------------------------------------
std::pair<int, bool> compute_rms_level(const float* samples, size_t n);
fs::path write_pcm16_wav(const fs::path& path, const float* samples, size_t n, int sample_rate);
bool read_wav_mono_16k(const fs::path& path, std::vector<float>* out, std::string* error = nullptr);

struct CapturedSegment {
    std::vector<float> samples;
    std::optional<double> gap_sec;
    std::optional<int64_t> start_sample;
    int utterance_gen = 0;
    bool counted = true;
};

// Merge two adjacent speech segments when separated by a short pause and within duration cap.
std::optional<CapturedSegment> merge_audio_segments(const CapturedSegment& prev,
                                                    const CapturedSegment& nxt,
                                                    double max_gap_sec = 1.20,
                                                    double max_duration_sec = 12.0,
                                                    int sample_rate = 16000);

std::pair<std::string, std::string> stitch_transcript_pair(
    const std::string& prev_text, const std::string& next_text, std::optional<double> gap_sec,
    double sentence_pause_sec = 1.50, bool lowercase_continuation = true);

std::string join_stitched_transcripts(const std::vector<std::pair<std::string, std::optional<double>>>& items,
                                      double sentence_pause_sec = 1.50,
                                      bool lowercase_continuation = true);

std::string format_preview_text(const std::string& raw, int max_chars = 90);
std::string apply_vocabulary_aliases(const std::string& text,
                                     const std::map<std::string, std::string>& vocab);

// ---- Steam Deck HID / haptics --------------------------------------------
constexpr const char* kSteamDeckHidId = "0003:000028DE:00001205";
constexpr unsigned long kHidiocsfeature65 = 0xC0414806UL;
constexpr uint8_t kIdTriggerHapticPulse = 0x8F;

const std::map<std::string, std::pair<int, uint8_t>>& deck_button_map();
std::optional<bool> decode_deck_button(const uint8_t* pkt, size_t len, const std::string& button);
std::array<uint8_t, 65> build_haptic_feature_report(int pad = 0, int amplitude = 1600,
                                                    int period_us = 12000, int count = 1);
bool trigger_deck_haptic(int fd, const std::string& kind, bool enabled);
std::optional<std::string> find_deck_hidraw();

// ---- uinput virtual keyboard ---------------------------------------------
class UInputPasteKeyboard {
public:
    UInputPasteKeyboard() = default;
    ~UInputPasteKeyboard();
    UInputPasteKeyboard(const UInputPasteKeyboard&) = delete;
    UInputPasteKeyboard& operator=(const UInputPasteKeyboard&) = delete;

    bool open();
    void close();
    bool available() const { return available_; }
    void send_key(const std::string& key_name, bool ctrl = false, bool shift = false, int repeat = 1);
    void send_paste(bool with_shift = false) { send_key("v", true, with_shift, 1); }

private:
    void emit(uint16_t type, uint16_t code, int32_t value);
    int fd_ = -1;
    bool available_ = false;
    std::mutex io_lock_;
};

// ---- clipboard -----------------------------------------------------------
struct ClipboardSnapshot {
    std::string mime;
    std::vector<uint8_t> data;
    bool is_text = false;
};

struct CommandResult {
    bool ran = false;
    int status = -1;
    std::vector<uint8_t> out;
};

// Run a short helper command with optional stdin bytes and captured stdout (binary safe).
CommandResult run_helper_command(const std::vector<std::string>& argv,
                                 const std::vector<uint8_t>& input,
                                 const std::map<std::string, std::string>& env,
                                 double timeout_sec = 2.0,
                                 bool capture_stdout = true);

class ClipboardBackend {
public:
    ClipboardBackend();
    std::optional<ClipboardSnapshot> snapshot();
    bool restore(const std::optional<ClipboardSnapshot>& snap);
    bool set_text(const std::string& text);
    bool set_binary(const std::string& mime, const std::vector<uint8_t>& data);
    std::optional<std::string> get_text_if_plain();

private:
    std::map<std::string, std::string> env() const;
    std::optional<std::string> wl_copy_, wl_paste_, dbus_send_, qdbus_, xclip_, xsel_;
};

// ---- desktop integration -------------------------------------------------
void notify_desktop(const std::string& title, const std::string& body, bool enabled);
void prepare_chimes(const DaemonConfig& cfg);
void play_chime(const DaemonConfig& cfg, bool rising);
std::string iso_time_seconds();
std::string json_escape(const std::string& s);

}  // namespace deckvox
