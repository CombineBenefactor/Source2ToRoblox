#pragma once
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace s2r {

// Persistent map of content keys to uploaded Roblox asset ids (and small extra data).
// Thread safe. Saved as JSON.
class AssetCache {
public:
    struct Entry {
        std::string assetId;
        std::string extra; // e.g. mesh initial size "x,y,z"
        int64_t time = 0;
    };

    explicit AssetCache(std::filesystem::path file);
    ~AssetCache();

    std::optional<Entry> get(const std::string& key) const;
    void put(const std::string& key, Entry e);
    void erase(const std::string& key);
    size_t size() const;
    void clear();
    void save();

    const std::filesystem::path& file() const { return file_; }

private:
    void load();
    std::filesystem::path file_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
    int dirty_ = 0;
};

// Standard locations under %LOCALAPPDATA%\Source2ToRoblox
std::filesystem::path appDataDirectory();
std::filesystem::path cacheDirectory(); // <data folder>\cache

// Data folder: decoded-texture and scan caches, the upload history, converted maps and flagged-image previews.
// Defaults to appDataDirectory() (where settings.json lives). The app sets it from its settings at start; a different
// folder set later only applies after a restart (the upload history is opened once).
void setDataDirectory(const std::filesystem::path& dir);
std::filesystem::path dataDirectory();
std::filesystem::path defaultOutputDirectory(); // <data folder>\output

} // namespace s2r
