#pragma once
#include "source2/Vpk.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace s2r {

// Layered virtual file system over loose directories and VPK archives (first mount wins).
class GameFileSystem {
public:
    GameFileSystem() = default;

    // Mounts every search path from <gameRoot>/<modDir>/gameinfo.gi (e.g. "game/hlvr").
    void mountGame(const fs::path& gameRoot, const std::string& modDir);
    void mountDirectory(const fs::path& dir);
    void mountVpk(const fs::path& vpk, bool front = false);

    bool exists(std::string_view path) const;
    std::optional<std::vector<uint8_t>> read(std::string_view path) const;
    // Reads a compiled resource; appends "_c" when the extension lacks it.
    std::optional<std::vector<uint8_t>> readResource(std::string_view path) const;
    std::optional<std::string> readText(std::string_view path) const;

    // Enumerates files whose normalized path starts with `prefix` and ends with `suffix`.
    std::vector<std::string> list(std::string_view prefix, std::string_view suffix = {}) const;

    const std::vector<std::string>& mountDescriptions() const { return descriptions_; }

private:
    struct Mount {
        std::shared_ptr<VpkArchive> vpk;
        fs::path directory;
    };
    std::vector<Mount> mounts_;
    std::vector<std::string> descriptions_;
};

} // namespace s2r
