#pragma once
// Persistent application settings. The Open Cloud API key is encrypted with Windows DPAPI
// (current user scope) before it is written to disk.
#include "convert/Converter.h"

#include <filesystem>
#include <string>
#include <vector>

namespace s2r {

struct QueuedMap {
    MapJob job;
    std::string gameName;
};

struct AppSettings {
    ConvertSettings convert;
    std::vector<std::filesystem::path> extraGameFolders;
    std::vector<QueuedMap> pendingQueue; // maps still queued when the app was closed
    std::string lastGameRoot;
    std::string lastMod;
    float uiScale = 1.0f;
    std::filesystem::path dataDirectory; // caches, upload history, maps ("" = S2R_Data next to the exe)

    // Runtime state (not saved).
    std::string loadError;     // set when settings.json exists but could not be read; saving is refused then
    bool apiKeyCleared = false; // the user emptied the API key field on purpose
};

std::filesystem::path settingsFilePath();
AppSettings loadAppSettings();
bool saveAppSettings(const AppSettings& settings);

// Copies the data folder's contents (caches, upload history, maps, flagged list) to another folder, keeping files that
// already exist there. Returns a summary.
std::string copyDataFolder(const std::filesystem::path& from, const std::filesystem::path& to);

// DPAPI helpers: protect returns base64 text; unprotect returns empty on failure.
std::string protectSecret(const std::string& secret);
std::string unprotectSecret(const std::string& protectedBase64);

} // namespace s2r
