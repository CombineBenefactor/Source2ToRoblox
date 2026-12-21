#pragma once
#include "roblox/Instance.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace s2r::rbx {

// Writes the children of `root` (a pseudo DataModel) as a binary place/model file (.rbxl / .rbxm).
std::vector<uint8_t> writeBinary(const Instance& root);
// Writes the children of `root` as an XML place/model file (.rbxlx / .rbxmx).
std::string writeXml(const Instance& root);

// Minimal binary model reader: extracts per-instance class, name and a few properties.
struct ReadInstance {
    std::string className;
    std::string name;
    int referent = -1;
    int parent = -1;
    std::string meshId;        // MeshPart MeshId / MeshContent URI
    std::string textureId;
    std::optional<Vector3f> initialSize;
    std::optional<Vector3f> size;
};

std::vector<ReadInstance> readBinaryModel(const std::vector<uint8_t>& bytes);

} // namespace s2r::rbx
