#include "app/AppSettings.h"

#include "convert/AssetCache.h"
#include "core/Log.h"
#include "core/Util.h"

#include <Windows.h>
#include <dpapi.h>

#include <nlohmann/json.hpp>

#include <format>
#include <thread>
#include <optional>
#include <chrono>

namespace s2r {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::vector<uint8_t> base64Decode(std::string_view in) {
    static int8_t table[256];
    static bool init = false;
    if (!init) {
        std::fill(std::begin(table), std::end(table), static_cast<int8_t>(-1));
        const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) table[static_cast<uint8_t>(chars[i])] = static_cast<int8_t>(i);
        init = true;
    }
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        int8_t v = table[static_cast<uint8_t>(c)];
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

const wchar_t* kEntropyDescription = L"Source2ToRoblox Open Cloud API key";

} // namespace

std::string protectSecret(const std::string& secret) {
    if (secret.empty()) return {};
    DATA_BLOB in{static_cast<DWORD>(secret.size()), reinterpret_cast<BYTE*>(const_cast<char*>(secret.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, kEntropyDescription, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        logError("Could not encrypt the API key (DPAPI error {})", GetLastError());
        return {};
    }
    std::string result = base64Encode(std::span<const uint8_t>(out.pbData, out.cbData));
    LocalFree(out.pbData);
    return result;
}

std::string unprotectSecret(const std::string& protectedBase64) {
    if (protectedBase64.empty()) return {};
    auto bytes = base64Decode(protectedBase64);
    DATA_BLOB in{static_cast<DWORD>(bytes.size()), bytes.data()};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        logWarn("Could not decrypt the saved API key (it was saved by another Windows user?)");
        return {};
    }
    std::string result(reinterpret_cast<char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return result;
}

fs::path settingsFilePath() { return appDataDirectory() / L"settings.json"; }

AppSettings loadAppSettings() {
    AppSettings s;
    const fs::path path = settingsFilePath();
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        logInfo("No saved settings yet ({})", pathToUtf8(path));
        return s;
    }
    // Another program (antivirus, indexer, a second instance) can hold the file for a moment: retry before giving up,
    // and never treat an unreadable file as "no settings".
    std::optional<std::string> text;
    json j;
    for (int attempt = 0; attempt < 10; ++attempt) {
        text = readFileText(path);
        if (text) {
            j = json::parse(*text, nullptr, false);
            if (j.is_object()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (!text || !j.is_object()) {
        s.loadError = text ? "settings.json is not valid JSON" : "settings.json could not be opened (it may be locked by another program)";
        logError("Could not load settings: {}. They will not be overwritten.", s.loadError);
        return s;
    }
    if (j.contains("convert")) settingsFromJson(j["convert"].dump(), s.convert);
    // Version 2: SurfaceAppearances are written into the place file by default (the plugin used to create them).
    if (j.value("version", 1) < 2 && s.convert.surfaceAppearance == SurfaceAppearanceMode::StudioPlugin)
        s.convert.surfaceAppearance = SurfaceAppearanceMode::InPlaceFile;
    s.convert.apiKey = unprotectSecret(j.value("apiKeyProtected", std::string()));
    if (j.contains("extraGameFolders") && j["extraGameFolders"].is_array())
        for (auto& f : j["extraGameFolders"])
            if (f.is_string()) s.extraGameFolders.push_back(utf8ToPath(f.get<std::string>()));
    if (j.contains("queue") && j["queue"].is_array())
        for (auto& q : j["queue"]) {
            if (!q.is_object()) continue;
            QueuedMap m;
            m.job.gameRoot = utf8ToPath(q.value("gameRoot", std::string()));
            m.job.mod = q.value("mod", std::string());
            m.job.map = q.value("map", std::string());
            m.job.mapVpk = utf8ToPath(q.value("mapVpk", std::string()));
            m.job.addonDir = utf8ToPath(q.value("addonDir", std::string()));
            m.job.displayName = q.value("displayName", m.job.map);
            m.gameName = q.value("gameName", std::string());
            if (!m.job.map.empty() && !m.job.gameRoot.empty()) s.pendingQueue.push_back(std::move(m));
        }
    try {
        s.lastGameRoot = j.value("lastGameRoot", std::string());
        s.lastMod = j.value("lastMod", std::string());
        s.uiScale = j.value("uiScale", 1.0f);
        s.dataDirectory = utf8ToPath(j.value("dataDirectory", std::string()));
    } catch (const std::exception&) {
    }
    if (!s.dataDirectory.empty()) setDataDirectory(s.dataDirectory);
    bool hadKey = !j.value("apiKeyProtected", std::string()).empty();
    if (hadKey && s.convert.apiKey.empty()) s.loadError = "the saved API key could not be decrypted (saved by another Windows user?)";
    logInfo("Loaded settings: API key {}, creator {}, uploads {}", s.convert.apiKey.empty() ? (hadKey ? "unreadable" : "not set") : "saved",
            s.convert.creator.id.empty() ? "not set" : "set", s.convert.upload ? "on" : "off");
    return s;
}

bool saveAppSettings(const AppSettings& s) {
    if (!s.loadError.empty()) {
        logWarn("Settings not saved: they were not loaded correctly ({}).", s.loadError);
        return false;
    }
    const fs::path path = settingsFilePath();
    std::error_code ec;
    // Keep a saved key unless the user cleared it on purpose.
    std::string protectedKey = protectSecret(s.convert.apiKey);
    if (s.convert.apiKey.empty() && !s.apiKeyCleared)
        if (auto old = readFileText(path)) {
            json oj = json::parse(*old, nullptr, false);
            if (oj.is_object()) protectedKey = oj.value("apiKeyProtected", std::string());
        }
    json j;
    j["version"] = 2;
    j["convert"] = json::parse(settingsToJson(s.convert, false));
    j["apiKeyProtected"] = protectedKey;
    json folders = json::array();
    for (auto& f : s.extraGameFolders) folders.push_back(pathToUtf8(f));
    j["extraGameFolders"] = folders;
    json queue = json::array();
    for (auto& q : s.pendingQueue)
        queue.push_back({{"gameRoot", pathToUtf8(q.job.gameRoot)},
                         {"mod", q.job.mod},
                         {"map", q.job.map},
                         {"mapVpk", pathToUtf8(q.job.mapVpk)},
                         {"addonDir", pathToUtf8(q.job.addonDir)},
                         {"displayName", q.job.displayName},
                         {"gameName", q.gameName}});
    j["queue"] = queue;
    j["lastGameRoot"] = s.lastGameRoot;
    j["lastMod"] = s.lastMod;
    j["uiScale"] = s.uiScale;
    j["dataDirectory"] = pathToUtf8(s.dataDirectory);
    try {
        fs::create_directories(settingsFilePath().parent_path(), ec);
        if (fs::exists(path, ec)) {
            auto backup = path;
            backup.replace_filename(L"settings.backup.json");
            fs::copy_file(path, backup, fs::copy_options::overwrite_existing, ec);
        }
        auto tmp = settingsFilePath();
        tmp += L".tmp";
        writeFileText(tmp, j.dump(2));
        fs::rename(tmp, settingsFilePath(), ec);
        if (ec) {
            writeFileText(settingsFilePath(), j.dump(2));
            fs::remove(tmp, ec);
        }
        return true;
    } catch (const std::exception& e) {
        logError("Could not save settings: {}", e.what());
        return false;
    }
}

std::string copyDataFolder(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (fs::equivalent(from, to, ec)) return "That is already the data folder.";
    fs::create_directories(to, ec);
    size_t files = 0, skipped = 0;
    uintmax_t bytes = 0;
    for (const wchar_t* name : {L"cache", L"output", L"upload_cache.json", L"flagged.json"}) {
        fs::path src = from / name;
        if (!fs::exists(src, ec)) continue;
        if (fs::is_regular_file(src, ec)) {
            fs::path dst = to / name;
            if (fs::exists(dst, ec)) {
                ++skipped;
                continue;
            }
            fs::copy_file(src, dst, ec);
            if (!ec) ++files, bytes += fs::file_size(dst, ec);
            continue;
        }
        for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            fs::path dst = to / name / fs::relative(it->path(), src, ec);
            if (it->is_directory(ec)) {
                fs::create_directories(dst, ec);
                continue;
            }
            if (fs::exists(dst, ec)) {
                ++skipped;
                continue;
            }
            fs::create_directories(dst.parent_path(), ec);
            std::error_code cec;
            fs::copy_file(it->path(), dst, cec);
            if (!cec) ++files, bytes += it->file_size(ec);
        }
    }
    std::string msg = std::format("Copied {} files ({}) to {}{}", files, formatBytes(bytes), pathToUtf8(to),
                                  skipped ? std::format("; kept {} files that were already there", skipped) : "");
    logInfo("{}", msg);
    return msg;
}

} // namespace s2r
