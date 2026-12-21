#include "app/FlaggedStore.h"

#include "convert/AssetCache.h"
#include "core/Log.h"
#include "core/Util.h"

#include <nlohmann/json.hpp>

#include <chrono>

namespace s2r {

using json = nlohmann::json;

FlaggedStore::FlaggedStore() : file_(dataDirectory() / L"flagged.json") { load(); }

void FlaggedStore::load() {
    std::lock_guard lock(mutex_);
    entries_.clear();
    auto text = readFileText(file_);
    if (!text) return;
    json j = json::parse(*text, nullptr, false);
    if (!j.is_object() || !j.contains("images") || !j["images"].is_array()) return;
    for (auto& e : j["images"]) {
        FlaggedEntry f;
        f.id = e.value("id", "");
        f.texture = e.value("texture", "");
        f.materials = e.value("materials", "");
        f.reasons = e.value("reasons", "");
        f.action = e.value("action", "");
        f.map = e.value("map", "");
        f.game = e.value("game", "");
        f.preview = utf8ToPath(e.value("preview", ""));
        f.state = e.value("state", "pending");
        f.assetId = e.value("assetId", "");
        f.note = e.value("note", "");
        f.time = e.value("time", int64_t{0});
        if (!f.id.empty()) entries_.push_back(std::move(f));
    }
}

void FlaggedStore::save() const {
    json arr = json::array();
    {
        std::lock_guard lock(mutex_);
        for (auto& f : entries_)
            arr.push_back({{"id", f.id}, {"texture", f.texture}, {"materials", f.materials}, {"reasons", f.reasons},
                           {"action", f.action}, {"map", f.map}, {"game", f.game}, {"preview", pathToUtf8(f.preview)},
                           {"state", f.state}, {"assetId", f.assetId}, {"note", f.note}, {"time", f.time}});
    }
    try {
        writeFileText(file_, json{{"version", 1}, {"images", arr}}.dump(1));
    } catch (const std::exception& e) {
        logWarn("Could not save the flagged image list: {}", e.what());
    }
}

void FlaggedStore::add(const std::vector<FlaggedImage>& images, const std::string& map, const std::string& game) {
    if (images.empty()) return;
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    {
        std::lock_guard lock(mutex_);
        for (const FlaggedImage& img : images) {
            std::string id;
            std::error_code ec;
            if (!img.preview.empty() && std::filesystem::exists(img.preview, ec)) {
                try {
                    id = sha256Hex(readFileBytes(img.preview)).substr(0, 24);
                } catch (...) {
                }
            }
            if (id.empty()) id = sha256Hex(img.texture + "|" + img.reasons).substr(0, 24);
            FlaggedEntry* existing = nullptr;
            for (auto& e : entries_)
                if (e.id == id) existing = &e;
            bool rejected = img.action == "rejected by Roblox";
            if (!existing) {
                entries_.push_back({});
                existing = &entries_.back();
                existing->id = id;
                existing->state = "pending";
            }
            existing->texture = img.texture;
            existing->materials = img.materials;
            existing->reasons = img.reasons;
            existing->action = img.action;
            existing->map = map;
            existing->game = game;
            existing->preview = img.preview;
            existing->time = now;
            if (rejected) existing->state = "rejected";
        }
    }
    save();
}

std::vector<FlaggedEntry> FlaggedStore::snapshot() const {
    std::lock_guard lock(mutex_);
    return entries_;
}

void FlaggedStore::update(const std::string& id, const std::function<void(FlaggedEntry&)>& fn) {
    {
        std::lock_guard lock(mutex_);
        for (auto& e : entries_)
            if (e.id == id) fn(e);
    }
    save();
}

size_t FlaggedStore::pendingCount() const {
    std::lock_guard lock(mutex_);
    size_t n = 0;
    for (auto& e : entries_) n += e.state == "pending";
    return n;
}

void FlaggedStore::removeDismissedAndApproved() {
    {
        std::lock_guard lock(mutex_);
        std::erase_if(entries_, [](const FlaggedEntry& e) { return e.state == "dismissed" || e.state == "approved"; });
    }
    save();
}

} // namespace s2r
