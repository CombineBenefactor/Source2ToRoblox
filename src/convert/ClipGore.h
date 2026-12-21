#pragma once
#include "source2/Texture.h"

#include <optional>
#include <string>
#include <vector>

namespace s2r {

// The image check's model: OpenAI's CLIP image model (ViT-B/32, MIT license; int8 ONNX export) run by ONNX Runtime
// (MIT). Each image is compared with descriptions of what the check looks for (blood and gore, alcohol, tobacco, drugs)
// and of harmless look-alikes (red paint, rust, soap and water bottles, plants, signs, ...); each category's score is
// its share of CLIP's match. Decisions are made per group: alcohol and tobacco share one score, because CLIP mixes up
// beer labels and cigarette packs. onnxruntime.dll and models\clip-vit-b32-vision-int8.onnx are loaded from the program
// folder when first needed; without them the model check is unavailable (names and text are still checked).
inline constexpr int kImageCategories = 4; // gore, alcohol, tobacco, drugs
inline constexpr int kImageGroups = 3;     // decisions: gore, alcohol/tobacco, drugs

struct ImageScore {
    float category[kImageCategories] = {}; // 0..1: share of CLIP's match per category
    float group[kImageGroups] = {};        // per decision group
    int topPrompt = -1;                    // best-matching description
    std::vector<float> embedding;          // normalized image embedding (512 values)

    const char* topText() const;
    int leadingCategory(int group) const; // the group's category with the larger share
};

const char* imageCategoryName(int category); // "gore", "alcohol", "tobacco", "drugs" (finding categories)
const char* imageCategoryWhat(int category); // "blood / gore", "alcohol", ... (for messages)
const char* imageGroupWhat(int group);       // "blood / gore", "alcohol or tobacco", "drugs"
float imageGroupHard(int group);             // score at which an image is held back
float imageGroupSoft(int group);             // score at which it is listed for review

bool imageModelAvailable();     // loads the model on first use (thread-safe)
std::string imageModelStatus(); // what is loaded, or why it is unavailable

// alphaIsOpacity: the alpha channel is transparency (decals, cutouts); it is composited over mid-gray.
std::optional<ImageScore> scoreImage(const Image& image, bool alphaIsOpacity);

// The image's normalized CLIP embedding ("fingerprint"), and the score computed from one (cheap: the embedding only
// depends on the pixels, so it can be cached while the descriptions change).
std::optional<std::vector<float>> clipEmbedding(const Image& image, bool alphaIsOpacity);
ImageScore scoreFromEmbedding(std::vector<float> embedding);
float embeddingSimilarity(const std::vector<float>& a, const std::vector<float>& b); // cosine, -1..1

// Reviews: images you marked as a problem or as fine. A new image at least this similar to a reviewed one gets the same
// verdict (similar blood decals are >= 0.90 alike; red paint reaches 0.91 against blood, so the bar is higher than
// that); anything less similar is left to the model.
inline constexpr float kReviewMatchSimilarity = 0.93f;

struct GoreReview {
    std::string id;       // the flagged image's id
    std::string texture;  // texture path, for messages
    bool bad = false;     // true: a problem (held back); false: fine
    std::vector<float> embedding;
    int64_t time = 0;
    std::string source;   // how it was given: "button", "approve", "reject" or "cli"
    std::string category; // what the model had flagged (gore, alcohol, tobacco, drugs), for messages
};

struct GoreReviewMatch {
    bool bad = false;
    float similarity = 0;
    std::string texture;
    std::string category;
};

// Stored in <data folder>\gore_reviews.json, shared by the app and the CLI. Thread-safe.
class GoreReviews {
public:
    static GoreReviews& instance();
    void add(GoreReview review); // replaces an earlier review of the same image, then saves
    void remove(const std::string& id, const std::string& onlySource); // drops the image's review if it came from onlySource
    std::optional<GoreReviewMatch> nearest(const std::vector<float>& embedding) const;
    std::optional<bool> verdict(const std::string& id) const; // true: marked a problem; false: fine; none: not reviewed
    size_t size() const;

private:
    GoreReviews();
    void loadIfChanged() const;
    void saveLocked() const;
    struct State;
    State* state_;
};

} // namespace s2r
