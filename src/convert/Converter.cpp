#include "convert/ConverterInternal.h"
#include "convert/CloudFinalize.h"

#include "core/Log.h"
#include "core/Util.h"
#include "roblox/PlaceFile.h"
#include "source2/Resource.h"
#include "source2/Texture.h"

#include "EmbeddedRuntime.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <random>
#include <format>
#include <regex>
#include <set>
#include <tuple>

#define STBI_NO_STDIO
#include <stb_image.h>

namespace s2r {

using namespace rbx;
using json = nlohmann::json;

namespace {

AssetCache& uploadCache() {
    static AssetCache cache(dataDirectory() / L"upload_cache.json");
    return cache;
}

std::string assetUrl(const std::string& id) { return "rbxassetid://" + id; }

uint32_t robloxMaterialFor(const std::string& surfaceProp, const std::string& path) {
    using namespace rbx::enums;
    std::string s = toLower(surfaceProp) + " " + toLower(path);
    struct Rule { const char* key; uint32_t mat; };
    static const Rule rules[] = {
        {"glass", Glass},       {"window", Glass},        {"metalgrate", DiamondPlate}, {"grate", DiamondPlate},
        {"chainlink", Metal},   {"rust", CorrodedMetal},  {"metal", Metal},              {"steel", Metal},
        {"iron", Metal},        {"tin", Metal},           {"woodplank", WoodPlanks},     {"wood_plank", WoodPlanks},
        {"plank", WoodPlanks},  {"wood", Wood},           {"brick", Brick},              {"concrete", Concrete},
        {"cement", Concrete},   {"asphalt", Asphalt},     {"pavement", Pavement},        {"cobble", Cobblestone},
        {"gravel", Pebble},     {"pebble", Pebble},       {"rock", Rock},                {"stone", Slate},
        {"marble", Marble},     {"granite", Granite},     {"tile", Marble},              {"ceramic", Marble},
        {"sand", Sand},         {"dirt", Ground},         {"soil", Ground},              {"mud", Mud},
        {"grass", Grass},       {"foliage", LeafyGrass},  {"leaf", LeafyGrass},          {"snow", Snow},
        {"ice", Ice},           {"carpet", Fabric},       {"cloth", Fabric},             {"fabric", Fabric},
        {"rubber", Plastic},    {"plastic", Plastic},     {"plaster", SmoothPlastic},    {"drywall", SmoothPlastic},
        {"paper", SmoothPlastic}, {"cardboard", SmoothPlastic},
    };
    for (auto& r : rules)
        if (s.find(r.key) != std::string::npos) return r.mat;
    return Plastic;
}

Mat3 inverse(const Mat3& m) {
    double det = m.determinant();
    Mat3 r;
    if (std::abs(det) < 1e-12) return r;
    double inv = 1.0 / det;
    const auto& a = m.m;
    r.m[0][0] = (a[1][1] * a[2][2] - a[1][2] * a[2][1]) * inv;
    r.m[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) * inv;
    r.m[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) * inv;
    r.m[1][0] = (a[1][2] * a[2][0] - a[1][0] * a[2][2]) * inv;
    r.m[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) * inv;
    r.m[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) * inv;
    r.m[2][0] = (a[1][0] * a[2][1] - a[1][1] * a[2][0]) * inv;
    r.m[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) * inv;
    r.m[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) * inv;
    return r;
}

uint64_t morton(const Vec3& p) {
    auto spread = [](uint64_t v) {
        v &= 0x1FFFFF;
        v = (v | v << 32) & 0x1F00000000FFFFull;
        v = (v | v << 16) & 0x1F0000FF0000FFull;
        v = (v | v << 8) & 0x100F00F00F00F00Full;
        v = (v | v << 4) & 0x10C30C30C30C30C3ull;
        v = (v | v << 2) & 0x1249249249249249ull;
        return v;
    };
    auto q = [](double x) { return static_cast<uint64_t>(std::clamp((x + 16384.0) * 32.0, 0.0, 2097151.0)); };
    return spread(q(p.x)) | (spread(q(p.y)) << 1) | (spread(q(p.z)) << 2);
}

// Roblox reduces meshes above 10,000 triangles, so larger meshes are split into several MeshParts.
constexpr size_t kMaxMeshTriangles = 10000;

// Version 2: meshes are pre-rotated for Roblox's glTF import (version 1 uploads came in turned around).
const std::string kMeshCachePrefix = "mesh2:";

bool isWorldModel(const std::string& path) { return startsWith(path, "maps/"); }


// Materials from model folders ("materials/models/...", "models/...") belong to props. Compiled maps bake static props
// into the world-node models next to the world geometry (Alyx merges per material, CS2 into "agg_merge" models), so
// this is how their draw calls are told apart: those become MeshParts like other props, the rest Parts.
// CS2 merges both props and world surfaces into "agg_merge" models. They stay MeshParts as a whole (as before): as
// Parts, two thirds of Mirage's walls would get textures turned against the source (a Texture cannot rotate).
bool isMergedModel(const std::string& path) { return path.find("_agg_merge_") != std::string::npos; }

bool isModelMaterial(const std::string& matPath) {
    std::string m = toLower(matPath);
    return startsWith(m, "models/") || m.find("/models/") != std::string::npos;
}

bool isPropEntity(const std::string& cls) {
    if (cls == "prop_handpose" || cls == "prop_hlvr_holoprojector") return false;
    return startsWith(cls, "prop_") || cls == "npc_furniture" || startsWith(cls, "item_");
}

bool isBrushEntity(const std::string& cls) {
    if (!startsWith(cls, "func_")) return false;
    static const char* skip[] = {"func_clip", "func_nav", "func_occluder", "func_areaportal", "func_ladder", "func_vehicleclip",
                                 "func_playerclip", "func_npcclip", "func_monitor", "func_lod", "func_buyzone", "func_bomb_target"};
    for (auto* s : skip)
        if (startsWith(cls, s)) return false;
    return true;
}

std::vector<uint8_t> gunzipIfNeeded(std::vector<uint8_t> data) {
    if (data.size() < 18 || data[0] != 0x1F || data[1] != 0x8B) return data;
    size_t pos = 10;
    uint8_t flags = data[3];
    if (flags & 4) pos += 2 + (data[pos] | (data[pos + 1] << 8));
    if (flags & 8)
        while (pos < data.size() && data[pos++]) {}
    if (flags & 16)
        while (pos < data.size() && data[pos++]) {}
    if (flags & 2) pos += 2;
    if (pos >= data.size()) return data;
    int outLen = 0;
    char* out = stbi_zlib_decode_noheader_malloc(reinterpret_cast<const char*>(data.data() + pos), static_cast<int>(data.size() - pos - 8), &outLen);
    if (!out) return data;
    std::vector<uint8_t> result(reinterpret_cast<uint8_t*>(out), reinterpret_cast<uint8_t*>(out) + outLen);
    free(out);
    return result;
}

// Parses MeshParts out of a downloaded model (binary or XML).
std::vector<ReadInstance> readModelMeshParts(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> data = gunzipIfNeeded(raw);
    std::vector<ReadInstance> out;
    if (data.size() > 8 && std::memcmp(data.data(), "<roblox!", 8) == 0) {
        for (auto& r : readBinaryModel(data))
            if (r.className == "MeshPart") out.push_back(std::move(r));
        return out;
    }
    std::string text(data.begin(), data.end());
    static const std::regex itemRe(R"(<Item\s+class="MeshPart")");
    static const std::regex nameRe(R"(<string\s+name="Name">([^<]*)</string>)");
    static const std::regex idRe(R"((rbxassetid://\d+|https?://[^<\s"]*?id=\d+))");
    static const std::regex sizeRe(
        R"(<Vector3\s+name="InitialSize">\s*<X>([^<]+)</X>\s*<Y>([^<]+)</Y>\s*<Z>([^<]+)</Z>)");
    std::vector<size_t> starts;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), itemRe); it != std::sregex_iterator(); ++it)
        starts.push_back(static_cast<size_t>(it->position()));
    for (size_t i = 0; i < starts.size(); ++i) {
        size_t end = i + 1 < starts.size() ? starts[i + 1] : text.size();
        std::string seg = text.substr(starts[i], end - starts[i]);
        ReadInstance r;
        r.className = "MeshPart";
        std::smatch m;
        if (std::regex_search(seg, m, nameRe)) r.name = m[1].str();
        auto meshPos = seg.find("name=\"MeshId\"");
        if (meshPos == std::string::npos) meshPos = seg.find("name=\"MeshContent\"");
        if (meshPos != std::string::npos) {
            std::string tail = seg.substr(meshPos, 400);
            if (std::regex_search(tail, m, idRe)) r.meshId = m[1].str();
        }
        if (std::regex_search(seg, m, sizeRe))
            r.initialSize = Vector3f{static_cast<float>(std::stod(m[1].str())), static_cast<float>(std::stod(m[2].str())),
                                     static_cast<float>(std::stod(m[3].str()))};
        out.push_back(std::move(r));
    }
    return out;
}

// Channel layout of a packed AO / roughness / metalness mask, recognised from a texture slot name ("g_tORM",
// "g_tRoughnessMetalnessAO") or a texture file name ("rock_orm_png_1a2b3c.vtex"). Mirrors the usual conventions:
// ORM / ARM = R occlusion, G roughness, B metalness; RMA = R roughness, G metalness, B occlusion; MRA = R metalness,
// G roughness, B occlusion.
struct PackedLayout {
    int ao = -1, rough = -1, metal = -1;
    const char* name = "";
};

std::optional<PackedLayout> packedLayoutFromName(std::string name) {
    name = toLower(name);
    if (startsWith(name, "g_t")) name = name.substr(3);
    name = fileNameOf(name);
    if (endsWith(name, ".vtex")) name = name.substr(0, name.size() - 5);
    for (auto& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
    static const struct {
        const char* token;
        PackedLayout layout;
    } kTokens[] = {
        {"orm", {0, 1, 2, "orm"}},
        {"arm", {0, 1, 2, "orm"}},
        {"aorm", {0, 1, 2, "orm"}},
        {"occlusionroughnessmetallic", {0, 1, 2, "orm"}},
        {"occlusionroughnessmetalness", {0, 1, 2, "orm"}},
        {"aoroughnessmetallic", {0, 1, 2, "orm"}},
        {"aoroughnessmetalness", {0, 1, 2, "orm"}},
        {"rma", {2, 0, 1, "rma"}},
        {"rmao", {2, 0, 1, "rma"}},
        {"roughnessmetalnessao", {2, 0, 1, "rma"}},
        {"roughnessmetallicao", {2, 0, 1, "rma"}},
        {"mra", {2, 1, 0, "mra"}},
        {"mrao", {2, 1, 0, "mra"}},
        {"metalnessroughnessao", {2, 1, 0, "mra"}},
        {"metallicroughnessao", {2, 1, 0, "mra"}},
    };
    for (auto& tok : split(name, '_'))
        for (auto& t : kTokens)
            if (tok == t.token) return t.layout;
    return std::nullopt;
}

// Roblox does not allow MaterialVariants on Glass; the part and its variant must share the base material.
uint32_t variantBaseMaterial(const MatInfo& mi) { return mi.baseMaterial == rbx::enums::Glass ? rbx::enums::SmoothPlastic : mi.baseMaterial; }

bool isDefaultTexture(const std::string& path) { return startsWith(toLower(path), "materials/default/"); }

// Sorts materials that are not ordinary opaque surfaces: effect cards and sky domes are dropped, decals and
// alpha-tested / translucent surfaces stay meshes so their UVs and alpha survive.
void classifyMaterial(const Material& mat, const std::string& path, MatInfo& mi) {
    std::string shader = toLower(mat.shader);
    std::string lp = toLower(path);
    auto flag = [&](const char* name) {
        auto it = mat.ints.find(name);
        return it != mat.ints.end() && it->second != 0;
    };
    if (lp.find("skydome") != std::string::npos || lp.find("sky_dome") != std::string::npos || lp.find("skysphere") != std::string::npos)
        mi.sky = true;
    mi.effect = mi.additive || shader.find("effects") != std::string::npos || shader.find("particle") != std::string::npos ||
                shader.find("sprite") != std::string::npos || startsWith(lp, "materials/effects/") || startsWith(lp, "materials/particle/");
    mi.overlay = flag("F_OVERLAY") || flag("F_DECAL_TEXTURE") || shader.find("overlay") != std::string::npos ||
                 shader.find("decal") != std::string::npos || lp.find("/decals/") != std::string::npos || startsWith(lp, "materials/decals/");
    mi.meshOnly = mi.overlay || mi.alphaTest || mi.translucent;
}

// Source 2 draws overlays/decals alpha-blended over the surface underneath (their texture alpha is the mask).

// Finds where a material keeps roughness and metalness: an explicit ORM-style mask, dedicated roughness /
// metalness textures, roughness packed into the normal map, or (Half-Life: Alyx) metalness in the color alpha.
void detectPbrSources(const Material& mat, MatInfo& mi) {
    for (auto& [slot, rawPath] : mat.textures) {
        std::string path = normalizeResourcePath(rawPath);
        if (path.empty() || isDefaultTexture(path)) continue;
        auto layout = packedLayoutFromName(slot);
        if (!layout) layout = packedLayoutFromName(path);
        if (!layout) continue;
        mi.roughTex = mi.metalTex = path;
        mi.roughChannel = layout->rough;
        mi.metalChannel = layout->metal;
        mi.pbrSource = layout->name;
        return;
    }
    mi.pbrSource = "native";
    auto slotTexture = [&](std::initializer_list<const char*> names) -> std::string {
        for (const char* n : names) {
            auto it = mat.textures.find(n);
            if (it != mat.textures.end() && !it->second.empty() && !isDefaultTexture(it->second)) return normalizeResourcePath(it->second);
        }
        return {};
    };
    if (auto t = slotTexture({"g_tRoughness", "g_tRoughness1", "g_tLayer1Roughness"}); !t.empty()) {
        mi.roughTex = t;
        mi.roughChannel = 5;
    } else if (!mi.normalTex.empty() && !isDefaultTexture(mi.normalTex)) {
        mi.roughTex = mi.normalTex;
        mi.roughChannel = 6;
    }
    if (auto t = slotTexture({"g_tMetalness", "g_tMetalness1", "g_tLayer1Metalness", "g_tMetalnessMask"}); !t.empty()) {
        mi.metalTex = t;
        mi.metalChannel = 5;
    } else if (auto it = mat.ints.find("F_METALNESS_TEXTURE"); it != mat.ints.end() && it->second != 0 && !mi.translucent && !mi.alphaTest &&
                                                               !mi.colorTex.empty()) {
        mi.metalTex = mi.colorTex; // Half-Life: Alyx packs metalness into the color alpha
        mi.metalChannel = 3;
    } else if (auto f = mat.floats.find("g_flMetalness"); f != mat.floats.end() && f->second > 0.02) {
        mi.metalConstant = std::clamp(f->second, 0.0, 1.0);
    }
}

std::string normalizeAssetUrl(const std::string& url) {
    static const std::regex idRe(R"((\d{3,}))");
    if (startsWith(url, "rbxassetid://")) return url;
    std::smatch m;
    std::string s = url;
    auto pos = s.find("id=");
    if (pos != std::string::npos) s = s.substr(pos);
    if (std::regex_search(s, m, idRe)) return "rbxassetid://" + m[1].str();
    return url;
}

} // namespace

std::string baseName(const std::string& path) { return stripExtension(fileNameOf(path)); }

// ============================================================================
// Setup and helpers
// ============================================================================

MapConverter::MapConverter(const MapJob& job, const ConvertSettings& settings, const ConvertProgress& progress)
    : job_(job), set_(settings), progress_(progress) {
    k_ = 1.0 / std::max(0.01, settings.unitsPerStud);
    uploads_ = &uploadCache();
    // Identifies this conversion, so the cloud finalizer can tell that Roblox loaded the version just published.
    std::random_device rd;
    buildId_ = std::format("{:08x}{:08x}{:08x}", rd(), rd(), static_cast<uint32_t>(std::time(nullptr)));
}

void MapConverter::stage(const std::string& name, double fraction) {
    logInfo("[{}] {}", job_.map, name);
    lastFraction_ = fraction;
    if (progress_.report) progress_.report(name, fraction);
}

void MapConverter::checkCancel() const {
    if (progress_.cancel && progress_.cancel->load()) throw CancelledError();
}

void MapConverter::warn(const std::string& msg) {
    logWarn("{}", msg);
    std::lock_guard lock(warnMutex_);
    if (result_.warnings.size() < 200) result_.warnings.push_back(msg);
}

Mat3 MapConverter::conj(const Mat3& m) const {
    Mat3 C;
    C.m[0][0] = 1; C.m[0][1] = 0; C.m[0][2] = 0;
    C.m[1][0] = 0; C.m[1][1] = 0; C.m[1][2] = 1;
    C.m[2][0] = 0; C.m[2][1] = -1; C.m[2][2] = 0;
    return C * m * C.transposed();
}

int MapConverter::surfaceId(const std::string& material, const Vec3& tint) {
    auto q = [](double v) { return static_cast<uint32_t>(std::clamp(v, 0.0, 1.0) * 255.0 + 0.5); };
    uint32_t key = (q(tint.x) << 16) | (q(tint.y) << 8) | q(tint.z);
    auto [it, inserted] = surfaceIndex_.try_emplace({material, key}, static_cast<int>(surfaces_.size()));
    if (inserted) surfaces_.push_back({material, tint});
    return it->second;
}

MatInfo& MapConverter::matInfo(const std::string& rawPath) {
    std::string path = normalizeResourcePath(rawPath);
    std::lock_guard lock(matsMutex_);
    auto [it, inserted] = mats_.try_emplace(path);
    MatInfo& mi = it->second;
    if (!inserted) return mi;
    mi.path = path;
    auto mat = loadMaterial(fs_, path);
    if (!mat) {
        mi.loaded = false;
        mi.baseMaterial = robloxMaterialFor("", path);
        return mi;
    }
    mi.loaded = true;
    mi.invisible = mat->isInvisible();
    mi.sky = mat->isSky() || path.find("toolsskybox") != std::string::npos;
    mi.translucent = mat->translucent();
    mi.alphaTest = mat->alphaTest();
    mi.additive = mat->additive();
    mi.selfIllum = mat->selfIllum();
    // Self-illumination: Source 2 adds albedo * mask * tint * scale * 2^brightness (brightness is in exposure stops;
    // g_flSelfIllumAlbedoFactor is 1 in every Alyx / CS2 material checked). Roblox adds mask * EmissiveTint *
    // EmissiveStrength to the lighting before multiplying by the color map, which is the same shape. The strength is
    // capped so bright lamps and holograms glow instead of clipping to flat white.
    if (mi.selfIllum) {
        auto mask = mat->textures.find("g_tSelfIllumMask");
        if (mask != mat->textures.end() && !mask->second.empty() && !isDefaultTexture(mask->second)) {
            auto num = [&](const char* k, double d) {
                auto f = mat->floats.find(k);
                return f == mat->floats.end() ? d : f->second;
            };
            constexpr double kMaxEmissiveStrength = 10.0;
            double strength = num("g_flSelfIllumScale", 1.0) * std::exp2(std::clamp(num("g_flSelfIllumBrightness", 0.0), -10.0, 10.0));
            mi.emissiveStrength = std::clamp(strength, 0.0, kMaxEmissiveStrength);
            mi.emissiveTex = normalizeResourcePath(mask->second);
            if (auto t = mat->vectors.find("g_vSelfIllumTint"); t != mat->vectors.end())
                mi.emissiveTint = {std::clamp(t->second.x, 0.0, 1.0), std::clamp(t->second.y, 0.0, 1.0), std::clamp(t->second.z, 0.0, 1.0)};
        }
    }
    mi.opacity = mat->opacity();
    mi.surfaceProp = mat->surfaceProperty();
    mi.colorTex = normalizeResourcePath(mat->colorTexture());
    mi.normalTex = normalizeResourcePath(mat->normalTexture());
    Vec4 t = mat->colorTint();
    mi.tint = {std::clamp(t.x, 0.0, 4.0), std::clamp(t.y, 0.0, 4.0), std::clamp(t.z, 0.0, 4.0)};
    mi.baseMaterial = robloxMaterialFor(mi.surfaceProp, path);
    mi.keepAlpha = mi.translucent || mi.alphaTest;
    classifyMaterial(*mat, path, mi);
    if (mi.overlay) mi.keepAlpha = true;
    detectPbrSources(*mat, mi);
    return mi;
}

// ============================================================================
// Pipeline
// ============================================================================

ConvertResult MapConverter::run() {
    try {
        stage("Mounting game files", 0.0);
        mountFileSystem();
        if (set_.upload) {
            if (set_.apiKey.empty() || set_.creator.id.empty())
                warn("Uploading is enabled but no API key or creator id is set; converting without uploads.");
            else {
                cloud_ = std::make_unique<OpenCloudClient>(set_.apiKey);
                cloud_->setCancelFlag(progress_.cancel);
                if (set_.cacheOnly) {
                    cloud_->setNoNewAssets(true);
                    logInfo("Cache-only run: assets missing from the upload history are left out, nothing is uploaded");
                }
                // A warned or banned account: wait (and keep retrying) instead of failing the map.
                cloud_->setAccountWaitHandler([this](bool waiting, const std::string& message, double minutes) {
                    if (!progress_.report) return;
                    if (waiting) {
                        std::time_t now = std::time(nullptr);
                        std::tm tm{};
                        localtime_s(&tm, &now);
                        char checked[8] = {};
                        std::strftime(checked, sizeof(checked), "%H:%M", &tm);
                        progress_.report(std::format("Waiting for your Roblox account ({}, checked {}). Acknowledge the warning on "
                                                     "roblox.com, then press Check now; otherwise it retries every {:.0f} min.",
                                                     message, checked, minutes),
                                         lastFraction_.load());
                    }
                    else
                        progress_.report("Roblox accepts uploads again; continuing", lastFraction_.load());
                });
            }
        }
        outDir_ = set_.outputDir.empty() ? defaultOutputDirectory() : set_.outputDir;
        assetDir_ = outDir_ / utf8ToPath(sanitizeName(job_.map) + "_assets");
        std::error_code ec;
        std::filesystem::create_directories(outDir_, ec);
        if (!cloud_) std::filesystem::remove_all(assetDir_, ec); // offline export: start from a clean asset folder

        stage("Loading map", 0.02);
        auto m = loadMap(fs_, job_.map);
        if (!m) throw std::runtime_error("Could not load maps/" + job_.map + "/world.vwrld_c");
        map_ = std::move(*m);
        checkCancel();

        stage("Loading models", 0.05);
        loadModels();
        checkCancel();
        stage("Collecting world geometry", 0.15);
        collectWorld();
        checkCancel();
        stage("Building parts", 0.2);
        buildGeometry();
        checkCancel();
        stage("Preparing meshes", 0.35);
        buildMeshAssets();
        checkCancel();
        stage("Resolving materials", 0.4);
        resolveMaterials();
        checkCancel();
        stage("Processing textures", 0.42);
        processTextures();
        checkCancel();
        stage("Uploading meshes", 0.6);
        uploadMeshes();
        checkCancel();
        stage("Building place", 0.8);
        buildPlace();
        checkCancel();
        stage("Writing place file", 0.9);
        writeOutput();
        uploads_->save();
        if (set_.publish || set_.cloudFinalize) {
            stage("Publishing place", 0.93);
            publish();
            if (set_.cloudFinalize && result_.publishedVersion >= 0) cloudFinish();
        }
        result_.ok = true;
        stage("Done", 1.0);
    } catch (const CancelledError&) {
        result_.cancelled = true;
        result_.error = "Cancelled";
    } catch (const OpenCloudError& e) {
        if (progress_.cancel && progress_.cancel->load()) {
            result_.cancelled = true;
            result_.error = "Cancelled";
        } else {
            result_.error = e.what();
        }
    } catch (const std::exception& e) {
        result_.error = e.what();
    }
    try {
        uploads_->save();
    } catch (...) {
    }
    result_.uploads = uploadCount_;
    result_.cachedUploads = cachedCount_;
    result_.failedUploads = failedCount_;
    return result_;
}

void MapConverter::mountFileSystem() {
    if (!job_.mapVpk.empty() && std::filesystem::exists(job_.mapVpk)) fs_.mountVpk(job_.mapVpk);
    if (!job_.addonDir.empty() && std::filesystem::exists(job_.addonDir)) {
        fs_.mountDirectory(job_.addonDir);
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(job_.addonDir, ec)) {
            std::string n = toLower(pathToUtf8(e.path().filename()));
            if (endsWith(n, "_dir.vpk")) fs_.mountVpk(e.path());
        }
        auto mapVpk = job_.addonDir / L"maps" / utf8ToPath(job_.map + ".vpk");
        if (std::filesystem::exists(mapVpk) && mapVpk != job_.mapVpk) fs_.mountVpk(mapVpk);
    }
    fs_.mountGame(job_.gameRoot, job_.mod);
    auto defaultVpk = job_.gameRoot / utf8ToPath(job_.mod) / L"maps" / utf8ToPath(job_.map + ".vpk");
    if (job_.mapVpk.empty() && std::filesystem::exists(defaultVpk)) fs_.mountVpk(defaultVpk, true);
    std::vector<std::filesystem::path> fgdDirs{job_.gameRoot / L"core", job_.gameRoot / utf8ToPath(job_.mod)};
    registerEntityKeyNamesFromFgds(fgdDirs);
}

void MapConverter::loadModels() {
    std::set<std::string> paths;
    for (auto& so : map_.sceneObjects) paths.insert(normalizeResourcePath(so.model));
    for (auto& e : map_.entities) {
        std::string cls = e.classname();
        if (!isPropEntity(cls) && !isBrushEntity(cls)) continue;
        std::string model = e.get("model");
        if (model.empty() || startsWith(toLower(model), "models/editor")) continue;
        paths.insert(normalizeResourcePath(model));
    }
    std::vector<std::string> list(paths.begin(), paths.end());
    std::vector<std::shared_ptr<ModelInfo>> loaded(list.size());
    std::atomic<size_t> done{0};
    unsigned threads = std::max(2u, std::thread::hardware_concurrency());
    parallelFor(list.size(), threads, [&](size_t i) {
        checkCancel();
        if (auto mi = loadModel(fs_, list[i])) loaded[i] = std::make_shared<ModelInfo>(std::move(*mi));
        size_t d = ++done;
        if (d % 200 == 0 && progress_.report) progress_.report(std::format("Loading models ({}/{})", d, list.size()), 0.05 + 0.1 * d / list.size());
    });
    for (size_t i = 0; i < list.size(); ++i) models_[list[i]] = loaded[i];
    logInfo("Loaded {} models", list.size());
}

void MapConverter::collectWorld() {
    // Draw calls of a model (within `only`, if given) with world materials, and with model-folder materials.
    auto splitDrawCalls = [](const ModelInfo& model, int skin, const std::vector<int>& only) {
        std::pair<std::vector<int>, std::vector<int>> out;
        int callIndex = -1;
        for (auto& mesh : model.meshes)
            for (auto& sm : mesh.subMeshes) {
                ++callIndex;
                if (!only.empty() && std::find(only.begin(), only.end(), callIndex) == only.end()) continue;
                std::string matPath = normalizeResourcePath(model.remapMaterial(sm.material, skin));
                (isModelMaterial(matPath) ? out.second : out.first).push_back(callIndex);
            }
        return out;
    };
    // Compiled maps bake prop_statics into world-node models ("mesh_model12", "_mt_<material>") and drop the prop's
    // model path; its materials survive and are usually named after the prop (models/props_junk/trashbin02.vmat).
    // Named after the material with the most triangles.
    auto nameFromMaterials = [](const ModelInfo& model, int skin, const std::vector<int>& calls) {
        std::map<std::string, size_t> tris;
        int callIndex = -1;
        for (auto& mesh : model.meshes)
            for (auto& sm : mesh.subMeshes) {
                ++callIndex;
                if (std::find(calls.begin(), calls.end(), callIndex) == calls.end()) continue;
                tris[baseName(normalizeResourcePath(model.remapMaterial(sm.material, skin)))] += sm.indices.size() / 3;
            }
        std::string best;
        size_t most = 0;
        for (auto& [name, n] : tris)
            if (n > most && !name.empty()) best = name, most = n;
        return best;
    };
    size_t bakedPropObjects = 0;
    auto addWorld = [&](const std::string& name, const ModelInfo& model, const Affine& xf, const Vec3& tint, int skin,
                        const std::vector<int>& drawCalls, const std::string& partName = {}) {
        WorldObject obj;
        obj.name = name;
        obj.partName = partName;
        Mat3 normalMat = inverse(xf.m).transposed();
        int callIndex = -1;
        for (auto& mesh : model.meshes)
            for (auto& sm : mesh.subMeshes) {
                ++callIndex;
                if (!drawCalls.empty() && std::find(drawCalls.begin(), drawCalls.end(), callIndex) == drawCalls.end()) continue;
                std::string matPath = normalizeResourcePath(model.remapMaterial(sm.material, skin));
                MatInfo& mi = matInfo(matPath);
                if (mi.invisible || mi.sky || mi.effect) continue;
                mi.usedOnWorld = true;
                Vec3 t = cmul(sm.tint, tint);
                int surf = surfaceId(matPath, t);
                bool hasN = sm.normals.size() == sm.positions.size();
                bool hasUV = sm.uvs.size() == sm.positions.size();
                for (size_t i = 0; i + 2 < sm.indices.size(); i += 3) {
                    GeoTriangle g;
                    g.surface = surf;
                    Vec3 nsum{};
                    Vec3 src[3];
                    for (int c = 0; c < 3; ++c) {
                        uint32_t vi = sm.indices[i + static_cast<size_t>(c)];
                        src[c] = xf.apply(toVec3(sm.positions[vi]));
                        g.p[c] = pos(src[c]);
                        if (hasN) nsum += toVec3(sm.normals[vi]);
                        if (hasUV) g.uv[c] = {sm.uvs[vi].x, sm.uvs[vi].y};
                        worldBounds_.add(g.p[c]);
                    }
                    if (hasN && lengthSq(nsum) > 1e-12) g.normalHint = normalize(dir(normalMat * nsum));
                    if (hasUV && mi.density.size() < 40000) {
                        double wa = length(cross(g.p[1] - g.p[0], g.p[2] - g.p[0])) * 0.5;
                        Vec2 a = g.uv[1] - g.uv[0], b = g.uv[2] - g.uv[0];
                        double ua = std::abs(a.x * b.y - a.y * b.x) * 0.5;
                        if (wa > 1e-6 && ua > 1e-9) mi.density.emplace_back(std::sqrt(wa / ua), wa);
                    }
                    (mi.meshOnly ? obj.meshTriangles : obj.triangles).push_back(g);
                }
            }
        if (!obj.triangles.empty() || !obj.meshTriangles.empty()) world_.push_back(std::move(obj));
    };

    for (auto& so : map_.sceneObjects) {
        std::string path = normalizeResourcePath(so.model);
        auto it = models_.find(path);
        if (it == models_.end() || !it->second) continue;
        const ModelInfo& model = *it->second;
        int skin = model.skinIndex(so.skin);
        if (isWorldModel(path)) {
            // World node: world geometry (Parts) and baked static props (MeshParts), told apart by material.
            auto [worldCalls, propCalls] = splitDrawCalls(model, skin, so.drawCalls);
            if (isMergedModel(path)) { // CS2 merged props and surfaces: all MeshParts
                propCalls.insert(propCalls.end(), worldCalls.begin(), worldCalls.end());
                std::sort(propCalls.begin(), propCalls.end());
                worldCalls.clear();
            }
            if (!worldCalls.empty()) addWorld(baseName(path), model, so.transform, {so.tint.x, so.tint.y, so.tint.z}, skin, worldCalls);
            if (!propCalls.empty() && set_.includeProps) {
                PropPlacement p;
                p.model = path;
                p.name = baseName(path);
                if (auto pos = p.name.find("agg_merge_"); pos != std::string::npos) p.name = p.name.substr(pos + 10);
                else if (std::string fromMat = nameFromMaterials(model, skin, propCalls); !fromMat.empty()) p.name = fromMat;
                p.skin = skin;
                p.transform = so.transform;
                p.tint = {so.tint.x, so.tint.y, so.tint.z};
                p.drawCalls = std::move(propCalls);
                props_.push_back(std::move(p));
                ++bakedPropObjects;
            }
        } else if (set_.includeProps) {
            PropPlacement p;
            p.model = path;
            p.name = baseName(path);
            p.skin = skin;
            p.transform = so.transform;
            p.tint = {so.tint.x, so.tint.y, so.tint.z};
            p.drawCalls = so.drawCalls;
            props_.push_back(std::move(p));
        }
    }
    for (auto& e : map_.entities) {
        std::string cls = e.classname();
        bool prop = isPropEntity(cls), brush = isBrushEntity(cls);
        if (!prop && !brush) continue;
        std::string model = normalizeResourcePath(e.get("model"));
        auto it = models_.find(model);
        if (it == models_.end() || !it->second) continue;
        if (e.getBool("StartDisabled") || e.getInt("rendermode", 0) == 10 || e.get("renderamt", "255") == "0") continue;
        Vec4 rc = e.getColor("rendercolor");
        Vec3 tint{rc.x / 255.0, rc.y / 255.0, rc.z / 255.0};
        std::string skinStr = e.get("skin");
        int skin = it->second->skinIndex(skinStr);
        if (brush || isWorldModel(model)) {
            if (!set_.includeBrushEntities) continue;
            auto [worldCalls, propCalls] = splitDrawCalls(*it->second, skin, {});
            if (!worldCalls.empty())
                addWorld(cls + "_" + baseName(model), *it->second, e.transform(), tint, skin, worldCalls,
                         e.targetname().empty() ? std::string() : sanitizeName(e.targetname()));
            if (!propCalls.empty() && set_.includeProps) {
                PropPlacement p;
                p.model = model;
                p.name = e.targetname().empty() ? nameFromMaterials(*it->second, skin, propCalls) : sanitizeName(e.targetname());
                if (p.name.empty()) p.name = baseName(model);
                p.skin = skin;
                p.transform = e.transform();
                p.tint = tint;
                p.drawCalls = std::move(propCalls);
                props_.push_back(std::move(p));
            }
        } else if (set_.includeProps) {
            PropPlacement p;
            p.model = model;
            p.name = e.targetname().empty() ? baseName(model) : sanitizeName(e.targetname());
            p.skin = skin;
            p.transform = e.transform();
            p.tint = tint;
            props_.push_back(std::move(p));
        }
    }
    size_t tris = 0;
    for (auto& w : world_) tris += w.triangles.size();
    logInfo("World: {} objects, {} triangles; props: {} ({} baked into world nodes, kept as meshes)", world_.size(), tris, props_.size(),
            bakedPropObjects);
}

void MapConverter::buildGeometry() {
    GeoSettings gs;
    gs.thickness = set_.partThickness;
    gs.detectSolids = set_.detectSolids;
    gs.mergeRectangles = set_.mergeRectangles;
    gs.meshFallback = set_.meshFallback;
    gs.fallbackMinParts = set_.fallbackMinParts;
    gs.minPartArea = set_.minPartArea;
    std::atomic<size_t> done{0};
    unsigned threads = std::max(2u, std::thread::hardware_concurrency());
    parallelFor(world_.size(), threads, [&](size_t i) {
        checkCancel();
        world_[i].geo = buildParts(world_[i].triangles, gs);
        world_[i].triangles.clear();
        world_[i].triangles.shrink_to_fit();
        if (!world_[i].meshTriangles.empty()) {
            std::map<int, MeshFallback> bySurface;
            for (auto& t : world_[i].meshTriangles) {
                auto& m = bySurface[t.surface];
                m.surface = t.surface;
                m.triangles.push_back(t);
            }
            for (auto& [k, m] : bySurface) world_[i].geo.meshes.push_back(std::move(m));
            world_[i].meshTriangles.clear();
            world_[i].meshTriangles.shrink_to_fit();
        }
        size_t d = ++done;
        if (d % 100 == 0 && progress_.report)
            progress_.report(std::format("Building parts ({}/{})", d, world_.size()), 0.2 + 0.15 * d / world_.size());
    });
    GeoStats total;
    size_t parts = 0;
    for (auto& w : world_) {
        auto& s = w.geo.stats;
        total.triangles += s.triangles;
        total.boxes += s.boxes;
        total.prisms += s.prisms;
        total.rectangles += s.rectangles;
        total.mergedRectangles += s.mergedRectangles;
        total.wedges += s.wedges;
        total.fallbackTriangles += s.fallbackTriangles;
        total.partArea += s.partArea;
        total.meshArea += s.meshArea;
        total.regionsChecked += s.regionsChecked;
        total.texturedParts += s.texturedParts;
        total.textureSkewedParts += s.textureSkewedParts;
        total.textureFlippedParts += s.textureFlippedParts;
        total.regionsAreaMismatch += s.regionsAreaMismatch;
        total.partsOffPlane += s.partsOffPlane;
        total.worstAreaError = std::max(total.worstAreaError, s.worstAreaError);
        parts += w.geo.parts.size();
    }
    logInfo("Geometry: {} triangles -> {} parts ({} boxes, {} prisms, {} rects ({} merged away), {} wedges); {} triangles as meshes",
            total.triangles, parts, total.boxes, total.prisms, total.rectangles, total.mergedRectangles, total.wedges,
            total.fallbackTriangles);
    logInfo("Surface area: {:.0f} studs^2 as parts ({:.1f}%), {:.0f} studs^2 as meshes", total.partArea,
            100.0 * total.partArea / std::max(1.0, total.partArea + total.meshArea), total.meshArea);
    logInfo("Geometry check: {} flat regions, {} with area mismatch (worst {:.2f}%), {} parts off their plane", total.regionsChecked,
            total.regionsAreaMismatch, total.worstAreaError * 100.0, total.partsOffPlane);
    logInfo("Texture placement: {} parts aligned to source UVs ({} use a mirrored image copy, {} only approximated: stretched "
            "unevenly and rotated)",
            total.texturedParts, total.textureFlippedParts, total.textureSkewedParts);
    for (auto& w : world_)
        for (auto& ps : w.geo.parts)
            if (ps.textured && ps.textureFlip) matInfo(surfaces_[static_cast<size_t>(ps.surface)].material).flipsNeeded |= static_cast<uint8_t>(1u << ps.textureFlip);
}

void MapConverter::resolveMaterials() {
    std::set<std::string> usedNames;
    for (auto& [path, mi] : mats_) {
        if (!mi.density.empty()) {
            std::sort(mi.density.begin(), mi.density.end());
            double total = 0;
            for (auto& d : mi.density) total += d.second;
            double acc = 0;
            for (auto& d : mi.density) {
                acc += d.second;
                if (acc >= total * 0.5) {
                    mi.studsPerTile = std::clamp(d.first, 0.1, 500.0);
                    break;
                }
            }
            mi.density.clear();
            mi.density.shrink_to_fit();
        }
        std::string name = "S2_" + sanitizeName(baseName(path), 40);
        while (usedNames.contains(name)) name += "_";
        usedNames.insert(name);
        mi.variantName = name;
    }
}

void MapConverter::processTextures() {
    // One job per unique texture output so shared textures are decoded and uploaded once.
    enum class Kind { Color, Normal, Mask, Constant, Flipped };
    struct TexJob {
        std::string vtex;
        Kind kind = Kind::Color;
        bool keepAlpha = false;
        int channel = -1;          // Mask: source channel code; Constant: value * 255
        std::string name;
        std::vector<uint8_t> png;
        Vec3 avg{0.7, 0.7, 0.7};
        double avgAlpha = 1.0;
        bool blank = false;        // mask with no information (all zero metalness)
        bool mirror = false;       // Normal / Mask: mirrored horizontally (for world part Textures with a mirrored image)
        std::string url;
        std::filesystem::path file;
    };
    std::vector<TexJob> jobs;
    std::map<std::tuple<std::string, int, bool, int>, size_t> jobIndex;
    struct Use {
        MatInfo* mat;
        size_t color = SIZE_MAX, normal = SIZE_MAX, rough = SIZE_MAX, metal = SIZE_MAX, emissive = SIZE_MAX;
        size_t flip[4] = {SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX};
        size_t mNormal = SIZE_MAX, mRough = SIZE_MAX, mMetal = SIZE_MAX, mEmissive = SIZE_MAX; // mirrored maps
    };
    std::vector<Use> uses;
    auto jobFor = [&](const std::string& vtex, Kind kind, bool keepAlpha, int channel, const std::string& name, bool mirror = false) {
        auto [it, inserted] = jobIndex.try_emplace({vtex, static_cast<int>(kind) + (mirror ? 16 : 0), keepAlpha, channel}, jobs.size());
        if (inserted) {
            TexJob j;
            j.vtex = vtex;
            j.kind = kind;
            j.keepAlpha = keepAlpha;
            j.channel = channel;
            j.name = name;
            j.mirror = mirror;
            jobs.push_back(std::move(j));
        }
        return it->second;
    };
    bool appearanceMaps = set_.surfaceAppearance != SurfaceAppearanceMode::Off && set_.includeProps;
    size_t emissiveMaterials = 0;
    // World materials need PBR maps for MaterialVariants, or for the world MeshParts' SurfaceAppearances.
    bool worldMaps = set_.appearance == AppearanceMode::MaterialVariants || set_.surfaceAppearance != SurfaceAppearanceMode::Off;
    size_t pbrMaterials = 0;
    std::map<std::string, size_t> pbrSources;
    for (auto& [p, mi] : mats_) {
        if (!(mi.usedOnWorld || mi.usedOnProps) || mi.colorTex.empty() || mi.invisible) continue;
        Use u{&mi};
        std::string base = baseName(mi.path);
        u.color = jobFor(mi.colorTex, Kind::Color, mi.keepAlpha, -1, base);
        if (set_.partTextures())
            for (int f = 1; f < 4; ++f)
                if (mi.flipsNeeded & (1u << f)) u.flip[f] = jobFor(mi.colorTex, Kind::Flipped, mi.keepAlpha, f, std::format("{}_mirror{}", base, f));
        bool wantsMaps = (mi.usedOnWorld && worldMaps) || (mi.usedOnProps && appearanceMaps);
        if (set_.uploadNormalMaps && wantsMaps && !mi.normalTex.empty()) u.normal = jobFor(mi.normalTex, Kind::Normal, false, -1, base + "_normal");
        if (set_.uploadPbrMaps && wantsMaps) {
            if (!mi.roughTex.empty()) u.rough = jobFor(mi.roughTex, Kind::Mask, false, mi.roughChannel, base + "_roughness");
            if (!mi.metalTex.empty())
                u.metal = jobFor(mi.metalTex, Kind::Mask, false, mi.metalChannel, base + "_metallic");
            else if (mi.metalConstant > 0)
                u.metal = jobFor({}, Kind::Constant, false, static_cast<int>(std::lround(mi.metalConstant * 255)), "metallic_constant");
            if (u.rough != SIZE_MAX || u.metal != SIZE_MAX) {
                ++pbrMaterials;
                ++pbrSources[mi.pbrSource];
            }
        }
        // Emissive masks only matter for SurfaceAppearances (MeshParts: props and world meshes).
        if (set_.surfaceAppearance != SurfaceAppearanceMode::Off && !mi.emissiveTex.empty() && mi.emissiveStrength > 0) {
            u.emissive = jobFor(mi.emissiveTex, Kind::Mask, false, 5, base + "_emissive");
            ++emissiveMaterials;
        }
        // World parts whose source UVs are mirrored show a mirrored copy of the image; their maps are mirrored too
        // (the normal map's X flips with it).
        if (set_.partTextures() && mi.usedOnWorld && (mi.flipsNeeded & 2u)) {
            if (u.normal != SIZE_MAX) u.mNormal = jobFor(mi.normalTex, Kind::Normal, false, -1, base + "_normal_mirror", true);
            if (u.rough != SIZE_MAX) u.mRough = jobFor(mi.roughTex, Kind::Mask, false, mi.roughChannel, base + "_roughness_mirror", true);
            if (u.metal != SIZE_MAX)
                u.mMetal = mi.metalTex.empty() ? u.metal : jobFor(mi.metalTex, Kind::Mask, false, mi.metalChannel, base + "_metallic_mirror", true);
            if (u.emissive != SIZE_MAX) u.mEmissive = jobFor(mi.emissiveTex, Kind::Mask, false, 5, base + "_emissive_mirror", true);
        }
        uses.push_back(u);
    }
    if (pbrMaterials > 0) {
        std::string detail;
        for (auto& [k, v] : pbrSources) detail += std::format("{}{} {}", detail.empty() ? "" : ", ", v, k);
        logInfo("PBR maps for {} materials ({})", pbrMaterials, detail);
    }
    if (emissiveMaterials > 0) logInfo("Emissive masks for {} self-illuminated materials", emissiveMaterials);
    auto texDir = cacheDirectory() / L"textures";
    std::error_code ec;
    std::filesystem::create_directories(texDir, ec);
    bool exportFiles = !cloud_;
    if (exportFiles) std::filesystem::create_directories(assetDir_ / L"textures", ec);

    std::atomic<size_t> done{0};
    unsigned threads = std::max(2u, std::thread::hardware_concurrency());
    int maxDim = std::max(16, set_.maxTextureSize);

    // Single-channel output like the reference ORM splitter: value copied to R, G and B, opaque alpha.
    auto extractMask = [](const Image& src, int channel, int& minV, int& maxV) {
        Image out;
        out.width = src.width;
        out.height = src.height;
        out.rgba.resize(src.rgba.size());
        minV = 255;
        maxV = 0;
        for (size_t i = 0; i + 3 < src.rgba.size(); i += 4) {
            int v;
            if (channel >= 0 && channel <= 3) v = src.rgba[i + static_cast<size_t>(channel)];
            else if (channel == 4) v = (src.rgba[i + 2] + src.rgba[i + 3] + 1) / 2;
            else v = std::max({src.rgba[i], src.rgba[i + 1], src.rgba[i + 2]});
            out.rgba[i] = out.rgba[i + 1] = out.rgba[i + 2] = static_cast<uint8_t>(v);
            out.rgba[i + 3] = 255;
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
        }
        return out;
    };
    auto constantImage = [](int value) {
        Image img;
        img.width = img.height = 4;
        img.rgba.assign(4 * 4 * 4, static_cast<uint8_t>(std::clamp(value, 0, 255)));
        for (size_t i = 3; i < img.rgba.size(); i += 4) img.rgba[i] = 255;
        return img;
    };

    parallelFor(jobs.size(), threads, [&](size_t i) {
        checkCancel();
        TexJob& job = jobs[i];
        try {
            uint64_t h = 0;
            if (job.kind == Kind::Constant) {
                job.png = constantImage(job.channel).encodePng(1);
                h = fnv1a64(std::span<const uint8_t>(job.png));
            } else {
                auto bytes = fs_.readResource(job.vtex);
                if (!bytes) {
                    warn("Texture not found: " + job.vtex);
                    return;
                }
                h = fnv1a64(*bytes);
                std::string suffix = job.kind == Kind::Color     ? (job.keepAlpha ? "a" : "o")
                                     : job.kind == Kind::Normal  ? "n"
                                     : job.kind == Kind::Flipped ? std::format("{}f{}", job.keepAlpha ? "a" : "o", job.channel)
                                                                 : std::format("m{}", job.channel);
                if (job.mirror) suffix += "h";
                std::string key = std::format("{}_{}_{}_v2", hex64(h), maxDim, suffix);
                auto file = texDir / utf8ToPath(key + ".png");
                auto meta = texDir / utf8ToPath(key + ".txt");
                if (std::filesystem::exists(file) && std::filesystem::exists(meta)) {
                    // Another job with the same image data may be replacing this file right now: decode instead.
                    try {
                        job.png = readFileBytes(file);
                    } catch (const std::exception&) {
                        job.png.clear();
                    }
                    if (auto t = readFileText(meta)) {
                        auto v = parseFloatList(*t);
                        if (v.size() >= 4) {
                            job.avg = {v[0], v[1], v[2]};
                            job.avgAlpha = v[3];
                        }
                        if (v.size() >= 5) job.blank = v[4] != 0;
                    }
                }
                if (job.png.empty()) {
                    Resource res(std::move(*bytes));
                    Texture tex(res);
                    if (job.kind == Kind::Mask) {
                        int channel = job.channel;
                        if (channel == 6) channel = tex.packedRoughnessChannel();
                        if (channel < 0) {
                            job.blank = true;
                        } else {
                            int minV = 0, maxV = 0;
                            Image mask = extractMask(tex.decodeRaw(0, maxDim), channel, minV, maxV);
                            // Metalness that is zero everywhere adds nothing (Roblox defaults to non-metal).
                            job.blank = (job.name.ends_with("_metallic") || job.name.ends_with("_emissive") ||
                                         job.name.ends_with("_metallic_mirror") || job.name.ends_with("_emissive_mirror")) &&
                                        maxV <= 2;
                            // Flat masks only need a tiny image; identical ones share one upload.
                            if (maxV - minV <= 2) mask = constantImage((minV + maxV) / 2);
                            else if (job.mirror) mask = mask.flippedHorizontal();
                            job.png = mask.encodePng(1); // 8-bit grayscale, Roblox's format for these maps
                            job.avg = {minV / 255.0, maxV / 255.0, 0};
                        }
                    } else {
                        Image img = tex.decode(0, maxDim);
                        if (job.kind == Kind::Flipped) {
                            if (job.channel & 1) img = img.flippedHorizontal();
                            if (job.channel & 2) img = img.flippedVertical();
                        }
                        if (job.kind == Kind::Normal && job.mirror) {
                            img = img.flippedHorizontal();
                            for (size_t k = 0; k + 3 < img.rgba.size(); k += 4) img.rgba[k] = static_cast<uint8_t>(255 - img.rgba[k]);
                        }
                        double alphaSum = 0;
                        for (size_t k = 3; k < img.rgba.size(); k += 4) {
                            alphaSum += img.rgba[k];
                            if (!job.keepAlpha) img.rgba[k] = 255;
                        }
                        job.avgAlpha = img.rgba.empty() ? 1.0 : alphaSum / static_cast<double>(img.rgba.size() / 4) / 255.0;
                        double r = 0.7, g = 0.7, b = 0.7;
                        img.averageColor(r, g, b);
                        job.avg = {r, g, b};
                        job.png = img.encodePng(job.keepAlpha ? 4 : 3);
                    }
                    try {
                        // Written under a temporary name and renamed into place, so a parallel job never reads half a file.
                        static std::atomic<uint64_t> tmpCounter{0};
                        auto place = [](const std::filesystem::path& dst, auto&& write) {
                            auto tmp = dst;
                            tmp += utf8ToPath(std::format(".{}.tmp", ++tmpCounter));
                            write(tmp);
                            std::error_code ec;
                            std::filesystem::rename(tmp, dst, ec);
                            if (ec) std::filesystem::remove(tmp, ec);
                        };
                        if (!job.png.empty()) place(file, [&](const std::filesystem::path& t) { writeFileBytes(t, job.png); });
                        place(meta, [&](const std::filesystem::path& t) {
                            writeFileText(t, std::format("{} {} {} {} {}", job.avg.x, job.avg.y, job.avg.z, job.avgAlpha, job.blank ? 1 : 0));
                        });
                    } catch (const std::exception& e) {
                        logDebug("texture cache write failed: {}", e.what());
                    }
                }
            }
            if (exportFiles && !job.png.empty() && !job.blank) {
                job.file = assetDir_ / L"textures" / utf8ToPath(sanitizeName(job.name) + "_" + hex64(h).substr(0, 6) + ".png");
                writeFileBytes(job.file, job.png);
            }
        } catch (const CancelledError&) {
            throw;
        } catch (const std::exception& e) {
            warn(std::format("Texture {}: {}", job.vtex, e.what()));
        }
        size_t d = ++done;
        if (d % 50 == 0 && progress_.report)
            progress_.report(std::format("Decoding textures ({}/{})", d, jobs.size()), 0.42 + 0.08 * static_cast<double>(d) / jobs.size());
    });
    result_.textures = jobs.size();

    // Content check: flagged color images are held back (or blurred) before anything is uploaded.
    if (set_.contentCheck != ContentCheckMode::Off) {
        stage("Checking images", 0.5);
        std::vector<std::vector<MatInfo*>> users(jobs.size());
        for (auto& u : uses) users[u.color].push_back(u.mat);
        std::set<std::string> allowed(set_.allowedImages.begin(), set_.allowedImages.end());
        std::vector<std::vector<ContentFinding>> findings(jobs.size());
        std::atomic<size_t> checked{0};
        size_t toCheck = 0;
        for (auto& j : jobs) toCheck += j.kind == Kind::Color && !j.png.empty();
        parallelFor(jobs.size(), threads, [&](size_t i) {
            checkCancel();
            TexJob& job = jobs[i];
            if (job.kind != Kind::Color || job.png.empty() || allowed.count(job.vtex)) return;
            std::vector<std::string> names{job.vtex};
            bool decal = false;
            for (MatInfo* m : users[i]) {
                names.push_back(m->path);
                decal |= m->overlay || m->alphaTest;
            }
            if (auto img = decodeImageFile(job.png)) findings[i] = checker().check(*img, sha256Hex(job.png).substr(0, 40), names, decal);
            size_t d = ++checked;
            if (d % 20 == 0 && progress_.report)
                progress_.report(std::format("Checking images ({}/{})", d, toCheck), 0.5 + 0.02 * static_cast<double>(d) / std::max<size_t>(1, toCheck));
        });
        std::map<std::string, std::vector<uint8_t>> blurredByVtex;
        size_t flaggedCount = 0;
        for (size_t i = 0; i < jobs.size(); ++i) {
            if (findings[i].empty()) continue;
            TexJob& job = jobs[i];
            ++flaggedCount;
            FlaggedImage f;
            f.texture = job.vtex;
            for (MatInfo* m : users[i]) f.materials += (f.materials.empty() ? "" : ", ") + m->path;
            f.reasons = describeFindings(findings[i]);
            bool act = hasHardFinding(findings[i]) && set_.contentCheck != ContentCheckMode::ReportOnly;
            if (!act) findings[i].clear(); // only listed for review; uploaded as usual
            f.action = !act ? "reported" : set_.contentCheck == ContentCheckMode::HoldBack ? "held back" : "blurred";
            try {
                auto dir = flaggedDir();
                std::filesystem::create_directories(dir, ec);
                f.preview = dir / utf8ToPath(sanitizeName(job.name) + "_" + sha256Hex(job.png).substr(0, 6) + ".png");
                writeFileBytes(f.preview, job.png);
            } catch (...) {
                f.preview.clear();
            }
            logWarn("Content check: {} ({}): {} -> {}", job.name, job.vtex, f.reasons, f.action);
            addFlagged(std::move(f));
            if (!act) continue;
            for (MatInfo* m : users[i]) m->heldBack = set_.contentCheck == ContentCheckMode::HoldBack;
            if (set_.contentCheck == ContentCheckMode::Blur) {
                if (auto img = decodeImageFile(job.png)) {
                    job.png = blurredForUpload(*img).encodePng(job.keepAlpha ? 4 : 3);
                    blurredByVtex[job.vtex] = job.png;
                }
            } else {
                job.png.clear();
                blurredByVtex[job.vtex] = {};
            }
            // The same picture also feeds mirrored copies, and its materials' normal / roughness / metalness maps can
            // show the same shapes.
            for (size_t k = 0; k < jobs.size(); ++k)
                if (jobs[k].kind == Kind::Flipped && jobs[k].vtex == job.vtex) jobs[k].png = blurredByVtex[job.vtex];
        }
        // Secondary maps used only by flagged materials are not uploaded either.
        std::vector<int> liveUsers(jobs.size(), 0), flaggedUsers(jobs.size(), 0);
        for (auto& u : uses) {
            bool flagged = !findings[u.color].empty() && set_.contentCheck != ContentCheckMode::ReportOnly;
            for (size_t k : {u.normal, u.rough, u.metal, u.emissive, u.mNormal, u.mRough, u.mMetal, u.mEmissive})
                if (k != SIZE_MAX) (flagged ? flaggedUsers : liveUsers)[k]++;
        }
        for (size_t k = 0; k < jobs.size(); ++k)
            if (flaggedUsers[k] > 0 && liveUsers[k] == 0) jobs[k].png.clear();
        if (flaggedCount > 0)
            warn(std::format("Content check flagged {} image(s); see the flagged list (previews in {}).", flaggedCount, pathToUtf8(flaggedDir())));
        else
            logInfo("Content check: no images flagged");
    }

    if (!exportFiles) {
        done = 0;
        parallelFor(jobs.size(), static_cast<unsigned>(std::max(1, set_.uploadThreads)), [&](size_t i) {
            checkCancel();
            if (!jobs[i].png.empty() && !jobs[i].blank) jobs[i].url = uploadImage(jobs[i].png, jobs[i].name, jobs[i].vtex);
            size_t d = ++done;
            if (progress_.report)
                progress_.report(std::format("Uploading textures ({}/{})", d, jobs.size()), 0.5 + 0.1 * static_cast<double>(d) / jobs.size());
        });
    }
    for (auto& u : uses) {
        const TexJob& c = jobs[u.color];
        u.mat->avgColor = c.avg;
        u.mat->avgAlpha = c.avgAlpha;
        u.mat->imageUrl = c.url;
        u.mat->pngFile = u.mat->heldBack ? std::filesystem::path() : c.file;
        if (u.normal != SIZE_MAX) u.mat->normalUrl = jobs[u.normal].url;
        for (int f = 1; f < 4; ++f)
            if (u.flip[f] != SIZE_MAX) u.mat->flipUrl[f] = jobs[u.flip[f]].url;
        if (u.rough != SIZE_MAX && !jobs[u.rough].blank) {
            u.mat->roughnessUrl = jobs[u.rough].url;
            u.mat->roughnessFile = jobs[u.rough].file;
        }
        if (u.metal != SIZE_MAX && !jobs[u.metal].blank) {
            u.mat->metalnessUrl = jobs[u.metal].url;
            u.mat->metalnessFile = jobs[u.metal].file;
        }
        if (u.emissive != SIZE_MAX && !jobs[u.emissive].blank) {
            u.mat->emissiveUrl = jobs[u.emissive].url;
            u.mat->emissiveFile = jobs[u.emissive].file;
        }
        auto mirrored = [&](size_t k) { return k != SIZE_MAX && !jobs[k].blank ? jobs[k].url : std::string(); };
        u.mat->mirrorNormalUrl = mirrored(u.mNormal);
        u.mat->mirrorRoughnessUrl = mirrored(u.mRough);
        u.mat->mirrorMetalnessUrl = mirrored(u.mMetal);
        u.mat->mirrorEmissiveUrl = mirrored(u.mEmissive);
    }
}

std::string MapConverter::uploadImage(const std::vector<uint8_t>& png, const std::string& name, const std::string& texture) {
    if (!cloud_ || png.empty()) return {};
    std::string key = "img:" + sha256Hex(png) + ":" + set_.creator.key();
    auto rejected = [&](const std::string& id) {
        FlaggedImage f;
        f.texture = texture.empty() ? name : texture;
        f.reasons = "Roblox moderation rejected the uploaded image (asset " + id + ")";
        f.action = "rejected by Roblox";
        try {
            auto dir = flaggedDir();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            f.preview = dir / utf8ToPath(sanitizeName(name) + "_rejected.png");
            writeFileBytes(f.preview, png);
        } catch (...) {
            f.preview.clear();
        }
        addFlagged(std::move(f));
        return std::string();
    };
    if (auto e = uploads_->get(key)) {
        // Images Roblox rejected are remembered so they are never uploaded again.
        if (e->extra == "rejected") return rejected(e->assetId);
        ++cachedCount_;
        return assetUrl(e->assetId);
    }
    try {
        std::string moderation;
        std::string id = cloud_->createAsset("Image", name, kUploadDescription, set_.creator, png, sanitizeName(name) + ".png",
                                             "image/png", &moderation);
        ++uploadCount_;
        if (toLower(moderation).find("reject") != std::string::npos) {
            uploads_->put(key, {id, "rejected", 0});
            warn(std::format("Roblox rejected image '{}' (asset {}); it is not used and will not be uploaded again.", name, id));
            return rejected(id);
        }
        uploads_->put(key, {id, {}, 0});
        return assetUrl(id);
    } catch (const OpenCloudError& e) {
        if (progress_.cancel && progress_.cancel->load()) throw CancelledError();
        ++failedCount_;
        warn(std::format("Image upload '{}' failed: {}", name, e.what()));
        if (e.status() == 401 || e.status() == 403) throw;
        return {};
    }
}

std::string MapConverter::uploadAudio(const std::vector<uint8_t>& data, const std::string& ext, const std::string& name, bool& newUpload) {
    newUpload = false;
    if (!cloud_ || data.empty()) return {};
    std::string key = "aud:" + sha256Hex(data) + ":" + set_.creator.key();
    if (auto e = uploads_->get(key)) {
        ++cachedCount_;
        return assetUrl(e->assetId);
    }
    try {
        std::string id = cloud_->createAsset("Audio", name, kUploadDescription, set_.creator, data, sanitizeName(name) + "." + ext,
                                             ext == "mp3" ? "audio/mpeg" : "audio/wav");
        uploads_->put(key, {id, {}, 0});
        ++uploadCount_;
        newUpload = true;
        return assetUrl(id);
    } catch (const OpenCloudError& e) {
        if (progress_.cancel && progress_.cancel->load()) throw CancelledError();
        ++failedCount_;
        warn(std::format("Audio upload '{}' failed: {}", name, e.what()));
        return {};
    }
}

ContentChecker& MapConverter::checker() {
    std::lock_guard lock(checkerMutex_);
    if (!checker_) {
        checker_ = std::make_unique<ContentChecker>(cacheDirectory() / L"scan", set_.extraBlockedWords);
        if (!ContentChecker::ocrAvailable())
            warn("Content check: Windows text recognition is not available on this PC (no OCR language installed), so text in "
                 "images is not checked. Names, barcodes, QR codes and blood still are.");
    }
    return *checker_;
}

void MapConverter::addFlagged(FlaggedImage f) {
    std::lock_guard lock(warnMutex_);
    result_.flagged.push_back(std::move(f));
}

std::filesystem::path MapConverter::flaggedDir() const { return outDir_ / utf8ToPath(sanitizeName(job_.map) + "_flagged"); }

// ============================================================================
// Meshes
// ============================================================================

std::string MapConverter::addMesh(GlbMesh mesh, const Vec3& size) {
    std::vector<uint8_t> hashData;
    auto app = [&](const void* p, size_t n) {
        auto* b = static_cast<const uint8_t*>(p);
        hashData.insert(hashData.end(), b, b + n);
    };
    app(mesh.positions.data(), mesh.positions.size() * 4);
    app(mesh.uvs.data(), mesh.uvs.size() * 4);
    app(mesh.indices.data(), mesh.indices.size() * 4);
    std::string hash = sha256Hex(hashData).substr(0, 32);
    std::lock_guard lock(meshesMutex_);
    auto [it, inserted] = meshes_.try_emplace(hash);
    if (inserted) {
        it->second.hash = hash;
        it->second.nodeName = "m" + hash.substr(0, 20);
        mesh.name = it->second.nodeName;
        it->second.glb = std::move(mesh);
        it->second.size = size;
        it->second.initialSize = size;
    }
    return hash;
}

const std::vector<ModelPiece>& MapConverter::pieces(const std::string& modelPath, int skin, bool mirror, const std::vector<int>& drawCalls) {
    std::string key = std::format("{}|{}|{}", modelPath, skin, mirror ? 1 : 0);
    for (int dc : drawCalls) key += std::format(",{}", dc);
    auto it = pieceCache_.find(key);
    if (it != pieceCache_.end()) return it->second;
    auto& out = pieceCache_[key];
    auto mit = models_.find(modelPath);
    if (mit == models_.end() || !mit->second) return out;
    const ModelInfo& model = *mit->second;
    const size_t maxTris = kMaxMeshTriangles;
    int callIndex = -1;
    for (auto& mesh : model.meshes)
        for (auto& sm : mesh.subMeshes) {
            ++callIndex;
            if (!drawCalls.empty() && std::find(drawCalls.begin(), drawCalls.end(), callIndex) == drawCalls.end()) continue;
            std::string matPath = normalizeResourcePath(model.remapMaterial(sm.material, skin));
            MatInfo& mi = matInfo(matPath);
            if (mi.invisible || mi.sky || mi.effect) continue;
            mi.usedOnProps = true;
            size_t triCount = sm.indices.size() / 3;
            bool hasN = sm.normals.size() == sm.positions.size();
            bool hasUV = sm.uvs.size() == sm.positions.size();
            for (size_t start = 0; start < triCount; start += maxTris) {
                size_t end = std::min(triCount, start + maxTris);
                std::unordered_map<uint32_t, uint32_t> remap;
                std::vector<uint32_t> verts;
                std::vector<uint32_t> idx;
                Bounds b;
                for (size_t t = start; t < end; ++t)
                    for (int c = 0; c < 3; ++c) {
                        uint32_t vi = sm.indices[t * 3 + static_cast<size_t>(c)];
                        auto [rit, ins] = remap.try_emplace(vi, static_cast<uint32_t>(verts.size()));
                        if (ins) {
                            verts.push_back(vi);
                            Vec3 p = toVec3(sm.positions[vi]);
                            if (mirror) p.x = -p.x;
                            b.add(p);
                        }
                        idx.push_back(rit->second);
                    }
                if (mirror)
                    for (size_t t = 0; t + 2 < idx.size(); t += 3) std::swap(idx[t + 1], idx[t + 2]);
                Vec3 c = b.center();
                GlbMesh g;
                Bounds rb;
                for (uint32_t vi : verts) {
                    Vec3 p = toVec3(sm.positions[vi]);
                    if (mirror) p.x = -p.x;
                    Vec3 r = pos(p - c);
                    rb.add(r);
                    g.positions.insert(g.positions.end(), {static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.z)});
                    if (hasN) {
                        Vec3 n = toVec3(sm.normals[vi]);
                        if (mirror) n.x = -n.x;
                        Vec3 rn = normalize(dir(n));
                        g.normals.insert(g.normals.end(), {static_cast<float>(rn.x), static_cast<float>(rn.y), static_cast<float>(rn.z)});
                    }
                    if (hasUV) g.uvs.insert(g.uvs.end(), {sm.uvs[vi].x, sm.uvs[vi].y});
                }
                g.indices = std::move(idx);
                Vec3 size = rb.size();
                size = {std::max(size.x, 0.001), std::max(size.y, 0.001), std::max(size.z, 0.001)};
                ModelPiece piece;
                piece.meshHash = addMesh(std::move(g), size);
                piece.material = matPath;
                piece.center = c;
                piece.tint = sm.tint;
                out.push_back(std::move(piece));
            }
        }
    return out;
}

void MapConverter::buildMeshAssets() {
    // Props
    for (auto& p : props_) {
        checkCancel();
        bool mirror = p.transform.m.determinant() < 0;
        pieces(p.model, p.skin, mirror, p.drawCalls);
    }
    // World fallback meshes (already in Roblox space). Triangles of all world objects are pooled per surface and
    // spatial cell so fine detail becomes a few large meshes instead of thousands of tiny ones.
    const double cell = 256.0;
    const size_t maxTris = kMaxMeshTriangles;
    std::map<std::tuple<int, int, int, int>, std::vector<const GeoTriangle*>> pools;
    for (auto& obj : world_)
        for (auto& fm : obj.geo.meshes)
            for (auto& tri : fm.triangles) {
                Vec3 c = (tri.p[0] + tri.p[1] + tri.p[2]) / 3.0;
                pools[{fm.surface, static_cast<int>(std::floor(c.x / cell)), static_cast<int>(std::floor(c.y / cell)),
                       static_cast<int>(std::floor(c.z / cell))}]
                    .push_back(&tri);
            }
    for (auto& [key, tris] : pools) {
        checkCancel();
        int surface = std::get<0>(key);
        bool overlay = matInfo(surfaces_[static_cast<size_t>(surface)].material).overlay;
        // Source 2 renders overlays with a depth bias; Roblox has none, so the decal mesh is lifted off the surface instead.
        const double lift = overlay ? 0.04 : 0.0;
        for (size_t start = 0; start < tris.size(); start += maxTris) {
            size_t end = std::min(tris.size(), start + maxTris);
            Bounds b;
            for (size_t t = start; t < end; ++t)
                for (auto& p : tris[t]->p) b.add(p);
            Vec3 c = b.center();
            GlbMesh g;
            for (size_t t = start; t < end; ++t) {
                const auto& tri = *tris[t];
                Vec3 n = normalize(cross(tri.p[1] - tri.p[0], tri.p[2] - tri.p[0]));
                bool flip = lengthSq(tri.normalHint) > 0 && dot(n, tri.normalHint) < 0;
                if (flip) n = -n;
                int order[3] = {0, flip ? 2 : 1, flip ? 1 : 2};
                for (int k : order) {
                    Vec3 nn = lengthSq(tri.normalHint) > 0 ? tri.normalHint : n;
                    Vec3 p = tri.p[k] - c + nn * lift;
                    g.positions.insert(g.positions.end(), {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
                    g.normals.insert(g.normals.end(), {static_cast<float>(nn.x), static_cast<float>(nn.y), static_cast<float>(nn.z)});
                    g.uvs.insert(g.uvs.end(), {static_cast<float>(tri.uv[k].x), static_cast<float>(tri.uv[k].y)});
                    g.indices.push_back(static_cast<uint32_t>(g.indices.size()));
                }
            }
            Vec3 size = b.size();
            size = {std::max(size.x, 0.001), std::max(size.y, 0.001), std::max(size.z, 0.001)};
            std::string hash = addMesh(std::move(g), size);
            fallbackPieces_[-1].push_back({hash, c, surface, overlay});
        }
    }
    for (auto& obj : world_) obj.geo.meshes.clear();
    logInfo("Unique meshes: {}", meshes_.size());
}

void MapConverter::uploadMeshes() {
    std::vector<MeshAsset*> all;
    for (auto& [h, m] : meshes_) all.push_back(&m);
    std::sort(all.begin(), all.end(), [](auto* a, auto* b) { return a->hash < b->hash; });

    if (!cloud_) {
        // Export mode: write GLB batches next to the place file for manual import.
        std::error_code ec;
        std::filesystem::create_directories(assetDir_ / L"meshes", ec);
        std::vector<GlbMesh> batch;
        size_t bytes = 0;
        int n = 0;
        auto flush = [&] {
            if (batch.empty()) return;
            writeFileBytes(assetDir_ / L"meshes" / utf8ToPath(std::format("meshes_{:03}.glb", n++)), writeGlb(batch));
            batch.clear();
            bytes = 0;
        };
        for (auto* m : all) {
            batch.push_back(m->glb);
            bytes += m->glb.positions.size() * 4 * 3;
            if (batch.size() >= 64 || bytes > 24 * 1024 * 1024) flush();
        }
        flush();
        return;
    }

    std::string creatorKey = set_.creator.key();
    std::vector<MeshAsset*> pending;
    std::map<std::string, std::vector<MeshAsset*>> unresolved; // model id -> meshes
    for (auto* m : all) {
        if (auto e = uploads_->get(kMeshCachePrefix + m->hash + ":" + creatorKey)) {
            if (startsWith(e->assetId, "model:")) {
                unresolved[e->assetId.substr(6)].push_back(m);
            } else {
                m->meshUrl = assetUrl(e->assetId);
                auto v = parseFloatList(e->extra);
                if (v.size() >= 3) m->initialSize = {v[0], v[1], v[2]};
                ++cachedCount_;
            }
        } else {
            pending.push_back(m);
        }
    }

    std::atomic<bool> deliveryDenied{false};
    std::mutex resolveMutex;
    auto resolve = [&](const std::string& modelId, std::vector<MeshAsset*>& meshes) {
        if (!deliveryDenied) {
            try {
                auto content = cloud_->downloadAsset(modelId);
                auto parts = readModelMeshParts(content);
                std::lock_guard lock(resolveMutex);
                for (auto* m : meshes) {
                    const ReadInstance* found = nullptr;
                    for (auto& p : parts)
                        if (p.name == m->nodeName && !p.meshId.empty()) found = &p;
                    if (!found)
                        for (auto& p : parts)
                            if (startsWith(p.name, m->nodeName) && !p.meshId.empty()) found = &p;
                    if (!found && meshes.size() == 1 && parts.size() == 1 && !parts[0].meshId.empty()) found = &parts[0];
                    if (!found) continue;
                    m->meshUrl = normalizeAssetUrl(found->meshId);
                    if (found->initialSize) m->initialSize = {found->initialSize->x, found->initialSize->y, found->initialSize->z};
                    std::string id = m->meshUrl.substr(std::string("rbxassetid://").size());
                    uploads_->put(kMeshCachePrefix + m->hash + ":" + creatorKey,
                                  {id, std::format("{},{},{}", m->initialSize.x, m->initialSize.y, m->initialSize.z), 0});
                }
            } catch (const OpenCloudError& e) {
                if (progress_.cancel && progress_.cancel->load()) throw CancelledError();
                if (e.status() == 401 || e.status() == 403) {
                    if (!deliveryDenied.exchange(true))
                        warn(std::string(e.what()) + " Meshes will be resolved by the S2R runtime script / Studio plugin instead.");
                } else {
                    warn(std::format("Could not read uploaded model {}: {}", modelId, e.what()));
                }
            } catch (const std::exception& e) {
                warn(std::format("Could not parse uploaded model {}: {}", modelId, e.what()));
            }
        }
        std::lock_guard lock(resolveMutex);
        for (auto* m : meshes)
            if (m->meshUrl.empty()) {
                m->pendingModel = modelId;
                uploads_->put(kMeshCachePrefix + m->hash + ":" + creatorKey, {"model:" + modelId, {}, 0});
            }
    };

    for (auto& [modelId, meshes] : unresolved) {
        checkCancel();
        resolve(modelId, meshes);
    }

    // Batch pending meshes into GLB model uploads.
    std::vector<std::vector<MeshAsset*>> batches;
    {
        std::vector<MeshAsset*> cur;
        size_t bytes = 0;
        for (auto* m : pending) {
            size_t sz = (m->glb.positions.size() + m->glb.normals.size() + m->glb.uvs.size() + m->glb.indices.size()) * 4;
            if (!cur.empty() && (cur.size() >= 40 || bytes + sz > 14 * 1024 * 1024)) {
                batches.push_back(std::move(cur));
                cur.clear();
                bytes = 0;
            }
            cur.push_back(m);
            bytes += sz;
        }
        if (!cur.empty()) batches.push_back(std::move(cur));
    }
    std::atomic<size_t> done{0};
    parallelFor(batches.size(), static_cast<unsigned>(std::clamp(set_.uploadThreads, 1, 3)), [&](size_t bi) {
        checkCancel();
        auto& batch = batches[bi];
        std::vector<GlbMesh> glbs;
        for (auto* m : batch) glbs.push_back(m->glb);
        auto glb = writeGlb(glbs);
        std::string name = std::format("{} meshes {}", job_.map, bi + 1);
        try {
            std::string modelId = cloud_->createAsset("Model", name.substr(0, 50), kUploadDescription, set_.creator, glb,
                                                      "meshes.glb", "model/gltf-binary");
            ++uploadCount_;
            resolve(modelId, batch);
        } catch (const OpenCloudError& e) {
            if (progress_.cancel && progress_.cancel->load()) throw CancelledError();
            ++failedCount_;
            warn(std::format("Mesh batch upload failed: {}", e.what()));
            if (e.status() == 401 || e.status() == 403) throw;
        }
        size_t d = ++done;
        if (progress_.report)
            progress_.report(std::format("Uploading meshes ({}/{} batches)", d, batches.size()), 0.6 + 0.2 * d / std::max<size_t>(1, batches.size()));
    });
}

// ============================================================================
// Place building
// ============================================================================

// PBR maps and self-illumination on a world part's Texture. All of it is stored in the place file; Roblox shows the
// maps once Studio has built the Texture's texture pack (the plugin's Finalize Map / Apply PBR does that in a
// published place). Until then the color image shows as usual.
void MapConverter::applyTextureMaps(rbx::Instance& t, const MatInfo& mi, bool mirrored) {
    const std::string& normal = mirrored ? mi.mirrorNormalUrl : mi.normalUrl;
    const std::string& rough = mirrored ? mi.mirrorRoughnessUrl : mi.roughnessUrl;
    const std::string& metal = mirrored ? mi.mirrorMetalnessUrl : mi.metalnessUrl;
    const std::string& emissive = mirrored ? mi.mirrorEmissiveUrl : mi.emissiveUrl;
    if (!normal.empty()) t.set("NormalMap", rbx::ContentId{normal});
    if (!rough.empty()) t.set("RoughnessMap", rbx::ContentId{rough});
    if (!metal.empty()) t.set("MetalnessMap", rbx::ContentId{metal});
    if (!emissive.empty() && mi.emissiveStrength > 0) {
        t.set("EmissiveMaskContent", rbx::ContentUri{emissive});
        t.set("EmissiveStrength", static_cast<float>(mi.emissiveStrength));
        t.set("EmissiveTint", rbx::toColor3(mi.emissiveTint.x, mi.emissiveTint.y, mi.emissiveTint.z));
    }
    if (!normal.empty() || !rough.empty() || !metal.empty() || !emissive.empty()) t.setAttribute("S2R_Pbr", true);
}

void MapConverter::applyPartAppearance(Instance& part, const Surface& s, bool world) {
    MatInfo& mi = matInfo(s.material);
    Vec3 color = cmul(s.tint, mi.tint);
    bool useVariant = world && set_.appearance == AppearanceMode::MaterialVariants && !mi.imageUrl.empty() && !mi.alphaTest;
    bool useTexture = world && set_.appearance == AppearanceMode::Textures && !mi.imageUrl.empty() && !mi.alphaTest;
    if (!useVariant) color = cmul(color, mi.avgColor);
    uint32_t material = useVariant ? variantBaseMaterial(mi)
                        : useTexture ? enums::SmoothPlastic // the Texture covers the face; no Roblox material pattern on the edges
                                     : (mi.baseMaterial == enums::Glass && !mi.translucent ? enums::SmoothPlastic : mi.baseMaterial);
    part.set("Material", EnumValue{material});
    part.set("MaterialVariantSerialized", useVariant ? mi.variantName : std::string());
    part.set("Color3uint8", toColor3u8(color.x, color.y, color.z));
    float transparency = 0;
    if (mi.additive) transparency = 0.7f;
    else if (mi.translucent) transparency = static_cast<float>(std::clamp(1.0 - mi.avgAlpha * mi.opacity, 0.15, 0.85));
    part.set("Transparency", transparency);
}

namespace {
void basePartProps(Instance& p, const CFrame& cf, const Vec3& size, bool collide) {
    p.set("Anchored", true);
    p.set("CFrame", toCFrame(cf));
    p.set("size", toV3(size));
    p.set("CanCollide", collide);
    p.set("CanTouch", false);
    p.set("CastShadow", true);
    p.set("TopSurface", EnumValue{enums::Smooth});
    p.set("BottomSurface", EnumValue{enums::Smooth});
}
} // namespace

Instance* MapConverter::makeMeshPart(Instance* parent, const MeshAsset& mesh, const CFrame& cf, const Vec3& size, const std::string& material,
                                     const Vec3& tint, bool collide, uint32_t fidelity, const std::string& name) {
    Instance* p = parent->add("MeshPart", name);
    Vec3 sz{std::max(size.x, 0.001), std::max(size.y, 0.001), std::max(size.z, 0.001)};
    basePartProps(*p, cf, sz, collide);
    MatInfo& mi = matInfo(material);
    p->set("MeshId", ContentId{mesh.meshUrl});
    p->set("TextureID", ContentId{mi.imageUrl});
    p->set("InitialSize", toV3(mesh.initialSize));
    p->set("CollisionFidelity", EnumValue{fidelity});
    p->set("RenderFidelity", EnumValue{enums::RF_Automatic});
    p->set("DoubleSided", mi.alphaTest || mi.translucent);
    Surface s{material, tint};
    applyPartAppearance(*p, s, false);
    if (!mi.imageUrl.empty()) {
        Vec3 c = cmul(tint, mi.tint);
        p->set("Color3uint8", toColor3u8(c.x, c.y, c.z));
        // Roblox only alpha-blends a MeshPart's TextureID when the part itself is slightly transparent (verified in
        // Studio: at 0 the texture alpha is ignored and decals render as opaque patches).
        if (mi.keepAlpha && mi.avgAlpha < 0.99 && !mi.additive) p->set("Transparency", 0.02f);
        // SurfaceAppearance carries the PBR maps (MaterialVariants tile per face and ignore mesh UVs) and gives
        // alpha-tested materials a clean cutout.
        bool hasMaps = !mi.roughnessUrl.empty() || !mi.metalnessUrl.empty() || !mi.normalUrl.empty() || !mi.emissiveUrl.empty();
        if (hasMaps || mi.alphaTest || mi.translucent) {
            Vec3 tintClamped{std::min(c.x, 1.0), std::min(c.y, 1.0), std::min(c.z, 1.0)};
            bool alpha = mi.alphaTest || mi.translucent;
            if (set_.surfaceAppearance == SurfaceAppearanceMode::InPlaceFile) {
                Instance* sa = p->add("SurfaceAppearance", "SurfaceAppearance");
                sa->set("ColorMap", ContentId{mi.imageUrl});
                if (!mi.normalUrl.empty()) sa->set("NormalMap", ContentId{mi.normalUrl});
                if (!mi.roughnessUrl.empty()) sa->set("RoughnessMap", ContentId{mi.roughnessUrl});
                if (!mi.metalnessUrl.empty()) sa->set("MetalnessMap", ContentId{mi.metalnessUrl});
                sa->set("AlphaMode", EnumValue{alpha ? enums::Alpha_Transparency : enums::Alpha_Overlay});
                sa->set("Color", toColor3(tintClamped.x, tintClamped.y, tintClamped.z));
                sa->setAttribute("S2R_Pbr", true); // Finalize Map / Apply PBR rebuild its texture pack if needed
                if (!mi.emissiveUrl.empty()) {
                    sa->set("EmissiveMaskContent", ContentUri{mi.emissiveUrl});
                    sa->set("EmissiveStrength", static_cast<float>(mi.emissiveStrength));
                    sa->set("EmissiveTint", toColor3(mi.emissiveTint.x, mi.emissiveTint.y, mi.emissiveTint.z));
                }
            } else if (set_.surfaceAppearance == SurfaceAppearanceMode::StudioPlugin) {
                // Read by the Studio plugin's "Finalize Map", which creates the SurfaceAppearances gradually.
                p->setAttribute("S2R_SA_ColorMap", mi.imageUrl);
                if (!mi.normalUrl.empty()) p->setAttribute("S2R_SA_NormalMap", mi.normalUrl);
                if (!mi.roughnessUrl.empty()) p->setAttribute("S2R_SA_RoughnessMap", mi.roughnessUrl);
                if (!mi.metalnessUrl.empty()) p->setAttribute("S2R_SA_MetalnessMap", mi.metalnessUrl);
                p->setAttribute("S2R_SA_AlphaMode", std::string(alpha ? "Transparency" : "Overlay"));
                p->setAttribute("S2R_SA_Color", toColor3(tintClamped.x, tintClamped.y, tintClamped.z));
                if (!mi.emissiveUrl.empty()) {
                    p->setAttribute("S2R_SA_EmissiveMask", mi.emissiveUrl);
                    p->setAttribute("S2R_SA_EmissiveStrength", static_cast<float>(mi.emissiveStrength));
                    p->setAttribute("S2R_SA_EmissiveTint", toColor3(mi.emissiveTint.x, mi.emissiveTint.y, mi.emissiveTint.z));
                }
            }
        }
    }
    if (!mesh.pendingModel.empty()) {
        p->setAttribute("S2R_PendingModel", mesh.pendingModel);
        p->setAttribute("S2R_MeshName", mesh.nodeName);
    } else if (mesh.meshUrl.empty()) {
        p->setAttribute("S2R_MeshHash", mesh.hash);
    }
    if (collide && fidelity != enums::CF_Box) p->setAttribute("S2R_FixCollision", true);
    ++result_.meshParts;
    return p;
}

void MapConverter::buildWorldInstances() {
    Instance* worldFolder = mapModel_->add("Folder", "World");
    size_t unionIndex = 0;
    for (size_t wi = 0; wi < world_.size(); ++wi) {
        checkCancel();
        auto& obj = world_[wi];
        if (obj.geo.parts.empty()) continue;
        Instance* folder = worldFolder->add("Folder", sanitizeName(obj.name));

        std::map<int, std::vector<const PartSpec*>> bySurface;
        for (auto& p : obj.geo.parts) bySurface[p.surface].push_back(&p);
        for (auto& [surf, list] : bySurface) {
            const Surface& s = surfaces_[static_cast<size_t>(surf)];
            MatInfo& mi = matInfo(s.material);
            // A union drops its parts' Textures, so in Textures mode only untextured surfaces are grouped for unions.
            bool textured = set_.appearance == AppearanceMode::Textures && !mi.imageUrl.empty() && !mi.alphaTest;
            bool canUnion = set_.unions && !mi.alphaTest && !mi.translucent && !mi.additive && !textured;
            std::vector<const PartSpec*> sorted = list;
            std::sort(sorted.begin(), sorted.end(), [](auto* a, auto* b) { return morton(a->cframe.p) < morton(b->cframe.p); });
            size_t chunk = static_cast<size_t>(std::max(2, set_.maxPartsPerUnion));
            for (size_t start = 0; start < sorted.size(); start += chunk) {
                size_t end = std::min(sorted.size(), start + chunk);
                Instance* parent = folder;
                if (canUnion && end - start >= 2) {
                    parent = folder->add("Folder", std::format("Union{}", ++unionIndex));
                    parent->addTag("S2R_Union");
                    ++result_.unionGroups;
                }
                // Compiled maps merge Hammer's solids per material, so a Part is named after its material (or its brush
                // entity); the solids' own names are not in the map.
                const std::string partName = obj.partName.empty() ? sanitizeName(baseName(s.material)) : obj.partName;
                for (size_t i = start; i < end; ++i) {
                    const PartSpec& ps = *sorted[i];
                    bool wedge = ps.kind == PartSpec::Kind::Wedge;
                    Instance* p = parent->add(wedge ? "WedgePart" : "Part", partName);
                    basePartProps(*p, ps.cframe, ps.size, true);
                    if (!wedge) p->set("shape", EnumValue{enums::Block});
                    applyPartAppearance(*p, s, true);
                    if (set_.partTextures() && !mi.imageUrl.empty() && !mi.alphaTest && (ps.textured || textured)) {
                        // Textures mode: the part's final look. MaterialVariants mode: a preview "S2R_Texture", visible
                        // without publishing, that the Studio plugin / Cloud finalize removes once the variants render.
                        Instance* t = p->add("Texture", textured ? "Texture" : "S2R_Texture");
                        t->set("Face", EnumValue{wedge ? enums::Right : enums::Top});
                        bool mirrored = false;
                        if (ps.textured) {
                            const std::string& flipped = mi.flipUrl[ps.textureFlip & 3];
                            mirrored = ps.textureFlip && !flipped.empty();
                            t->set("Texture", ContentId{mirrored ? flipped : mi.imageUrl});
                            if (ps.textureRotation != 0) t->set("Rotation", static_cast<float>(ps.textureRotation));
                            t->set("StudsPerTileU", static_cast<float>(ps.studsPerTileU));
                            t->set("StudsPerTileV", static_cast<float>(ps.studsPerTileV));
                            t->set("OffsetStudsU", static_cast<float>(ps.offsetU));
                            t->set("OffsetStudsV", static_cast<float>(ps.offsetV));
                        } else {
                            // No usable source UVs on this piece: tile at the material's scale.
                            t->set("Texture", ContentId{mi.imageUrl});
                            t->set("StudsPerTileU", static_cast<float>(mi.studsPerTile));
                            t->set("StudsPerTileV", static_cast<float>(mi.studsPerTile));
                        }
                        Vec3 c = cmul(s.tint, mi.tint);
                        t->set("Color3", toColor3(std::min(c.x, 1.0), std::min(c.y, 1.0), std::min(c.z, 1.0)));
                        Vec3 avg = cmul(c, mi.avgColor); // shows on the thin edges and before the image loads
                        p->set("Color3uint8", toColor3u8(avg.x, avg.y, avg.z));
                        if (textured && set_.surfaceAppearance != SurfaceAppearanceMode::Off) applyTextureMaps(*t, mi, mirrored);
                    }
                    if (mi.alphaTest && !mi.imageUrl.empty()) {
                        p->set("Transparency", 1.0f);
                        Instance* t = p->add("Texture", "Texture");
                        t->set("Texture", ContentId{mi.imageUrl});
                        t->set("Face", EnumValue{wedge ? enums::Right : enums::Top});
                        t->set("StudsPerTileU", static_cast<float>(mi.studsPerTile));
                        t->set("StudsPerTileV", static_cast<float>(mi.studsPerTile));
                        Vec3 c = cmul(s.tint, mi.tint);
                        t->set("Color3", toColor3(c.x, c.y, c.z));
                    }
                    ++result_.parts;
                }
            }
        }
    }
    if (auto fb = fallbackPieces_.find(-1); fb != fallbackPieces_.end()) {
        Instance* meshFolder = worldFolder->add("Folder", "Meshes");
        for (auto& piece : fb->second) {
            auto& mesh = meshes_.at(piece.hash);
            const Surface& s = surfaces_[static_cast<size_t>(piece.surface)];
            // A decal whose texture was held back would only be a solid-colour quad.
            if (piece.overlay && matInfo(s.material).heldBack) continue;
            CFrame cf;
            cf.p = piece.center;
            Instance* mp = makeMeshPart(meshFolder, mesh, cf, mesh.size, s.material, s.tint, !piece.overlay,
                                        piece.overlay ? enums::CF_Box : enums::CF_Precise, baseName(s.material));
            if (piece.overlay) {
                mp->set("CastShadow", false);
                mp->set("CanQuery", false);
            }
        }
    }
}

void MapConverter::buildPropInstances() {
    if (props_.empty()) return;
    Instance* folder = mapModel_->add("Folder", "Props");
    for (auto& p : props_) {
        checkCancel();
        Mat3 M = p.transform.m;
        bool mirror = M.determinant() < 0;
        const auto& ps = pieces(p.model, p.skin, mirror, p.drawCalls);
        if (ps.empty()) continue;
        if (mirror)
            for (int r = 0; r < 3; ++r) M.m[r][0] = -M.m[r][0];
        Vec3 c0 = M.column(0), c1 = M.column(1), c2 = M.column(2);
        double sx = length(c0), sy = length(c1), sz = length(c2);
        if (sx < 1e-9 || sy < 1e-9 || sz < 1e-9) continue;
        Mat3 R = orthonormalize(Mat3::fromColumns(c0 / sx, c1 / sy, c2 / sz));
        // A prop with several meshes (one per material) becomes one Model; every mesh is named after the prop.
        Instance* parent = folder;
        if (ps.size() > 1) parent = folder->add("Model", p.name);
        for (auto& piece : ps) {
            if (const MatInfo& pm = matInfo(piece.material); pm.heldBack && (pm.overlay || pm.alphaTest || pm.translucent)) continue;
            auto& mesh = meshes_.at(piece.meshHash);
            Vec3 sc{piece.center.x * sx, piece.center.y * sy, piece.center.z * sz};
            CFrame cf;
            cf.r = conj(R);
            cf.p = pos(R * sc + p.transform.t);
            Vec3 size{mesh.size.x * sx, mesh.size.y * sz, mesh.size.z * sy};
            double maxDim = std::max({size.x, size.y, size.z});
            bool collide = set_.propCollision && maxDim > 1.0;
            // Merged prop models hold many scattered instances: a hull would block the space between them.
            // Props baked into world-node models are many props merged into one mesh: one hull around them would block
            // the space between them.
            uint32_t fidelity = isWorldModel(p.model) ? enums::CF_Precise : (maxDim < 2.0 ? enums::CF_Box : enums::CF_Hull);
            makeMeshPart(parent, mesh, cf, size, piece.material, cmul(piece.tint, p.tint), collide, fidelity, p.name);
        }
    }
}

void MapConverter::buildPlace() {
    root_ = std::make_unique<Instance>("DataModel", "DataModel");
    workspace_ = root_->add("Workspace", "Workspace");
    workspace_->setService(true);
    lighting_ = root_->add("Lighting", "Lighting");
    lighting_->setService(true);
    materialService_ = root_->add("MaterialService", "MaterialService");
    materialService_->setService(true);
    materialService_->set("Use2022Materials", true);
    soundService_ = root_->add("SoundService", "SoundService");
    soundService_->setService(true);
    replicatedStorage_ = root_->add("ReplicatedStorage", "ReplicatedStorage");
    replicatedStorage_->setService(true);
    serverScripts_ = root_->add("ServerScriptService", "ServerScriptService");
    serverScripts_->setService(true);
    Instance* starterPlayer = root_->add("StarterPlayer", "StarterPlayer");
    starterPlayer->setService(true);
    starterPlayerScripts_ = starterPlayer->add("StarterPlayerScripts", "StarterPlayerScripts");

    mapModel_ = workspace_->add("Folder", sanitizeName(job_.map));
    mapModel_->setAttribute("S2R_Map", job_.map);
    mapModel_->setAttribute("S2R_Game", job_.mod);
    mapModel_->setAttribute("S2R_UnitsPerStud", set_.unitsPerStud);
    mapModel_->setAttribute("S2R_BuildId", buildId_);

    // Material variants for world surfaces
    if (set_.appearance == AppearanceMode::MaterialVariants) {
        for (auto& [path, mi] : mats_) {
            if (!mi.usedOnWorld || mi.imageUrl.empty() || mi.alphaTest) continue;
            Instance* v = materialService_->add("MaterialVariant", mi.variantName);
            v->set("BaseMaterial", EnumValue{variantBaseMaterial(mi)});
            v->set("ColorMap", ContentId{mi.imageUrl});
            if (!mi.normalUrl.empty()) v->set("NormalMap", ContentId{mi.normalUrl});
            if (!mi.roughnessUrl.empty()) v->set("RoughnessMap", ContentId{mi.roughnessUrl});
            if (!mi.metalnessUrl.empty()) v->set("MetalnessMap", ContentId{mi.metalnessUrl});
            v->set("StudsPerTile", static_cast<float>(mi.studsPerTile));
            v->set("MaterialPattern", EnumValue{enums::Pattern_Regular});
            v->setAttribute("S2R_Material", path);
        }
    }

    buildWorldInstances();
    buildPropInstances();
    buildEnvironment();
    if (set_.includeSoundscapes) buildSoundscapes();
    if (set_.includeSpawn) buildSpawn();

    if (worldBounds_.valid()) workspace_->set("FallenPartsDestroyHeight", static_cast<float>(std::min(-500.0, worldBounds_.min.y - 200.0)));

    Instance* runtime = serverScripts_->add("Script", "S2R_Runtime");
    runtime->set("Source", ProtectedString{std::string(reinterpret_cast<const char*>(embedded::kRuntimeScript), embedded::kRuntimeScriptSize)});
    runtime->setAttribute("RunUnions", set_.unions && set_.runtimeUnions);
    runtime->setAttribute("ResolveMeshes", true);
    runtime->setAttribute("FixCollisions", true);
    runtime->setAttribute("SolveSun", true);
}

void MapConverter::writeOutput() {
    auto file = outDir_ / utf8ToPath(sanitizeName(job_.map) + (set_.xmlOutput ? ".rbxlx" : ".rbxl"));
    if (set_.xmlOutput) {
        writeFileText(file, writeXml(*root_));
    } else {
        writeFileBytes(file, writeBinary(*root_));
    }
    result_.placeFile = file;
    logInfo("Wrote {} ({}; {} instances)", pathToUtf8(file), formatBytes(std::filesystem::file_size(file)), root_->descendantCount());
}

void MapConverter::publish() {
    if (!cloud_) {
        warn("Publishing skipped: no API key / creator configured.");
        return;
    }
    if (set_.universeId.empty() || set_.placeId.empty()) {
        warn("Publishing skipped: universe id and place id are required.");
        return;
    }
    auto bytes = readFileBytes(result_.placeFile);
    // With cloud finishing the converted place is stored as a saved version first; the finished place is saved (or
    // published live) from Roblox afterwards.
    bool live = set_.publishLive && !set_.cloudFinalize;
    result_.publishedVersion = cloud_->publishPlace(set_.universeId, set_.placeId, bytes, set_.xmlOutput, live);
    logInfo("Published {} to place {} (version {})", job_.map, set_.placeId, result_.publishedVersion);
}

void MapConverter::cloudFinish() {
    CloudFinalizeOptions o;
    o.universeId = set_.universeId;
    o.placeId = set_.placeId;
    o.buildId = buildId_;
    o.publishLive = set_.publishLive;
    o.unions = set_.cloudUnions;
    o.pbr = set_.surfaceAppearance == SurfaceAppearanceMode::StudioPlugin;
    o.cancel = progress_.cancel;
    o.report = [this](const std::string& name, double f) {
        if (progress_.report) progress_.report("Finishing on Roblox: " + name, 0.93 + 0.07 * std::clamp(f, 0.0, 1.0));
    };
    stage("Finishing on Roblox", 0.93);
    CloudFinalizeResult r = cloudFinalize(*cloud_, o);
    checkCancel();
    if (!r.ok) {
        warn("Finishing on Roblox failed: " + r.error + ". The converted place is published; open it in Studio and use the "
             "Source2ToRoblox plugin's Finalize Map, or fix the problem and convert again.");
        return;
    }
    result_.cloudFinalized = true;
}

std::string uploadApprovedImage(OpenCloudClient& cloud, const Creator& creator, const std::vector<uint8_t>& png, const std::string& name,
                                bool& rejected) {
    rejected = false;
    AssetCache& cache = uploadCache();
    std::string key = "img:" + sha256Hex(png) + ":" + creator.key();
    if (auto e = cache.get(key)) {
        rejected = e->extra == "rejected";
        return rejected ? std::string() : e->assetId;
    }
    std::string moderation;
    std::string id = cloud.createAsset("Image", name, kUploadDescription, creator, png, sanitizeName(name) + ".png", "image/png", &moderation);
    rejected = toLower(moderation).find("reject") != std::string::npos;
    cache.put(key, {id, rejected ? "rejected" : "", 0});
    cache.save();
    logInfo("Approved image '{}' uploaded as {}{}", name, id, rejected ? " (rejected by Roblox)" : "");
    return rejected ? std::string() : id;
}

std::vector<std::pair<std::string, std::string>> meshIdsInModel(const std::vector<uint8_t>& raw) {
    std::vector<std::pair<std::string, std::string>> out;
    for (auto& r : readModelMeshParts(raw)) out.emplace_back(r.name, normalizeAssetUrl(r.meshId));
    return out;
}

ConvertResult convertMap(const MapJob& job, const ConvertSettings& settings, const ConvertProgress& progress) {
    MapConverter c(job, settings, progress);
    return c.run();
}

// ============================================================================
// Settings JSON
// ============================================================================

std::string settingsToJson(const ConvertSettings& s, bool includeSecrets) {
    json j = {
        {"unitsPerStud", s.unitsPerStud},     {"partThickness", s.partThickness},   {"detectSolids", s.detectSolids},
        {"mergeRectangles", s.mergeRectangles}, {"meshFallback", s.meshFallback},   {"fallbackMinParts", s.fallbackMinParts}, {"minPartArea", s.minPartArea},
        {"unions", s.unions},                 {"maxPartsPerUnion", s.maxPartsPerUnion}, {"runtimeUnions", s.runtimeUnions},
        {"appearance", static_cast<int>(s.appearance)}, {"maxTextureSize", s.maxTextureSize}, {"uploadNormalMaps", s.uploadNormalMaps},
        {"uploadPbrMaps", s.uploadPbrMaps},   {"previewTextures", s.previewTextures},   {"surfaceAppearanceMode", static_cast<int>(s.surfaceAppearance)},
        {"includeProps", s.includeProps},     {"includeBrushEntities", s.includeBrushEntities}, {"propCollision", s.propCollision},
        {"includeLights", s.includeLights},   {"maxLights", s.maxLights},           {"lightBrightness", s.lightBrightness},
        {"lightRange", s.lightRange},         {"includeSky", s.includeSky},         {"skyResolution", s.skyResolution},
        {"includeFog", s.includeFog},         {"includePostEffects", s.includePostEffects}, {"includeSoundscapes", s.includeSoundscapes},
        {"uploadAudio", s.uploadAudio},       {"maxAudioUploads", s.maxAudioUploads}, {"includeSpawn", s.includeSpawn},
        {"upload", s.upload},                 {"xmlOutput", s.xmlOutput},           {"outputDir", pathToUtf8(s.outputDir)},
        {"uploadThreads", s.uploadThreads},   {"publish", s.publish},               {"publishLive", s.publishLive},
        {"universeId", s.universeId},         {"placeId", s.placeId},               {"creatorIsGroup", s.creator.isGroup},
        {"creatorId", s.creator.id},          {"cloudFinalize", s.cloudFinalize},   {"cloudUnions", s.cloudUnions},
        {"contentCheck", static_cast<int>(s.contentCheck)}, {"extraBlockedWords", s.extraBlockedWords},
        {"allowedImages", s.allowedImages},
    };
    if (includeSecrets) j["apiKey"] = s.apiKey;
    return j.dump(2);
}

void settingsFromJson(const std::string& text, ConvertSettings& s) {
    json j = json::parse(text, nullptr, false);
    if (!j.is_object()) return;
    auto get = [&](const char* k, auto& v) {
        if (j.contains(k)) {
            try {
                v = j[k].get<std::remove_reference_t<decltype(v)>>();
            } catch (...) {
            }
        }
    };
    get("unitsPerStud", s.unitsPerStud);
    get("partThickness", s.partThickness);
    get("detectSolids", s.detectSolids);
    get("mergeRectangles", s.mergeRectangles);
    get("meshFallback", s.meshFallback);
    get("fallbackMinParts", s.fallbackMinParts);
    get("minPartArea", s.minPartArea);
    get("unions", s.unions);
    get("maxPartsPerUnion", s.maxPartsPerUnion);
    get("runtimeUnions", s.runtimeUnions);
    int appearance = static_cast<int>(s.appearance);
    get("appearance", appearance);
    s.appearance = static_cast<AppearanceMode>(std::clamp(appearance, 0, 2));
    get("maxTextureSize", s.maxTextureSize);
    get("uploadNormalMaps", s.uploadNormalMaps);
    get("uploadPbrMaps", s.uploadPbrMaps);
    get("previewTextures", s.previewTextures);
    int saMode = static_cast<int>(s.surfaceAppearance);
    get("surfaceAppearanceMode", saMode);
    s.surfaceAppearance = static_cast<SurfaceAppearanceMode>(std::clamp(saMode, 0, 2));
    get("includeProps", s.includeProps);
    get("includeBrushEntities", s.includeBrushEntities);
    get("propCollision", s.propCollision);
    get("includeLights", s.includeLights);
    get("maxLights", s.maxLights);
    get("lightBrightness", s.lightBrightness);
    get("lightRange", s.lightRange);
    get("includeSky", s.includeSky);
    get("skyResolution", s.skyResolution);
    get("includeFog", s.includeFog);
    get("includePostEffects", s.includePostEffects);
    get("includeSoundscapes", s.includeSoundscapes);
    get("uploadAudio", s.uploadAudio);
    get("maxAudioUploads", s.maxAudioUploads);
    get("includeSpawn", s.includeSpawn);
    get("upload", s.upload);
    get("xmlOutput", s.xmlOutput);
    std::string out = pathToUtf8(s.outputDir);
    get("outputDir", out);
    s.outputDir = utf8ToPath(out);
    get("uploadThreads", s.uploadThreads);
    get("publish", s.publish);
    get("publishLive", s.publishLive);
    get("universeId", s.universeId);
    get("placeId", s.placeId);
    get("creatorIsGroup", s.creator.isGroup);
    get("creatorId", s.creator.id);
    get("cloudFinalize", s.cloudFinalize);
    get("cloudUnions", s.cloudUnions);
    int contentCheck = static_cast<int>(s.contentCheck);
    get("contentCheck", contentCheck);
    s.contentCheck = static_cast<ContentCheckMode>(std::clamp(contentCheck, 0, 3));
    get("extraBlockedWords", s.extraBlockedWords);
    get("allowedImages", s.allowedImages);
    get("apiKey", s.apiKey);
}

} // namespace s2r
