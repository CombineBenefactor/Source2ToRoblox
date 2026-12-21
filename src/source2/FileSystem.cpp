#include "source2/FileSystem.h"

#include "core/Log.h"
#include "source2/KeyValues.h"

#include <set>

namespace s2r {

void GameFileSystem::mountVpk(const fs::path& vpk, bool front) {
    try {
        Mount m;
        m.vpk = std::make_shared<VpkArchive>(vpk);
        descriptions_.push_back("vpk: " + pathToUtf8(vpk));
        if (front) mounts_.insert(mounts_.begin(), std::move(m));
        else mounts_.push_back(std::move(m));
    } catch (const std::exception& e) {
        logWarn("Failed to mount {}: {}", pathToUtf8(vpk), e.what());
    }
}

void GameFileSystem::mountDirectory(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    Mount m;
    m.directory = dir;
    descriptions_.push_back("dir: " + pathToUtf8(dir));
    mounts_.push_back(std::move(m));
}

void GameFileSystem::mountGame(const fs::path& gameRoot, const std::string& modDir) {
    std::vector<std::string> searchDirs;
    auto gi = readFileText(gameRoot / utf8ToPath(modDir) / L"gameinfo.gi");
    if (gi) {
        KVValue kv = parseKV1Text(*gi);
        const KVValue* info = kv.find("GameInfo");
        const KVValue* sp = info ? (*info)["FileSystem"].find("SearchPaths") : nullptr;
        if (sp) {
            for (auto& [key, value] : sp->members()) {
                // Keys may combine tags: "Game+Mod", "Game_LowViolence"
                std::string k = toLower(key);
                if (k.find("lowviolence") != std::string::npos) continue;
                bool isGame = false;
                for (auto& part : split(k, '+'))
                    if (part == "game" || part == "mod") isGame = true;
                if (!isGame) continue;
                std::string dir = value.asString();
                dir = replaceAll(dir, "|gameinfo_path|", modDir + "/");
                dir = replaceAll(dir, "|all_source_engine_paths|", "");
                if (dir.empty()) continue;
                if (std::find(searchDirs.begin(), searchDirs.end(), dir) == searchDirs.end()) searchDirs.push_back(dir);
            }
        }
    }
    if (searchDirs.empty()) {
        searchDirs.push_back(modDir);
        searchDirs.push_back("core");
    }
    for (auto& d : searchDirs) {
        fs::path dir = gameRoot / utf8ToPath(d);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        // Loose files override packed ones (matches engine behavior for development content).
        mountDirectory(dir);
        for (auto& entry : fs::directory_iterator(dir, ec)) {
            auto name = toLower(pathToUtf8(entry.path().filename()));
            if (endsWith(name, "_dir.vpk") && startsWith(name, "pak")) mountVpk(entry.path());
        }
    }
}

bool GameFileSystem::exists(std::string_view path) const {
    std::string p = normalizeResourcePath(path);
    for (auto& m : mounts_) {
        if (m.vpk) {
            if (m.vpk->contains(p)) return true;
        } else {
            std::error_code ec;
            if (fs::is_regular_file(m.directory / utf8ToPath(p), ec)) return true;
        }
    }
    return false;
}

std::optional<std::vector<uint8_t>> GameFileSystem::read(std::string_view path) const {
    std::string p = normalizeResourcePath(path);
    for (auto& m : mounts_) {
        if (m.vpk) {
            if (auto* e = m.vpk->find(p)) {
                try {
                    return m.vpk->read(*e);
                } catch (const std::exception& ex) {
                    logWarn("Read failed for {} in {}: {}", p, pathToUtf8(m.vpk->path()), ex.what());
                }
            }
        } else {
            fs::path f = m.directory / utf8ToPath(p);
            std::error_code ec;
            if (fs::is_regular_file(f, ec)) {
                try {
                    return readFileBytes(f);
                } catch (...) {
                }
            }
        }
    }
    return std::nullopt;
}

std::optional<std::vector<uint8_t>> GameFileSystem::readResource(std::string_view path) const {
    return read(compiledPath(path));
}

std::optional<std::string> GameFileSystem::readText(std::string_view path) const {
    auto data = read(path);
    if (!data) return std::nullopt;
    std::string s(data->begin(), data->end());
    if (s.size() >= 3 && static_cast<uint8_t>(s[0]) == 0xEF && static_cast<uint8_t>(s[1]) == 0xBB &&
        static_cast<uint8_t>(s[2]) == 0xBF)
        s.erase(0, 3);
    return s;
}

std::vector<std::string> GameFileSystem::list(std::string_view prefix, std::string_view suffix) const {
    std::set<std::string> out;
    std::string pre = normalizeResourcePath(prefix);
    std::string suf = toLower(suffix);
    for (auto& m : mounts_) {
        if (m.vpk) {
            for (auto& [name, e] : m.vpk->entries())
                if (startsWith(name, pre) && endsWith(name, suf)) out.insert(name);
        } else {
            fs::path base = m.directory;
            // Only scan the prefix directory, not the entire tree.
            std::string preDir = pre;
            auto slash = preDir.rfind('/');
            preDir = slash == std::string::npos ? std::string() : preDir.substr(0, slash);
            fs::path scan = preDir.empty() ? base : base / utf8ToPath(preDir);
            std::error_code ec;
            if (!fs::is_directory(scan, ec)) continue;
            for (auto it = fs::recursive_directory_iterator(scan, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) break;
                if (!it->is_regular_file(ec)) continue;
                std::string rel = normalizeResourcePath(pathToUtf8(fs::relative(it->path(), base, ec)));
                if (startsWith(rel, pre) && endsWith(rel, suf)) out.insert(rel);
            }
        }
    }
    return {out.begin(), out.end()};
}

} // namespace s2r
