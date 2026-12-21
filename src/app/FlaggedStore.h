#pragma once
// Images the content check flagged (or Roblox rejected), kept across conversions and app restarts in
// S2R_Data\flagged.json, so they can be reviewed and approved in the app's "Flagged images" window.
#include "convert/Converter.h"

#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace s2r {

struct FlaggedEntry {
    std::string id;          // hash of the image
    std::string texture;     // texture path (what approving adds to the allowed list)
    std::string materials;
    std::string reasons;
    std::string action;      // what the converter did: held back, blurred, reported, rejected by Roblox
    std::string map;
    std::string game;
    std::filesystem::path preview;
    std::string state;       // pending, approved, dismissed (shown as "Rejected by you"), rejected (by Roblox)
    std::string assetId;     // after approval
    std::string note;        // last error
    int64_t time = 0;
};

class FlaggedStore {
public:
    FlaggedStore();
    void load();
    void save() const;
    // Adds a conversion's flagged images (an image already listed keeps its state).
    void add(const std::vector<FlaggedImage>& images, const std::string& map, const std::string& game);
    std::vector<FlaggedEntry> snapshot() const;
    void update(const std::string& id, const std::function<void(FlaggedEntry&)>& fn);
    size_t pendingCount() const;
    void removeDismissedAndApproved();

private:
    mutable std::mutex mutex_;
    std::vector<FlaggedEntry> entries_;
    std::filesystem::path file_;
};

} // namespace s2r
