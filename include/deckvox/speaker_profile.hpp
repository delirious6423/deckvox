#pragma once

#include "deckvox/common.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace deckvox {

constexpr double kDefaultSpeakerThreshold = 0.35;

fs::path default_speaker_profile_path();

std::vector<float> normalize_embedding(std::vector<float> v);
float cosine_similarity(const std::vector<float>& a, const std::vector<float>& b);

struct SpeakerProfile {
    std::string name = "default";
    std::string model;
    int dim = 0;
    double threshold = kDefaultSpeakerThreshold;
    int sample_count = 0;
    std::vector<float> embedding;

    bool load(const fs::path& path, std::string* error = nullptr);
    bool save(const fs::path& path, std::string* error = nullptr) const;
};

// Dynamically loads libsherpa-onnx-c-api.so (and its sibling libonnxruntime.so)
// only when a voice profile/speaker model is actually used.
class SpeakerEmbeddingExtractor {
public:
    SpeakerEmbeddingExtractor();
    ~SpeakerEmbeddingExtractor();
    SpeakerEmbeddingExtractor(const SpeakerEmbeddingExtractor&) = delete;
    SpeakerEmbeddingExtractor& operator=(const SpeakerEmbeddingExtractor&) = delete;

    bool load(const fs::path& model_path, std::string* error = nullptr);
    void close();
    bool loaded() const { return model_ != nullptr; }
    int dim() const { return dim_; }
    const std::string& library_path() const { return library_path_; }

    bool extract(const std::vector<float>& samples_16k, std::vector<float>* out,
                 std::string* error = nullptr);

private:
    void* lib_ = nullptr;
    void* model_ = nullptr;
    int dim_ = 0;
    std::string library_path_;
    std::mutex mu_;
    struct Api;
    std::unique_ptr<Api> api_;
};

}  // namespace deckvox
