#pragma once
#include "source2/Texture.h"

#include <optional>
#include <string>
#include <vector>

namespace s2r {

// Blood / gore check with OpenAI's CLIP image model (ViT-B/32, MIT license; int8 ONNX export) run by ONNX Runtime (MIT).
// The image is compared with descriptions of blood and gore and of harmless look-alikes (red paint, rust, brick,
// skin, ...); the share of the match that goes to blood / gore is the score. onnxruntime.dll and
// models\clip-vit-b32-vision-int8.onnx are loaded from the program folder when first needed; without them the check
// is unavailable and the content check falls back to its color hint.
struct GoreScore {
    float probability = 0;          // 0..1: how much of CLIP's match goes to the blood / gore descriptions
    int topPrompt = -1;             // best-matching description
    std::vector<float> embedding;   // normalized image embedding (512 values)

    const char* topText() const;
    bool topIsGore() const;
};

bool goreModelAvailable();      // loads the model on first use (thread-safe)
std::string goreModelStatus();  // what is loaded, or why it is unavailable
float goreHardThreshold();      // score at which an image is held back
float goreSoftThreshold();      // score at which it is listed for review

// alphaIsOpacity: the alpha channel is transparency (decals, cutouts); it is composited over mid-gray.
std::optional<GoreScore> scoreGore(const Image& image, bool alphaIsOpacity);

// The image's normalized CLIP embedding ("fingerprint"), and the score computed from one (cheap: the embedding only
// depends on the pixels, so it can be cached while the descriptions change).
std::optional<std::vector<float>> clipEmbedding(const Image& image, bool alphaIsOpacity);
GoreScore goreFromEmbedding(std::vector<float> embedding);
float embeddingSimilarity(const std::vector<float>& a, const std::vector<float>& b); // cosine, -1..1

// Reviews: images you marked as blood / gore or as harmless. A new image at least this similar to a reviewed one
// gets the same verdict (similar blood decals are >= 0.90 alike; red paint reaches 0.91 against blood, so the bar is
// higher than that); anything less similar is left to the model.
inline constexpr float kReviewMatchSimilarity = 0.93f;

struct GoreReview {
    std::string id;       // the flagged image's id
    std::string texture;  // texture path, for messages
    bool gore = false;
    std::vector<float> embedding;
    int64_t time = 0;
    std::string source;   // how it was given: "button", "approve", "reject" or "cli"
};

struct GoreReviewMatch {
    bool gore = false;
    float similarity = 0;
    std::string texture;
};

// Stored in <data folder>\gore_reviews.json, shared by the app and the CLI. Thread-safe.
class GoreReviews {
public:
    static GoreReviews& instance();
    void add(GoreReview review); // replaces an earlier review of the same image, then saves
    void remove(const std::string& id, const std::string& onlySource); // drops the image's review if it came from onlySource
    std::optional<GoreReviewMatch> nearest(const std::vector<float>& embedding) const;
    std::optional<bool> verdict(const std::string& id) const; // how an image was reviewed, if it was
    size_t size() const;

private:
    GoreReviews();
    void loadIfChanged() const;
    void saveLocked() const;
    struct State;
    State* state_;
};

} // namespace s2r
