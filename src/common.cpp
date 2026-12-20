#include "deckvox/common.hpp"

#include <algorithm>
#include <arpa/inet.h>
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
#include <pwd.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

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
        if (c < 0x80) {
            out.push_back(c);
            ++i;
            continue;
        }
        char32_t cp = 0;
        size_t n = 0;
        char32_t min_cp = 0;
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; min_cp = 0x80; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; min_cp = 0x800; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; min_cp = 0x10000; }
        else {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        if (i + n > s.size()) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        bool valid = true;
        for (size_t k = 1; k < n; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { valid = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!valid || cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back(0xFFFD);
            ++i;
            continue;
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
    long buf_sz = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (buf_sz < 0) buf_sz = 16384;
    std::vector<char> buf(static_cast<size_t>(buf_sz));
    struct passwd pwd{};
    struct passwd* res = nullptr;
    if (getpwuid_r(getuid(), &pwd, buf.data(), buf.size(), &res) == 0 && res && res->pw_dir && *res->pw_dir) {
        return fs::path(res->pw_dir);
    }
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
    struct stat st{};
    if (::lstat(p.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    } else if (errno != ENOENT) {
        return false;
    }
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec) return false;
    if (::lstat(p.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    if (::chmod(p.c_str(), 0700) != 0) return false;
    return true;
}

bool write_file_private(const fs::path& p, std::string_view data, bool atomic) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
        if (ec) return false;
    }
    std::string target_str = p.string();
    int fd = -1;
    if (atomic) {
        std::string tmpl = target_str + ".tmp.XXXXXX";
        fd = ::mkstemp(&tmpl[0]);
        if (fd < 0) return false;
        target_str = tmpl;
    } else {
        fd = ::open(target_str.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
    }
    bool ok = (::fchmod(fd, 0600) == 0);
    size_t off = 0;
    while (ok && off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        if (atomic) ::unlink(target_str.c_str());
        return false;
    }
    if (atomic) {
        if (::rename(target_str.c_str(), p.c_str()) != 0) {
            ::unlink(target_str.c_str());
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
        if (p.size() == 1) return home_dir().string();
        if (p[1] == '/') {
            size_t idx = 1;
            while (idx < p.size() && p[idx] == '/') ++idx;
            if (idx == p.size()) return home_dir().string();
            return (home_dir() / p.substr(idx)).string();
        }
    }
    return p;
}

namespace {

void build_envp(const std::map<std::string, std::string>& env_overrides,
                std::vector<std::string>* storage,
                std::vector<char*>* envp) {
    std::map<std::string, std::string> merged;
    if (environ) {
        for (char** e = environ; *e; ++e) {
            std::string_view sv(*e);
            size_t eq = sv.find('=');
            if (eq != std::string_view::npos) {
                merged.emplace(std::string(sv.substr(0, eq)), std::string(sv.substr(eq + 1)));
            }
        }
    }
    for (const auto& [k, v] : env_overrides) {
        merged[k] = v;
    }
    storage->clear();
    storage->reserve(merged.size());
    envp->clear();
    envp->reserve(merged.size() + 1);
    for (const auto& [k, v] : merged) {
        storage->push_back(k + "=" + v);
        envp->push_back(const_cast<char*>(storage->back().c_str()));
    }
    envp->push_back(nullptr);
}

std::string resolve_executable(const std::string& name,
                               const std::map<std::string, std::string>& env_overrides) {
    if (name.empty() || name.find('/') != std::string::npos) return name;
    auto it = env_overrides.find("PATH");
    const char* path = (it != env_overrides.end()) ? it->second.c_str() : std::getenv("PATH");
    if (!path) return name;
    for (const auto& dir : split(path, ':')) {
        fs::path p = fs::path(dir.empty() ? "." : dir) / name;
        if (access(p.c_str(), X_OK) == 0) return p.string();
    }
    return name;
}

void close_fds_from(int min_fd) {
#ifdef __NR_close_range
    if (::syscall(__NR_close_range, static_cast<unsigned int>(min_fd), ~0U, 0U) == 0) {
        return;
    }
#endif
    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (max_fd <= 0) max_fd = 1024;
    if (max_fd > 65536) max_fd = 65536;
    for (int fd = min_fd; fd < static_cast<int>(max_fd); ++fd) {
        ::close(fd);
    }
}

pid_t waitpid_retry(pid_t pid, int* status, int options) {
    pid_t wp = -1;
    do {
        wp = ::waitpid(pid, status, options);
    } while (wp < 0 && errno == EINTR);
    return wp;
}

}  // namespace

int run_command(const std::vector<std::string>& argv, std::string* out, std::string* err,
                double timeout_sec, const std::map<std::string, std::string>& env_overrides) {
    if (argv.empty()) return -1;
    std::string exe = resolve_executable(argv[0], env_overrides);
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    std::vector<std::string> env_storage;
    std::vector<char*> cenvp;
    build_envp(env_overrides, &env_storage, &cenvp);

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
        execve(exe.c_str(), cargv.data(), cenvp.data());
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    auto deadline = monotonic_seconds() + std::max(0.01, timeout_sec);
    bool out_open = true, err_open = true, timed_out = false, reaped = false, wait_err = false;
    int status = 0;
    std::string so, se;
    while (out_open || err_open || !reaped) {
        double remain = deadline - monotonic_seconds();
        if (remain <= 0) { timed_out = true; break; }
        if (out_open || err_open) {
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
                            if (is_out) { if (out) so.append(buf, static_cast<size_t>(n)); }
                            else if (err) se.append(buf, static_cast<size_t>(n));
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
        } else {
            // Pipes reached EOF, wait briefly before polling waitpid again.
            int wait_ms = static_cast<int>(std::min(remain, 0.02) * 1000);
            if (wait_ms > 0) poll(nullptr, 0, wait_ms);
        }
        if (!reaped) {
            pid_t wp = waitpid_retry(pid, &status, WNOHANG);
            if (wp == pid) {
                reaped = true;
                // Drain remaining pipe data briefly.
                while (out_open || err_open) {
                    bool progress = false;
                    char buf[8192];
                    if (out_open) {
                        ssize_t n = read(out_pipe[0], buf, sizeof(buf));
                        if (n > 0) { if (out) so.append(buf, static_cast<size_t>(n)); progress = true; }
                        else if (n < 0 && errno == EINTR) { progress = true; }
                        else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) out_open = false;
                    }
                    if (err_open) {
                        ssize_t n = read(err_pipe[0], buf, sizeof(buf));
                        if (n > 0) { if (err) se.append(buf, static_cast<size_t>(n)); progress = true; }
                        else if (n < 0 && errno == EINTR) { progress = true; }
                        else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) err_open = false;
                    }
                    if (!progress) break;
                }
                break;
            } else if (wp < 0) {
                wait_err = true;
                break;
            }
        }
    }
    close(out_pipe[0]);
    close(err_pipe[0]);
    if (timed_out) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
    if (!reaped) {
        pid_t wp = waitpid_retry(pid, &status, 0);
        if (wp < 0) wait_err = true;
    }
    if (out) *out = so;
    if (err) *err = se;
    if (timed_out) return 124;
    if (wait_err) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

void spawn_detached(const std::vector<std::string>& argv,
                    const std::map<std::string, std::string>& env_overrides) {
    if (argv.empty()) return;
    std::string exe = resolve_executable(argv[0], env_overrides);
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    std::vector<std::string> env_storage;
    std::vector<char*> cenvp;
    build_envp(env_overrides, &env_storage, &cenvp);

    pid_t pid = fork();
    if (pid < 0) return;
    if (pid > 0) {
        int status = 0;
        waitpid_retry(pid, &status, 0);
        return;
    }
    setsid();
    pid_t pid2 = fork();
    if (pid2 != 0) _exit(0);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
    }
    close_fds_from(3);
    execve(exe.c_str(), cargv.data(), cenvp.data());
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
    std::string b = base_name_of(parts[0]);
    if (b == "deckvox-daemon" || b == "deckvox" || b == "dictation_daemon.py") {
        if (b == "deckvox" && parts.size() >= 2 && parts[1] != "daemon") return false;
        return true;
    }
    return false;
}

bool is_loopback_host(const std::string& host) {
    std::string h = lower(trim(strip_brackets(host)));
    if (h == "localhost") return true;
    struct in_addr addr4{};
    if (inet_pton(AF_INET, h.c_str(), &addr4) == 1) {
        return (ntohl(addr4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    struct in6_addr addr6{};
    if (inet_pton(AF_INET6, h.c_str(), &addr6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&addr6) != 0;
    }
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
