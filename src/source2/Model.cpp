#include "source2/Model.h"

#include "core/BinaryReader.h"
#include "core/Log.h"
#include "core/Util.h"
#include "source2/FileSystem.h"

#include <meshoptimizer.h>
#include <zstd.h>

#include <cmath>
#include <cstring>
#include <format>
#include <unordered_map>

namespace s2r {

// ============================================================================
// Material
// ============================================================================

std::string Material::colorTexture() const {
    static const char* keys[] = {"g_tColor", "g_tColor1", "g_tColorA", "g_tColor0", "g_tLayer1Color", "g_tBaseColor",
                                 "g_tColorB", "g_tColor2", "g_tSelfIllumMask"};
    for (auto* k : keys) {
        auto it = textures.find(k);
        if (it != textures.end() && !it->second.empty()) return it->second;
    }
    for (auto& [k, v] : textures)
        if (k.find("Color") != std::string::npos && !v.empty()) return v;
    return {};
}

std::string Material::normalTexture() const {
    static const char* keys[] = {"g_tNormal", "g_tNormal1", "g_tNormalA", "g_tNormalRoughness", "g_tLayer1NormalRoughness"};
    for (auto* k : keys) {
        auto it = textures.find(k);
        if (it != textures.end() && !it->second.empty()) return it->second;
    }
    return {};
}

std::string Material::surfaceProperty() const {
    auto it = stringAttributes.find("PhysicsSurfaceProperties");
    return it != stringAttributes.end() ? it->second : std::string();
}

Vec4 Material::colorTint() const {
    auto it = vectors.find("g_vColorTint");
    if (it != vectors.end()) return it->second;
    return {1, 1, 1, 1};
}

bool Material::translucent() const {
    auto it = ints.find("F_TRANSLUCENT");
    return (it != ints.end() && it->second != 0) || additive();
}

bool Material::alphaTest() const {
    auto it = ints.find("F_ALPHA_TEST");
    return it != ints.end() && it->second != 0;
}

bool Material::additive() const {
    auto it = ints.find("F_ADDITIVE_BLEND");
    return it != ints.end() && it->second != 0;
}

bool Material::selfIllum() const {
    auto it = ints.find("F_SELF_ILLUM");
    return it != ints.end() && it->second != 0;
}

double Material::opacity() const {
    auto it = floats.find("g_flOpacityScale");
    return it != floats.end() ? it->second : 1.0;
}

bool Material::isToolMaterial() const {
    std::string n = toLower(name);
    return n.find("materials/tools/") != std::string::npos || startsWith(toLower(shader), "tools_");
}

bool Material::isInvisible() const {
    std::string n = toLower(name);
    if (!isToolMaterial()) return false;
    // toolsblack is the only tool material meant to render.
    return n.find("toolsblack") == std::string::npos;
}

bool Material::isSky() const {
    std::string s = toLower(shader);
    return s.find("sky") != std::string::npos;
}

std::optional<Material> loadMaterial(const GameFileSystem& fs, const std::string& path) {
    auto bytes = fs.readResource(path);
    if (!bytes) return std::nullopt;
    try {
        Resource res(std::move(*bytes));
        const KVValue& d = res.data();
        Material m;
        m.name = d.getString("m_materialName", path);
        m.shader = d.getString("m_shaderName");
        for (auto& p : d["m_textureParams"].items()) m.textures[p.getString("m_name")] = p.getString("m_pValue");
        for (auto& p : d["m_vectorParams"].items()) m.vectors[p.getString("m_name")] = p["m_value"].toVec4({1, 1, 1, 1});
        for (auto& p : d["m_floatParams"].items()) m.floats[p.getString("m_name")] = p.getDouble("m_flValue");
        for (auto& p : d["m_intParams"].items()) m.ints[p.getString("m_name")] = p.getInt("m_nValue");
        for (auto& p : d["m_stringAttributes"].items()) m.stringAttributes[p.getString("m_name")] = p.getString("m_value");
        for (auto& p : d["m_intAttributes"].items()) m.intAttributes[p.getString("m_name")] = p.getInt("m_nValue");
        return m;
    } catch (const std::exception& e) {
        logWarn("Material {}: {}", path, e.what());
        return std::nullopt;
    }
}

// ============================================================================
// Vertex / index buffers
// ============================================================================

namespace {

enum Dxgi : uint32_t {
    R32G32B32A32_FLOAT = 2, R32G32B32_FLOAT = 6, R16G16B16A16_FLOAT = 10, R16G16B16A16_UNORM = 11,
    R16G16B16A16_SNORM = 13, R32G32_FLOAT = 16, R8G8B8A8_UNORM = 28, R8G8B8A8_SNORM = 31, R16G16_FLOAT = 34,
    R16G16_UNORM = 35, R16G16_SNORM = 37, R32_FLOAT = 41, R32_UINT = 42, R8G8_UNORM = 49,
};

struct InputField {
    std::string semantic;
    int semanticIndex = 0;
    uint32_t format = 0;
    uint32_t offset = 0;
};

struct BufferData {
    uint32_t count = 0;
    uint32_t stride = 0;
    std::vector<InputField> fields;
    std::vector<uint8_t> data;
};

float half(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    if (exp == 0) return (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mant), -24);
    if (exp == 31) return sign ? -INFINITY : INFINITY;
    return (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mant | 0x400), static_cast<int>(exp) - 25);
}

std::vector<uint8_t> decompressBuffer(std::span<const uint8_t> src, uint32_t count, uint32_t stride, bool isVertex,
                                      bool zstd, bool meshopt) {
    size_t expected = static_cast<size_t>(count) * stride;
    std::vector<uint8_t> tmp;
    if (zstd) {
        tmp.resize(expected);
        size_t r = src.empty() ? 0 : ZSTD_decompress(tmp.data(), tmp.size(), src.data(), src.size());
        if (ZSTD_isError(r)) throw ParseError("mesh buffer ZSTD decompression failed");
        tmp.resize(r);
        src = tmp;
    }
    if (!meshopt) {
        if (src.size() < expected) throw ParseError("mesh buffer too small");
        return std::vector<uint8_t>(src.begin(), src.begin() + static_cast<ptrdiff_t>(expected));
    }
    std::vector<uint8_t> out(expected);
    int rc = isVertex ? meshopt_decodeVertexBuffer(out.data(), count, stride, src.data(), src.size())
                      : meshopt_decodeIndexBuffer(out.data(), count, stride, src.data(), src.size());
    if (rc != 0) throw ParseError(std::format("meshopt {} buffer decode failed ({})", isVertex ? "vertex" : "index", rc));
    return out;
}

// Binary VBIB / MBUF block.
void readBinaryVBIB(const Resource& res, const ResourceBlock& block, std::vector<BufferData>& vbs, std::vector<BufferData>& ibs) {
    BinaryReader r(res.bytes());
    size_t base = block.offset;
    r.seek(base);
    uint32_t vbOffset = r.u32();
    uint32_t vbCount = r.u32();
    uint32_t ibOffset = r.u32();
    uint32_t ibCount = r.u32();
    auto readBuffers = [&](size_t start, uint32_t n, bool isVertex, std::vector<BufferData>& out) {
        for (uint32_t i = 0; i < n; ++i) {
            r.seek(start + i * 24);
            BufferData b;
            b.count = r.u32();
            int32_t sizeField = r.i32();
            b.stride = static_cast<uint32_t>(sizeField) & 0x3FFFFFF;
            bool meshopt = (sizeField & 0x4000000) == 0;
            bool zstd = (sizeField & 0x8000000) != 0;
            size_t refA = r.position();
            uint32_t attrOffset = r.u32();
            uint32_t attrCount = r.u32();
            size_t refB = r.position();
            uint32_t dataOffset = r.u32();
            int32_t totalSize = r.i32();
            for (uint32_t a = 0; a < attrCount; ++a) {
                r.seek(refA + attrOffset + a * 56);
                InputField f;
                f.semantic = toLower(r.fixedString(32));
                f.semanticIndex = r.i32();
                f.format = r.u32();
                f.offset = r.u32();
                b.fields.push_back(std::move(f));
            }
            r.seek(refB + dataOffset);
            auto raw = r.bytes(static_cast<size_t>(totalSize));
            size_t expected = static_cast<size_t>(b.count) * b.stride;
            if (expected > static_cast<size_t>(totalSize)) b.data = decompressBuffer(raw, b.count, b.stride, isVertex, zstd, meshopt);
            else b.data.assign(raw.begin(), raw.begin() + static_cast<ptrdiff_t>(expected));
            out.push_back(std::move(b));
        }
    };
    readBuffers(base + vbOffset, vbCount, true, vbs);
    readBuffers(base + 8 + ibOffset, ibCount, false, ibs);
}

// KV3 described buffers (m_vertexBuffers / m_indexBuffers with m_pData or block indices).
BufferData readKVBuffer(const Resource& res, const KVValue& kv, bool isVertex) {
    BufferData b;
    b.count = static_cast<uint32_t>(kv.getInt("m_nElementCount"));
    b.stride = static_cast<uint32_t>(kv.getInt("m_nElementSizeInBytes"));
    for (auto& f : kv["m_inputLayoutFields"].items()) {
        InputField fld;
        const KVValue& sem = f["m_pSemanticName"];
        if (sem.isString()) fld.semantic = toLower(sem.str());
        else {
            auto bytes = sem.toBytes();
            std::string s(bytes.begin(), bytes.end());
            s = s.c_str();
            fld.semantic = toLower(s);
        }
        fld.semanticIndex = static_cast<int>(f.getInt("m_nSemanticIndex"));
        fld.format = static_cast<uint32_t>(f.getInt("m_Format"));
        fld.offset = static_cast<uint32_t>(f.getInt("m_nOffset"));
        b.fields.push_back(std::move(fld));
    }
    size_t expected = static_cast<size_t>(b.count) * b.stride;
    if (const KVValue* data = kv.find("m_pData")) {
        auto bytes = data->toBytes();
        if (bytes.size() == expected) b.data = std::move(bytes);
        else b.data = decompressBuffer(bytes, b.count, b.stride, isVertex, false, true);
    } else {
        int64_t blockIndex = kv.getInt("m_nBlockIndex", -1);
        const ResourceBlock* blk = blockIndex >= 0 ? res.blockAt(static_cast<size_t>(blockIndex)) : nullptr;
        if (!blk) throw ParseError("mesh buffer block missing");
        bool meshopt = kv.getInt("m_bMeshoptCompressed") == 1;
        bool zstd = kv.getInt("m_bCompressedZSTD") == 1;
        auto span = res.blockData(*blk);
        if (meshopt || zstd) b.data = decompressBuffer(span, b.count, b.stride, isVertex, zstd, meshopt);
        else b.data.assign(span.begin(), span.end());
    }
    return b;
}

V3f decompressNormalV1(float x, float y) {
    x -= 128.0f;
    y -= 128.0f;
    float zSignBit = x < 0 ? 1.0f : 0.0f, tSignBit = y < 0 ? 1.0f : 0.0f;
    float zSign = -((2 * zSignBit) - 1), tSign = -((2 * tSignBit) - 1);
    x = (x * zSign) - zSignBit;
    y = (y * tSign) - tSignBit;
    x -= 64;
    y -= 64;
    float xSignBit = x < 0 ? 1.0f : 0.0f, ySignBit = y < 0 ? 1.0f : 0.0f;
    float xSign = -((2 * xSignBit) - 1), ySign = -((2 * ySignBit) - 1);
    x = ((x * xSign) - xSignBit) / 63.0f;
    y = ((y * ySign) - ySignBit) / 63.0f;
    float z = 1.0f - x - y;
    float oolen = 1.0f / std::sqrt(x * x + y * y + z * z);
    return {x * oolen * xSign, y * oolen * ySign, z * oolen * zSign};
}

V3f decompressNormalV2(uint32_t packed) {
    float xb = static_cast<float>((packed >> 12) & 0x3ff), yb = static_cast<float>((packed >> 22) & 0x3ff);
    float x = (xb / 1023.0f) * 2.0f - 1.0f, y = (yb / 1023.0f) * 2.0f - 1.0f;
    float z = 1.0f - std::abs(x) - std::abs(y);
    float comp = std::clamp(-z, 0.0f, 1.0f);
    x += x >= 0 ? -comp : comp;
    y += y >= 0 ? -comp : comp;
    float len = std::sqrt(x * x + y * y + z * z);
    if (len > 0) { x /= len; y /= len; z /= len; }
    return {x, y, z};
}

// Reads vertex attributes from all vertex streams bound by a draw call (attributes can be split across buffers,
// e.g. positions in one stream and texture coordinates in another).
struct VertexStream {
    const BufferData* buffer = nullptr;
    int64_t offset = 0; // vertex offset of this binding (bind offset / stride)
};

struct VertexReader {
    std::vector<VertexStream> streams;
    const InputField* pos = nullptr;
    const InputField* nrm = nullptr;
    const InputField* uv = nullptr;
    const InputField* col = nullptr;
    std::unordered_map<const InputField*, size_t> streamOf;

    explicit VertexReader(std::vector<VertexStream> s) : streams(std::move(s)) {
        auto take = [&](const InputField*& slot, const InputField& f, size_t si) {
            if (!slot) {
                slot = &f;
                streamOf[&f] = si;
            }
        };
        for (size_t si = 0; si < streams.size(); ++si)
            for (auto& f : streams[si].buffer->fields) {
                if (f.semantic == "position") take(pos, f, si);
                else if (f.semantic == "normal") take(nrm, f, si);
                else if (f.semantic == "texcoord" && f.semanticIndex == 0) take(uv, f, si);
                else if (f.semantic == "color" && f.semanticIndex == 0) take(col, f, si);
            }
        if (!uv)
            for (size_t si = 0; si < streams.size() && !uv; ++si)
                for (auto& f : streams[si].buffer->fields)
                    if (f.semantic == "texcoord") {
                        take(uv, f, si);
                        break;
                    }
    }

    const uint8_t* at(uint32_t v, const InputField& f) const {
        const VertexStream& st = streams[streamOf.at(&f)];
        int64_t vi = static_cast<int64_t>(v) + st.offset;
        if (vi < 0 || vi >= static_cast<int64_t>(st.buffer->count)) throw ParseError("vertex index out of range");
        size_t off = static_cast<size_t>(vi) * st.buffer->stride + f.offset;
        if (off + 4 > st.buffer->data.size()) throw ParseError("vertex index out of range");
        return st.buffer->data.data() + off;
    }

    V3f position(uint32_t v) const {
        const uint8_t* p = at(v, *pos);
        V3f o;
        if (pos->format == R16G16B16A16_FLOAT) {
            uint16_t h[3];
            std::memcpy(h, p, 6);
            o = {half(h[0]), half(h[1]), half(h[2])};
        } else {
            std::memcpy(&o, p, 12);
        }
        return o;
    }

    V3f normal(uint32_t v) const {
        const uint8_t* p = at(v, *nrm);
        switch (nrm->format) {
        case R32G32B32_FLOAT:
        case R32G32B32A32_FLOAT: { V3f o; std::memcpy(&o, p, 12); return o; }
        case R32_UINT: { uint32_t u; std::memcpy(&u, p, 4); return decompressNormalV2(u); }
        case R8G8B8A8_UNORM: return decompressNormalV1(p[0], p[1]);
        case R16G16B16A16_FLOAT: { uint16_t h[3]; std::memcpy(h, p, 6); return {half(h[0]), half(h[1]), half(h[2])}; }
        default: return {0, 0, 1};
        }
    }

    V2f texcoord(uint32_t v) const {
        const uint8_t* p = at(v, *uv);
        switch (uv->format) {
        case R32G32_FLOAT:
        case R32G32B32_FLOAT:
        case R32G32B32A32_FLOAT: { V2f o; std::memcpy(&o, p, 8); return o; }
        case R16G16_FLOAT:
        case R16G16B16A16_FLOAT: { uint16_t h[2]; std::memcpy(h, p, 4); return {half(h[0]), half(h[1])}; }
        case R16G16_UNORM: { uint16_t h[2]; std::memcpy(h, p, 4); return {h[0] / 65535.0f, h[1] / 65535.0f}; }
        case R16G16_SNORM: { int16_t h[2]; std::memcpy(h, p, 4); return {h[0] / 32767.0f, h[1] / 32767.0f}; }
        case R32_FLOAT: { float f; std::memcpy(&f, p, 4); return {f, 0}; }
        default: return {};
        }
    }

    V4f color(uint32_t v) const {
        const uint8_t* p = at(v, *col);
        switch (col->format) {
        case R8G8B8A8_UNORM: return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f};
        case R32G32B32A32_FLOAT: { V4f o; std::memcpy(&o, p, 16); return o; }
        case R16G16B16A16_FLOAT: { uint16_t h[4]; std::memcpy(h, p, 8); return {half(h[0]), half(h[1]), half(h[2]), half(h[3])}; }
        default: return {};
        }
    }
};

uint32_t readIndex(const BufferData& ib, size_t i) {
    if (ib.stride == 2) {
        if (i * 2 + 2 > ib.data.size()) throw ParseError("index out of range");
        uint16_t v;
        std::memcpy(&v, ib.data.data() + i * 2, 2);
        return v;
    }
    if (i * 4 + 4 > ib.data.size()) throw ParseError("index out of range");
    uint32_t v;
    std::memcpy(&v, ib.data.data() + i * 4, 4);
    return v;
}

} // namespace

RenderMesh decodeRenderMesh(const Resource& res, const KVValue& meshData, const ResourceBlock* vbibBlock) {
    RenderMesh mesh;
    std::vector<BufferData> vbs, ibs;
    if (vbibBlock) {
        readBinaryVBIB(res, *vbibBlock, vbs, ibs);
    } else if (meshData.contains("m_vertexBuffers") && meshData["m_vertexBuffers"].size() > 0) {
        for (auto& v : meshData["m_vertexBuffers"].items()) vbs.push_back(readKVBuffer(res, v, true));
        for (auto& v : meshData["m_indexBuffers"].items()) ibs.push_back(readKVBuffer(res, v, false));
    } else if (auto* vbib = res.findBlock(fourcc("VBIB"))) {
        readBinaryVBIB(res, *vbib, vbs, ibs);
    }

    for (auto& so : meshData["m_sceneObjects"].items()) {
        for (auto& dc : so["m_drawCalls"].items()) {
            std::string prim = dc.getString("m_nPrimitiveType", "RENDER_PRIM_TRIANGLES");
            if (prim != "RENDER_PRIM_TRIANGLES" && prim != "5") continue;
            SubMesh sm;
            sm.material = dc.getString("m_material");
            if (sm.material.empty()) sm.material = dc.getString("m_pMaterial");
            Vec3 tint = dc["m_vTintColor"].toVec3({1, 1, 1});
            if (tint.x == 0 && tint.y == 0 && tint.z == 0) tint = {1, 1, 1};
            sm.tint = tint;

            size_t ibIndex = static_cast<size_t>(dc["m_indexBuffer"].getInt("m_hBuffer"));
            if (ibIndex >= ibs.size()) continue;
            const BufferData& ib = ibs[ibIndex];
            std::vector<VertexStream> streams;
            bool badStream = false;
            for (auto& binding : dc["m_vertexBuffers"].items()) {
                size_t vbIndex = static_cast<size_t>(binding.getInt("m_hBuffer"));
                if (vbIndex >= vbs.size()) {
                    badStream = true;
                    break;
                }
                const BufferData& vb = vbs[vbIndex];
                size_t bind = static_cast<size_t>(binding.getInt("m_nBindOffsetBytes"));
                streams.push_back({&vb, vb.stride ? static_cast<int64_t>(bind / vb.stride) : 0});
            }
            if (badStream || streams.empty()) continue;
            VertexReader reader(std::move(streams));
            if (!reader.pos) continue;

            int64_t baseVertex = dc.getInt("m_nBaseVertex");
            size_t startIndex = static_cast<size_t>(dc.getInt("m_nStartIndex"));
            size_t indexCount = static_cast<size_t>(dc.getInt("m_nIndexCount"));
            size_t ibBind = static_cast<size_t>(dc["m_indexBuffer"].getInt("m_nBindOffsetBytes"));
            if (ib.stride) startIndex += ibBind / ib.stride;
            const int64_t posCount = static_cast<int64_t>(reader.streams[reader.streamOf.at(reader.pos)].buffer->count) -
                                     reader.streams[reader.streamOf.at(reader.pos)].offset;

            std::unordered_map<uint32_t, uint32_t> remap;
            remap.reserve(indexCount);
            sm.indices.reserve(indexCount);
            for (size_t i = 0; i < indexCount; ++i) {
                int64_t vi64 = static_cast<int64_t>(readIndex(ib, startIndex + i)) + baseVertex;
                if (vi64 < 0 || vi64 >= posCount) throw ParseError("vertex index outside buffer");
                uint32_t vi = static_cast<uint32_t>(vi64);
                auto [it, inserted] = remap.try_emplace(vi, static_cast<uint32_t>(sm.positions.size()));
                if (inserted) {
                    V3f p = reader.position(vi);
                    sm.positions.push_back(p);
                    mesh.bounds.add(toVec3(p));
                    if (reader.nrm) sm.normals.push_back(reader.normal(vi));
                    if (reader.uv) sm.uvs.push_back(reader.texcoord(vi));
                    if (reader.col) sm.colors.push_back(reader.color(vi));
                }
                sm.indices.push_back(it->second);
            }
            sm.indices.resize(sm.indices.size() / 3 * 3);
            if (!sm.indices.empty()) mesh.subMeshes.push_back(std::move(sm));
        }
    }
    return mesh;
}

// ============================================================================
// Model
// ============================================================================

size_t ModelInfo::triangleCount() const {
    size_t n = 0;
    for (auto& m : meshes)
        for (auto& s : m.subMeshes) n += s.triangleCount();
    return n;
}

int ModelInfo::skinIndex(const std::string& skinName) const {
    if (skinName.empty() || skinName == "default") return 0;
    if (auto n = parseInt(skinName)) return static_cast<int>(*n);
    for (size_t i = 0; i < skinNames.size(); ++i)
        if (iequals(skinNames[i], skinName)) return static_cast<int>(i);
    return 0;
}

std::string ModelInfo::remapMaterial(const std::string& material, int skin) const {
    if (skin <= 0 || materialGroups.empty() || static_cast<size_t>(skin) >= materialGroups.size()) return material;
    const auto& base = materialGroups[0];
    const auto& target = materialGroups[static_cast<size_t>(skin)];
    for (size_t i = 0; i < base.size() && i < target.size(); ++i)
        if (iequals(normalizeResourcePath(base[i]), normalizeResourcePath(material))) return target[i];
    return material;
}

std::optional<ModelInfo> loadModel(const GameFileSystem& fs, const std::string& path) {
    auto bytes = fs.readResource(path);
    if (!bytes) {
        logWarn("Model not found: {}", path);
        return std::nullopt;
    }
    try {
        Resource res(std::move(*bytes));
        const KVValue& d = res.data();
        ModelInfo info;
        info.name = d.getString("m_name", path);
        info.surfaceProperty = d["m_modelInfo"].getString("m_sSurfaceProperty");

        for (auto& g : d["m_materialGroups"].items()) {
            info.skinNames.push_back(g.getString("m_name"));
            info.materialGroups.push_back(g["m_materials"].toStrings());
        }

        auto lodMasks = d["m_refLODGroupMasks"].toNumbers();
        auto groupMasks = d["m_refMeshGroupMasks"].toNumbers();
        uint64_t defaultGroupMask = d["m_nDefaultMeshGroupMask"].asUInt(~0ull);
        auto includeMesh = [&](size_t meshIndex) {
            if (meshIndex < lodMasks.size()) {
                uint64_t lod = static_cast<uint64_t>(static_cast<int64_t>(lodMasks[meshIndex]));
                if ((lod & 1) == 0) return false;
            }
            if (meshIndex < groupMasks.size()) {
                uint64_t gm = static_cast<uint64_t>(static_cast<int64_t>(groupMasks[meshIndex]));
                if (defaultGroupMask != 0 && (gm & defaultGroupMask) == 0) return false;
            }
            return true;
        };

        // Embedded meshes (CTRL block)
        if (auto* ctrlBlock = res.findBlock(fourcc("CTRL"))) {
            KVValue ctrl = res.parseBlockKV3(*ctrlBlock);
            for (auto& em : ctrl["embedded_meshes"].items()) {
                try {
                    if (em.contains("vbib_block")) {
                        size_t meshIndex = static_cast<size_t>(em.getInt("mesh_index"));
                        if (!includeMesh(meshIndex)) continue;
                        auto* dataBlock = res.blockAt(static_cast<size_t>(em.getInt("data_block")));
                        auto* vbibBlock = res.blockAt(static_cast<size_t>(em.getInt("vbib_block")));
                        if (!dataBlock) continue;
                        KVValue meshData = res.parseBlockKV3(*dataBlock);
                        RenderMesh rm = decodeRenderMesh(res, meshData, vbibBlock);
                        rm.name = em.getString("name");
                        info.bounds.add(rm.bounds.min);
                        info.bounds.add(rm.bounds.max);
                        info.meshes.push_back(std::move(rm));
                    } else {
                        size_t meshIndex = static_cast<size_t>(em.getInt("m_nMeshIndex"));
                        if (!includeMesh(meshIndex)) continue;
                        auto* dataBlock = res.blockAt(static_cast<size_t>(em.getInt("m_nDataBlock")));
                        if (!dataBlock) continue;
                        KVValue meshData = res.parseBlockKV3(*dataBlock);
                        // Buffers are described on the embedded mesh entry itself.
                        KVValue merged = meshData;
                        merged.set("m_vertexBuffers", em["m_vertexBuffers"]);
                        merged.set("m_indexBuffers", em["m_indexBuffers"]);
                        RenderMesh rm = decodeRenderMesh(res, merged, nullptr);
                        rm.name = em.getString("m_Name");
                        info.bounds.add(rm.bounds.min);
                        info.bounds.add(rm.bounds.max);
                        info.meshes.push_back(std::move(rm));
                    }
                } catch (const std::exception& e) {
                    logWarn("Model {}: embedded mesh failed: {}", path, e.what());
                }
            }
        }

        // Referenced meshes
        auto refMeshes = d["m_refMeshes"].toStrings();
        for (size_t i = 0; i < refMeshes.size(); ++i) {
            if (refMeshes[i].empty() || !includeMesh(i)) continue;
            auto meshBytes = fs.readResource(refMeshes[i]);
            if (!meshBytes) {
                logWarn("Mesh not found: {}", refMeshes[i]);
                continue;
            }
            try {
                Resource meshRes(std::move(*meshBytes));
                RenderMesh rm = decodeRenderMesh(meshRes, meshRes.data(), nullptr);
                rm.name = refMeshes[i];
                info.bounds.add(rm.bounds.min);
                info.bounds.add(rm.bounds.max);
                info.meshes.push_back(std::move(rm));
            } catch (const std::exception& e) {
                logWarn("Mesh {}: {}", refMeshes[i], e.what());
            }
        }
        return info;
    } catch (const std::exception& e) {
        logWarn("Model {}: {}", path, e.what());
        return std::nullopt;
    }
}

} // namespace s2r
