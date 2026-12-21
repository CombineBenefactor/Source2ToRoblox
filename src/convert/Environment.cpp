// Lighting, sky, fog, post effects, lights, soundscapes and spawn conversion.
#include "convert/ConverterInternal.h"

#include "core/Log.h"
#include "core/Util.h"
#include "source2/Resource.h"
#include "source2/Sound.h"
#include "source2/Texture.h"

#include "EmbeddedSoundscapes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <set>

namespace s2r {

using namespace rbx;

namespace {

const Entity* findFirst(const MapData& map, std::initializer_list<const char*> classes, bool skipDisabled = false) {
    for (const char* c : classes)
        for (auto& e : map.entities)
            if (e.classname() == c && !(skipDisabled && e.getBool("StartDisabled"))) return &e;
    return nullptr;
}

const Entity* findByName(const MapData& map, const std::string& name) {
    if (name.empty()) return nullptr;
    for (auto& e : map.entities)
        if (iequals(e.targetname(), name)) return &e;
    return nullptr;
}

Vec3 color255(const Vec4& c) { return {c.x / 255.0, c.y / 255.0, c.z / 255.0}; }

// Calibration of Source lighting values to Roblox (tuned by comparing converted maps in Studio).
constexpr double kSunBrightnessScale = 0.73;   // light_environment brightness -> Lighting.Brightness
constexpr double kSkyAmbientScale = 0.25;     // sky color * intensity -> Lighting.OutdoorAmbient
constexpr double kExposureOffset = -0.3;      // stops added to the converted exposure
constexpr double kFogDensity = 0.155;          // Atmosphere density for 400-stud fog at full opacity
constexpr double kLumensPerBrightness = 500;  // CS2 light lumens per Roblox light brightness unit
constexpr double kLegacyLightScale = 1.0;     // legacy light brightness -> Roblox light brightness

// The soundscape a zone entity plays: a sound event when the entity uses one (CS2), else the soundscape script name.
std::string zoneSoundscape(const Entity& e) {
    std::string ev = e.get("soundevent");
    if (!ev.empty() && e.getBool("enablesoundevent", true)) return ev;
    return e.get("soundscape");
}

std::string timeOfDay(double clock) {
    clock = std::fmod(std::fmod(clock, 24.0) + 24.0, 24.0);
    int h = static_cast<int>(clock);
    int m = static_cast<int>((clock - h) * 60);
    int s = static_cast<int>(((clock - h) * 60 - m) * 60);
    return std::format("{:02}:{:02}:{:02}", h, m, s);
}

// Source direction a light points to (its local +X axis).
Vec3 forwardOf(const Vec3& angles) { return anglesToMatrix(angles) * Vec3{1, 0, 0}; }

float linearToSrgb(float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

struct CubeFace {
    std::vector<float> rgb;
    int w = 0, h = 0;
};

// Samples a D3D-convention cubemap (faces +X,-X,+Y,-Y,+Z,-Z) along a Source-space direction.
Vec3 sampleCube(const std::vector<CubeFace>& faces, const Vec3& d) {
    double ax = std::abs(d.x), ay = std::abs(d.y), az = std::abs(d.z);
    int face;
    double sc, tc, ma;
    if (ax >= ay && ax >= az) {
        ma = ax;
        if (d.x > 0) { face = 0; sc = -d.z; tc = -d.y; }
        else { face = 1; sc = d.z; tc = -d.y; }
    } else if (ay >= az) {
        ma = ay;
        if (d.y > 0) { face = 2; sc = d.x; tc = d.z; }
        else { face = 3; sc = d.x; tc = -d.z; }
    } else {
        ma = az;
        if (d.z > 0) { face = 4; sc = d.x; tc = -d.y; }
        else { face = 5; sc = -d.x; tc = -d.y; }
    }
    const CubeFace& f = faces[static_cast<size_t>(face)];
    if (f.rgb.empty()) return {};
    double u = (sc / ma + 1) * 0.5 * f.w - 0.5, v = (tc / ma + 1) * 0.5 * f.h - 0.5;
    int x0 = std::clamp(static_cast<int>(std::floor(u)), 0, f.w - 1), y0 = std::clamp(static_cast<int>(std::floor(v)), 0, f.h - 1);
    int x1 = std::min(x0 + 1, f.w - 1), y1 = std::min(y0 + 1, f.h - 1);
    double fx = std::clamp(u - x0, 0.0, 1.0), fy = std::clamp(v - y0, 0.0, 1.0);
    auto px = [&](int x, int y) {
        const float* p = &f.rgb[(static_cast<size_t>(y) * f.w + x) * 3];
        return Vec3{p[0], p[1], p[2]};
    };
    return (px(x0, y0) * (1 - fx) + px(x1, y0) * fx) * (1 - fy) + (px(x0, y1) * (1 - fx) + px(x1, y1) * fx) * fy;
}

// Samples an equirectangular (lat-long) panorama along a Source-space direction.
Vec3 sampleLatLong(const CubeFace& img, const Vec3& d) {
    double yaw = std::atan2(d.y, d.x), pitch = std::asin(std::clamp(d.z, -1.0, 1.0));
    double u = (0.5 - yaw / (2 * kPi)) * img.w, v = (0.5 - pitch / kPi) * img.h;
    int x = std::clamp(static_cast<int>(u), 0, img.w - 1), y = std::clamp(static_cast<int>(v), 0, img.h - 1);
    const float* p = &img.rgb[(static_cast<size_t>(y) * img.w + x) * 3];
    return {p[0], p[1], p[2]};
}

// Roblox skybox faces: view direction and image axes in Roblox space, measured in Studio with labeled test faces.
// SkyboxLf is the face at +X and SkyboxRt the one at -X; Up has its image top toward +X, Dn toward -X.
// For every face the image's right axis is forward x up (no mirroring).
struct RobloxSkyFace {
    const char* prop;
    Vec3 forward, right, up;
};
const RobloxSkyFace kSkyFaces[6] = {
    {"SkyboxFt", {0, 0, -1}, {1, 0, 0}, {0, 1, 0}},
    {"SkyboxBk", {0, 0, 1}, {-1, 0, 0}, {0, 1, 0}},
    {"SkyboxLf", {1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
    {"SkyboxRt", {-1, 0, 0}, {0, 0, -1}, {0, 1, 0}},
    {"SkyboxUp", {0, 1, 0}, {0, 0, -1}, {1, 0, 0}},
    {"SkyboxDn", {0, -1, 0}, {0, 0, -1}, {-1, 0, 0}},
};

} // namespace

namespace {

// Black-body color for a temperature in Kelvin (Tanner Helland's approximation), 0..1.
Vec3 kelvinToRgb(double kelvin) {
    double t = std::clamp(kelvin, 1000.0, 40000.0) / 100.0;
    auto c = [](double v) { return std::clamp(v, 0.0, 255.0) / 255.0; };
    double r = t <= 66 ? 255 : 329.698727446 * std::pow(t - 60, -0.1332047592);
    double g = t <= 66 ? 99.4708025861 * std::log(t) - 161.1195681661 : 288.1221695283 * std::pow(t - 60, -0.0755148492);
    double b = t >= 66 ? 255 : (t <= 19 ? 0 : 138.5177312231 * std::log(t - 10) - 305.0447927307);
    return {c(r), c(g), c(b)};
}

// Light color: CS2 lights in color-temperature mode use Kelvin, others an RGB color.
Vec3 lightColor(const Entity& e) {
    Vec3 c = color255(e.getColor("color"));
    if (e.get("colormode") == "1" && e.getFloat("colortemperature", 0) > 0) c = kelvinToRgb(e.getFloat("colortemperature", 6500));
    return c;
}

// Approximates a color-grading lookup table with Roblox ColorCorrection parameters.
struct ColorGrade {
    bool valid = false;
    double brightness = 0, contrast = 0, saturation = 0;
    Vec3 tint{1, 1, 1};
};

ColorGrade fitColorLut(const std::vector<uint8_t>& lut, int dim) {
    ColorGrade g;
    size_t n = static_cast<size_t>(dim);
    if (dim < 2 || lut.size() < n * n * n * 4) return g;
    auto at = [&](bool redFastest, size_t r, size_t gg, size_t b) {
        size_t idx = redFastest ? ((b * n + gg) * n + r) : ((r * n + gg) * n + b);
        const uint8_t* p = &lut[idx * 4];
        return Vec3{p[0] / 255.0, p[1] / 255.0, p[2] / 255.0};
    };
    // Pick the memory order that is closest to an identity mapping.
    double err[2] = {0, 0};
    for (int o = 0; o < 2; ++o)
        for (size_t i = 0; i < n; i += std::max<size_t>(1, n / 8)) {
            double v = static_cast<double>(i) / (n - 1);
            Vec3 c = at(o == 0, i, n / 2, n - 1 - i);
            err[o] += std::abs(c.x - v) + std::abs(c.z - (1 - v));
        }
    bool redFastest = err[0] <= err[1];
    auto f = [&](double r, double gg, double b) {
        auto q = [&](double v) { return static_cast<size_t>(std::lround(std::clamp(v, 0.0, 1.0) * (n - 1))); };
        return at(redFastest, q(r), q(gg), q(b));
    };
    auto lum = [](const Vec3& c) { return 0.2126 * c.x + 0.7152 * c.y + 0.0722 * c.z; };
    Vec3 mid = f(0.5, 0.5, 0.5);
    double l25 = lum(f(0.25, 0.25, 0.25)), l50 = lum(mid), l75 = lum(f(0.75, 0.75, 0.75));
    g.brightness = std::clamp(l50 - 0.5, -0.5, 0.5);
    g.contrast = std::clamp((l75 - l25) / 0.5 - 1.0, -0.5, 1.0);
    double m = std::max({mid.x, mid.y, mid.z, 1e-3});
    g.tint = {mid.x / m, mid.y / m, mid.z / m};
    double chroma = 0;
    const Vec3 sat[3] = {{0.75, 0.25, 0.25}, {0.25, 0.75, 0.25}, {0.25, 0.25, 0.75}};
    for (auto& in : sat) {
        Vec3 o = f(in.x, in.y, in.z);
        chroma += (std::max({o.x, o.y, o.z}) - std::min({o.x, o.y, o.z})) / 0.5;
    }
    g.saturation = std::clamp(chroma / 3.0 - 1.0, -1.0, 1.0);
    g.valid = true;
    return g;
}

} // namespace

void MapConverter::buildEnvironment() {
    Instance& L = *lighting_;
    L.set("Technology", EnumValue{enums::Tech_Future});
    L.set("GlobalShadows", true);
    L.set("EnvironmentDiffuseScale", 1.0f);
    L.set("EnvironmentSpecularScale", 1.0f);

    // ---- Sun and ambient (light_environment) ----
    const Entity* sun = findFirst(map_, {"light_environment", "light_sun"});
    bool hasSun = sun && sun->getBool("enabled", true);
    if (hasSun) {
        Vec3 color = lightColor(*sun);
        double brightness = sun->getFloat("brightness", 1.0) * sun->getFloat("brightnessscale", 1.0);
        L.set("Brightness", static_cast<float>(std::clamp(brightness * kSunBrightnessScale * set_.lightBrightness, 0.0, 10.0)));
        L.set("ColorShift_Top", toColor3(color.x, color.y, color.z));
        L.set("ColorShift_Bottom", toColor3(0, 0, 0));
        Vec3 sky = color255(sun->getColor("skycolor", {128, 128, 128, 255})) * std::clamp(sun->getFloat("skyintensity", 1.0), 0.0, 4.0);
        Vec3 outdoor = sky * kSkyAmbientScale;
        L.set("OutdoorAmbient", toColor3(std::min(outdoor.x, 1.0), std::min(outdoor.y, 1.0), std::min(outdoor.z, 1.0)));
        Vec3 amb = color255(sun->getColor("ambient_color", {0, 0, 0, 255}));
        L.set("Ambient", toColor3(std::max(amb.x, 0.06), std::max(amb.y, 0.06), std::max(amb.z, 0.06)));
        L.set("ShadowSoftness", static_cast<float>(std::clamp(sun->getFloat("angulardiameter", 1.0) * 0.15, 0.05, 1.0)));
        // Point Roblox's sun exactly along the Source sun. Measured in Studio: GetSunDirection() =
        // (sin h cos p, -cos h cos p, sin p) with h = ClockTime/24 * 360 deg and p = GeographicLatitude - 23.5 deg.
        Vec3 toSun = normalize(dir(-forwardOf(sun->angles())));
        lighting_->setAttribute("S2R_SunDirection", toV3(toSun));
        double p = std::asin(std::clamp(toSun.z, -1.0, 1.0));
        double latitude = std::clamp(rad2deg(p) + 23.5, -90.0, 90.0);
        double h = std::atan2(toSun.x, -toSun.y);
        double clock = std::fmod(h / (2 * kPi) * 24.0 + 24.0, 24.0);
        L.set("GeographicLatitude", static_cast<float>(latitude));
        L.set("TimeOfDay", timeOfDay(clock));
    } else {
        L.set("Brightness", 1.0f);
        L.set("Ambient", toColor3(0.3, 0.3, 0.3));
        L.set("OutdoorAmbient", toColor3(0.45, 0.45, 0.45));
        L.set("TimeOfDay", std::string("14:00:00"));
        L.set("ShadowSoftness", 0.2f);
    }

    // Sky
    if (set_.includeSky) {
        const Entity* skyEnt = nullptr;
        if (sun) skyEnt = findByName(map_, sun->get("skytexture"));
        if (!skyEnt || skyEnt->classname() != "env_sky") skyEnt = findFirst(map_, {"env_sky"}, true);
        if (!skyEnt) skyEnt = findFirst(map_, {"env_sky"});
        std::string skyMaterial;
        Vec3 tint{1, 1, 1};
        double brightnessScale = 1.0;
        if (skyEnt) {
            skyMaterial = skyEnt->get("skyname");
            tint = color255(skyEnt->getColor("tint_color"));
            brightnessScale = skyEnt->getFloat("brightnessscale", 1.0);
        } else if (const Entity* ws = findFirst(map_, {"worldspawn"})) {
            skyMaterial = ws->get("skyname");
            if (!skyMaterial.empty() && skyMaterial.find('/') == std::string::npos) skyMaterial = "materials/skybox/" + skyMaterial + ".vmat";
        }
        if (!skyMaterial.empty()) {
            try {
                auto mat = loadMaterial(fs_, normalizeResourcePath(skyMaterial));
                std::string texPath;
                if (mat)
                    for (auto& [k, v] : mat->textures)
                        if (k.find("Sky") != std::string::npos || k.find("Cube") != std::string::npos || k == "g_tColor") texPath = v;
                auto bytes = texPath.empty() ? std::nullopt : fs_.readResource(texPath);
                if (!bytes) throw std::runtime_error("sky texture not found (" + skyMaterial + ")");
                Resource res(std::move(*bytes));
                Texture tex(res);
                int res0 = std::clamp(set_.skyResolution, 64, 2048);
                std::vector<CubeFace> faces(6);
                CubeFace pano;
                if (tex.isCubemap()) {
                    for (int f = 0; f < 6; ++f) faces[static_cast<size_t>(f)].rgb = tex.decodeLinear(f, res0, faces[static_cast<size_t>(f)].w, faces[static_cast<size_t>(f)].h);
                } else {
                    pano.rgb = tex.decodeLinear(0, res0 * 2, pano.w, pano.h);
                }
                Vec3 scale = tint * brightnessScale;
                // Exposure: map the 99th percentile luminance to ~1.
                std::vector<float> lum;
                auto collectLum = [&](const std::vector<float>& rgb) {
                    for (size_t i = 0; i + 2 < rgb.size(); i += 3 * 7)
                        lum.push_back(0.2126f * rgb[i] + 0.7152f * rgb[i + 1] + 0.0722f * rgb[i + 2]);
                };
                if (tex.isCubemap())
                    for (auto& f : faces) collectLum(f.rgb);
                else
                    collectLum(pano.rgb);
                float exposure = 1.0f;
                if (!lum.empty() && tex.isHdr()) {
                    auto nth = lum.begin() + static_cast<ptrdiff_t>(lum.size() * 99 / 100);
                    std::nth_element(lum.begin(), nth, lum.end());
                    if (*nth > 1e-4f) exposure = 1.0f / *nth;
                }
                Instance* sky = L.add("Sky", "Sky");
                sky->set("CelestialBodiesShown", false);
                sky->set("StarCount", int32_t{0});
                int n = std::min(res0, tex.isCubemap() ? faces[0].w : pano.h / 2);
                n = std::max(n, 64);
                bool any = false;
                Vec3 horizonSum{};
                double horizonCount = 0;
                for (auto& face : kSkyFaces) {
                    checkCancel();
                    Image img;
                    img.width = img.height = n;
                    img.rgba.resize(static_cast<size_t>(n) * n * 4);
                    for (int y = 0; y < n; ++y)
                        for (int x = 0; x < n; ++x) {
                            double u = (x + 0.5) / n * 2 - 1, v = (y + 0.5) / n * 2 - 1;
                            Vec3 dr = normalize(face.forward + face.right * u - face.up * v);
                            Vec3 ds{dr.x, -dr.z, dr.y}; // Roblox -> Source axes
                            Vec3 c = tex.isCubemap() ? sampleCube(faces, ds) : sampleLatLong(pano, ds);
                            c = cmul(c, scale) * exposure;
                            uint8_t* o = &img.rgba[(static_cast<size_t>(y) * n + x) * 4];
                            if (tex.isHdr()) {
                                o[0] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.x)) * 255.0f + 0.5f);
                                o[1] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.y)) * 255.0f + 0.5f);
                                o[2] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.z)) * 255.0f + 0.5f);
                            } else {
                                o[0] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.x)) * 255.0f + 0.5f);
                                o[1] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.y)) * 255.0f + 0.5f);
                                o[2] = static_cast<uint8_t>(linearToSrgb(static_cast<float>(c.z)) * 255.0f + 0.5f);
                            }
                            o[3] = 255;
                            if (std::abs(dr.y) < 0.06 && (x % 4) == 0 && (y % 4) == 0) {
                                horizonSum += Vec3{o[0] / 255.0, o[1] / 255.0, o[2] / 255.0};
                                horizonCount += 1;
                            }
                        }
                    auto png = img.encodePng();
                    std::string faceName = std::string(face.prop).substr(6);
                    // Content check: a sky face cannot be left out, so a flagged one is blurred instead.
                    if (set_.contentCheck != ContentCheckMode::Off) {
                        std::string label = std::format("{}_sky_{}", job_.map, faceName);
                        auto findings = checker().check(img, sha256Hex(png).substr(0, 40), {label}, false);
                        if (hasHardFinding(findings)) {
                            FlaggedImage f;
                            f.texture = label;
                            f.reasons = describeFindings(findings);
                            f.action = set_.contentCheck == ContentCheckMode::ReportOnly ? "reported" : "blurred";
                            try {
                                std::error_code ec;
                                std::filesystem::create_directories(flaggedDir(), ec);
                                f.preview = flaggedDir() / utf8ToPath(sanitizeName(label) + ".png");
                                writeFileBytes(f.preview, png);
                            } catch (...) {
                                f.preview.clear();
                            }
                            logWarn("Content check: sky face {}: {} -> {}", faceName, f.reasons, f.action);
                            bool allowed = std::find(set_.allowedImages.begin(), set_.allowedImages.end(), label) != set_.allowedImages.end();
                            if (!allowed) {
                                addFlagged(std::move(f));
                                if (set_.contentCheck != ContentCheckMode::ReportOnly) png = blurredForUpload(img).encodePng();
                            }
                        }
                    }
                    if (canUpload()) {
                        std::string url = uploadImage(png, std::format("{}_sky_{}", job_.map, faceName));
                        if (!url.empty()) {
                            sky->set(face.prop, ContentId{url});
                            any = true;
                        }
                    } else {
                        std::error_code ec;
                        std::filesystem::create_directories(assetDir_ / L"sky", ec);
                        writeFileBytes(assetDir_ / L"sky" / utf8ToPath(faceName + ".png"), png);
                    }
                }
                if (horizonCount > 0) {
                    skyHorizon_ = horizonSum / horizonCount;
                    hasSkyHorizon_ = true;
                }
                if (!any) lighting_->remove(sky);
            } catch (const CancelledError&) {
                throw;
            } catch (const std::exception& e) {
                warn(std::string("Sky conversion failed: ") + e.what());
            }
        }
    }

    // ---- Post processing (post_processing_volume + .vpost) ----
    if (set_.includePostEffects) {
        const Entity* pp = nullptr;
        for (auto& e : map_.entities)
            if (e.classname() == "post_processing_volume" && !e.getBool("StartDisabled") && (e.getBool("master") || !pp)) pp = &e;
        double exposureStops = 0;
        double bloomStrength = 0.15, bloomThreshold = 1.5;
        ColorGrade grade;
        if (pp) {
            exposureStops += pp->getFloat("exposurecompensation", 0.0);
            if (pp->getBool("enableexposure", true)) {
                double lo = std::max(0.01, pp->getFloat("MinExposure", 1.0)), hi = std::max(lo, pp->getFloat("MaxExposure", 1.0));
                exposureStops += std::log2(std::sqrt(lo * hi)); // middle of the auto-exposure range
            }
            std::string vpost = normalizeResourcePath(pp->get("postprocessing"));
            if (!vpost.empty())
                if (auto bytes = fs_.readResource(vpost)) {
                    try {
                        Resource res(std::move(*bytes));
                        const KVValue& d = res.data();
                        if (d.getBool("m_bHasTonemapParams")) exposureStops += d["m_toneMapParams"].getDouble("m_flExposureBias", 0.0);
                        if (d.getBool("m_bHasBloomParams")) {
                            const KVValue& bp = d["m_bloomParams"];
                            bloomStrength = std::max({bp.getDouble("m_flScreenBloomStrength", 0), bp.getDouble("m_flBloomStrength", 0),
                                                      bp.getDouble("m_flBlurBloomStrength", 0)});
                            bloomThreshold = bp.getDouble("m_flBloomThreshold", bloomThreshold);
                        }
                        if (d.getBool("m_bHasColorCorrection"))
                            grade = fitColorLut(d["m_colorCorrectionVolumeData"].toBytes(), static_cast<int>(d.getInt("m_nColorCorrectionVolumeDim", 32)));
                    } catch (const std::exception& e) {
                        warn(std::format("Post processing {}: {}", vpost, e.what()));
                    }
                }
        }
        L.set("ExposureCompensation", static_cast<float>(std::clamp(exposureStops + kExposureOffset, -3.0, 3.0)));
        if (bloomStrength > 0.001) {
            Instance* bloom = L.add("BloomEffect", "Bloom");
            bloom->set("Intensity", static_cast<float>(std::clamp(bloomStrength * 3.0, 0.05, 1.0)));
            bloom->set("Size", 24.0f);
            bloom->set("Threshold", static_cast<float>(std::clamp(bloomThreshold, 0.5, 4.0)));
        }
        if (grade.valid && (std::abs(grade.brightness) > 0.01 || std::abs(grade.contrast) > 0.02 || std::abs(grade.saturation) > 0.02 ||
                            std::min({grade.tint.x, grade.tint.y, grade.tint.z}) < 0.98)) {
            Instance* cc = L.add("ColorCorrectionEffect", "ColorCorrection");
            cc->set("Brightness", static_cast<float>(grade.brightness));
            cc->set("Contrast", static_cast<float>(grade.contrast));
            cc->set("Saturation", static_cast<float>(grade.saturation));
            cc->set("TintColor", toColor3(grade.tint.x, grade.tint.y, grade.tint.z));
        }
        if (hasSun) {
            Instance* rays = L.add("SunRaysEffect", "SunRays");
            rays->set("Intensity", 0.04f);
            rays->set("Spread", 0.6f);
        }
    }

    // ---- Fog -> Atmosphere ----
    if (set_.includeFog) {
        const Entity* gradient = findFirst(map_, {"env_gradient_fog", "env_fog_controller"}, true);
        const Entity* cubemap = findFirst(map_, {"env_cubemap_fog"}, true);
        const Entity* volumetric = nullptr;
        for (auto& e : map_.entities)
            if (e.classname() == "env_volumetric_fog_controller" && !e.getBool("StartDisabled") && (e.getBool("IsMaster") || !volumetric))
                volumetric = &e;
        double endUnits = 0, opacity = 1.0;
        Vec3 color = skyHorizon_;
        bool have = false;
        if (gradient) {
            endUnits = gradient->getFloat("fogend", 4000);
            opacity = gradient->getFloat("fogmaxopacity", 1.0) * std::clamp(gradient->getFloat("FogStrength", 1.0), 0.0, 1.0);
            color = color255(gradient->getColor("fogcolor", {128, 128, 128, 255}));
            have = true;
        } else if (cubemap) {
            endUnits = cubemap->getFloat("cubemapfogenddistance", 8000);
            opacity = cubemap->getFloat("cubemapfogmaxopacity", 1.0);
            have = true;
        } else if (volumetric) {
            endUnits = volumetric->getFloat("DrawDistance", 1500) * 4;
            opacity = 0.5;
            color = {0.72, 0.72, 0.72};
            have = true;
        }
        if (have) {
            double endStuds = std::max(50.0, studs(endUnits));
            Instance* atm = L.add("Atmosphere", "Atmosphere");
            atm->set("Density", static_cast<float>(std::clamp(kFogDensity * std::sqrt(400.0 / endStuds) * opacity, 0.02, 0.6)));
            atm->set("Offset", 0.0f);
            atm->set("Color", toColor3(color.x, color.y, color.z));
            atm->set("Decay", toColor3(color.x * 0.6, color.y * 0.6, color.z * 0.6));
            double haze = volumetric ? std::clamp(volumetric->getFloat("FogStrength", 1.0), 0.0, 3.0) : 0.1;
            atm->set("Haze", static_cast<float>(haze));
            atm->set("Glare", hasSun ? 0.2f : 0.0f);
        }
    }

    // ---- Lights: one invisible anchor part per light in a Lights folder ----
    if (!set_.includeLights) return;
    struct LightEnt {
        const Entity* e;
        double brightness;
        double score;
    };
    std::vector<LightEnt> lights;
    for (auto& e : map_.entities) {
        std::string cls = e.classname();
        if (cls != "light_omni" && cls != "light_omni2" && cls != "light_spot" && cls != "light_rect" && cls != "light_ortho" &&
            cls != "light_barn" && cls != "light_capsule" && cls != "light")
            continue;
        if (!e.getBool("enabled", true) || e.getBool("StartDisabled")) continue;
        if (e.has("renderdiffuse") && !e.getBool("renderdiffuse", true)) continue; // fog-only lights
        if (e.get("directlight", "1") == "0") continue;                         // bounce/indirect-only lights
        double b;
        if (e.getFloat("brightness_units", 0) == 1 && e.getFloat("brightness_lumens", 0) > 0)
            b = e.getFloat("brightness_lumens", 0) / kLumensPerBrightness; // CS2 physical units
        else
            b = e.getFloat("brightness", 1.0) * kLegacyLightScale;
        b *= e.getFloat("brightnessscale", 1.0);
        if (b <= 0.001) continue;
        double range = e.getFloat("range", 512);
        if (range <= 0) range = 2048;
        lights.push_back({&e, b, b * std::min(range, 2048.0)});
    }
    std::sort(lights.begin(), lights.end(), [](auto& a, auto& b) { return a.score > b.score; });
    if (static_cast<int>(lights.size()) > set_.maxLights) {
        warn(std::format("{} lights found; keeping the {} strongest", lights.size(), set_.maxLights));
        lights.resize(static_cast<size_t>(std::max(0, set_.maxLights)));
    }
    if (lights.empty()) return;
    Instance* folder = mapModel_->add("Folder", "Lights");
    for (auto& le : lights) {
        const Entity& e = *le.e;
        std::string cls = e.classname();
        Vec3 forward = normalize(dir(forwardOf(e.angles())));
        double outer = 180;
        if (cls == "light_spot") outer = e.getFloat("outerconeangle", 45);
        else if (cls == "light_omni2") outer = e.getFloat("outer_angle", 180);
        else if (cls == "light_barn") outer = 60;
        else if (cls == "light_ortho") outer = 30;
        bool rect = cls == "light_rect";
        bool spot = !rect && outer < 179;
        Instance* part = folder->add("Part", e.targetname().empty() ? cls : sanitizeLightName(e.targetname()));
        Vec3 size{0.2, 0.2, 0.2};
        if (rect) {
            auto sp = e.getVec3("size_params", {16, 16, 0});
            size = {std::max(0.2, studs(sp.x)), std::max(0.2, studs(sp.y)), 0.2};
        }
        CFrame cf;
        cf.p = pos(e.origin());
        cf.r = lookRotation(forward); // Front face (LookVector) points where the light shines
        part->set("CFrame", toCFrame(cf));
        part->set("size", toV3(size));
        part->set("Anchored", true);
        part->set("CanCollide", false);
        part->set("CanTouch", false);
        part->set("CanQuery", false);
        part->set("CastShadow", false);
        part->set("Transparency", 1.0f);
        part->set("shape", EnumValue{enums::Block});
        const char* lightClass = rect ? "SurfaceLight" : (spot ? "SpotLight" : "PointLight");
        Instance* light = part->add(lightClass, lightClass);
        Vec3 c = lightColor(e);
        light->set("Color", toColor3(c.x, c.y, c.z));
        light->set("Brightness", static_cast<float>(std::clamp(le.brightness * set_.lightBrightness, 0.0, 10.0)));
        double range = e.getFloat("range", 512);
        double r = range <= 0 ? 60.0 : studs(range) * set_.lightRange;
        light->set("Range", static_cast<float>(std::clamp(r, 2.0, 60.0)));
        light->set("Shadows", e.get("castshadows", "1") != "0");
        light->set("Enabled", true);
        if (rect) {
            light->set("Face", EnumValue{enums::Front});
            light->set("Angle", 120.0f);
        } else if (spot) {
            light->set("Face", EnumValue{enums::Front});
            light->set("Angle", static_cast<float>(std::clamp(outer * 2.0, 1.0, 180.0)));
        }
        part->setAttribute("S2R_Class", cls);
        ++result_.lights;
    }
}

std::string MapConverter::sanitizeLightName(const std::string& n) {
    std::string s = n;
    if (startsWith(s, "[PR#]")) s = s.substr(5);
    if (s.size() > 50) s = s.substr(0, 50);
    return s.empty() ? std::string("Light") : s;
}

void MapConverter::buildSpawn() {
    const Entity* start = nullptr;
    for (auto& e : map_.entities)
        if (e.classname() == "info_player_start" && (e.getInt("spawnflags") & 1)) start = &e;
    if (!start) start = findFirst(map_, {"info_player_start", "info_player_counterterrorist", "info_player_terrorist", "info_player_teamspawn",
                                         "info_player_deathmatch", "info_hlvr_equip_player"});
    if (!start) return;
    Instance* sp = mapModel_->add("SpawnLocation", "SpawnLocation");
    CFrame cf;
    double yaw = deg2rad(start->angles().y);
    cf.r = lookRotation(dir(Vec3{std::cos(yaw), std::sin(yaw), 0}));
    cf.p = pos(start->origin()) - Vec3{0, 0.5, 0};
    sp->set("Anchored", true);
    sp->set("CFrame", toCFrame(cf));
    sp->set("size", Vector3f{4, 1, 4});
    sp->set("Transparency", 1.0f);
    sp->set("CanCollide", false);
    sp->set("CanTouch", true);
    sp->set("CastShadow", false);
    sp->set("Neutral", true);
    sp->set("Enabled", true);
    sp->set("Duration", int32_t{0});
    sp->set("shape", EnumValue{enums::Block});
    sp->set("TopSurface", EnumValue{enums::Smooth});
    sp->set("BottomSurface", EnumValue{enums::Smooth});
}

void MapConverter::buildSoundscapes() {
    std::vector<const Entity*> zones;
    for (auto& e : map_.entities) {
        std::string cls = e.classname();
        if ((cls == "env_soundscape" || cls == "snd_soundscape" || cls == "env_soundscape_triggerable" || cls == "snd_soundscape_triggerable" ||
             cls == "env_soundscape_proxy") &&
            !zoneSoundscape(e).empty())
            zones.push_back(&e);
    }
    if (zones.empty()) return;
    stage("Converting soundscapes", 0.85);
    SoundEventDatabase events;
    events.load(fs_);
    SoundscapeDatabase scapes;
    scapes.load(fs_);

    Instance* data = replicatedStorage_->add("Folder", "S2R_Soundscapes");
    Instance* zoneFolder = data->add("Folder", "Zones");
    Instance* scapeFolder = data->add("Folder", "Soundscapes");
    std::map<std::string, bool> built;
    std::map<std::string, std::string> audioUrls; // vsnd -> url
    std::map<std::string, bool> audioLooped;
    int newUploads = 0;
    bool budgetWarned = false;

    auto soundFor = [&](const std::string& rawFile, bool& looped) -> std::string {
        std::string file = normalizeResourcePath(rawFile);
        if (!endsWith(file, ".vsnd")) file = stripExtension(file) + ".vsnd";
        if (!startsWith(file, "sounds/")) file = "sounds/" + file;
        if (auto it = audioUrls.find(file); it != audioUrls.end()) {
            looped = audioLooped[file];
            return it->second;
        }
        std::string url;
        looped = false;
        auto bytes = fs_.readResource(file);
        if (!bytes) {
            warn("Sound file not found: " + file);
        } else {
            try {
                Resource res(std::move(*bytes));
                auto sd = decodeSound(res);
                if (sd) {
                    looped = sd->looped;
                    if (set_.uploadAudio && canUpload()) {
                        std::string key = "aud:" + sha256Hex(sd->bytes) + ":" + set_.creator.key();
                        bool cached = uploads_->get(key).has_value();
                        if (cached || newUploads < set_.maxAudioUploads) {
                            bool isNew = false;
                            url = uploadAudio(sd->bytes, sd->extension, baseName(file), isNew);
                            if (isNew) ++newUploads;
                        } else if (!budgetWarned) {
                            budgetWarned = true;
                            warn(std::format("Audio upload budget ({}) reached; remaining soundscape sounds are left without SoundId",
                                             set_.maxAudioUploads));
                        }
                    } else if (!canUpload()) {
                        std::error_code ec;
                        std::filesystem::create_directories(assetDir_ / L"sounds", ec);
                        writeFileBytes(assetDir_ / L"sounds" / utf8ToPath(sanitizeName(baseName(file)) + "." + sd->extension), sd->bytes);
                    }
                }
            } catch (const CancelledError&) {
                throw;
            } catch (const std::exception& e) {
                warn(std::format("Sound {}: {}", file, e.what()));
            }
        }
        audioUrls[file] = url;
        audioLooped[file] = looped;
        return url;
    };

    for (const Entity* z : zones) {
        checkCancel();
        std::string name = zoneSoundscape(*z);
        Instance* zone = zoneFolder->add("Configuration", "Zone");
        zone->setAttribute("Soundscape", name);
        zone->setAttribute("Origin", toV3(pos(z->origin())));
        double radius = z->getFloat("radius", 128);
        zone->setAttribute("Radius", radius <= 0 ? 1e6 : studs(radius));
        zone->setAttribute("StartDisabled", z->getBool("StartDisabled"));
        for (int i = 0; i < 8; ++i) {
            std::string target = z->get(std::format("position{}", i));
            if (const Entity* t = findByName(map_, target)) zone->setAttribute(std::format("Position{}", i), toV3(pos(t->origin())));
        }
        if (built[toLower(name)]) continue;
        built[toLower(name)] = true;
        auto sc = scapes.resolve(name);
        if (!sc && events.resolve(name)) {
            // Newer games (CS2) let soundscape entities play a sound event directly; its child events are the layers.
            Soundscape direct;
            direct.name = name;
            std::vector<std::string> pending{name};
            std::set<std::string> visited;
            while (!pending.empty() && direct.layers.size() < 16) {
                std::string ev = pending.front();
                pending.erase(pending.begin());
                if (!visited.insert(toLower(ev)).second) continue;
                auto info = events.resolve(ev);
                if (!info) continue;
                if (!info->files.empty()) {
                    SoundscapeLayer layer;
                    layer.kind = SoundscapeLayer::Kind::Event;
                    layer.event = ev;
                    layer.noChildren = true;
                    direct.layers.push_back(layer);
                }
                if (visited.size() < 32) pending.insert(pending.end(), info->children.begin(), info->children.end());
            }
            if (!direct.layers.empty()) sc = std::move(direct);
        }
        if (!sc) {
            if (!iequals(name, "nothing") && !iequals(name, "none")) warn("Soundscape not found: " + name);
            continue;
        }
        Instance* folder = scapeFolder->add("Folder", name);
        int layerIndex = 0;
        for (auto& layer : sc->layers) {
            ++layerIndex;
            std::vector<std::string> files;
            double volume = layer.volume;
            double pitch = layer.pitch;
            double radiusUnits = 0;
            bool positional = layer.position >= 0 || layer.origin.has_value();
            std::optional<Vec3> eventOrigin = layer.origin;
            if (layer.kind == SoundscapeLayer::Kind::Event) {
                auto info = events.resolve(layer.event);
                if (!info) {
                    warn("Sound event not found: " + layer.event);
                    continue;
                }
                volume *= info->volume;
                pitch *= info->pitch;
                radiusUnits = std::max(info->radius, info->falloffMax);
                if (info->worldPosition && !layer.origin) {
                    eventOrigin = info->worldPosition;
                    positional = true;
                }
                if (!info->files.empty()) files.push_back(info->files.front());
                if (!layer.noChildren)
                for (auto& child : info->children) {
                    if (files.size() >= 8) break;
                    if (auto ci = events.resolve(child); ci && !ci->files.empty()) files.push_back(ci->files.front());
                }
            } else {
                files = layer.waves;
                if (files.size() > 6) files.resize(6);
            }
            // Multichannel ambience is authored as one mono file per speaker (_l, _r, _ls, _rs ...).
            // Roblox cannot pan 2D sounds, so keep one channel per set and compensate the volume.
            {
                static const char* kChannels[] = {"_l", "_r", "_ls", "_rs", "_c", "_lfe", "_fl", "_fr", "_rl", "_rr", "_sl", "_sr"};
                std::vector<std::string> unique;
                std::set<std::string> seen;
                size_t dropped = 0;
                for (auto& f : files) {
                    std::string stem = toLower(stripExtension(f));
                    for (const char* ch : kChannels)
                        if (endsWith(stem, ch)) {
                            stem = stem.substr(0, stem.size() - std::strlen(ch));
                            break;
                        }
                    if (seen.insert(stem).second) unique.push_back(f);
                    else ++dropped;
                }
                if (dropped > 0 && layer.kind != SoundscapeLayer::Kind::Random) volume *= std::min(2.0, std::sqrt(1.0 + static_cast<double>(dropped)));
                files = std::move(unique);
            }
            int variant = 0;
            for (auto& f : files) {
                bool looped = false;
                std::string url = soundFor(f, looped);
                Instance* s = folder->add("Sound", std::format("L{}_{}", layerIndex, ++variant));
                s->set("SoundId", ContentId{url});
                s->set("Volume", static_cast<float>(std::clamp(volume, 0.0, 3.0)));
                s->set("PlaybackSpeed", static_cast<float>(std::clamp(pitch, 0.25, 4.0)));
                bool isLoop = layer.kind == SoundscapeLayer::Kind::Looping || (layer.kind == SoundscapeLayer::Kind::Event && looped);
                s->set("Looped", isLoop);
                s->set("RollOffMode", EnumValue{enums::RollOff_InverseTapered});
                s->set("xmlRead_MinDistance_3", 10.0f);
                s->set("xmlRead_MaxDistance_3", static_cast<float>(radiusUnits > 0 ? std::clamp(studs(radiusUnits), 20.0, 1000.0) : 400.0));
                s->setAttribute("Layer", static_cast<double>(layerIndex));
                s->setAttribute("Kind", std::string(isLoop ? "loop" : "random"));
                s->setAttribute("Position", static_cast<double>(layer.position));
                s->setAttribute("Positional", positional);
                if (eventOrigin) s->setAttribute("Origin", toV3(pos(*eventOrigin)));
                double tmin = layer.timeMin > 0 ? layer.timeMin : 6.0, tmax = layer.timeMax > 0 ? layer.timeMax : 18.0;
                s->setAttribute("TimeMin", tmin);
                s->setAttribute("TimeMax", std::max(tmin, tmax));
                if (layer.radiusMax > 0) s->setAttribute("RandomRadius", studs(layer.radiusMax));
                s->setAttribute("SourceFile", f);
                ++result_.sounds;
            }
        }
    }

    Instance* player = starterPlayerScripts_->add("LocalScript", "S2R_Soundscapes");
    player->set("Source", ProtectedString{std::string(reinterpret_cast<const char*>(embedded::kSoundscapeScript), embedded::kSoundscapeScriptSize)});
}

} // namespace s2r
