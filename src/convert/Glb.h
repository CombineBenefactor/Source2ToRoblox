#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace s2r {

struct GlbMesh {
    std::string name;
    std::vector<float> positions; // xyz
    std::vector<float> normals;   // xyz (optional)
    std::vector<float> uvs;       // uv (optional)
    std::vector<uint32_t> indices;
};

// Writes a binary glTF 2.0 file with one node per mesh (no materials).
std::vector<uint8_t> writeGlb(const std::vector<GlbMesh>& meshes);

} // namespace s2r
