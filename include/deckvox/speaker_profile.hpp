#pragma once

#include "deckvox/common.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace deckvox {

// Personalized speaker profile saved as JSON at ~/.config/deckvox/voice_profile.json.
// Enrollment averages L2-normalized CAM++ speaker embeddings; the daemon compares
// each speech segment's embedding by cosine similarity against threshold.
constexpr double kDefaultSpeakerThreshold = 0.35;

// Auto-detected profile path: <config dir>/voice_profile.json.
fs::path default_speaker_profile_path();

// L2-normalize an embedding vector; returns zero vector unchanged if norm ~0.
std::vector<float> normalize_embedding(std::vector<float> v);
float cosine_similarity(const std::vector<float>& a, const std::vector<float>& b);

struct SpeakerProfile {
    std::string name = "default";   // human-readable profile label
    std::string model;              // embedding model filename used for compatibility diagnostics
    int dim = 0;                    // embedding vector dimension (192 for CAM++)
    double threshold = kDefaultSpeakerThreshold; // cosine match threshold in [0, 1]
    int sample_count = 0;           // total enrolled samples (16 kHz frames)
    std::vector<float> embedding;   // L2-normalized speaker embedding

    bool load(const fs::path& path, std::string* error = nullptr);
    bool save(const fs::path& path, std::string* error = nullptr) const;
};

// Dynamically loads libsherpa-onnx-c-api.so only when a voice profile/speaker
// model is actually used.
class SpeakerEmbeddingExtractor {
public:
    SpeakerEmbeddingExtractor();
    ~SpeakerEmbeddingExtractor();
    SpeakerEmbeddingExtractor(const SpeakerEmbeddingExtractor&) = delete;
    SpeakerEmbeddingExtractor& operator=(const SpeakerEmbeddingExtractor&) = delete;

    bool load(const fs::path& model_path, std::string* error = nullptr);
    void close();
    bool loaded() const {
        std::lock_guard<std::mutex> lock(mu_);
        return model_ != nullptr;
    }
    int dim() const {
        std::lock_guard<std::mutex> lock(mu_);
        return dim_;
    }
    std::string library_path() const {
        std::lock_guard<std::mutex> lock(mu_);
        return library_path_;
    }

    bool extract(const std::vector<float>& samples_16k, std::vector<float>* out,
                 std::string* error = nullptr);

private:
    void* model_ = nullptr;
    int dim_ = 0;
    std::string library_path_;
    mutable std::mutex mu_;
    struct Api;
    std::unique_ptr<Api> api_;
};

}  // namespace deckvox
