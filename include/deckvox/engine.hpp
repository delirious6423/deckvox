#pragma once

#include "deckvox/config.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace deckvox {

namespace fs = std::filesystem;

constexpr const char* kDefaultAsrModelFile = "cohere-transcribe-2.0-nano-Q6_K.gguf";
constexpr const char* kDefaultVadModelFile = "silero-vad-v6.2-F32.gguf";
constexpr const char* kDefaultSpeakerModelFile =
    "3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx";
constexpr const char* kTranscribeReleaseVersion = "0.6.0";
constexpr const char* kTranscribeAsset =
    "transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz";

struct ModelAsset {
    std::string name;
    std::string url;
    std::string sha256;
    uint64_t bytes = 0;
};

const std::vector<ModelAsset>& asr_model_assets();
const std::vector<ModelAsset>& vad_model_assets();
const ModelAsset& transcribe_runtime_asset();
const ModelAsset* find_asr_asset(const std::string& name_or_quant);
std::string normalize_asr_model_name(const std::string& value);
fs::path resolve_models_dir(const std::map<std::string, struct ConfigValue>& dictation_cfg,
                            const std::map<std::string, struct ConfigValue>& server_cfg);
fs::path resolve_asr_model_path(const std::map<std::string, struct ConfigValue>& dictation_cfg,
                                const std::map<std::string, struct ConfigValue>& server_cfg);
fs::path resolve_vad_model_path(const std::map<std::string, struct ConfigValue>& dictation_cfg,
                                const std::map<std::string, struct ConfigValue>& server_cfg);
fs::path resolve_speaker_model_path(const std::map<std::string, struct ConfigValue>& dictation_cfg,
                                    const std::map<std::string, struct ConfigValue>& server_cfg);
std::optional<fs::path> resolve_transcribe_library();
std::string engine_model_id(const fs::path& model_path);

std::string clean_asr_text(const std::string& raw);

class Engine {
public:
    explicit Engine(std::string model_path = "", int threads = 4,
                    std::string language = "", std::string prompt = "",
                    std::vector<std::string> vocabulary = {},
                    std::string transcript_style = "clean");
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void set_model_path(std::string path) { model_path_ = std::move(path); }
    const std::string& model_path() const { return model_path_; }
    bool library_available() const { return lib_ != nullptr; }
    std::string library_path() const { return lib_path_; }
    std::string library_error() const { return lib_error_; }

    // Load model weights into memory. Thread-safe. Returns false and fills error on failure.
    bool load(std::string* error = nullptr);
    void unload();
    bool loaded() const;
    double last_load_seconds() const { return last_load_seconds_; }
    const std::string& backend_name() const { return backend_; }

    // Transcribe 16 kHz mono float32 PCM. Serialized internally.
    bool transcribe(const std::vector<float>& samples, const std::string& language,
                    std::string* text, std::string* error = nullptr,
                    double* elapsed_sec = nullptr);

    struct Api;
    bool ensure_library(std::string* error);

private:
    void* handle_ = nullptr;
    void* lib_ = nullptr;  // opaque marker describing loaded symbols
    Api* api_ = nullptr;
    std::string model_path_;
    std::string lib_path_;
    std::string lib_error_;
    int threads_ = 4;
    std::string default_language_;
    std::string prompt_;
    std::vector<std::string> vocabulary_;
    std::string transcript_style_ = "clean";

    mutable std::mutex mu_;
    struct transcribe_model* model_ = nullptr;
    double last_load_seconds_ = 0.0;
    std::string backend_;
};

struct VadSegment {
    double start_sec = 0.0;
    double end_sec = 0.0;
};

class VadEngine {
public:
    explicit VadEngine(int threads = 2);
    ~VadEngine();

    VadEngine(const VadEngine&) = delete;
    VadEngine& operator=(const VadEngine&) = delete;

    bool load(const std::string& model_path, std::string* error = nullptr);
    void unload();
    bool loaded() const;
    int frame_samples() const;

    // Offline run: returns speech segments in 16 kHz PCM.
    bool run(const std::vector<float>& samples, double threshold, double min_silence_sec,
             double min_speech_sec, double pad_sec, double max_speech_sec,
             std::vector<VadSegment>* out, std::string* error = nullptr);

    // Streaming VAD API (512-sample frames at 16 kHz).
    bool reset_stream();
    bool feed(const float* samples, int n_samples, std::vector<float>* probs,
              std::string* error = nullptr);
    bool flush(std::vector<float>* probs, std::string* error = nullptr);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    int threads_ = 2;
};

}  // namespace deckvox
