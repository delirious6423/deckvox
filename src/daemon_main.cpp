#include "deckvox/daemon.hpp"

#include "deckvox/commands.hpp"
#include "deckvox/common.hpp"
#include "deckvox/daemon_helpers.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace deckvox;

void print_usage(std::ostream& os) {
    os << "usage: deckvox-daemon [options]\n"
          "\n"
          "Deckvox continuous dictation daemon.\n"
          "\n"
          "options:\n"
          "  --version              show version and exit\n"
          "  --button BUTTON        dictation trigger button (default L4)\n"
          "  --cancel-button BUTTON context-sensitive cancel/clear button (default R4)\n"
          "  --preload-button BUTTON dedicated model preload button (default NONE)\n"
          "  --mode MODE            toggle | hold | hybrid (default hybrid)\n"
          "  --server-url URL       Deckvox server base URL\n"
          "  --vad-model PATH       Silero VAD GGUF model path\n"
          "  --warm-mic / --no-warm-mic\n"
          "                         keep a warm PipeWire mic stream with pre-roll\n"
          "  --test-buttons SECONDS monitor Steam Deck HID buttons for N seconds\n"
          "  --test-vad WAV         run offline Silero VAD + ASR test on a 16 kHz WAV\n";
}

bool parse_bool_flag(const std::string& value, const std::string& name, bool* out) {
    if (value == "1" || value == "true" || value == "yes" || value == "on") {
        *out = true;
        return true;
    }
    if (value == "0" || value == "false" || value == "no" || value == "off") {
        *out = false;
        return true;
    }
    std::cerr << "error: invalid boolean for " << name << ": " << value << "\n";
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    init_logging("DICTATION_LOG_LEVEL");

    std::map<std::string, std::string> overrides;
    std::optional<double> test_buttons;
    std::optional<fs::path> test_vad;
    std::string test_vad_server_url;
    std::optional<fs::path> test_vad_model;

    auto need_value = [&](int& i, const std::string& arg) -> const char* {
        if (i + 1 >= argc) {
            std::cerr << "error: " << arg << " requires a value\n";
            return nullptr;
        }
        return argv[++i];
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(std::cout);
            return 0;
        }
        if (arg == "--version") {
            std::cout << "deckvox-daemon " << version_string() << "\n";
            return 0;
        }
        // Support both "--flag value" and "--flag=value".
        std::string value;
        bool has_inline = false;
        auto eq = arg.find('=');
        if (starts_with(arg, "--") && eq != std::string::npos) {
            value = arg.substr(eq + 1);
            arg = arg.substr(0, eq);
            has_inline = true;
        }
        auto get_value = [&]() -> std::optional<std::string> {
            if (has_inline) return value;
            const char* v = need_value(i, arg);
            if (!v) return std::nullopt;
            return std::string(v);
        };

        if (arg == "--warm-mic" || arg == "--no-warm-mic") {
            bool flag = arg == "--warm-mic";
            if (has_inline) {
                if (!parse_bool_flag(value, "--warm-mic", &flag)) return 2;
            }
            overrides["warm_mic"] = flag ? "true" : "false";
            continue;
        }
        if (arg == "--button" || arg == "--cancel-button" || arg == "--preload-button" ||
            arg == "--mode") {
            auto v = get_value();
            if (!v) return 2;
            std::string key = arg.substr(2);
            std::replace(key.begin(), key.end(), '-', '_');
            if (arg == "--button" || arg == "--cancel-button" || arg == "--preload-button") {
                *v = upper(*v);
                const bool is_none = *v == "NONE";
                const bool known =
                    is_none || deck_button_map().count(*v) > 0 ||
                    std::find(valid_buttons().begin(), valid_buttons().end(), *v) != valid_buttons().end();
                if (!known) {
                    std::cerr << "error: invalid choice for " << arg << ": '" << *v << "' (choose from ";
                    for (size_t idx = 0; idx < valid_buttons().size(); ++idx) {
                        if (idx) std::cerr << ", ";
                        std::cerr << valid_buttons()[idx];
                    }
                    std::cerr << ")\n";
                    return 2;
                }
            } else {
                *v = lower(*v);
                if (std::find(valid_modes().begin(), valid_modes().end(), *v) ==
                    valid_modes().end()) {
                    std::cerr << "error: invalid choice for --mode: '" << *v << "' (choose from ";
                    for (size_t idx = 0; idx < valid_modes().size(); ++idx) {
                        if (idx) std::cerr << ", ";
                        std::cerr << valid_modes()[idx];
                    }
                    std::cerr << ")\n";
                    return 2;
                }
            }
            overrides[key] = *v;
            continue;
        }
        if (arg == "--server-url" || arg == "--vad-model") {
            auto v = get_value();
            if (!v) return 2;
            if (arg == "--server-url") {
                overrides["server_url"] = *v;
                test_vad_server_url = *v;
            } else {
                overrides["vad_model"] = *v;
                test_vad_model = fs::path(*v);
            }
            continue;
        }
        if (arg == "--test-buttons") {
            auto v = get_value();
            if (!v) return 2;
            try {
                size_t used = 0;
                double secs = std::stod(*v, &used);
                if (used != v->size() || !std::isfinite(secs) || !(secs > 0.0)) {
                    throw std::invalid_argument("bad");
                }
                test_buttons = secs;
            } catch (...) {
                std::cerr << "error: invalid --test-buttons value: " << *v << "\n";
                return 2;
            }
            continue;
        }
        if (arg == "--test-vad") {
            auto v = get_value();
            if (!v) return 2;
            test_vad = fs::path(*v);
            continue;
        }
        std::cerr << "error: unrecognized argument: " << argv[i] << "\n";
        print_usage(std::cerr);
        return 2;
    }

    if (test_buttons) {
        return daemon_test_buttons(*test_buttons);
    }
    if (test_vad) {
        return daemon_test_vad_wav(*test_vad, test_vad_server_url, test_vad_model.value_or(fs::path()));
    }

    DaemonConfig cfg;
    try {
        cfg = load_daemon_config();
        apply_config_cli_overrides(cfg, overrides);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    try {
        return run_daemon(std::move(cfg));
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
