#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifndef DECKVOX_VERSION
#define DECKVOX_VERSION "0.4.0"
#endif

namespace deckvox {

namespace fs = std::filesystem;

constexpr const char* kVersion = DECKVOX_VERSION;
constexpr int kSampleRate = 16000;
constexpr int kWindowSize = 512;

// ---- logging -------------------------------------------------------------
enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };
void init_logging(const char* env_key);
void log_msg(LogLevel level, const std::string& msg);
inline void log_debug(const std::string& m) { log_msg(LogLevel::Debug, m); }
inline void log_info(const std::string& m) { log_msg(LogLevel::Info, m); }
inline void log_warn(const std::string& m) { log_msg(LogLevel::Warn, m); }
inline void log_error(const std::string& m) { log_msg(LogLevel::Error, m); }

// ---- strings / env -------------------------------------------------------
std::string trim(std::string_view s);
std::string lower(std::string_view s);
std::string upper(std::string_view s);
bool starts_with(std::string_view s, std::string_view p);
bool ends_with(std::string_view s, std::string_view p);
std::vector<std::string> split(std::string_view s, char delim);
std::string join(const std::vector<std::string>& v, const std::string& sep);
std::string replace_all(std::string s, std::string_view from, std::string_view to);
bool env_present(const std::string& key);
std::optional<std::string> env_value(const std::string& key);
std::string env_or(const std::string& key, const std::string& def = "");
std::optional<std::string> which(const std::string& name);
std::string getenv_compat(const char* key);

// UTF-8 helpers
size_t utf8_length(std::string_view s);
std::vector<char32_t> utf8_codepoints(std::string_view s);
bool is_cjk_codepoint(char32_t cp);
bool is_cjk_char_at_end(std::string_view s);
bool needs_trailing_space(std::string_view s);
std::string utf8_lower_first_word(std::string s);

// ---- files / runtime -----------------------------------------------------
fs::path home_dir();
fs::path config_path();
fs::path base_dir();       // directory containing the running binary
fs::path default_models_dir();
bool mkdir_private(const fs::path& p);
bool write_file_private(const fs::path& p, std::string_view data, bool atomic = true);
std::optional<std::string> read_file(const fs::path& p);
std::string format_iso_time();
double monotonic_seconds();
std::string expand_user(const std::string& p);

// ---- process / system ----------------------------------------------------
int run_command(const std::vector<std::string>& argv, std::string* out = nullptr,
                std::string* err = nullptr, double timeout_sec = 10.0,
                const std::map<std::string, std::string>& env_overrides = {});
void spawn_detached(const std::vector<std::string>& argv,
                    const std::map<std::string, std::string>& env_overrides = {});
double current_rss_mb();
double peak_rss_mb();
size_t current_rss_bytes();
std::optional<int> read_pid_file(const fs::path& p);
bool pid_looks_like_daemon(int pid);
bool is_loopback_host(const std::string& host);
std::string strip_brackets(std::string host);
std::string map_language_to_code(const std::string& lang);

// ---- misc ----------------------------------------------------------------
std::string version_string();
std::string build_info();

}  // namespace deckvox
