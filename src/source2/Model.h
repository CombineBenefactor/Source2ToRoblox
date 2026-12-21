#pragma once
#include "core/Math.h"
#include "source2/Resource.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace s2r {

class GameFileSystem;

struct V2f { float x = 0, y = 0; };
struct V3f { float x = 0, y = 0, z = 0; };
struct V4f { float x = 1, y = 1, z = 1, w = 1; };

inline Vec3 toVec3(const V3f& v) { return {v.x, v.y, v.z}; }

// One draw call of a render mesh with its own compact vertex arrays.
struct SubMesh {
    std::string material;          // e.g. "materials/foo/bar.vmat"
    Vec3 tint{1, 1, 1};            // draw call tint (linear)
    std::vector<V3f> positions;
    std::vector<V3f> normals;      // may be empty
    std::vector<V2f> uvs;          // may be empty
    std::vector<V4f> colors;       // may be empty (vertex colors 0..1)
    std::vector<uint32_t> indices; // triangle list
    size_t triangleCount() const { return indices.size() / 3; }
};

struct RenderMesh {
    std::string name;
    std::vector<SubMesh> subMeshes;
    Bounds bounds;
};

// Material parameters from a compiled .vmat_c.
struct Material {
    std::string name;
    std::string shader;
    std::map<std::string, std::string> textures;
    std::map<std::string, Vec4> vectors;
    std::map<std::string, double> floats;
    std::map<std::string, int64_t> ints;
    std::map<std::string, std::string> stringAttributes;
    std::map<std::string, int64_t> intAttributes;

    std::string colorTexture() const;
    std::string normalTexture() const;
    std::string surfaceProperty() const;
    Vec4 colorTint() const;
    bool translucent() const;
    bool alphaTest() const;
    bool additive() const;
    bool isToolMaterial() const;  // nodraw, clip, trigger, skybox ...
    bool isInvisible() const;     // tool material that is never rendered
    bool isSky() const;
    bool selfIllum() const;
    double opacity() const;
};

std::optional<Material> loadMaterial(const GameFileSystem& fs, const std::string& path);

// Decodes a render mesh (CRenderMesh KV3 + vertex/index buffers) inside `res`.
// `dataBlock`/`vbibBlock` select embedded mesh blocks (model MDAT/MBUF); nullptr uses DATA/VBIB.
RenderMesh decodeRenderMesh(const Resource& res, const KVValue& meshData, const ResourceBlock* vbibBlock);

struct ModelInfo {
    std::string name;
    std::string surfaceProperty;
    std::vector<RenderMesh> meshes; // LOD 0, default mesh group
    std::vector<std::vector<std::string>> materialGroups; // skins (group 0 = default)
    std::vector<std::string> skinNames;
    Bounds bounds;
    size_t triangleCount() const;
    // Returns the material remapped for a given skin.
    std::string remapMaterial(const std::string& material, int skin) const;
    int skinIndex(const std::string& skinName) const;
};

std::optional<ModelInfo> loadModel(const GameFileSystem& fs, const std::string& path);

} // namespace s2r
