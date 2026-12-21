#pragma once
#include "roblox/OpenCloud.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace s2r {

// Description given to every asset the tool uploads to Roblox.
inline constexpr const char* kUploadDescription = "Generated with Source2ToRoblox by CombineSupremacy";

// How world parts look. Textures: a Texture on each part's visible face, aligned to the source UVs; works in any place
// and needs no texture packs. MaterialVariants: tiled variants with PBR maps, only rendered in a published place once
// Studio has built their texture packs. Colors: the average texture color.
enum class AppearanceMode : int { MaterialVariants = 0, Colors = 1, Textures = 2 };

// How MeshParts get their SurfaceAppearance (PBR maps, alpha cutout).
// SurfaceAppearances draw their maps from a "TexturePack" that Studio builds and uploads (rate limited, published
// places only). InPlaceFile (default) writes them into the place file with the uploaded asset ids: Studio builds the
// missing packs when the place opens, and the plugin's Finalize Map / Apply PBR rebuilds any it could not, paced.
// StudioPlugin leaves only attributes for the plugin (or the Cloud finalize) to create them from.
enum class SurfaceAppearanceMode : int { Off = 0, StudioPlugin = 1, InPlaceFile = 2 };

// What happens to an image the content check flags (barcodes, tobacco / alcohol / drug text, gore, ...).
enum class ContentCheckMode : int { Off = 0, HoldBack = 1, Blur = 2, ReportOnly = 3 };

struct ConvertSettings {
    // Geometry
    double unitsPerStud = 12.0;      // Source units per Roblox stud
    double partThickness = 0.05;     // studs, for surface slabs and wedges
    bool detectSolids = true;        // closed boxes / prisms become solid parts
    bool mergeRectangles = true;
    bool meshFallback = true;        // dense curved world geometry becomes MeshParts
    int fallbackMinParts = 300;
    double minPartArea = 2.0;        // studs^2; finer flat detail becomes MeshParts
    bool unions = true;              // group world parts into union groups
    int maxPartsPerUnion = 200;
    bool runtimeUnions = true;       // server script unions groups at runtime when not finalized in Studio
    // Appearance
    AppearanceMode appearance = AppearanceMode::Textures;
    bool previewTextures = true;     // MaterialVariants mode: preview Textures on world parts until the texture packs work
    // World parts get aligned Texture instances (final in Textures mode, a preview with MaterialVariants).
    bool partTextures() const {
        return appearance == AppearanceMode::Textures || (appearance == AppearanceMode::MaterialVariants && previewTextures);
    }
    int maxTextureSize = 1024;
    bool uploadNormalMaps = false;
    bool uploadPbrMaps = true;       // roughness / metalness maps from ORM masks and packed channels
    SurfaceAppearanceMode surfaceAppearance = SurfaceAppearanceMode::InPlaceFile;
    // Content
    bool includeProps = true;
    bool includeBrushEntities = true;
    bool propCollision = true;
    bool includeLights = true;
    int maxLights = 256;
    double lightBrightness = 1.0;
    double lightRange = 1.0;
    bool includeSky = true;
    int skyResolution = 1024;
    bool includeFog = true;
    bool includePostEffects = true;
    bool includeSoundscapes = true;
    bool uploadAudio = true;
    int maxAudioUploads = 40;
    bool includeSpawn = true;
    // Content check before uploading (see ContentCheck.h)
    ContentCheckMode contentCheck = ContentCheckMode::HoldBack;
    std::string extraBlockedWords;           // more words to look for (comma separated)
    std::vector<std::string> allowedImages;  // texture paths the user allowed after review
    // Output and upload
    bool upload = true;              // upload textures/meshes/audio with Open Cloud
    bool cacheOnly = false;          // test runs (CLI --cache-only, not saved): use the upload history, upload nothing new
    bool xmlOutput = false;          // .rbxlx instead of .rbxl
    std::filesystem::path outputDir;
    int uploadThreads = 4;
    // Publishing
    bool publish = false;
    bool publishLive = false;        // Published (live) instead of Saved
    std::string universeId;
    std::string placeId;
    // Cloud edition: after publishing, finish the place on a Roblox-hosted Team Create server (sun, meshes, collisions,
    // SurfaceAppearances, unions) and save it there, instead of using the Studio plugin.
    bool cloudFinalize = false;
    bool cloudUnions = false;        // union part groups on Roblox even though that removes their preview textures
    // Credentials
    std::string apiKey;
    rbx::Creator creator;
};

struct MapJob {
    std::filesystem::path gameRoot;  // <Game>/game (contains core/ and the mod folder)
    std::string mod;                 // e.g. "hlvr"
    std::string map;                 // map name, e.g. "a1_intro_world"
    std::filesystem::path mapVpk;    // optional: the map's VPK
    std::filesystem::path addonDir;  // optional: addon content folder
    std::string displayName;
};

struct ConvertProgress {
    std::function<void(const std::string& stage, double fraction)> report;
    const std::atomic<bool>* cancel = nullptr;
};

// An image the content check flagged (or Roblox rejected).
struct FlaggedImage {
    std::string texture;      // texture path; "Allow" adds it to ConvertSettings::allowedImages
    std::string materials;    // materials that use it
    std::string reasons;
    std::string action;       // "held back", "blurred", "reported", "rejected by Roblox"
    std::filesystem::path preview;
};

struct ConvertResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::filesystem::path placeFile;
    int64_t publishedVersion = -1;
    bool cloudFinalized = false;     // Cloud edition: the place was finished and saved on Roblox
    size_t parts = 0, unionGroups = 0, meshParts = 0, lights = 0, sounds = 0, textures = 0;
    size_t uploads = 0, cachedUploads = 0, failedUploads = 0;
    std::vector<std::string> warnings;
    std::vector<FlaggedImage> flagged;
};

ConvertResult convertMap(const MapJob& job, const ConvertSettings& settings, const ConvertProgress& progress);

// Uploads an image the user approved after the content check, under the same upload-cache key the converter uses,
// so later conversions reuse it. Returns the asset id ("" when Roblox rejected it; `rejected` is set then).
std::string uploadApprovedImage(rbx::OpenCloudClient& cloud, const rbx::Creator& creator, const std::vector<uint8_t>& png,
                                const std::string& name, bool& rejected);

// (MeshPart name, mesh asset url) pairs of a downloaded model (binary or XML, gzip or not).
std::vector<std::pair<std::string, std::string>> meshIdsInModel(const std::vector<uint8_t>& raw);

// Settings persistence helpers (JSON text).
std::string settingsToJson(const ConvertSettings& s, bool includeSecrets);
void settingsFromJson(const std::string& text, ConvertSettings& s);

} // namespace s2r
