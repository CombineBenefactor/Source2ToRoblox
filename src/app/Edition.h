#pragma once
// Which edition this executable is. Both are built from the same sources; the Cloud edition (S2R_CLOUD_EDITION)
// finishes converted places on Roblox through Open Cloud instead of needing the Studio plugin.
#include "convert/Converter.h"

namespace s2r {

#ifdef S2R_CLOUD_EDITION
inline constexpr bool kCloudEdition = true;
inline constexpr const char* kAppTitle = "Source2ToRoblox Cloud";
inline constexpr const wchar_t* kAppTitleW = L"Source2ToRoblox Cloud";
#else
inline constexpr bool kCloudEdition = false;
inline constexpr const char* kAppTitle = "Source2ToRoblox";
inline constexpr const wchar_t* kAppTitleW = L"Source2ToRoblox";
#endif

// Both editions share one settings file; the edition decides whether places are finished on Roblox.
inline ConvertSettings editionSettings(ConvertSettings c) {
    c.cloudFinalize = kCloudEdition;
    if (kCloudEdition && c.surfaceAppearance == SurfaceAppearanceMode::InPlaceFile) c.surfaceAppearance = SurfaceAppearanceMode::StudioPlugin;
    return c;
}

} // namespace s2r
