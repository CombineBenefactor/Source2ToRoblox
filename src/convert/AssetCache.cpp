#include <mutex>
#include "convert/AssetCache.h"

#include "core/Log.h"
#include "core/Util.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <fstream>

namespace s2r {

using json = nlohmann::json;

namespace {
bool isWritableDirectory(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!std::filesystem::is_directory(dir, ec)) return false;
    auto probe = dir / L".write_test";
    {
        std::ofstream f(probe, std::ios::binary);
        if (!f) return false;
        f << "ok";
    }
    std::filesystem::remove(probe, ec);
    return true;
}
} // namespace

// Settings, upload cache and caches live in "S2R_Data" next to the executable, so the GUI and the CLI share them
// however they are started. (AppData is not reliable: Windows redirects it for programs launched from packaged apps.)
// Falls back to %LOCALAPPDATA%\Source2ToRoblox when the executable's folder is not writable.
std::filesystem::path appDataDirectory() {
    static const std::filesystem::path dir = [] {
        auto local = executableDirectory() / L"S2R_Data";
        if (isWritableDirectory(local)) return local;
        auto fallback = localAppDataDirectory() / L"Source2ToRoblox";
        std::error_code ec;
        std::filesystem::create_directories(fallback, ec);
        return fallback;
    }();
    return dir;
}

namespace {
std::mutex g_dataMutex;
std::filesystem::path g_dataDir;
bool g_dataUsed = false;
} // namespace

// Caller holds g_dataMutex.
void useDataDirectoryLocked(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!isWritableDirectory(dir)) {
        logWarn("The data folder {} cannot be written to; using {} instead.", pathToUtf8(dir), pathToUtf8(appDataDirectory()));
        return;
    }
    g_dataDir = dir;
}

// The "dataDirectory" saved in settings.json (empty when none is set or the file cannot be read).
std::filesystem::path savedDataDirectory() {
    auto text = readFileText(appDataDirectory() / L"settings.json");
    if (!text) return {};
    json j = json::parse(*text, nullptr, false);
    if (!j.is_object() || !j.contains("dataDirectory") || !j["dataDirectory"].is_string()) return {};
    return utf8ToPath(j["dataDirectory"].get<std::string>());
}

void setDataDirectory(const std::filesystem::path& dir) {
    std::lock_guard lock(g_dataMutex);
    if (dir.empty() || dir == g_dataDir) return;
    if (g_dataUsed) {
        logInfo("The data folder {} is used after the app restarts.", pathToUtf8(dir));
        return;
    }
    useDataDirectoryLocked(dir);
}

std::filesystem::path dataDirectory() {
    std::lock_guard lock(g_dataMutex);
    if (!g_dataUsed) {
        // First use: whatever runs first (the flagged list, the upload history, settings loading), the folder saved
        // in settings.json applies.
        g_dataUsed = true;
        if (g_dataDir.empty())
            if (auto saved = savedDataDirectory(); !saved.empty()) useDataDirectoryLocked(saved);
    }
    return g_dataDir.empty() ? appDataDirectory() : g_dataDir;
}

std::filesystem::path defaultOutputDirectory() { return dataDirectory() / L"output"; }

std::filesystem::path cacheDirectory() {
    auto dir = dataDirectory() / L"cache";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

AssetCache::AssetCache(std::filesystem::path file) : file_(std::move(file)) { load(); }

AssetCache::~AssetCache() {
    try {
        save();
    } catch (...) {
    }
}

void AssetCache::load() {
    std::lock_guard lock(mutex_);
    entries_.clear();
    auto text = readFileText(file_);
    if (!text) return;
    try {
        json j = json::parse(*text);
        for (auto& [k, v] : j["entries"].items()) {
            Entry e;
            e.assetId = v.value("id", "");
            e.extra = v.value("extra", "");
            e.time = v.value("time", int64_t{0});
            if (!e.assetId.empty()) entries_[k] = std::move(e);
        }
    } catch (const std::exception& e) {
        logWarn("Upload cache {} is unreadable ({}); starting fresh", pathToUtf8(file_), e.what());
    }
}

std::optional<AssetCache::Entry> AssetCache::get(const std::string& key) const {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return std::nullopt;
    return it->second;
}

void AssetCache::put(const std::string& key, Entry e) {
    bool doSave = false;
    {
        std::lock_guard lock(mutex_);
        if (e.time == 0)
            e.time = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        entries_[key] = std::move(e);
        doSave = ++dirty_ >= 16;
    }
    if (doSave) save();
}

void AssetCache::erase(const std::string& key) {
    std::lock_guard lock(mutex_);
    entries_.erase(key);
    ++dirty_;
}

size_t AssetCache::size() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

void AssetCache::clear() {
    std::lock_guard lock(mutex_);
    entries_.clear();
    ++dirty_;
}

void AssetCache::save() {
    std::string text;
    {
        std::lock_guard lock(mutex_);
        if (dirty_ == 0 && std::filesystem::exists(file_)) return;
        json j;
        j["version"] = 1;
        json& e = j["entries"];
        e = json::object();
        for (auto& [k, v] : entries_) {
            json o = {{"id", v.assetId}, {"time", v.time}};
            if (!v.extra.empty()) o["extra"] = v.extra;
            e[k] = std::move(o);
        }
        text = j.dump(1);
        dirty_ = 0;
    }
    static std::mutex writeMutex; // the GUI may save while a conversion does
    std::lock_guard write(writeMutex);
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    writeFileText(file_, text);
}

} // namespace s2r
