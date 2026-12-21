#pragma once
// Internal state shared by the converter translation units.
#include "convert/ContentCheck.h"
#include "convert/AssetCache.h"
#include "convert/Converter.h"
#include "convert/Glb.h"
#include "convert/WorldGeometry.h"
#include "roblox/Instance.h"
#include "roblox/OpenCloud.h"
#include "source2/FileSystem.h"
#include "source2/Model.h"
#include "source2/World.h"

#include <atomic>
#include <cctype>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace s2r {

class Texture;

// Runs fn(i) for i in [0, n) on `threads` workers. Rethrows the first exception.
template <class F>
void parallelFor(size_t n, unsigned threads, F&& fn) {
    if (n == 0) return;
    threads = std::max(1u, std::min<unsigned>(threads, static_cast<unsigned>(n)));
    if (threads == 1) {
        for (size_t i = 0; i < n; ++i) fn(i);
        return;
    }
    std::atomic<size_t> next{0};
    std::exception_ptr error;
    std::mutex errorMutex;
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            for (;;) {
                size_t i = next++;
                if (i >= n) break;
                try {
                    fn(i);
                } catch (...) {
                    std::lock_guard lock(errorMutex);
                    if (!error) error = std::current_exception();
                    next = n;
                }
            }
        });
    for (auto& t : pool) t.join();
    if (error) std::rethrow_exception(error);
}

// File/instance name safe subset of a string (keeps the tail when too long).
inline std::string sanitizeName(std::string s, size_t maxLen = 60) {
    for (auto& c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) c = '_';
    if (s.size() > maxLen) s = s.substr(s.size() - maxLen);
    return s;
}

// "materials/foo/bar.vmat" -> "bar"
std::string baseName(const std::string& path);

struct CancelledError : std::exception {
    const char* what() const noexcept override { return "cancelled"; }
};

struct MatInfo {
    std::string path;
    bool loaded = false;
    bool invisible = false;
    bool sky = false;
    bool translucent = false;
    bool alphaTest = false;
    bool additive = false;
    bool selfIllum = false;
    bool effect = false;    // particles / smoke / additive glow cards: not converted
    bool overlay = false;   // decals and overlays: non-colliding MeshParts lifted slightly off the surface
    bool meshOnly = false;  // keeps its UVs and alpha as a MeshPart instead of becoming Parts (decals, cutouts, glass)
    bool heldBack = false;  // its color texture was held back by the content check (not uploaded)
    double opacity = 1.0;
    std::string surfaceProp;
    std::string colorTex, normalTex;
    Vec3 tint{1, 1, 1};
    uint32_t baseMaterial = rbx::enums::Plastic;
    // texture results
    bool keepAlpha = false;
    Vec3 avgColor{0.7, 0.7, 0.7};
    double avgAlpha = 1.0;
    std::string imageUrl;   // rbxassetid://...
    std::string normalUrl;
    std::filesystem::path pngFile;
    // PBR sources. Channel: 0-3 = R,G,B,A; 5 = max(R,G,B) (grayscale or single-channel masks);
    // 6 = roughness packed into a HemiOct normal map (channel read from the texture's codec info).
    std::string roughTex, metalTex;
    int roughChannel = -1, metalChannel = -1;
    double metalConstant = 0;        // used when there is no metalness texture
    std::string pbrSource;           // "orm", "rma", "mra", "native" (for logs)
    std::string roughnessUrl, metalnessUrl;
    uint8_t flipsNeeded = 0;          // bit (1 << flip) for mirrored image copies used by world part Textures
    std::string flipUrl[4];           // [flip] -> mirrored copy of the color image (index 0 unused)
    // Horizontally mirrored copies of the maps, for world part Textures that use flipUrl[1].
    std::string mirrorNormalUrl, mirrorRoughnessUrl, mirrorMetalnessUrl, mirrorEmissiveUrl;
    std::filesystem::path roughnessFile, metalnessFile;
    // Self-illumination (F_SELF_ILLUM with a g_tSelfIllumMask) -> SurfaceAppearance emission on MeshParts.
    std::string emissiveTex;          // mask texture (read as channel 5: the brightest of R, G, B)
    Vec3 emissiveTint{1, 1, 1};       // g_vSelfIllumTint
    double emissiveStrength = 0;      // g_flSelfIllumScale * 2^g_flSelfIllumBrightness (stops), capped
    std::string emissiveUrl;
    std::filesystem::path emissiveFile;
    // world usage
    bool usedOnWorld = false;
    bool usedOnProps = false;
    std::vector<std::pair<double, double>> density; // (studs per tile, weight)
    double studsPerTile = 8.0;
    std::string variantName;
};

struct Surface {
    std::string material; // normalized material path
    Vec3 tint{1, 1, 1};
};

struct MeshAsset {
    std::string hash;
    GlbMesh glb;
    Vec3 size;            // native extents (studs, Roblox axes)
    std::string meshUrl;  // rbxassetid://...
    Vec3 initialSize;
    std::string pendingModel; // model asset id when the mesh id could not be resolved yet
    std::string nodeName;
};

struct ModelPiece {
    std::string meshHash;
    std::string material;
    Vec3 center;   // model space (Source units, mirrored if needed)
    Vec3 tint{1, 1, 1};
};

struct WorldObject {
    std::string name;
    std::string partName; // Part name (a brush entity's name); empty: each Part is named after its material
    std::vector<GeoTriangle> triangles;
    std::vector<GeoTriangle> meshTriangles; // surfaces that must stay meshes (decals, cutouts, translucent)
    GeoResult geo;
};

struct PropPlacement {
    std::string model;
    std::string name;
    int skin = 0;
    Affine transform;
    Vec3 tint{1, 1, 1};
    bool collide = true;
    std::vector<int> drawCalls; // when non-empty only these draw calls (merged aggregate models)
};

class MapConverter {
public:
    MapConverter(const MapJob& job, const ConvertSettings& settings, const ConvertProgress& progress);
    ConvertResult run();

    // --- shared helpers (used by Environment.cpp) ---
    void stage(const std::string& name, double fraction);
    void checkCancel() const;
    void warn(const std::string& msg);
    Vec3 pos(const Vec3& s) const { return Vec3{s.x, s.z, -s.y} * k_; }
    static Vec3 dir(const Vec3& s) { return Vec3{s.x, s.z, -s.y}; }
    Mat3 conj(const Mat3& m) const;
    double studs(double units) const { return units * k_; }
    // Returns the url, or "" (failed, or rejected by Roblox moderation; `texture` names it in the flagged list).
    std::string uploadImage(const std::vector<uint8_t>& png, const std::string& name, const std::string& texture = {});
    // Content check (ContentCheck.h)
    ContentChecker& checker();
    void addFlagged(FlaggedImage f);
    std::filesystem::path flaggedDir() const;
    std::unique_ptr<ContentChecker> checker_;
    std::mutex checkerMutex_;
    std::atomic<double> lastFraction_{0};
    std::string uploadAudio(const std::vector<uint8_t>& data, const std::string& ext, const std::string& name, bool& newUpload);
    bool canUpload() const { return cloud_ != nullptr; }

    void buildEnvironment(); // Environment.cpp: lighting, sky, fog, effects
    void buildSoundscapes(); // Environment.cpp
    void buildSpawn();       // Environment.cpp
    static std::string sanitizeLightName(const std::string& n);

    const MapJob& job_;
    const ConvertSettings& set_;
    const ConvertProgress& progress_;
    GameFileSystem fs_;
    std::unique_ptr<rbx::OpenCloudClient> cloud_;
    AssetCache* uploads_ = nullptr;
    double k_ = 1.0 / 12.0;
    MapData map_;
    ConvertResult result_;
    std::filesystem::path outDir_;
    std::filesystem::path assetDir_;

    std::unique_ptr<rbx::Instance> root_;
    rbx::Instance* workspace_ = nullptr;
    rbx::Instance* mapModel_ = nullptr;
    rbx::Instance* lighting_ = nullptr;
    rbx::Instance* materialService_ = nullptr;
    rbx::Instance* soundService_ = nullptr;
    rbx::Instance* replicatedStorage_ = nullptr;
    rbx::Instance* serverScripts_ = nullptr;
    rbx::Instance* starterPlayerScripts_ = nullptr;
    Bounds worldBounds_;
    Vec3 skyHorizon_{0.78, 0.82, 0.88}; // average sky color at the horizon (fog color for sky-colored fog)
    bool hasSkyHorizon_ = false;
    std::atomic<size_t> uploadCount_{0}, cachedCount_{0}, failedCount_{0};
    std::mutex warnMutex_;

private:
    void mountFileSystem();
    void loadModels();
    void collectWorld();
    void buildGeometry();
    void resolveMaterials();
    void processTextures();
    void buildMeshAssets();
    void uploadMeshes();
    void buildPlace();
    void buildWorldInstances();
    void buildPropInstances();
    void writeOutput();
    void publish();
    void cloudFinish();
    std::string buildId_;

    int surfaceId(const std::string& material, const Vec3& tint);
    MatInfo& matInfo(const std::string& path);
    const std::vector<ModelPiece>& pieces(const std::string& model, int skin, bool mirror, const std::vector<int>& drawCalls = {});
    std::string addMesh(GlbMesh mesh, const Vec3& size);
    void applyPartAppearance(rbx::Instance& part, const Surface& s, bool world);
    void applyTextureMaps(rbx::Instance& texture, const MatInfo& mi, bool mirrored);
    rbx::Instance* makeMeshPart(rbx::Instance* parent, const MeshAsset& mesh, const CFrame& cf, const Vec3& size,
                                const std::string& material, const Vec3& tint, bool collide, uint32_t fidelity, const std::string& name);

    std::unordered_map<std::string, std::shared_ptr<ModelInfo>> models_;
    std::vector<WorldObject> world_;
    std::vector<PropPlacement> props_;
    std::vector<Surface> surfaces_;
    std::map<std::pair<std::string, uint32_t>, int> surfaceIndex_;
    std::map<std::string, MatInfo> mats_;
    std::mutex matsMutex_;
    std::unordered_map<std::string, MeshAsset> meshes_;
    std::mutex meshesMutex_;
    std::map<std::string, std::vector<ModelPiece>> pieceCache_;
    std::map<int, std::vector<std::string>> fallbackMeshes_; // world object index -> mesh hashes (with centers)
    struct FallbackPiece { std::string hash; Vec3 center; int surface; bool overlay = false; };
    std::map<int, std::vector<FallbackPiece>> fallbackPieces_;
};

} // namespace s2r
