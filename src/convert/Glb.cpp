#include "convert/Glb.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <limits>

namespace s2r {

using json = nlohmann::json;

std::vector<uint8_t> writeGlb(const std::vector<GlbMesh>& meshes) {
    std::vector<uint8_t> bin;
    json bufferViews = json::array(), accessors = json::array(), jmeshes = json::array(), nodes = json::array();
    json sceneNodes = json::array();

    auto addView = [&](const void* data, size_t bytes, int target) {
        while (bin.size() % 4) bin.push_back(0);
        size_t offset = bin.size();
        bin.resize(offset + bytes);
        std::memcpy(bin.data() + offset, data, bytes);
        json v = {{"buffer", 0}, {"byteOffset", offset}, {"byteLength", bytes}};
        if (target) v["target"] = target;
        bufferViews.push_back(v);
        return static_cast<int>(bufferViews.size() - 1);
    };

    for (auto& src : meshes) {
        size_t vcount = src.positions.size() / 3;
        if (vcount == 0 || src.indices.empty()) continue;
        // Roblox's glTF import turns models around (glTF faces +Z, Roblox -Z): measured in Studio, a mesh comes in
        // rotated 180 degrees about Y. Pre-rotate so the MeshPart's local axes match the coordinates given here.
        GlbMesh m = src;
        for (size_t i = 0; i < m.positions.size(); i += 3) {
            m.positions[i] = -m.positions[i];
            m.positions[i + 2] = -m.positions[i + 2];
        }
        for (size_t i = 0; i + 2 < m.normals.size(); i += 3) {
            m.normals[i] = -m.normals[i];
            m.normals[i + 2] = -m.normals[i + 2];
        }
        json attributes;
        {
            float mn[3] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
            float mx[3] = {-mn[0], -mn[1], -mn[2]};
            for (size_t i = 0; i < vcount; ++i)
                for (int c = 0; c < 3; ++c) {
                    mn[c] = std::min(mn[c], m.positions[i * 3 + c]);
                    mx[c] = std::max(mx[c], m.positions[i * 3 + c]);
                }
            int view = addView(m.positions.data(), m.positions.size() * 4, 34962);
            accessors.push_back({{"bufferView", view}, {"componentType", 5126}, {"count", vcount}, {"type", "VEC3"},
                                 {"min", {mn[0], mn[1], mn[2]}}, {"max", {mx[0], mx[1], mx[2]}}});
            attributes["POSITION"] = accessors.size() - 1;
        }
        if (m.normals.size() == m.positions.size()) {
            int view = addView(m.normals.data(), m.normals.size() * 4, 34962);
            accessors.push_back({{"bufferView", view}, {"componentType", 5126}, {"count", vcount}, {"type", "VEC3"}});
            attributes["NORMAL"] = accessors.size() - 1;
        }
        if (m.uvs.size() == vcount * 2) {
            int view = addView(m.uvs.data(), m.uvs.size() * 4, 34962);
            accessors.push_back({{"bufferView", view}, {"componentType", 5126}, {"count", vcount}, {"type", "VEC2"}});
            attributes["TEXCOORD_0"] = accessors.size() - 1;
        }
        int iview = addView(m.indices.data(), m.indices.size() * 4, 34963);
        accessors.push_back({{"bufferView", iview}, {"componentType", 5125}, {"count", m.indices.size()}, {"type", "SCALAR"}});
        size_t indexAccessor = accessors.size() - 1;
        jmeshes.push_back({{"name", m.name}, {"primitives", json::array({{{"attributes", attributes}, {"indices", indexAccessor}, {"mode", 4}}})}});
        nodes.push_back({{"name", m.name}, {"mesh", jmeshes.size() - 1}});
        sceneNodes.push_back(nodes.size() - 1);
    }
    while (bin.size() % 4) bin.push_back(0);

    json gltf = {
        {"asset", {{"version", "2.0"}, {"generator", "Source2ToRoblox"}}},
        {"scene", 0},
        {"scenes", json::array({{{"nodes", sceneNodes}}})},
        {"nodes", nodes},
        {"meshes", jmeshes},
        {"accessors", accessors},
        {"bufferViews", bufferViews},
        {"buffers", json::array({{{"byteLength", bin.size()}}})},
    };
    std::string text = gltf.dump();
    while (text.size() % 4) text.push_back(' ');

    std::vector<uint8_t> out;
    auto put32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    uint32_t total = 12 + 8 + static_cast<uint32_t>(text.size()) + 8 + static_cast<uint32_t>(bin.size());
    put32(0x46546C67); // glTF
    put32(2);
    put32(total);
    put32(static_cast<uint32_t>(text.size()));
    put32(0x4E4F534A); // JSON
    out.insert(out.end(), text.begin(), text.end());
    put32(static_cast<uint32_t>(bin.size()));
    put32(0x004E4942); // BIN
    out.insert(out.end(), bin.begin(), bin.end());
    return out;
}

} // namespace s2r
