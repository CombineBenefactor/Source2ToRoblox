#pragma once
#include "core/Math.h"

#include <cstdint>
#include <vector>

namespace s2r {

// A world triangle in Roblox space (studs).
struct GeoTriangle {
    Vec3 p[3];
    Vec2 uv[3];
    Vec3 normalHint; // front-facing direction (from vertex normals); zero = use winding
    int surface = 0; // caller-defined surface id (material + tint)
};

struct PartSpec {
    enum class Kind : uint8_t { Block, Wedge } kind = Kind::Block;
    CFrame cframe;
    Vec3 size;
    int surface = 0;
    bool solid = false; // came from a closed box/prism (not a thin slab)
    // Texture placement on the visible face (slab: Top, wedge: Right) reproducing the source UVs.
    bool textured = false;
    bool textureSkewed = false; // stretched differently in U and V *and* rotated: only approximated
    uint8_t textureFlip = 0;    // 1 = image mirrored horizontally (mirrored source UVs)
    double studsPerTileU = 0, studsPerTileV = 0, offsetU = 0, offsetV = 0;
    double textureRotation = 0; // Texture.Rotation, degrees
};

struct MeshFallback {
    int surface = 0;
    std::vector<GeoTriangle> triangles;
};

struct GeoSettings {
    double thickness = 0.05;       // slab thickness in studs
    bool detectSolids = true;      // closed boxes / wedge prisms become solid parts
    bool mergeRectangles = true;
    bool meshFallback = true;      // dense non-planar areas become MeshParts
    int fallbackMinParts = 300;    // component must need at least this many parts to fall back
    double fallbackRatio = 1.2;    // ... and parts/triangles ratio above this
    double minPartArea = 2.0;      // planar regions whose average part area (studs^2) is below this become meshes
    bool uvAware = true;           // keep regions within one continuous UV mapping and compute texture placement
    double weldEpsilon = 0.002;    // studs
    double minTriangleArea = 1e-5; // studs^2
};

struct GeoStats {
    size_t triangles = 0, components = 0, boxes = 0, prisms = 0, rectangles = 0, mergedRectangles = 0, wedges = 0,
           fallbackTriangles = 0;
    double partArea = 0, meshArea = 0; // studs^2 of surface converted to parts / meshes
    // Self-check: each flat region's parts must cover exactly its area, with faces in its plane.
    size_t regionsChecked = 0, regionsAreaMismatch = 0, partsOffPlane = 0;
    size_t texturedParts = 0, textureSkewedParts = 0, textureFlippedParts = 0;
    double worstAreaError = 0; // relative
};

struct GeoResult {
    std::vector<PartSpec> parts;
    std::vector<MeshFallback> meshes;
    GeoStats stats;
};

GeoResult buildParts(const std::vector<GeoTriangle>& triangles, const GeoSettings& settings);

// Constructs a wedge part covering the right triangle (r = right-angle vertex) with its visible side facing `normal`.
PartSpec makeWedge(const Vec3& r, const Vec3& p, const Vec3& q, const Vec3& normal, double thickness, int surface);
// Constructs a slab whose top face is the rectangle (corner o, edges u and v) facing `normal`.
PartSpec makeSlab(const Vec3& o, const Vec3& u, const Vec3& v, const Vec3& normal, double thickness, int surface);

// Dev: places a texture on `ps` for the source mapping uv(p) = (u0 + gu.(p - origin), v0 + gv.(p - origin)).
void placeTextureForTest(PartSpec& ps, const Vec3& origin, const Vec3& gu, const Vec3& gv, double u0, double v0);

} // namespace s2r
