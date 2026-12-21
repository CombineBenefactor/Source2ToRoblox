#pragma once
#include "roblox/OpenCloud.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace s2r {

// Cloud edition: finishes a published place without Roblox Studio. A Roblox-hosted Team Create server is started
// through Open Cloud, the steps the Studio plugin performs (sun, pending meshes, mesh collisions, SurfaceAppearances,
// unions) run there as Luau Execution tasks, and AssetService:SavePlaceAsync stores the result as a new place version.
//
// The API key needs universe.place.luau-execution-session:read/write (tasks), universe:write and universe:publish
// (forwarded to SavePlaceAsync), and must belong to a user (Team Create tasks do not accept group-owned keys).

struct CloudFinalizeOptions {
    std::string universeId;
    std::string placeId;
    std::string buildId;          // S2R_BuildId of the converted place that was just published ("" = do not check)
    bool publishLive = false;     // save as a published (live) version instead of a saved one
    bool unions = false;          // union part groups even when that drops their preview textures
    bool pbr = true;              // SurfaceAppearances for MeshParts
    std::function<void(const std::string& stage, double fraction)> report;
    const std::atomic<bool>* cancel = nullptr;
};

struct CloudFinalizeResult {
    bool ok = false;
    bool saved = false;
    std::string error;
    std::vector<std::string> notes; // per-step summaries
};

CloudFinalizeResult cloudFinalize(rbx::OpenCloudClient& cloud, const CloudFinalizeOptions& options);

// Runs one finalizer step (info, probe, sun, meshes, collisions, pbr, unions, save) once on a Team Create server of
// the place, starting one if none is running and stopping it afterwards if it was started here. Returns the step's
// JSON result. For diagnostics (s2r-cloud-cli).
std::string cloudRunStep(rbx::OpenCloudClient& cloud, const CloudFinalizeOptions& options, const std::string& step);

} // namespace s2r
