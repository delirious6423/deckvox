#include "deckvox/speaker_profile.hpp"

#include "json.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <sstream>

namespace deckvox {

namespace {

using json = nlohmann::json;

struct ExtractorConfig {
    const char* model;
    int32_t num_threads;
    int32_t debug;
    const char* provider;
};

std::optional<fs::path> resolve_speaker_library() {
    if (auto ev = env_value("SPEAKER_LIB")) {
        std::string v = trim(*ev);
        if (!v.empty()) return fs::path(expand_user(v));
    }
    const fs::path exe_dir = base_dir();
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        exe_dir / "libsherpa-onnx-c-api.so",
        exe_dir / "lib" / "libsherpa-onnx-c-api.so",
        exe_dir.parent_path() / "lib" / "libsherpa-onnx-c-api.so",
        exe_dir.parent_path() / "vendor" / "sherpa-onnx" / "libsherpa-onnx-c-api.so",
        fs::current_path(ec) / "lib" / "libsherpa-onnx-c-api.so",
        fs::current_path(ec) / "vendor" / "sherpa-onnx" / "libsherpa-onnx-c-api.so",
    };
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c, ec)) return c;
    }
    return std::nullopt;
}

}  // namespace

struct SpeakerEmbeddingExtractor::Api {
    using CreateFn = const void* (*)(const ExtractorConfig*);
    using DestroyFn = void (*)(const void*);
    using DimFn = int32_t (*)(const void*);
    using CreateStreamFn = const void* (*)(const void*);
    using AcceptWaveformFn = void (*)(const void*, int32_t, const float*, int32_t);
    using InputFinishedFn = void (*)(const void*);
    using DestroyStreamFn = void (*)(const void*);
    using IsReadyFn = int32_t (*)(const void*, const void*);
    using ComputeFn = const float* (*)(const void*, const void*);
    using DestroyEmbeddingFn = void (*)(const float*);

    void* handle = nullptr;
    CreateFn create = nullptr;
    DestroyFn destroy = nullptr;
    DimFn dim = nullptr;
    CreateStreamFn create_stream = nullptr;
    AcceptWaveformFn accept_waveform = nullptr;
    InputFinishedFn input_finished = nullptr;
    DestroyStreamFn destroy_stream = nullptr;
    IsReadyFn is_ready = nullptr;
    ComputeFn compute = nullptr;
    DestroyEmbeddingFn destroy_embedding = nullptr;

    ~Api() {
        if (handle) dlclose(handle);
    }
};

fs::path default_speaker_profile_path() {
    return config_path().parent_path() / "voice_profile.json";
}

bool has_finite_nonzero_norm(const std::vector<float>& v) {
    if (v.empty()) return false;
    double norm_sq = 0.0;
    for (float x : v) {
        if (!std::isfinite(x)) return false;
        double d = static_cast<double>(x);
        norm_sq += d * d;
    }
    if (!std::isfinite(norm_sq)) return false;
    double norm = std::sqrt(norm_sq);
    return std::isfinite(norm) && norm > 1e-12;
}

std::vector<float> normalize_embedding(std::vector<float> v) {
    double norm_sq = 0.0;
    for (float x : v) {
        if (!std::isfinite(x)) {
            std::fill(v.begin(), v.end(), 0.0f);
            return v;
        }
        double d = static_cast<double>(x);
        norm_sq += d * d;
    }
    if (!std::isfinite(norm_sq)) {
        std::fill(v.begin(), v.end(), 0.0f);
        return v;
    }
    double norm = std::sqrt(norm_sq);
    if (!std::isfinite(norm) || norm <= 1e-12) {
        std::fill(v.begin(), v.end(), 0.0f);
        return v;
    }
    for (float& x : v) x = static_cast<float>(static_cast<double>(x) / norm);
    return v;
}

float cosine_similarity(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.empty() || a.size() != b.size()) return 0.0f;
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return 0.0f;
        double da = static_cast<double>(a[i]);
        double db = static_cast<double>(b[i]);
        dot += da * db;
        na += da * da;
        nb += db * db;
    }
    if (!std::isfinite(dot) || !std::isfinite(na) || !std::isfinite(nb)) return 0.0f;
    if (na <= 1e-20 || nb <= 1e-20) return 0.0f;
    double sim = dot / (std::sqrt(na) * std::sqrt(nb));
    return std::isfinite(sim) ? static_cast<float>(sim) : 0.0f;
}

bool SpeakerProfile::load(const fs::path& path, std::string* error) {
    auto raw = read_file(path);
    if (!raw) {
        if (error) *error = "cannot read voice profile: " + path.string();
        return false;
    }
    try {
        json j = json::parse(*raw);
        if (!j.is_object()) throw std::runtime_error("expected JSON object");
        SpeakerProfile tmp;
        tmp.name = j.value("name", std::string("default"));
        tmp.model = j.value("model", std::string(""));
        tmp.dim = j.value("dim", 0);
        tmp.threshold = j.value("threshold", kDefaultSpeakerThreshold);
        tmp.sample_count = j.value("sample_count", 0);
        if (!j.contains("embedding") || !j["embedding"].is_array())
            throw std::runtime_error("missing embedding array");
        for (const auto& v : j["embedding"]) {
            if (!v.is_number()) throw std::runtime_error("embedding contains a non-number");
            float f = v.get<float>();
            if (!std::isfinite(f)) throw std::runtime_error("embedding contains a non-finite value");
            tmp.embedding.push_back(f);
        }
        if (tmp.embedding.empty()) throw std::runtime_error("empty embedding");
        if (tmp.dim < 0) throw std::runtime_error("invalid embedding dimension");
        if (tmp.dim == 0) tmp.dim = static_cast<int>(tmp.embedding.size());
        if (static_cast<size_t>(tmp.dim) != tmp.embedding.size())
            throw std::runtime_error("dimension does not match embedding length");
        if (!std::isfinite(tmp.threshold) || tmp.threshold < 0.0 || tmp.threshold > 1.0)
            throw std::runtime_error("invalid threshold");
        if (!has_finite_nonzero_norm(tmp.embedding))
            throw std::runtime_error("embedding is zero or non-finite");
        tmp.embedding = normalize_embedding(std::move(tmp.embedding));
        *this = std::move(tmp);
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::string("invalid voice profile: ") + e.what();
        return false;
    }
}

bool SpeakerProfile::save(const fs::path& path, std::string* error) const {
    if (embedding.empty()) {
        if (error) *error = "invalid voice profile: empty embedding";
        return false;
    }
    if (!has_finite_nonzero_norm(embedding)) {
        if (error) *error = "invalid voice profile: embedding is zero or non-finite";
        return false;
    }
    if (dim <= 0 || static_cast<size_t>(dim) != embedding.size()) {
        if (error) *error = "invalid voice profile: dimension does not match embedding length";
        return false;
    }
    if (!std::isfinite(threshold) || threshold < 0.0 || threshold > 1.0) {
        if (error) *error = "invalid voice profile: threshold must be in [0, 1]";
        return false;
    }
    try {
        json j;
        j["version"] = 1;
        j["name"] = name;
        j["model"] = model;
        j["dim"] = dim;
        j["threshold"] = threshold;
        j["sample_count"] = sample_count;
        j["embedding"] = embedding;
        if (!write_file_private(path, j.dump(), true)) {
            if (error) *error = "cannot write voice profile: " + path.string();
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::string("cannot serialize voice profile: ") + e.what();
        return false;
    }
}

SpeakerEmbeddingExtractor::SpeakerEmbeddingExtractor() = default;
SpeakerEmbeddingExtractor::~SpeakerEmbeddingExtractor() { close(); }

bool SpeakerEmbeddingExtractor::load(const fs::path& model_path, std::string* error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (model_) return true;
    std::error_code ec;
    if (!fs::is_regular_file(model_path, ec)) {
        if (error) *error = "speaker embedding model not found: " + model_path.string() +
                            ". Run scripts/setup.sh to download it.";
        return false;
    }
    auto found = resolve_speaker_library();
    if (!found) {
        if (error) *error = "libsherpa-onnx-c-api.so not found (run scripts/setup.sh or set SPEAKER_LIB)";
        return false;
    }
    void* h = dlopen(found->c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* e = dlerror();
        if (error) *error = "failed to load " + found->string() + ": " + (e ? e : "unknown error");
        return false;
    }
    auto api = std::make_unique<Api>();
    api->handle = h;
    auto load_sym = [&](const char* name, auto* out) -> bool {
        *out = reinterpret_cast<std::decay_t<decltype(*out)>>(dlsym(h, name));
        if (!*out) {
            if (error) *error = std::string("speaker library missing symbol: ") + name;
            return false;
        }
        return true;
    };
    bool ok = true;
    ok &= load_sym("SherpaOnnxCreateSpeakerEmbeddingExtractor", &api->create);
    ok &= load_sym("SherpaOnnxDestroySpeakerEmbeddingExtractor", &api->destroy);
    ok &= load_sym("SherpaOnnxSpeakerEmbeddingExtractorDim", &api->dim);
    ok &= load_sym("SherpaOnnxSpeakerEmbeddingExtractorCreateStream", &api->create_stream);
    ok &= load_sym("SherpaOnnxOnlineStreamAcceptWaveform", &api->accept_waveform);
    ok &= load_sym("SherpaOnnxOnlineStreamInputFinished", &api->input_finished);
    ok &= load_sym("SherpaOnnxDestroyOnlineStream", &api->destroy_stream);
    ok &= load_sym("SherpaOnnxSpeakerEmbeddingExtractorIsReady", &api->is_ready);
    ok &= load_sym("SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding", &api->compute);
    ok &= load_sym("SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding", &api->destroy_embedding);
    if (!ok) {
        dlclose(h);
        api->handle = nullptr;
        return false;
    }
    ExtractorConfig cfg{};
    cfg.model = model_path.c_str();
    cfg.num_threads = 1;
    cfg.debug = 0;
    cfg.provider = "cpu";
    const void* m = api->create(&cfg);
    if (!m) {
        if (error) *error = "SherpaOnnxCreateSpeakerEmbeddingExtractor failed for " + model_path.string();
        dlclose(h);
        api->handle = nullptr;
        return false;
    }
    int32_t d = api->dim(m);
    if (d <= 0) {
        if (error) *error = "speaker extractor returned invalid embedding dimension";
        api->destroy(m);
        dlclose(h);
        api->handle = nullptr;
        return false;
    }
    model_ = const_cast<void*>(m);
    dim_ = d;
    library_path_ = found->string();
    api_ = std::move(api);
    return true;
}

void SpeakerEmbeddingExtractor::close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (model_ && api_ && api_->destroy) api_->destroy(model_);
    model_ = nullptr;
    dim_ = 0;
    if (api_) {
        // Api destructor owns the dlopen handle.
        api_.reset();
    }
    library_path_.clear();
}

bool SpeakerEmbeddingExtractor::extract(const std::vector<float>& samples_16k,
                                        std::vector<float>* out, std::string* error) {
    if (out) out->clear();
    std::lock_guard<std::mutex> lock(mu_);
    if (!model_ || !api_) {
        if (error) *error = "speaker extractor is not loaded";
        return false;
    }
    if (samples_16k.empty()) {
        if (error) *error = "speaker audio is empty";
        return false;
    }
    const void* stream = api_->create_stream(model_);
    if (!stream) {
        if (error) *error = "failed to create speaker embedding stream";
        return false;
    }
    const int n = static_cast<int>(std::min<size_t>(samples_16k.size(), 16000 * 60));
    api_->accept_waveform(stream, kSampleRate, samples_16k.data(), n);
    api_->input_finished(stream);
    if (!api_->is_ready(model_, stream)) {
        api_->destroy_stream(stream);
        if (error) *error = "speaker audio is too short for embedding extraction";
        return false;
    }
    const float* vec = api_->compute(model_, stream);
    if (!vec) {
        api_->destroy_stream(stream);
        if (error) *error = "speaker embedding extraction failed";
        return false;
    }
    std::vector<float> emb(vec, vec + dim_);
    api_->destroy_embedding(vec);
    api_->destroy_stream(stream);
    if (!has_finite_nonzero_norm(emb)) {
        if (error) *error = "speaker embedding is zero or non-finite";
        return false;
    }
    if (out) *out = normalize_embedding(std::move(emb));
    return true;
}

}  // namespace deckvox
