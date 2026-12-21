#include "source2/World.h"

#include "core/Log.h"
#include "core/Util.h"
#include "source2/FileSystem.h"
#include "source2/Resource.h"

#include <mutex>
#include <regex>
#include <set>
#include <tuple>
#include <map>

namespace s2r {

// ============================================================================
// Entity key names
// ============================================================================

namespace {
std::mutex gKeyNamesMutex;
std::unordered_map<uint32_t, std::string>& keyNames() {
    static std::unordered_map<uint32_t, std::string> names = [] {
        std::unordered_map<uint32_t, std::string> m;
        for (const char* k : {"classname", "targetname", "origin", "angles", "scales", "model", "skin", "rendercolor", "renderamt",
                              "color", "brightness", "range", "castshadows", "enabled", "skyname", "soundscape", "radius",
                              "parentname", "hammeruniqueid", "spawnflags", "modelscale", "soundName", "message",
                              "ambient_color", "skycolor", "skyintensity", "outerconeangle", "innerconeangle", "fogcolor",
                              "fogstart", "fogend", "fogmaxdensity", "tint_color", "brightnessscale", "lightsourceradius"})
            m[murmurHash2LowerCase(k)] = k;
        return m;
    }();
    return names;
}
} // namespace

void registerEntityKeyName(std::string_view key) {
    std::lock_guard lock(gKeyNamesMutex);
    keyNames().try_emplace(murmurHash2LowerCase(key), std::string(key));
}

void registerEntityKeyNamesFromFgds(const std::vector<std::filesystem::path>& dirs) {
    static const std::regex keyRe(R"(^\s*([A-Za-z_][A-Za-z0-9_]*)\s*\()");
    for (auto& dir : dirs) {
        std::error_code ec;
        for (auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file() || toLower(pathToUtf8(entry.path().extension())) != ".fgd") continue;
            auto text = readFileText(entry.path());
            if (!text) continue;
            for (auto& line : split(*text, '\n')) {
                std::smatch m;
                std::string l(line);
                if (std::regex_search(l, m, keyRe)) registerEntityKeyName(m[1].str());
            }
        }
    }
}

std::string entityKeyName(uint32_t hash) {
    std::lock_guard lock(gKeyNamesMutex);
    auto it = keyNames().find(hash);
    return it != keyNames().end() ? it->second : std::string();
}

// ============================================================================
// Entity
// ============================================================================

const KVValue* Entity::find(std::string_view key) const {
    auto it = values.find(murmurHash2LowerCase(key));
    if (it != values.end()) return &it->second;
    return nullptr;
}

std::string Entity::get(std::string_view key, std::string_view def) const {
    auto* v = find(key);
    return v ? v->asString(def) : std::string(def);
}

double Entity::getFloat(std::string_view key, double def) const {
    auto* v = find(key);
    if (!v) return def;
    if (v->isString()) return parseDouble(v->str()).value_or(def);
    return v->asDouble(def);
}

int64_t Entity::getInt(std::string_view key, int64_t def) const {
    auto* v = find(key);
    return v ? v->asInt(def) : def;
}

bool Entity::getBool(std::string_view key, bool def) const {
    auto* v = find(key);
    return v ? v->asBool(def) : def;
}

Vec3 Entity::getVec3(std::string_view key, Vec3 def) const {
    auto* v = find(key);
    if (!v) return def;
    auto n = v->toNumbers();
    if (n.size() < 3) return def;
    return {n[0], n[1], n[2]};
}

Vec4 Entity::getColor(std::string_view key, Vec4 def) const {
    auto* v = find(key);
    if (!v) return def;
    auto n = v->toNumbers();
    if (n.size() < 3) return def;
    return {n[0], n[1], n[2], n.size() >= 4 ? n[3] : 255.0};
}

Vec3 Entity::scales() const {
    if (has("scales")) return getVec3("scales", {1, 1, 1});
    double s = getFloat("modelscale", 1.0);
    if (s == 0) s = 1;
    return {s, s, s};
}

Affine Entity::transform() const {
    Affine a;
    Vec3 sc = scales();
    Mat3 scale;
    scale.m[0][0] = sc.x;
    scale.m[1][1] = sc.y;
    scale.m[2][2] = sc.z;
    a.m = anglesToMatrix(angles()) * scale;
    a.t = origin();
    return a;
}

Mat3 anglesToMatrix(const Vec3& a) {
    // Source: yaw about Z, pitch about Y (positive pitch looks down), roll about X.
    double pitch = deg2rad(a.x), yaw = deg2rad(a.y), roll = deg2rad(a.z);
    return Mat3::rotZ(yaw) * Mat3::rotY(pitch) * Mat3::rotX(roll);
}

// ============================================================================
// Map loading
// ============================================================================

namespace {

Affine parseTransform(const KVValue& v) {
    Affine a;
    if (v.size() < 3) return a;
    for (int r = 0; r < 3; ++r) {
        auto row = v.at(static_cast<size_t>(r)).toNumbers();
        if (row.size() < 4) return Affine::identity();
        a.m.m[r][0] = row[0];
        a.m.m[r][1] = row[1];
        a.m.m[r][2] = row[2];
        a.t[r] = row[3];
    }
    return a;
}

Entity parseEntity(const KVValue& ekv) {
    Entity e;
    if (const KVValue* kv3 = ekv.find("keyValues3Data")) {
        const KVValue& values = (*kv3)["values"];
        for (auto& [k, v] : values.members()) {
            e.values[murmurHash2LowerCase(k)] = v;
            e.named.emplace_back(k, v);
        }
    } else if (const KVValue* blob = ekv.find("m_keyValuesData")) {
        auto bytes = blob->toBytes();
        for (auto& [hash, v] : parseLegacyEntityKeyValues(bytes)) e.values[hash] = std::move(v);
    }
    for (auto& c : ekv["m_connections"].items()) e.connections.push_back(c);
    return e;
}

void loadLump(const GameFileSystem& fs, const std::string& path, MapData& map, std::set<std::string>& visited, int depth) {
    std::string norm = normalizeResourcePath(path);
    if (depth > 16 || !visited.insert(norm).second) return;
    auto bytes = fs.readResource(path);
    if (!bytes) {
        logWarn("Entity lump not found: {}", path);
        return;
    }
    try {
        Resource res(std::move(*bytes));
        const KVValue& d = res.data();
        for (auto& ekv : d["m_entityKeyValues"].items()) {
            try {
                Entity e = parseEntity(ekv);
                if (e.has("classname")) map.entities.push_back(std::move(e));
            } catch (const std::exception& ex) {
                logDebug("Skipping entity in {}: {}", path, ex.what());
            }
        }
        for (auto& child : d["m_childLumps"].toStrings()) loadLump(fs, child, map, visited, depth + 1);
    } catch (const std::exception& e) {
        logWarn("Entity lump {}: {}", path, e.what());
    }
}

} // namespace

std::optional<MapData> loadMap(const GameFileSystem& fs, const std::string& mapName) {
    MapData map;
    map.name = mapName;
    std::string worldPath = "maps/" + mapName + "/world.vwrld";
    auto bytes = fs.readResource(worldPath);
    if (!bytes) {
        logError("World not found: {}", worldPath);
        return std::nullopt;
    }
    Resource world(std::move(*bytes));
    const KVValue& wd = world.data();

    for (auto& node : wd["m_worldNodes"].items()) {
        std::string prefix = node.getString("m_worldNodePrefix");
        if (prefix.empty()) continue;
        auto nodeBytes = fs.readResource(replaceAll(prefix, "\\", "/") + ".vwnod");
        if (!nodeBytes) {
            logWarn("World node not found: {}", prefix);
            continue;
        }
        try {
            Resource nodeRes(std::move(*nodeBytes));
            const KVValue& nd = nodeRes.data();
            auto layerIndices = nd["m_sceneObjectLayerIndices"].toNumbers();
            auto layerNames = nd["m_layerNames"].toStrings();
            size_t idx = 0;
            for (auto& so : nd["m_sceneObjects"].items()) {
                size_t i = idx++;
                // Skip objects on non-base layers (they are toggled at runtime, usually disabled by default).
                if (i < layerIndices.size()) {
                    auto li = static_cast<size_t>(layerIndices[i]);
                    if (li < layerNames.size() && layerNames[li] != "world_layer_base" && !layerNames[li].empty()) continue;
                }
                SceneObject obj;
                obj.model = so.getString("m_renderableModel");
                if (obj.model.empty()) continue;
                obj.transform = parseTransform(so["m_vTransform"]);
                Vec4 tint = so["m_vTintColor"].toVec4({1, 1, 1, 1});
                if (tint.x == 0 && tint.y == 0 && tint.z == 0 && tint.w == 0) tint = {1, 1, 1, 1};
                obj.tint = tint;
                obj.skin = so.getString("m_skin");
                obj.flags = so["m_nObjectTypeFlags"].asInt(0);
                map.sceneObjects.push_back(std::move(obj));
            }
            // Aggregate scene objects (merged/instanced fragments, newer games). Fragments without their own
            // transform are already in world space and are merged into one object per tint.
            for (auto& ag : nd["m_aggregateSceneObjects"].items()) {
                std::string model = ag.getString("m_renderableModel");
                if (model.empty()) continue;
                const KVValue& transforms = ag["m_fragmentTransforms"];
                size_t nextTransform = 0;
                std::map<std::tuple<double, double, double>, SceneObject> merged;
                for (auto& frag : ag["m_aggregateMeshes"].items()) {
                    int drawCall = static_cast<int>(frag.getInt("m_nDrawCallIndex"));
                    uint64_t lodMask = frag["m_nLODGroupMask"].asUInt(0);
                    bool hasTransform = frag.getBool("m_bHasTransform");
                    Affine xf;
                    if (hasTransform && nextTransform < transforms.size()) xf = parseTransform(transforms.at(nextTransform++));
                    // A mask of 0 means the fragment is not part of a LOD group (always drawn).
                    if (lodMask != 0 && (lodMask & 1) == 0) continue;
                    Vec3 tint = frag["m_vTintColor"].toVec3({1, 1, 1});
                    if (tint.x > 1.0 || tint.y > 1.0 || tint.z > 1.0) tint = tint / 255.0;
                    if (hasTransform) {
                        SceneObject obj;
                        obj.model = model;
                        obj.drawCalls.push_back(drawCall);
                        obj.transform = xf;
                        obj.tint = {tint.x, tint.y, tint.z, 1};
                        map.sceneObjects.push_back(std::move(obj));
                    } else {
                        SceneObject& obj = merged[{tint.x, tint.y, tint.z}];
                        obj.model = model;
                        obj.tint = {tint.x, tint.y, tint.z, 1};
                        obj.drawCalls.push_back(drawCall);
                    }
                }
                for (auto& [key, obj] : merged) map.sceneObjects.push_back(std::move(obj));
            }
        } catch (const std::exception& e) {
            logWarn("World node {}: {}", prefix, e.what());
        }
    }

    std::set<std::string> visited;
    for (auto& lump : wd["m_entityLumps"].toStrings()) loadLump(fs, lump, map, visited, 0);
    logInfo("Loaded map {}: {} scene objects, {} entities", mapName, map.sceneObjects.size(), map.entities.size());
    return map;
}

} // namespace s2r
