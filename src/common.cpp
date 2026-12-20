#include "deckvox/common.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace deckvox {

namespace {
std::atomic<int> g_log_level{static_cast<int>(LogLevel::Info)};

std::string base_name_of(const std::string& path) {
    auto pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}
}  // namespace

void init_logging(const char* env_key) {
    std::string raw = upper(trim(env_or(env_key, "INFO")));
    LogLevel lvl = LogLevel::Info;
    if (raw == "DEBUG" || raw == "TRACE") lvl = LogLevel::Debug;
    else if (raw == "WARN" || raw == "WARNING") lvl = LogLevel::Warn;
    else if (raw == "ERROR" || raw == "CRITICAL") lvl = LogLevel::Error;
    else if (raw == "INFO") lvl = LogLevel::Info;
    else {
        std::cerr << "Invalid " << env_key << "=" << raw << "; falling back to INFO\n";
    }
    g_log_level.store(static_cast<int>(lvl));
}

void log_msg(LogLevel level, const std::string& msg) {
    if (static_cast<int>(level) < g_log_level.load()) return;
    const char* name = "INFO";
    switch (level) {
        case LogLevel::Debug: name = "DEBUG"; break;
        case LogLevel::Info: name = "INFO"; break;
        case LogLevel::Warn: name = "WARN"; break;
        case LogLevel::Error: name = "ERROR"; break;
    }
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    std::fprintf(stderr, "%s [%s] deckvox: %s\n", buf, name, msg.c_str());
    std::fflush(stderr);
}

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string upper(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(0, p.size()) == p;
}

bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}

std::vector<std::string> split(std::string_view s, char delim) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        auto pos = s.find(delim, start);
        if (pos == std::string_view::npos) {
            out.emplace_back(s.substr(start));
            break;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

bool env_present(const std::string& key) { return std::getenv(key.c_str()) != nullptr; }

std::optional<std::string> env_value(const std::string& key) {
    const char* v = std::getenv(key.c_str());
    if (!v) return std::nullopt;
    return std::string(v);
}

std::string env_or(const std::string& key, const std::string& def) {
    const char* v = std::getenv(key.c_str());
    return v ? std::string(v) : def;
}

std::string getenv_compat(const char* key) { return env_or(key, ""); }

std::optional<std::string> which(const std::string& name) {
    if (name.empty()) return std::nullopt;
    if (name.find('/') != std::string::npos) {
        if (access(name.c_str(), X_OK) == 0) return name;
        return std::nullopt;
    }
    const char* path = std::getenv("PATH");
    if (!path) return std::nullopt;
    for (const auto& dir : split(path, ':')) {
        fs::path p = fs::path(dir.empty() ? "." : dir) / name;
        if (access(p.c_str(), X_OK) == 0) return p.string();
    }
    return std::nullopt;
}

std::vector<char32_t> utf8_codepoints(std::string_view s) {
    std::vector<char32_t> out;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        size_t n = 1;
        if (c < 0x80) { cp = c; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
        else { cp = 0xFFFD; n = 1; }
        if (i + n > s.size()) { cp = 0xFFFD; n = 1; }
        for (size_t k = 1; k < n; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { cp = 0xFFFD; n = 1; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        out.push_back(cp);
        i += n;
    }
    return out;
}

size_t utf8_length(std::string_view s) { return utf8_codepoints(s).size(); }

bool is_cjk_codepoint(char32_t cp) {
    return (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool is_cjk_char_at_end(std::string_view s) {
    auto cps = utf8_codepoints(s);
    return !cps.empty() && is_cjk_codepoint(cps.back());
}

bool needs_trailing_space(std::string_view s) {
    if (s.empty()) return false;
    auto cps = utf8_codepoints(s);
    if (cps.empty()) return false;
    char32_t cp = cps.back();
    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') return false;
    if (is_cjk_codepoint(cp)) return false;
    // ASCII letter/digit/punctuation or common non-CJK word characters.
    if (cp < 128) return std::isalnum(static_cast<unsigned char>(cp)) || std::ispunct(static_cast<unsigned char>(cp));
    return true;
}

std::string utf8_lower_first_word(std::string s) {
    if (s.empty() || s[0] < 'A' || s[0] > 'Z') return s;
    size_t i = 0;
    while (i < s.size() && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '\'')) ++i;
    std::string lead = s.substr(0, i);
    if (lead == "I" || starts_with(lead, "I'")) return s;
    int upper_count = 0;
    for (char ch : lead) if (ch >= 'A' && ch <= 'Z') ++upper_count;
    if (upper_count >= 2) return s;
    s[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
    return s;
}

fs::path home_dir() {
    const char* h = std::getenv("HOME");
    if (h && *h) return fs::path(h);
    return fs::path("/tmp");
}

fs::path config_path() {
    std::string explicit_path = trim(env_or("DECKVOX_CONFIG", ""));
    if (!explicit_path.empty()) return fs::path(explicit_path);
    std::string xdg = trim(env_or("XDG_CONFIG_HOME", ""));
    fs::path base = xdg.empty() ? home_dir() / ".config" : fs::path(xdg);
    return base / "deckvox" / "config.toml";
}

fs::path base_dir() {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (ec || exe.empty()) return fs::current_path(ec);
    return exe.parent_path();
}

fs::path default_models_dir() {
    std::error_code ec;
    fs::path exe_dir = base_dir();
    for (const fs::path& cand : {exe_dir / "models", exe_dir.parent_path() / "models",
                                 fs::current_path(ec) / "models"}) {
        if (fs::is_directory(cand, ec)) return cand;
    }
    fs::path cwd = fs::current_path(ec);
    if (fs::exists(cwd / "scripts" / "setup.sh", ec)) return cwd / "models";
    return exe_dir / "models";
}

bool mkdir_private(const fs::path& p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec) return false;
    chmod(p.c_str(), 0700);
    return true;
}

bool write_file_private(const fs::path& p, std::string_view data, bool atomic) {
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    fs::path target = p;
    if (atomic) {
        target = p;
        target += ".tmp." + std::to_string(getpid());
    }
    int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);
    if (!ok) {
        ::unlink(target.c_str());
        return false;
    }
    if (atomic) {
        if (::rename(target.c_str(), p.c_str()) != 0) {
            ::unlink(target.c_str());
            return false;
        }
    }
    return true;
}

std::optional<std::string> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string format_iso_time() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    return buf;
}

double monotonic_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string expand_user(const std::string& p) {
    if (starts_with(p, "~")) {
        if (p.size() == 1 || p[1] == '/') return (home_dir() / p.substr(p.size() > 1 ? 2 : 1)).string();
    }
    return p;
}

int run_command(const std::vector<std::string>& argv, std::string* out, std::string* err,
                double timeout_sec, const std::map<std::string, std::string>& env_overrides) {
    if (argv.empty()) return -1;
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return -1;
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]); close(err_pipe[0]); close(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        close(out_pipe[0]); close(out_pipe[1]); close(err_pipe[0]); close(err_pipe[1]);
        for (const auto& [k, v] : env_overrides) setenv(k.c_str(), v.c_str(), 1);
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    auto deadline = monotonic_seconds() + std::max(0.01, timeout_sec);
    bool out_open = true, err_open = true, timed_out = false;
    std::string so, se;
    while (out_open || err_open) {
        double remain = deadline - monotonic_seconds();
        if (remain <= 0) { timed_out = true; break; }
        struct pollfd fds[2];
        int nf = 0;
        if (out_open) fds[nf++] = {out_pipe[0], POLLIN, 0};
        if (err_open) fds[nf++] = {err_pipe[0], POLLIN, 0};
        int r = poll(fds, nf, static_cast<int>(std::min(remain, 0.2) * 1000));
        if (r < 0 && errno != EINTR) break;
        if (r > 0) {
            char buf[8192];
            for (int i = 0; i < nf; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                bool is_out = fds[i].fd == out_pipe[0];
                while (true) {
                    ssize_t n = read(fds[i].fd, buf, sizeof(buf));
                    if (n > 0) {
                        if (is_out) { if (out) so.append(buf, n); }
                        else if (err) se.append(buf, n);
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
            }
        }
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            // Drain remaining pipe data briefly.
            while (out_open || err_open) {
                bool progress = false;
                char buf[8192];
                if (out_open) {
                    ssize_t n = read(out_pipe[0], buf, sizeof(buf));
                    if (n > 0) { if (out) so.append(buf, n); progress = true; }
                    else if (n == 0 || (errno != EAGAIN && errno != EINTR)) out_open = false;
                }
                if (err_open) {
                    ssize_t n = read(err_pipe[0], buf, sizeof(buf));
                    if (n > 0) { if (err) se.append(buf, n); progress = true; }
                    else if (n == 0 || (errno != EAGAIN && errno != EINTR)) err_open = false;
                }
                if (!progress) break;
            }
            close(out_pipe[0]); close(err_pipe[0]);
            if (out) *out = so;
            if (err) *err = se;
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
            return -1;
        }
    }
    close(out_pipe[0]);
    close(err_pipe[0]);
    if (timed_out) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (out) *out = so;
    if (err) *err = se;
    if (timed_out) return 124;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

void spawn_detached(const std::vector<std::string>& argv,
                    const std::map<std::string, std::string>& env_overrides) {
    if (argv.empty()) return;
    pid_t pid = fork();
    if (pid != 0) return;
    setsid();
    pid_t pid2 = fork();
    if (pid2 != 0) _exit(0);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }
    for (const auto& [k, v] : env_overrides) setenv(k.c_str(), v.c_str(), 1);
    std::vector<char*> cargv;
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    execvp(cargv[0], cargv.data());
    _exit(127);
}

size_t current_rss_bytes() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (starts_with(line, "VmRSS:")) {
            std::istringstream ss(line.substr(6));
            unsigned long kb = 0;
            ss >> kb;
            return static_cast<size_t>(kb) * 1024;
        }
    }
    return 0;
}

double current_rss_mb() { return static_cast<double>(current_rss_bytes()) / (1024.0 * 1024.0); }

double peak_rss_mb() {
    struct rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
}

std::optional<int> read_pid_file(const fs::path& p) {
    auto raw = read_file(p);
    if (!raw) return std::nullopt;
    std::string s = trim(*raw);
    if (s.empty() || s.size() > 10) return std::nullopt;
    for (char c : s) if (c < '0' || c > '9') return std::nullopt;
    long long v = std::stoll(s);
    if (v < 2 || v > 4194304) return std::nullopt;
    return static_cast<int>(v);
}

bool pid_looks_like_daemon(int pid) {
    auto raw = read_file(fs::path("/proc") / std::to_string(pid) / "cmdline");
    if (!raw) return false;
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i < raw->size(); ++i) {
        if ((*raw)[i] == '\0') {
            parts.emplace_back(raw->substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < raw->size()) parts.emplace_back(raw->substr(start));
    if (parts.empty()) return false;
    if (parts[0].find(' ') == std::string::npos) {
        std::string b = base_name_of(parts[0]);
        if (b == "deckvox-daemon" || b == "deckvox" || b == "dictation_daemon.py") {
            if (b == "deckvox" && parts.size() >= 2 && parts[1] != "daemon") return false;
            return true;
        }
    }
    return false;
}

bool is_loopback_host(const std::string& host) {
    std::string h = lower(trim(strip_brackets(host)));
    if (h == "localhost" || h == "::1" || h == "127.0.0.1") return true;
    if (starts_with(h, "127.")) return true;
    // Parse remaining IPv4 loopback range strictly.
    if (h.rfind("127.", 0) == 0) return true;
    return false;
}

std::string strip_brackets(std::string host) {
    host = trim(host);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    return host;
}

std::string map_language_to_code(const std::string& lang) {
    std::string l = lower(trim(lang));
    if (l.empty() || l == "auto" || l == "detect") return "";
    static const std::map<std::string, std::string> names = {
        {"english", "en"}, {"chinese", "zh"}, {"mandarin", "zh"}, {"中文", "zh"},
        {"japanese", "ja"}, {"korean", "ko"}, {"french", "fr"}, {"german", "de"},
        {"spanish", "es"}, {"italian", "it"}, {"portuguese", "pt"}, {"dutch", "nl"},
        {"polish", "pl"}, {"greek", "el"}, {"vietnamese", "vi"}, {"arabic", "ar"},
    };
    auto it = names.find(l);
    if (it != names.end()) return it->second;
    // Accept region forms like en-US -> en for the 14 supported languages.
    static const std::vector<std::string> codes = {"en", "fr", "de", "it", "es", "pt", "el",
                                                   "nl", "pl", "zh", "ja", "ko", "vi", "ar"};
    for (const auto& c : codes) {
        if (l == c || starts_with(l, c + "-") || starts_with(l, c + "_")) return c;
    }
    return l;
}

std::string version_string() { return kVersion; }

std::string build_info() {
    return std::string("deckvox ") + kVersion + " (native C++17, transcribe.cpp)";
}

}  // namespace deckvox
