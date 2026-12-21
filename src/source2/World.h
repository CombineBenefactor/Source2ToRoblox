#pragma once
#include "core/Math.h"
#include "source2/KeyValues.h"

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace s2r {

class GameFileSystem;

// 3x4 affine transform (rotation/scale + translation) in Source coordinates.
struct Affine {
    Mat3 m;   // linear part (columns = transformed basis vectors)
    Vec3 t;
    Vec3 apply(const Vec3& p) const { return m * p + t; }
    Vec3 applyDir(const Vec3& d) const { return m * d; }
    Affine operator*(const Affine& o) const { return {m * o.m, m * o.t + t}; }
    static Affine identity() { return {}; }
};

struct Entity {
    std::unordered_map<uint32_t, KVValue> values;
    std::vector<std::pair<std::string, KVValue>> named; // when names are known (KV3 lumps)
    std::vector<KVValue> connections;

    const KVValue* find(std::string_view key) const;
    bool has(std::string_view key) const { return find(key) != nullptr; }
    std::string get(std::string_view key, std::string_view def = {}) const;
    double getFloat(std::string_view key, double def = 0) const;
    int64_t getInt(std::string_view key, int64_t def = 0) const;
    bool getBool(std::string_view key, bool def = false) const;
    Vec3 getVec3(std::string_view key, Vec3 def = {}) const;
    // Color as 0..255 RGB(A); handles "r g b", "r g b a" and arrays. Alpha defaults to 255.
    Vec4 getColor(std::string_view key, Vec4 def = {255, 255, 255, 255}) const;
    std::string classname() const { return get("classname"); }
    std::string targetname() const { return get("targetname"); }
    Vec3 origin() const { return getVec3("origin"); }
    Vec3 angles() const { return getVec3("angles"); } // pitch yaw roll in degrees
    Vec3 scales() const;
    Affine transform() const;
};

struct SceneObject {
    std::string model;
    Affine transform;
    Vec4 tint{1, 1, 1, 1};
    std::string skin;
    int64_t flags = 0;
    std::vector<int> drawCalls; // when non-empty only these sub meshes (aggregate fragments)
};

struct MapData {
    std::string name;
    std::vector<SceneObject> sceneObjects;
    std::vector<Entity> entities;
};

// Known entity key names, used to name keys of hashed (legacy binary) entity lumps.
void registerEntityKeyName(std::string_view key);
// Scans FGD files (entity definitions) in the given directories for key names.
void registerEntityKeyNamesFromFgds(const std::vector<std::filesystem::path>& dirs);
std::string entityKeyName(uint32_t hash); // empty if unknown

// Rotation matrix for Source QAngle (pitch, yaw, roll) in degrees.
Mat3 anglesToMatrix(const Vec3& pitchYawRoll);

// Loads maps/<name>/world.vwrld_c, its world nodes and entity lumps.
std::optional<MapData> loadMap(const GameFileSystem& fs, const std::string& mapName);

} // namespace s2r
