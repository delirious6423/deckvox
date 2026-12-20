#include "deckvox/engine.hpp"

#include "deckvox/common.hpp"
#include "transcribe.h"
#include "transcribe/vad.h"

#include <dlfcn.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

namespace deckvox {
namespace {

std::string table_string(const ConfigTable& tbl, const std::string& key, const std::string& def) {
    auto it = tbl.find(key);
    if (it == tbl.end() || !it->second.is_string()) return def;
    std::string v = trim(it->second.s);
    return v.empty() ? def : v;
}

void log_bridge(transcribe_log_level level, const char* msg, void*) {
    if (!msg) return;
    std::string m = trim(msg);
    if (m.empty()) return;
    if (level == TRANSCRIBE_LOG_LEVEL_ERROR) log_error(std::string("transcribe: ") + m);
    else if (level == TRANSCRIBE_LOG_LEVEL_WARN) log_warn(std::string("transcribe: ") + m);
    else log_debug(std::string("transcribe: ") + m);
}

}  // namespace

const std::vector<ModelAsset>& asr_model_assets() {
    static const std::vector<ModelAsset> assets = {
        {"cohere-transcribe-2.0-nano-Q6_K.gguf",
         "https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/cohere-transcribe-2.0-nano-Q6_K.gguf",
         "367ab6e7dabc0e9c439281fa65565fc47a81080bb8c7cbaafd754d6e8fd2ffaf", 420820000ULL},
        {"cohere-transcribe-2.0-nano-Q8_0.gguf",
         "https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/cohere-transcribe-2.0-nano-Q8_0.gguf",
         "2afb16bce03e75f2c25aefc3dbc0eaba8734a98a6ddb3bba50147d6b6fcbcd89", 527797280ULL},
        {"cohere-transcribe-2.0-nano-Q4_K_M.gguf",
         "https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/cohere-transcribe-2.0-nano-Q4_K_M.gguf",
         "96685bb54510d43e6cd7c729d02931a232466721cc4de3cec5d5d4f3438bcf81", 334728224ULL},
    };
    return assets;
}

const std::vector<ModelAsset>& vad_model_assets() {
    static const std::vector<ModelAsset> assets = {
        {"silero-vad-v6.2-F32.gguf",
         "https://huggingface.co/handy-computer/silero-vad-v6.2-gguf/resolve/main/silero-vad-v6.2-F32.gguf",
         "0d871a800c420fdd5d1b17a3aea4296d1c39608f0ff4a9295eb76457eb1c88e6", 1241056ULL},
    };
    return assets;
}

const ModelAsset& transcribe_runtime_asset() {
    static const ModelAsset asset = {
        "transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz",
        "https://github.com/handy-computer/transcribe.cpp/releases/download/v0.6.0/transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz",
        "6c5825c73f98f7413c66450fabb31e9c3213434f9491356aa78e09ea8964da6d",
        22614272ULL,
    };
    return asset;
}

const ModelAsset* find_asr_asset(const std::string& name_or_quant) {
    std::string q = lower(trim(name_or_quant));
    if (q.empty()) q = "q6_k";
    if (q == "q6_k" || q == "q6" || q == "default") q = "cohere-transcribe-2.0-nano-q6_k.gguf";
    else if (q == "q8_0" || q == "q8") q = "cohere-transcribe-2.0-nano-q8_0.gguf";
    else if (q == "q4_k_m" || q == "q4") q = "cohere-transcribe-2.0-nano-q4_k_m.gguf";
    for (const auto& a : asr_model_assets()) {
        if (lower(a.name) == q) return &a;
    }
    return nullptr;
}

std::string normalize_asr_model_name(const std::string& value) {
    std::string v = trim(value);
    if (v.empty()) return kDefaultAsrModelFile;
    if (const ModelAsset* a = find_asr_asset(v)) return a->name;
    std::string l = lower(v);
    if (l == "q6_k" || l == "q8_0" || l == "q4_k_m") return "cohere-transcribe-2.0-nano-" + upper(v) + ".gguf";
    return v;
}

fs::path resolve_models_dir(const ConfigTable& dictation_cfg, const ConfigTable& server_cfg) {
    if (auto ev = env_value("VOICE_MODELS_DIR")) {
        std::string v = trim(*ev);
        if (!v.empty()) return fs::path(expand_user(v));
        return default_models_dir();
    }
    for (const ConfigTable* tbl : {&server_cfg, &dictation_cfg}) {
        auto it = tbl->find("models_dir");
        if (it != tbl->end() && it->second.is_string()) {
            std::string v = trim(it->second.s);
            if (!v.empty()) return fs::path(expand_user(v));
        }
    }
    return default_models_dir();
}

fs::path resolve_asr_model_path(const ConfigTable& dictation_cfg, const ConfigTable& server_cfg) {
    fs::path models_dir = resolve_models_dir(dictation_cfg, server_cfg);
    std::string raw;
    if (auto ev = env_value("VOICE_ASR_MODEL")) {
        std::string v = trim(*ev);
        raw = v.empty() ? std::string(kDefaultAsrModelFile) : v;
    } else {
        raw = table_string(server_cfg, "asr_model", kDefaultAsrModelFile);
    }
    raw = expand_user(normalize_asr_model_name(raw));
    fs::path p(raw);
    if (p.is_absolute()) return p;
    // If a directory was configured (legacy compatibility), look for the default
    // GGUF inside it; otherwise treat the value as a model filename.
    fs::path under = models_dir / p;
    std::error_code ec;
    if (fs::is_directory(under, ec) && !ec) {
        fs::path candidate = under / kDefaultAsrModelFile;
        if (fs::exists(candidate, ec) && !ec) return candidate;
        ec.clear();
        for (const auto& entry : fs::directory_iterator(under, ec)) {
            if (ec) break;
            std::error_code rec;
            if (entry.is_regular_file(rec) && !rec &&
                lower(entry.path().extension().string()) == ".gguf")
                return entry.path();
        }
    }
    return under;
}

fs::path resolve_vad_model_path(const ConfigTable& dictation_cfg, const ConfigTable& server_cfg) {
    fs::path models_dir = resolve_models_dir(dictation_cfg, server_cfg);
    std::string raw;
    if (auto ev = env_value("DICTATION_VAD_MODEL")) {
        std::string v = trim(*ev);
        raw = v.empty() ? std::string(kDefaultVadModelFile) : v;
    } else {
        raw = table_string(dictation_cfg, "vad_model", kDefaultVadModelFile);
    }
    raw = expand_user(raw);
    fs::path p(raw);
    if (p.is_absolute()) return p;
    return models_dir / p;
}

fs::path resolve_speaker_model_path(const ConfigTable& dictation_cfg, const ConfigTable& server_cfg) {
    fs::path models_dir = resolve_models_dir(dictation_cfg, server_cfg);
    std::string raw;
    if (auto ev = env_value("DICTATION_SPEAKER_MODEL")) {
        std::string v = trim(*ev);
        raw = v.empty() ? std::string(kDefaultSpeakerModelFile) : v;
    } else {
        raw = table_string(dictation_cfg, "speaker_model", kDefaultSpeakerModelFile);
    }
    raw = expand_user(raw);
    fs::path p(raw);
    if (p.is_absolute()) return p;
    return models_dir / p;
}

std::optional<fs::path> resolve_transcribe_library() {
    if (auto ev = env_value("TRANSCRIBE_LIB")) {
        std::string v = trim(*ev);
        if (!v.empty()) return fs::path(expand_user(v));
    }
    const fs::path exe_dir = base_dir();
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        exe_dir / "libtranscribe.so",
        exe_dir / "libtranscribe.so.0",
        exe_dir / "lib" / "libtranscribe.so",
        exe_dir.parent_path() / "lib" / "libtranscribe.so",
        exe_dir / "transcribe" / "libtranscribe.so",
        exe_dir / "vendor" / "transcribe" / "libtranscribe.so",
        exe_dir.parent_path() / "vendor" / "transcribe" / "libtranscribe.so",
        exe_dir.parent_path() / "build" / "vendor" / "transcribe" / "libtranscribe.so",
        exe_dir / "runtime" / "transcribe" / "libtranscribe.so",
        fs::current_path(ec) / "vendor" / "transcribe" / "libtranscribe.so",
        fs::current_path(ec) / "build" / "vendor" / "transcribe" / "libtranscribe.so",
        fs::current_path(ec) / "models" / "transcribe" / "libtranscribe.so",
    };
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c, ec)) return c;
    }
    return std::nullopt;
}

std::string engine_model_id(const fs::path& model_path) {
    if (!model_path.empty()) return model_path.filename().string();
    return kDefaultAsrModelFile;
}

std::string clean_asr_text(const std::string& raw) {
    std::string text = trim(raw);
    size_t pos = text.rfind("<asr_text>");
    if (pos != std::string::npos) text = text.substr(pos + std::strlen("<asr_text>"));
    text = replace_all(text, "</asr_text>", "");
    // Remove <|...|> special tags.
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        if (i + 2 <= text.size() && text[i] == '<' && text[i + 1] == '|') {
            size_t end = text.find("|>", i + 2);
            if (end != std::string::npos) {
                i = end + 2;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    return trim(out);
}

// ---- shared transcribe.cpp dynamic library ---------------------------------
struct Engine::Api {
    void* handle = nullptr;
    const char* (*version)() = nullptr;
    size_t (*abi_struct_size)(transcribe_abi_struct) = nullptr;
    void (*log_set)(transcribe_log_callback, void*) = nullptr;
    const char* (*status_string)(int) = nullptr;
    void (*model_load_params_init)(transcribe_model_load_params*) = nullptr;
    transcribe_status (*model_load_file)(const char*, const transcribe_model_load_params*,
                                         transcribe_model**) = nullptr;
    void (*model_free)(transcribe_model*) = nullptr;
    const char* (*model_backend)(const transcribe_model*) = nullptr;
    const char* (*model_arch_string)(const transcribe_model*) = nullptr;
    void (*session_params_init)(transcribe_session_params*) = nullptr;
    transcribe_status (*session_init)(transcribe_model*, const transcribe_session_params*,
                                      transcribe_session**) = nullptr;
    void (*session_free)(transcribe_session*) = nullptr;
    void (*run_params_init)(transcribe_run_params*) = nullptr;
    transcribe_status (*run)(transcribe_session*, const float*, int,
                             const transcribe_run_params*) = nullptr;
    const char* (*full_text)(const transcribe_session*) = nullptr;
    const char* (*detected_language)(const transcribe_session*) = nullptr;
    void (*backend_init_params_init)(transcribe_backend_init_params*) = nullptr;
    transcribe_status (*init_backends_ex)(const transcribe_backend_init_params*) = nullptr;
    transcribe_status (*init_backends_default)() = nullptr;
    void (*vad_info_init)(transcribe_vad_info*) = nullptr;
    transcribe_status (*vad_get_info)(const transcribe_model*, transcribe_vad_info*) = nullptr;
    void (*vad_session_params_init)(transcribe_vad_session_params*) = nullptr;
    transcribe_status (*vad_session_init)(transcribe_model*, const transcribe_vad_session_params*,
                                          transcribe_vad_session**) = nullptr;
    void (*vad_session_free)(transcribe_vad_session*) = nullptr;
    void (*vad_params_init)(transcribe_vad_params*) = nullptr;
    void (*vad_result_init)(transcribe_vad_result*) = nullptr;
    void (*vad_segment_init)(transcribe_vad_segment*) = nullptr;
    transcribe_status (*vad_run)(transcribe_vad_session*, const float*, int,
                                 const transcribe_vad_params*) = nullptr;
    transcribe_status (*vad_stream_feed)(transcribe_vad_session*, const float*, int) = nullptr;
    transcribe_status (*vad_stream_flush)(transcribe_vad_session*) = nullptr;
    void (*vad_stream_reset)(transcribe_vad_session*) = nullptr;
    transcribe_status (*vad_get_result)(const transcribe_vad_session*, transcribe_vad_result*) = nullptr;
    const float* (*vad_probs)(const transcribe_vad_session*) = nullptr;
    transcribe_status (*vad_get_segment)(const transcribe_vad_session*, int,
                                         transcribe_vad_segment*) = nullptr;
    bool backends_ready = false;
};

namespace {

template <typename T>
bool load_sym(void* handle, const char* name, T* out, bool required, std::string* err) {
    void* p = dlsym(handle, name);
    if (!p) {
        if (required && err && err->empty()) *err = std::string("missing symbol ") + name;
        return false;
    }
    *out = reinterpret_cast<T>(p);
    return true;
}

struct SharedLib {
    std::mutex mu;
    bool initialized = false;
    bool ok = false;
    std::string path;
    std::string error;
    Engine::Api api;
};

SharedLib& shared_lib() {
    static SharedLib lib;
    return lib;
}

}  // namespace

bool Engine::ensure_library(std::string* error) {
    SharedLib& s = shared_lib();
    std::lock_guard<std::mutex> lock(s.mu);
    if (!s.initialized) {
        s.initialized = true;
        auto found = resolve_transcribe_library();
        if (!found) {
            s.error = "transcribe.cpp runtime library not found (run scripts/setup.sh or set TRANSCRIBE_LIB)";
        } else {
            void* h = dlopen(found->c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!h) {
                const char* e = dlerror();
                s.error = "failed to load transcribe.cpp library " + found->string() + ": " +
                          (e ? e : "unknown error");
            } else {
                Api& a = s.api;
                a.handle = h;
                std::string sym_err;
                bool good = true;
                good &= load_sym(h, "transcribe_log_set", &a.log_set, false, &sym_err);
                good &= load_sym(h, "transcribe_status_string", &a.status_string, false, &sym_err);
                good &= load_sym(h, "transcribe_model_load_params_init", &a.model_load_params_init, true, &sym_err);
                good &= load_sym(h, "transcribe_model_load_file", &a.model_load_file, true, &sym_err);
                good &= load_sym(h, "transcribe_model_free", &a.model_free, true, &sym_err);
                good &= load_sym(h, "transcribe_session_params_init", &a.session_params_init, true, &sym_err);
                good &= load_sym(h, "transcribe_session_init", &a.session_init, true, &sym_err);
                good &= load_sym(h, "transcribe_session_free", &a.session_free, true, &sym_err);
                good &= load_sym(h, "transcribe_run_params_init", &a.run_params_init, true, &sym_err);
                good &= load_sym(h, "transcribe_run", &a.run, true, &sym_err);
                good &= load_sym(h, "transcribe_full_text", &a.full_text, true, &sym_err);
                load_sym(h, "transcribe_version", &a.version, false, &sym_err);
                load_sym(h, "transcribe_abi_struct_size", &a.abi_struct_size, false, &sym_err);
                load_sym(h, "transcribe_model_backend", &a.model_backend, false, &sym_err);
                load_sym(h, "transcribe_model_arch_string", &a.model_arch_string, false, &sym_err);
                load_sym(h, "transcribe_detected_language", &a.detected_language, false, &sym_err);
                load_sym(h, "transcribe_backend_init_params_init", &a.backend_init_params_init, false, &sym_err);
                load_sym(h, "transcribe_init_backends_ex", &a.init_backends_ex, false, &sym_err);
                load_sym(h, "transcribe_init_backends_default", &a.init_backends_default, false, &sym_err);
                load_sym(h, "transcribe_vad_info_init", &a.vad_info_init, false, &sym_err);
                load_sym(h, "transcribe_vad_get_info", &a.vad_get_info, false, &sym_err);
                load_sym(h, "transcribe_vad_session_params_init", &a.vad_session_params_init, false, &sym_err);
                load_sym(h, "transcribe_vad_session_init", &a.vad_session_init, false, &sym_err);
                load_sym(h, "transcribe_vad_session_free", &a.vad_session_free, false, &sym_err);
                load_sym(h, "transcribe_vad_params_init", &a.vad_params_init, false, &sym_err);
                load_sym(h, "transcribe_vad_result_init", &a.vad_result_init, false, &sym_err);
                load_sym(h, "transcribe_vad_segment_init", &a.vad_segment_init, false, &sym_err);
                load_sym(h, "transcribe_vad_run", &a.vad_run, false, &sym_err);
                load_sym(h, "transcribe_vad_stream_feed", &a.vad_stream_feed, false, &sym_err);
                load_sym(h, "transcribe_vad_stream_flush", &a.vad_stream_flush, false, &sym_err);
                load_sym(h, "transcribe_vad_stream_reset", &a.vad_stream_reset, false, &sym_err);
                load_sym(h, "transcribe_vad_get_result", &a.vad_get_result, false, &sym_err);
                load_sym(h, "transcribe_vad_probs", &a.vad_probs, false, &sym_err);
                load_sym(h, "transcribe_vad_get_segment", &a.vad_get_segment, false, &sym_err);
                if (!good) {
                    s.error = "transcribe.cpp library is missing required symbols: " + sym_err;
                    dlclose(h);
                    a.handle = nullptr;
                } else {
                    std::string abi_err;
                    if (a.version) {
                        const char* ver = a.version();
                        int maj = -1, min = -1;
                        if (!ver || std::sscanf(ver, "%d.%d", &maj, &min) != 2 ||
                            maj != TRANSCRIBE_VERSION_MAJOR || min != TRANSCRIBE_VERSION_MINOR) {
                            abi_err = std::string("incompatible transcribe.cpp version '") +
                                      (ver ? ver : "null") + "' (expected " +
                                      std::to_string(TRANSCRIBE_VERSION_MAJOR) + "." +
                                      std::to_string(TRANSCRIBE_VERSION_MINOR) + ".x)";
                        }
                    }
                    if (abi_err.empty() && a.abi_struct_size) {
                        auto check_sz = [&](transcribe_abi_struct which, size_t expected, const char* name) {
                            size_t got = a.abi_struct_size(which);
                            if (got != 0 && got != expected && abi_err.empty()) {
                                abi_err = std::string("ABI mismatch for ") + name + " (library=" +
                                          std::to_string(got) + ", header=" + std::to_string(expected) + ")";
                            }
                        };
                        check_sz(TRANSCRIBE_ABI_MODEL_LOAD_PARAMS, sizeof(transcribe_model_load_params),
                                 "transcribe_model_load_params");
                        check_sz(TRANSCRIBE_ABI_SESSION_PARAMS, sizeof(transcribe_session_params),
                                 "transcribe_session_params");
                        check_sz(TRANSCRIBE_ABI_RUN_PARAMS, sizeof(transcribe_run_params),
                                 "transcribe_run_params");
                        check_sz(TRANSCRIBE_ABI_BACKEND_INIT_PARAMS, sizeof(transcribe_backend_init_params),
                                 "transcribe_backend_init_params");
                    }
                    if (!abi_err.empty()) {
                        s.error = "transcribe.cpp ABI check failed: " + abi_err;
                        dlclose(h);
                        a.handle = nullptr;
                    } else {
                        if (a.log_set) a.log_set(&log_bridge, nullptr);
                        s.path = found->string();
                        s.ok = true;
                    }
                }
            }
        }
    }
    if (!s.ok) {
        if (error) *error = s.error;
        return false;
    }
    api_ = &s.api;
    lib_path_ = s.path;
    lib_ = s.api.handle;
    if (!s.api.backends_ready) {
        s.api.backends_ready = true;
        if (s.api.init_backends_ex && s.api.backend_init_params_init) {
            transcribe_backend_init_params bp{};
            s.api.backend_init_params_init(&bp);
            bp.allowed_backends = TRANSCRIBE_BACKEND_MASK_CPU;
            transcribe_status st = s.api.init_backends_ex(&bp);
            if (st != TRANSCRIBE_OK) {
                log_warn("transcribe backend initialization returned " + std::to_string(static_cast<int>(st)));
            }
        } else if (s.api.init_backends_default) {
            s.api.init_backends_default();
        }
    }
    return true;
}

Engine::Engine(std::string model_path, int threads, std::string language, std::string prompt,
               std::vector<std::string> vocabulary, std::string transcript_style)
    : model_path_(std::move(model_path)),
      threads_(std::max(1, threads)),
      default_language_(std::move(language)),
      prompt_(std::move(prompt)),
      vocabulary_(std::move(vocabulary)),
      transcript_style_(std::move(transcript_style)) {}

Engine::~Engine() { unload(); }

void Engine::set_model_path(std::string path) {
    std::lock_guard<std::mutex> lock(mu_);
    model_path_ = std::move(path);
}

std::string Engine::model_path() const {
    std::lock_guard<std::mutex> lock(mu_);
    return model_path_;
}

bool Engine::library_available() const {
    std::lock_guard<std::mutex> lock(mu_);
    return lib_ != nullptr;
}

std::string Engine::library_path() const {
    std::lock_guard<std::mutex> lock(mu_);
    return lib_path_;
}

std::string Engine::library_error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return lib_error_;
}

double Engine::last_load_seconds() const {
    std::lock_guard<std::mutex> lock(mu_);
    return last_load_seconds_;
}

std::string Engine::backend_name() const {
    std::lock_guard<std::mutex> lock(mu_);
    return backend_;
}

bool Engine::loaded() const {
    std::lock_guard<std::mutex> lock(mu_);
    return model_ != nullptr;
}

void Engine::unload() {
    std::lock_guard<std::mutex> lock(mu_);
    if (model_ && api_ && api_->model_free) {
        api_->model_free(model_);
    }
    model_ = nullptr;
    backend_.clear();
}

bool Engine::load(std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (model_) return true;
    if (!ensure_library(error)) return false;
    if (model_path_.empty()) {
        if (error) *error = "ASR model path is empty";
        return false;
    }
    std::error_code ec;
    if (!fs::is_regular_file(model_path_, ec)) {
        if (error) *error = "ASR model file not found: " + model_path_ +
                            ". Run scripts/setup.sh to download models.";
        return false;
    }
    transcribe_model_load_params lp{};
    api_->model_load_params_init(&lp);
    lp.backend = TRANSCRIBE_BACKEND_CPU;
    lp.no_mmap = false;
    transcribe_model* m = nullptr;
    double t0 = monotonic_seconds();
    transcribe_status st = api_->model_load_file(model_path_.c_str(), &lp, &m);
    if (st != TRANSCRIBE_OK || !m) {
        std::string desc = api_->status_string ? api_->status_string(static_cast<int>(st)) : "load failed";
        if (error) *error = "ASR model failed to load (" + desc + "): " + model_path_;
        if (m && api_->model_free) api_->model_free(m);
        return false;
    }
    model_ = m;
    last_load_seconds_ = monotonic_seconds() - t0;
    if (api_->model_backend) {
        const char* b = api_->model_backend(model_);
        backend_ = b ? b : "CPU";
    }
    log_info("Loaded ASR model " + fs::path(model_path_).filename().string() + " in " +
             std::to_string(last_load_seconds_) + "s | threads=" + std::to_string(threads_) +
             " | rss=" + std::to_string(current_rss_mb()) + " MB");
    return true;
}

bool Engine::transcribe(const std::vector<float>& samples, const std::string& language,
                        std::string* text, std::string* error, double* elapsed_sec) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!api_) {
        std::string e;
        // ensure_library expects the caller not to hold mu_; but it is re-entrant safe
        // only through the shared mutex. Use a direct load path without locking mu_ twice.
        if (!ensure_library(&e)) {
            if (error) *error = e;
            return false;
        }
    }
    if (!model_) {
        if (error) *error = "ASR model is not loaded";
        return false;
    }
    if (samples.empty()) {
        if (text) text->clear();
        if (elapsed_sec) *elapsed_sec = 0.0;
        return true;
    }
    transcribe_session_params sp{};
    api_->session_params_init(&sp);
    sp.n_threads = threads_;
    sp.kv_type = TRANSCRIBE_KV_TYPE_AUTO;
    transcribe_session* sess = nullptr;
    transcribe_status st = api_->session_init(model_, &sp, &sess);
    if (st != TRANSCRIBE_OK || !sess) {
        std::string desc = api_->status_string ? api_->status_string(static_cast<int>(st)) : "session error";
        if (error) *error = std::string("ASR session failed: ") + desc;
        return false;
    }
    transcribe_run_params rp{};
    api_->run_params_init(&rp);
    rp.task = TRANSCRIBE_TASK_TRANSCRIBE;
    rp.timestamps = TRANSCRIBE_TIMESTAMPS_NONE;
    std::string lang = map_language_to_code(language);
    if (lang.empty()) lang = map_language_to_code(default_language_);
    if (!lang.empty()) rp.language = lang.c_str();
    if (!prompt_.empty()) rp.prompt = prompt_.c_str();
    if (transcript_style_ == "clean") rp.transcript_style = TRANSCRIBE_TRANSCRIPT_STYLE_CLEAN;
    else if (transcript_style_ == "verbatim") rp.transcript_style = TRANSCRIBE_TRANSCRIPT_STYLE_VERBATIM;
    std::vector<const char*> vocab_ptrs;
    vocab_ptrs.reserve(vocabulary_.size());
    for (const auto& v : vocabulary_) vocab_ptrs.push_back(v.c_str());
    if (!vocab_ptrs.empty()) {
        rp.vocabulary = vocab_ptrs.data();
        rp.n_vocabulary = static_cast<int32_t>(vocab_ptrs.size());
    }
    double t0 = monotonic_seconds();
    // transcribe_run takes int n_samples.
    int n = static_cast<int>(std::min<size_t>(samples.size(), static_cast<size_t>(INT32_MAX)));
    st = api_->run(sess, samples.data(), n, &rp);
    double elapsed = monotonic_seconds() - t0;
    const char* raw_text = api_->full_text ? api_->full_text(sess) : nullptr;
    std::string result = raw_text ? raw_text : "";
    api_->session_free(sess);
    if (st == TRANSCRIBE_ERR_OUTPUT_TRUNCATED || st == TRANSCRIBE_ERR_OUTPUT_REPETITION) {
        std::string desc = api_->status_string
                               ? api_->status_string(static_cast<int>(st))
                               : (st == TRANSCRIBE_ERR_OUTPUT_TRUNCATED ? "output truncated"
                                                                        : "output repetition");
        log_warn("ASR decode returned partial output: " + desc);
    } else if (st != TRANSCRIBE_OK) {
        std::string desc = api_->status_string ? api_->status_string(static_cast<int>(st)) : "decode error";
        if (error) *error = std::string("ASR decode failed: ") + desc;
        return false;
    }
    if (text) *text = clean_asr_text(result);
    if (elapsed_sec) *elapsed_sec = elapsed;
    return true;
}

// ---- VAD -------------------------------------------------------------------
struct VadEngine::Impl {
    Engine::Api* api = nullptr;
    transcribe_model* model = nullptr;
    transcribe_vad_session* session = nullptr;
    int frame_samples = 512;
    std::mutex mu;
};

VadEngine::VadEngine(int threads) : impl_(new Impl()), threads_(std::max(1, threads)) {}
VadEngine::~VadEngine() {
    unload();
    delete impl_;
}

bool VadEngine::load(const std::string& model_path, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->model) return true;
    Engine tmp;
    if (!tmp.ensure_library(error)) return false;
    {
        SharedLib& s = shared_lib();
        std::lock_guard<std::mutex> slock(s.mu);
        impl_->api = s.api.handle ? &s.api : nullptr;
    }
    if (!impl_->api || !impl_->api->vad_session_init || !impl_->api->vad_get_info ||
        !impl_->api->vad_run || !impl_->api->vad_session_free ||
        !impl_->api->vad_get_result || !impl_->api->vad_session_params_init ||
        !impl_->api->vad_params_init || !impl_->api->vad_result_init ||
        !impl_->api->vad_segment_init) {
        if (error) *error = "transcribe.cpp library does not expose the required VAD C API";
        return false;
    }
    if (impl_->api->abi_struct_size) {
        auto check_sz = [&](transcribe_abi_struct which, size_t expected, const char* name) -> bool {
            size_t got = impl_->api->abi_struct_size(which);
            if (got != 0 && got != expected) {
                if (error) {
                    *error = std::string("VAD ABI mismatch for ") + name + " (library=" +
                             std::to_string(got) + ", header=" + std::to_string(expected) + ")";
                }
                return false;
            }
            return true;
        };
        if (!check_sz(TRANSCRIBE_ABI_VAD_INFO, sizeof(transcribe_vad_info), "transcribe_vad_info") ||
            !check_sz(TRANSCRIBE_ABI_VAD_SESSION_PARAMS, sizeof(transcribe_vad_session_params),
                      "transcribe_vad_session_params") ||
            !check_sz(TRANSCRIBE_ABI_VAD_PARAMS, sizeof(transcribe_vad_params), "transcribe_vad_params") ||
            !check_sz(TRANSCRIBE_ABI_VAD_RESULT, sizeof(transcribe_vad_result), "transcribe_vad_result") ||
            !check_sz(TRANSCRIBE_ABI_VAD_SEGMENT, sizeof(transcribe_vad_segment), "transcribe_vad_segment")) {
            return false;
        }
    }
    std::error_code ec;
    if (!fs::is_regular_file(model_path, ec)) {
        if (error) *error = "VAD model file not found: " + model_path;
        return false;
    }
    transcribe_model_load_params lp{};
    impl_->api->model_load_params_init(&lp);
    lp.backend = TRANSCRIBE_BACKEND_CPU;
    transcribe_model* m = nullptr;
    transcribe_status st = impl_->api->model_load_file(model_path.c_str(), &lp, &m);
    if (st != TRANSCRIBE_OK || !m) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(st)) : "load error";
        if (error) *error = "VAD model failed to load (" + desc + "): " + model_path;
        if (m && impl_->api->model_free) impl_->api->model_free(m);
        return false;
    }
    if (impl_->api->vad_info_init && impl_->api->vad_get_info) {
        transcribe_vad_info info{};
        impl_->api->vad_info_init(&info);
        if (impl_->api->vad_get_info(m, &info) == TRANSCRIBE_OK && info.frame_samples > 0) {
            impl_->frame_samples = info.frame_samples;
        }
    }
    transcribe_vad_session* s = nullptr;
    transcribe_vad_session_params sp{};
    if (impl_->api->vad_session_params_init) impl_->api->vad_session_params_init(&sp);
    sp.n_threads = threads_;
    st = impl_->api->vad_session_init(m, &sp, &s);
    if (st != TRANSCRIBE_OK || !s) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(st)) : "session error";
        if (error) *error = "VAD session failed (" + desc + ")";
        if (impl_->api->model_free) impl_->api->model_free(m);
        return false;
    }
    impl_->model = m;
    impl_->session = s;
    return true;
}

void VadEngine::unload() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->api) {
        if (impl_->session && impl_->api->vad_session_free) impl_->api->vad_session_free(impl_->session);
        if (impl_->model && impl_->api->model_free) impl_->api->model_free(impl_->model);
    }
    impl_->session = nullptr;
    impl_->model = nullptr;
}

bool VadEngine::loaded() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->model && impl_->session;
}

int VadEngine::frame_samples() const {
    if (!impl_) return 512;
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->frame_samples;
}

bool VadEngine::run(const std::vector<float>& samples, double threshold, double min_silence_sec,
                    double min_speech_sec, double pad_sec, double max_speech_sec,
                    std::vector<VadSegment>* out, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->api || !impl_->session) {
        if (error) *error = "VAD is not loaded";
        return false;
    }
    if (out) out->clear();
    if (samples.empty()) return true;
    auto sec_to_ms = [](double sec) -> int32_t {
        if (!std::isfinite(sec) || sec <= 0.0) return 0;
        double ms = sec * 1000.0;
        if (!std::isfinite(ms) || ms >= static_cast<double>(INT32_MAX)) return INT32_MAX;
        return static_cast<int32_t>(ms);
    };
    transcribe_vad_params p{};
    if (impl_->api->vad_params_init) impl_->api->vad_params_init(&p);
    p.threshold = threshold;
    p.min_silence_ms = sec_to_ms(min_silence_sec);
    p.min_speech_ms = sec_to_ms(min_speech_sec);
    p.speech_pad_ms = sec_to_ms(pad_sec);
    p.max_speech_ms = sec_to_ms(max_speech_sec);
    int n = static_cast<int>(std::min<size_t>(samples.size(), static_cast<size_t>(INT32_MAX)));
    transcribe_status st = impl_->api->vad_run(impl_->session, samples.data(), n, &p);
    if (st != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(st)) : "VAD error";
        if (error) *error = desc;
        return false;
    }
    transcribe_vad_result res{};
    if (impl_->api->vad_result_init) impl_->api->vad_result_init(&res);
    transcribe_status rst = impl_->api->vad_get_result(impl_->session, &res);
    if (rst != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(rst)) : "VAD result error";
        if (error) *error = desc;
        return false;
    }
    for (int i = 0; i < res.n_segments; ++i) {
        transcribe_vad_segment seg{};
        if (impl_->api->vad_segment_init) impl_->api->vad_segment_init(&seg);
        if (impl_->api->vad_get_segment(impl_->session, i, &seg) == TRANSCRIBE_OK && out) {
            out->push_back({static_cast<double>(seg.start_sample) / 16000.0,
                            static_cast<double>(seg.end_sample) / 16000.0});
        }
    }
    return true;
}

bool VadEngine::reset_stream() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->api || !impl_->session) return false;
    if (impl_->api->vad_stream_reset) impl_->api->vad_stream_reset(impl_->session);
    return true;
}

bool VadEngine::feed(const float* samples, int n_samples, std::vector<float>* probs, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->api || !impl_->session || !impl_->api->vad_stream_feed) {
        if (error) *error = "VAD streaming is not available";
        return false;
    }
    transcribe_status st = impl_->api->vad_stream_feed(impl_->session, samples, n_samples);
    if (st != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(st)) : "VAD error";
        if (error) *error = desc;
        return false;
    }
    transcribe_vad_result res{};
    if (impl_->api->vad_result_init) impl_->api->vad_result_init(&res);
    transcribe_status rst = impl_->api->vad_get_result(impl_->session, &res);
    if (rst != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(rst)) : "VAD result error";
        if (error) *error = desc;
        return false;
    }
    const float* p = impl_->api->vad_probs ? impl_->api->vad_probs(impl_->session) : nullptr;
    if (p && res.n_probs > 0 && probs) probs->insert(probs->end(), p, p + res.n_probs);
    return true;
}

bool VadEngine::flush(std::vector<float>* probs, std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->api || !impl_->session || !impl_->api->vad_stream_flush) {
        if (error) *error = "VAD streaming is not available";
        return false;
    }
    transcribe_status st = impl_->api->vad_stream_flush(impl_->session);
    if (st != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(st)) : "VAD error";
        if (error) *error = desc;
        return false;
    }
    transcribe_vad_result res{};
    if (impl_->api->vad_result_init) impl_->api->vad_result_init(&res);
    transcribe_status rst = impl_->api->vad_get_result(impl_->session, &res);
    if (rst != TRANSCRIBE_OK) {
        std::string desc = impl_->api->status_string ? impl_->api->status_string(static_cast<int>(rst)) : "VAD result error";
        if (error) *error = desc;
        return false;
    }
    const float* p = impl_->api->vad_probs ? impl_->api->vad_probs(impl_->session) : nullptr;
    if (p && res.n_probs > 0 && probs) probs->insert(probs->end(), p, p + res.n_probs);
    return true;
}

}  // namespace deckvox
