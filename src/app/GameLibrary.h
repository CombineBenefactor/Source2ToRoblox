#pragma once
// Detection of installed Source 2 games (Steam libraries + user folders) and their maps.
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace s2r {

struct GameMod {
    std::string dir;   // folder under game/, e.g. "hlvr"
    std::string title; // from gameinfo.gi
};

struct GameInstall {
    std::string name;                  // display name (Steam name or folder name)
    std::string appId;                 // Steam app id, empty for custom folders
    std::filesystem::path installDir;  // steamapps/common/<game>
    std::filesystem::path gameRoot;    // folder containing core/ and the mod folders
    std::vector<GameMod> mods;
    bool custom = false;
};

struct MapEntry {
    std::string name;                  // map name (maps/<name>/world.vwrld_c)
    std::string mod;
    std::filesystem::path vpk;         // map VPK if packed
    std::filesystem::path addonDir;    // addon content folder for addon maps
    std::string addon;                 // addon name (empty for base game maps)
    uint64_t size = 0;                 // bytes on disk
};

// Steam installation folder from the registry (empty if Steam is not installed).
std::filesystem::path steamInstallDirectory();
// All Steam library folders (including the main Steam folder).
std::vector<std::filesystem::path> steamLibraryFolders();
// Finds Source 2 games in Steam libraries plus the given extra folders.
std::vector<GameInstall> detectGames(const std::vector<std::filesystem::path>& extraFolders);
// Interprets a user-chosen folder (install dir, game/ folder or a mod folder) as a game.
std::optional<GameInstall> gameFromFolder(const std::filesystem::path& folder);
// Lists convertible maps of one mod, including addon maps.
std::vector<MapEntry> listMaps(const GameInstall& game, const std::string& mod);

} // namespace s2r
