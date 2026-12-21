#include "app/GameLibrary.h"

#include "core/Log.h"
#include "core/Util.h"
#include "source2/KeyValues.h"
#include "source2/Vpk.h"

#include <Windows.h>

#include <algorithm>
#include <set>

namespace s2r {

namespace fs = std::filesystem;

namespace {

std::wstring readRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* value) {
    wchar_t buffer[1024];
    DWORD size = sizeof(buffer);
    if (RegGetValueW(root, subKey, value, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) return {};
    return buffer;
}

const KVValue* findChildI(const KVValue& v, std::string_view key) {
    if (!v.isObject()) return nullptr;
    for (auto& [k, child] : v.members())
        if (iequals(k, key)) return &child;
    return nullptr;
}

std::string childString(const KVValue& v, std::string_view key) {
    const KVValue* c = findChildI(v, key);
    return c ? c->asString() : std::string();
}

std::string modTitle(const fs::path& gameinfo, const std::string& fallback) {
    auto text = readFileText(gameinfo);
    if (!text) return fallback;
    try {
        KVValue root = parseKV1Text(*text);
        const KVValue* info = findChildI(root, "GameInfo");
        if (info) {
            std::string title = childString(*info, "game");
            if (title.empty()) title = childString(*info, "title");
            if (!title.empty()) return title;
        }
    } catch (const std::exception&) {
    }
    return fallback;
}

// Returns the mod folders (containing gameinfo.gi) directly under `gameRoot`.
std::vector<GameMod> findMods(const fs::path& gameRoot) {
    std::vector<GameMod> mods;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(gameRoot, ec)) {
        if (!e.is_directory(ec)) continue;
        std::string dir = pathToUtf8(e.path().filename());
        if (iequals(dir, "core") || iequals(dir, "bin")) continue;
        auto gi = e.path() / L"gameinfo.gi";
        if (!fs::exists(gi, ec)) continue;
        mods.push_back({dir, modTitle(gi, dir)});
    }
    std::sort(mods.begin(), mods.end(), [](const GameMod& a, const GameMod& b) { return a.dir < b.dir; });
    return mods;
}

// Looks for a Source 2 "game" root (a folder whose subfolders hold gameinfo.gi) up to `depth` levels below `dir`.
std::optional<fs::path> findGameRoot(const fs::path& dir, int depth) {
    std::error_code ec;
    auto direct = dir / L"game";
    if (fs::is_directory(direct, ec) && !findMods(direct).empty()) return direct;
    if (!findMods(dir).empty() && fs::exists(dir / L"core", ec)) return dir;
    if (depth <= 0) return std::nullopt;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_directory(ec)) continue;
        std::string n = toLower(pathToUtf8(e.path().filename()));
        if (n == "bin" || n == "content" || n == "sdk_content" || n == "_commonredist" || n == "redist") continue;
        if (auto r = findGameRoot(e.path(), depth - 1)) return r;
    }
    return std::nullopt;
}

// True when the archive holds maps/<name>/world.vwrld_c and world geometry (world nodes). Entity-only overlay
// worlds such as HL:Alyx's *_commentary maps have no world nodes and are skipped.
bool archiveHasMap(const VpkArchive& archive, const std::string& name) {
    std::string base = "maps/" + toLower(name) + "/";
    if (!archive.contains(base + "world.vwrld_c")) return false;
    std::string nodes = base + "worldnodes/";
    for (auto& [path, entry] : archive.entries())
        if (startsWith(path, nodes)) return true;
    return false;
}

bool vpkHasWorld(const fs::path& vpk, std::string& mapName) {
    try {
        VpkArchive archive(vpk);
        if (archiveHasMap(archive, mapName)) return true;
        // Map VPKs whose file name differs from the map inside.
        for (auto& [path, entry] : archive.entries())
            if (startsWith(path, "maps/") && endsWith(path, "/world.vwrld_c")) {
                std::string inner = path.substr(5, path.size() - 5 - std::string("/world.vwrld_c").size());
                if (inner.find('/') == std::string::npos && archiveHasMap(archive, inner)) {
                    mapName = inner;
                    return true;
                }
            }
    } catch (const std::exception& e) {
        logDebug("skipping {}: {}", pathToUtf8(vpk), e.what());
    }
    return false;
}

void scanMapsFolder(const fs::path& mapsDir, const std::string& mod, const fs::path& addonDir, const std::string& addon,
                    std::vector<MapEntry>& out, std::set<std::string>& seen) {
    std::error_code ec;
    if (!fs::is_directory(mapsDir, ec)) return;
    for (auto& e : fs::directory_iterator(mapsDir, ec)) {
        std::string file = pathToUtf8(e.path().filename());
        if (e.is_regular_file(ec) && iendsWith(file, ".vpk")) {
            std::string name = stripExtension(file);
            if (iendsWith(name, "_dir")) continue;
            if (!vpkHasWorld(e.path(), name)) continue;
            std::string key = addon + "|" + toLower(name);
            if (!seen.insert(key).second) continue;
            MapEntry m;
            m.name = name;
            m.mod = mod;
            m.vpk = e.path();
            m.addonDir = addonDir;
            m.addon = addon;
            m.size = e.file_size(ec);
            out.push_back(std::move(m));
        } else if (e.is_directory(ec) && fs::exists(e.path() / L"world.vwrld_c", ec) && fs::is_directory(e.path() / L"worldnodes", ec)) {
            std::string key = addon + "|" + toLower(file);
            if (!seen.insert(key).second) continue;
            MapEntry m;
            m.name = file;
            m.mod = mod;
            m.addonDir = addonDir;
            m.addon = addon;
            for (auto& f : fs::recursive_directory_iterator(e.path(), ec))
                if (f.is_regular_file(ec)) m.size += f.file_size(ec);
            out.push_back(std::move(m));
        }
    }
}

} // namespace

fs::path steamInstallDirectory() {
    std::wstring p = readRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (p.empty()) p = readRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
    if (p.empty()) p = readRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath");
    if (p.empty()) return {};
    return fs::path(p).lexically_normal();
}

std::vector<fs::path> steamLibraryFolders() {
    std::vector<fs::path> libs;
    std::set<std::string> seen;
    auto add = [&](const fs::path& p) {
        std::error_code ec;
        if (p.empty() || !fs::is_directory(p / L"steamapps", ec)) return;
        fs::path canonical = fs::weakly_canonical(p, ec);
        if (seen.insert(toLower(pathToUtf8(canonical.empty() ? p : canonical))).second) libs.push_back(p);
    };
    fs::path steam = steamInstallDirectory();
    add(steam);
    if (!steam.empty()) {
        if (auto text = readFileText(steam / L"steamapps" / L"libraryfolders.vdf")) {
            try {
                KVValue root = parseKV1Text(*text);
                const KVValue* folders = findChildI(root, "libraryfolders");
                if (folders && folders->isObject())
                    for (auto& [k, v] : folders->members()) {
                        std::string path = v.isObject() ? childString(v, "path") : v.asString();
                        if (!path.empty()) add(utf8ToPath(path));
                    }
            } catch (const std::exception& e) {
                logWarn("Could not read libraryfolders.vdf: {}", e.what());
            }
        }
    }
    return libs;
}

std::optional<GameInstall> gameFromFolder(const fs::path& folder) {
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return std::nullopt;
    fs::path root;
    // A mod folder (contains gameinfo.gi): its parent is the game root.
    if (fs::exists(folder / L"gameinfo.gi", ec)) root = folder.parent_path();
    else if (auto r = findGameRoot(folder, 3)) root = *r;
    else return std::nullopt;
    GameInstall g;
    g.gameRoot = root;
    g.installDir = iequals(pathToUtf8(root.filename()), "game") ? root.parent_path() : root;
    g.mods = findMods(root);
    if (g.mods.empty()) return std::nullopt;
    g.name = g.mods.front().title.empty() ? pathToUtf8(g.installDir.filename()) : g.mods.front().title;
    g.custom = true;
    return g;
}

std::vector<GameInstall> detectGames(const std::vector<fs::path>& extraFolders) {
    std::vector<GameInstall> games;
    std::set<std::string> roots;
    auto addGame = [&](GameInstall g) {
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(g.gameRoot, ec);
        if (!roots.insert(toLower(pathToUtf8(canonical.empty() ? g.gameRoot : canonical))).second) return;
        games.push_back(std::move(g));
    };
    for (auto& lib : steamLibraryFolders()) {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(lib / L"steamapps", ec)) {
            std::string file = pathToUtf8(e.path().filename());
            if (!istartsWith(file, "appmanifest_") || !iendsWith(file, ".acf")) continue;
            auto text = readFileText(e.path());
            if (!text) continue;
            try {
                KVValue root = parseKV1Text(*text);
                const KVValue* state = findChildI(root, "AppState");
                if (!state) continue;
                std::string installdir = childString(*state, "installdir");
                if (installdir.empty()) continue;
                fs::path dir = lib / L"steamapps" / L"common" / utf8ToPath(installdir);
                if (!fs::is_directory(dir, ec)) continue;
                auto gameRoot = findGameRoot(dir, 3);
                if (!gameRoot) continue;
                GameInstall g;
                g.name = childString(*state, "name");
                if (g.name.empty()) g.name = installdir;
                g.appId = childString(*state, "appid");
                g.installDir = dir;
                g.gameRoot = *gameRoot;
                g.mods = findMods(*gameRoot);
                if (!g.mods.empty()) addGame(std::move(g));
            } catch (const std::exception& ex) {
                logDebug("skipping {}: {}", file, ex.what());
            }
        }
    }
    for (auto& f : extraFolders)
        if (auto g = gameFromFolder(f)) addGame(std::move(*g));
    std::sort(games.begin(), games.end(), [](const GameInstall& a, const GameInstall& b) { return toLower(a.name) < toLower(b.name); });
    logInfo("Detected {} Source 2 game(s)", games.size());
    return games;
}

std::vector<MapEntry> listMaps(const GameInstall& game, const std::string& mod) {
    std::vector<MapEntry> maps;
    std::set<std::string> seen;
    fs::path modDir = game.gameRoot / utf8ToPath(mod);
    scanMapsFolder(modDir / L"maps", mod, {}, {}, maps, seen);
    // Maps packed into the mod's main pak (no separate map VPK).
    std::error_code ec;
    auto pak = modDir / L"pak01_dir.vpk";
    if (fs::exists(pak, ec)) {
        try {
            VpkArchive archive(pak);
            for (auto& [path, entry] : archive.entries()) {
                if (!startsWith(path, "maps/") || !endsWith(path, "/world.vwrld_c")) continue;
                std::string name = path.substr(5, path.size() - 5 - std::string("/world.vwrld_c").size());
                if (name.find('/') != std::string::npos || !archiveHasMap(archive, name) || !seen.insert("|" + name).second) continue;
                MapEntry m;
                m.name = name;
                m.mod = mod;
                maps.push_back(std::move(m));
            }
        } catch (const std::exception& e) {
            logDebug("could not list {}: {}", pathToUtf8(pak), e.what());
        }
    }
    // Addons: game/<mod>_addons/<addon>/maps
    auto addons = game.gameRoot / utf8ToPath(mod + "_addons");
    for (auto& e : fs::directory_iterator(addons, ec)) {
        if (!e.is_directory(ec)) continue;
        std::string addon = pathToUtf8(e.path().filename());
        scanMapsFolder(e.path() / L"maps", mod, e.path(), addon, maps, seen);
    }
    std::sort(maps.begin(), maps.end(), [](const MapEntry& a, const MapEntry& b) {
        if (a.addon != b.addon) return a.addon < b.addon;
        return toLower(a.name) < toLower(b.name);
    });
    return maps;
}

} // namespace s2r
