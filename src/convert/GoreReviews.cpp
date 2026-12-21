#include "convert/AssetCache.h"
#include "convert/ClipGore.h"
#include "convert/ClipGorePrompts.h"
#include "core/Log.h"
#include "core/Util.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <mutex>

namespace s2r {

using json = nlohmann::json;

struct GoreReviews::State {
    std::mutex mutex;
    std::vector<GoreReview> reviews;
    std::filesystem::path file;
    std::filesystem::file_time_type stamp{};
    bool loaded = false;
};

GoreReviews::GoreReviews() : state_(new State) {} // lives as long as the process

GoreReviews& GoreReviews::instance() {
    static GoreReviews reviews;
    return reviews;
}

// Caller holds the mutex. Re-reads the file when another program (the CLI, a second app window) changed it.
void GoreReviews::loadIfChanged() const {
    State& s = *state_;
    if (s.file.empty()) s.file = dataDirectory() / L"gore_reviews.json";
    std::error_code ec;
    auto stamp = std::filesystem::last_write_time(s.file, ec);
    if (ec || (s.loaded && stamp == s.stamp)) return;
    s.loaded = true;
    s.stamp = stamp;
    auto text = readFileText(s.file);
    json j = text ? json::parse(*text, nullptr, false) : json();
    if (!j.is_object() || !j.contains("reviews") || !j["reviews"].is_array()) {
        logWarn("Gore reviews: {} could not be read", pathToUtf8(s.file));
        return;
    }
    std::vector<GoreReview> list;
    for (auto& r : j["reviews"]) {
        if (!r.is_object()) continue;
        GoreReview g;
        g.id = r.value("id", std::string());
        g.texture = r.value("texture", std::string());
        g.bad = r.value("bad", r.value("gore", false)); // version 1 files saved "gore"
        g.category = r.value("category", std::string(r.contains("gore") ? "gore" : ""));
        g.time = r.value("time", int64_t{0});
        g.source = r.value("source", std::string());
        if (r.contains("embedding") && r["embedding"].is_array())
            for (auto& v : r["embedding"])
                if (v.is_number()) g.embedding.push_back(v.get<float>());
        if (!g.id.empty() && g.embedding.size() == 512) list.push_back(std::move(g));
    }
    s.reviews = std::move(list);
}

void GoreReviews::add(GoreReview review) {
    State& s = *state_;
    std::lock_guard lock(s.mutex);
    loadIfChanged();
    if (review.time == 0)
        review.time = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::erase_if(s.reviews, [&](const GoreReview& r) { return r.id == review.id; });
    logInfo("Image review: {} as {} ({})", review.texture.empty() ? review.id : review.texture, review.bad ? "a problem" : "not a problem",
            review.source.empty() ? "button" : review.source);
    s.reviews.push_back(std::move(review));
    saveLocked();
}

void GoreReviews::remove(const std::string& id, const std::string& onlySource) {
    State& s = *state_;
    std::lock_guard lock(s.mutex);
    loadIfChanged();
    size_t n = std::erase_if(s.reviews, [&](const GoreReview& r) { return r.id == id && r.source == onlySource; });
    if (n == 0) return;
    logInfo("Image review undone ({})", onlySource);
    saveLocked();
}

// Caller holds the mutex.
void GoreReviews::saveLocked() const {
    State& s = *state_;
    json list = json::array();
    for (auto& r : s.reviews)
        list.push_back({{"id", r.id}, {"texture", r.texture}, {"bad", r.bad}, {"category", r.category}, {"time", r.time}, {"source", r.source},
                        {"embedding", r.embedding}});
    json j = {{"version", 2}, {"model", "clip-vit-b32-vision-int8"}, {"reviews", list}};
    try {
        auto tmp = s.file;
        tmp += L".tmp";
        writeFileText(tmp, j.dump());
        std::error_code ec;
        std::filesystem::rename(tmp, s.file, ec);
        if (ec) {
            writeFileText(s.file, j.dump());
            std::filesystem::remove(tmp, ec);
        }
        s.stamp = std::filesystem::last_write_time(s.file, ec);
    } catch (const std::exception& e) {
        logError("Gore review could not be saved: {}", e.what());
    }
}

std::optional<GoreReviewMatch> GoreReviews::nearest(const std::vector<float>& embedding) const {
    State& s = *state_;
    std::lock_guard lock(s.mutex);
    loadIfChanged();
    std::optional<GoreReviewMatch> best;
    for (auto& r : s.reviews) {
        float sim = embeddingSimilarity(embedding, r.embedding);
        if (sim >= kReviewMatchSimilarity && (!best || sim > best->similarity)) best = GoreReviewMatch{r.bad, sim, r.texture, r.category};
    }
    // Built-in reviews (shipped with the program); your own reviews win when they are at least as similar.
    if (embedding.size() == 512)
        for (int i = 0; i < clipgore::kBuiltinSafe; ++i) {
            float sim = 0;
            for (int k = 0; k < 512; ++k) sim += embedding[k] * clipgore::kBuiltinSafeEmbeddings[i][k];
            if (sim >= kReviewMatchSimilarity && (!best || sim > best->similarity))
                best = GoreReviewMatch{false, sim, std::string("built-in review: ") + clipgore::kBuiltinSafeName[i], {}};
        }
    return best;
}

std::optional<bool> GoreReviews::verdict(const std::string& id) const {
    State& s = *state_;
    std::lock_guard lock(s.mutex);
    loadIfChanged();
    for (auto& r : s.reviews)
        if (r.id == id) return r.bad;
    return std::nullopt;
}

size_t GoreReviews::size() const {
    State& s = *state_;
    std::lock_guard lock(s.mutex);
    loadIfChanged();
    return s.reviews.size();
}

} // namespace s2r
