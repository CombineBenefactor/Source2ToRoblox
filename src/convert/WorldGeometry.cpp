#include "convert/WorldGeometry.h"

#include "core/Log.h"

#include <algorithm>
#include <format>
#include <cstdlib>
#include <atomic>
#include <cmath>
#include <map>
#include <numeric>
#include <unordered_map>

namespace s2r {

PartSpec makeWedge(const Vec3& r, const Vec3& p0, const Vec3& q0, const Vec3& normal, double thickness, int surface) {
    Vec3 p = p0, q = q0;
    Vec3 Y = normalize(p - r);
    Vec3 Z = normalize(r - q);
    Vec3 X = cross(Y, Z);
    if (dot(X, normal) < 0) {
        std::swap(p, q);
        Y = normalize(p - r);
        Z = normalize(r - q);
    }
    Z = normalize(Z - Y * dot(Y, Z));
    X = cross(Y, Z);
    PartSpec s;
    s.kind = PartSpec::Kind::Wedge;
    s.surface = surface;
    s.size = {std::max(thickness, 0.001), std::max(length(p - r), 0.001), std::max(length(q - r), 0.001)};
    s.cframe.r = Mat3::fromColumns(X, Y, Z);
    s.cframe.p = r + (p - r) * 0.5 + (q - r) * 0.5 - X * (thickness * 0.5);
    return s;
}

PartSpec makeSlab(const Vec3& o, const Vec3& u, const Vec3& v, const Vec3& normal, double thickness, int surface) {
    Vec3 X = normalize(u);
    Vec3 Y = normalize(normal - X * dot(normal, X));
    Vec3 Z = cross(X, Y);
    PartSpec s;
    s.kind = PartSpec::Kind::Block;
    s.surface = surface;
    s.size = {std::max(length(u), 0.001), std::max(thickness, 0.001), std::max(length(v), 0.001)};
    s.cframe.r = Mat3::fromColumns(X, Y, Z);
    s.cframe.p = o + u * 0.5 + v * 0.5 - Y * (thickness * 0.5);
    return s;
}

namespace {

// Corners of the face that shows the surface: a slab's top (+Y) face or a wedge's right (+X) triangle.
std::vector<Vec3> visibleFace(const PartSpec& ps) {
    const CFrame& cf = ps.cframe;
    const Vec3& sz = ps.size;
    if (ps.kind == PartSpec::Kind::Wedge) {
        double x = sz.x / 2, h = sz.y / 2, d = sz.z / 2;
        return {cf * Vec3{x, -h, d}, cf * Vec3{x, h, d}, cf * Vec3{x, -h, -d}};
    }
    double x = sz.x / 2, y = sz.y / 2, z = sz.z / 2;
    return {cf * Vec3{-x, y, -z}, cf * Vec3{x, y, -z}, cf * Vec3{x, y, z}, cf * Vec3{-x, y, z}};
}

double faceArea(const PartSpec& ps) { return ps.kind == PartSpec::Kind::Wedge ? ps.size.y * ps.size.z * 0.5 : ps.size.x * ps.size.z; }

// Affine UV mapping of a planar triangle: uv(p) = uv0 + (gu, gv) . (p - origin).
struct UvMap {
    bool valid = false;
    Vec3 origin, gu, gv;
    double u0 = 0, v0 = 0;
    double u(const Vec3& p) const { return u0 + dot(gu, p - origin); }
    double v(const Vec3& p) const { return v0 + dot(gv, p - origin); }
};

UvMap uvMapOf(const GeoTriangle& g) {
    UvMap m;
    Vec3 e1 = g.p[1] - g.p[0], e2 = g.p[2] - g.p[0];
    Vec3 n = cross(e1, e2);
    double nn = lengthSq(n);
    if (nn < 1e-18) return m;
    Vec3 a = cross(e2, n) / nn, b = cross(n, e1) / nn; // a.e1 = 1, b.e2 = 1, a.e2 = b.e1 = 0
    m.gu = a * (g.uv[1].x - g.uv[0].x) + b * (g.uv[2].x - g.uv[0].x);
    m.gv = a * (g.uv[1].y - g.uv[0].y) + b * (g.uv[2].y - g.uv[0].y);
    m.origin = g.p[0];
    m.u0 = g.uv[0].x;
    m.v0 = g.uv[0].y;
    m.valid = lengthSq(m.gu) > 1e-12 && lengthSq(m.gv) > 1e-12;
    return m;
}

// Same mapping up to whole-tile shifts (tiling textures repeat every 1.0 in u and v).
bool sameUvMapping(const UvMap& a, const UvMap& b) {
    if (!a.valid || !b.valid) return a.valid == b.valid;
    double tu = 0.01 * std::max(length(a.gu), 1e-3) + 1e-5, tv = 0.01 * std::max(length(a.gv), 1e-3) + 1e-5;
    if (length(a.gu - b.gu) > tu || length(a.gv - b.gv) > tv) return false;
    double du = a.u(b.origin) - b.u0, dv = a.v(b.origin) - b.v0;
    return std::abs(du - std::round(du)) < 0.01 && std::abs(dv - std::round(dv)) < 0.01;
}

// Texture placement measured in Studio (with Texture.Rotation, 2026-12-21). On a part's Top face the image starts at the
// (+X, +Z) corner and runs toward -X (U) and -Z (V); on a wedge's Right (+X) face it starts at the (+Y, +Z) corner and
// runs toward -Z (U) and -Y (V). With (s, t) measured from that corner along U and V and m the face's center, Roblox maps
//   uv = c + R(-Rotation) * diag(1 / StudsPerTileU, 1 / StudsPerTileV) * ((s, t) - m),
//   c  = ((m.s + OffsetStudsU) / StudsPerTileU, (m.t + OffsetStudsV) / StudsPerTileV),   R(a) = [[cos a, -sin a], [sin a, cos a]]
// (it scales before it rotates, around the face's center). So any source mapping with the same texel density along U
// and V is reproduced exactly, rotated ones included; a mirrored one uses a horizontally flipped copy of the image.
// Mappings stretched differently along U and V *and* rotated against the face are approximated (textureSkewed).
bool placeTexture(PartSpec& ps, const UvMap& m) {
    if (!m.valid) return false;
    Vec3 X = ps.cframe.r.column(0), Y = ps.cframe.r.column(1), Z = ps.cframe.r.column(2);
    Vec3 origin = ps.cframe.p + X * (ps.size.x / 2) + Y * (ps.size.y / 2) + Z * (ps.size.z / 2);
    Vec3 axisU, axisV;
    double extU, extV;
    if (ps.kind == PartSpec::Kind::Wedge) {
        axisU = -Z, axisV = -Y, extU = ps.size.z, extV = ps.size.y;
    } else {
        axisU = -X, axisV = -Z, extU = ps.size.x, extV = ps.size.z;
    }
    // Derivatives of the source (u, v) along (s, t).
    double a = dot(m.gu, axisU), b = dot(m.gu, axisV), c = dot(m.gv, axisU), d = dot(m.gv, axisV);
    double det = a * d - b * c;
    if (std::abs(det) < 1e-12) return false;
    bool flip = det < 0; // mirrored: sample a horizontally flipped image, u' = -u
    if (flip) a = -a, b = -b;
    // Closest rotation (polar decomposition A = R(phi) P); P's diagonal gives the tile sizes.
    double phi = std::atan2(c - b, a + d);
    double cs = std::cos(phi), sn = std::sin(phi);
    double p11 = cs * a + sn * c, p12 = cs * b + sn * d, p21 = -sn * a + cs * c, p22 = -sn * b + cs * d;
    if (p11 <= 1e-9 || p22 <= 1e-9) return false;
    ps.studsPerTileU = std::clamp(1.0 / p11, 0.01, 10000.0);
    ps.studsPerTileV = std::clamp(1.0 / p22, 0.01, 10000.0);
    double rot = -phi * 180.0 / kPi;
    rot = std::fmod(rot + 360.0, 360.0);
    if (rot > 359.995) rot = 0;
    ps.textureRotation = std::abs(rot) < 0.005 ? 0.0 : rot;
    // Offsets from the source UV at the face's center.
    Vec3 center = origin + axisU * (extU / 2) + axisV * (extV / 2);
    double uc = m.u(center) * (flip ? -1.0 : 1.0), vc = m.v(center);
    auto wrap = [](double x, double period) {
        double r = std::fmod(x, period);
        return r < 0 ? r + period : r;
    };
    ps.offsetU = wrap(uc * ps.studsPerTileU - extU / 2, ps.studsPerTileU);
    ps.offsetV = wrap(vc * ps.studsPerTileV - extV / 2, ps.studsPerTileV);
    ps.textureFlip = flip ? 1 : 0;
    ps.textured = true;
    ps.textureSkewed = std::abs(p12) > 0.05 * std::min(p11, p22) || std::abs(p21) > 0.05 * std::min(p11, p22);
    return ps.textureSkewed;
}

struct QKey {
    int64_t x, y, z;
    bool operator==(const QKey& o) const { return x == o.x && y == o.y && z == o.z; }
};
struct QKeyHash {
    size_t operator()(const QKey& k) const {
        uint64_t h = static_cast<uint64_t>(k.x) * 0x9E3779B97F4A7C15ull;
        h ^= static_cast<uint64_t>(k.y) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
        h ^= static_cast<uint64_t>(k.z) * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};

struct Tri {
    int v[3];
    int surf;
    Vec3 n;
    double d;
    double area;
    int src;
};

uint64_t edgeKey(int a, int b) {
    if (a > b) std::swap(a, b);
    return (static_cast<uint64_t>(static_cast<uint32_t>(a)) << 32) | static_cast<uint32_t>(b);
}

struct Rect2 {
    double a0, a1, b0, b1;
};

class Builder {
public:
    Builder(const std::vector<GeoTriangle>& input, const GeoSettings& s, GeoResult& out) : in_(input), s_(s), out_(out) {}

    void run() {
        weld();
        buildEdges();
        auto comps = components();
        out_.stats.components += comps.size();
        for (auto& comp : comps) processComponent(comp);
    }

private:
    const std::vector<GeoTriangle>& in_;
    const GeoSettings& s_;
    GeoResult& out_;
    std::vector<Vec3> verts_;
    std::vector<Tri> tris_;
    std::unordered_map<uint64_t, std::vector<int>> edges_;

    const Vec3& P(int v) const { return verts_[static_cast<size_t>(v)]; }

    void weld() {
        std::unordered_map<QKey, int, QKeyHash> map;
        double inv = 1.0 / s_.weldEpsilon;
        auto vid = [&](const Vec3& p) {
            QKey k{std::llround(p.x * inv), std::llround(p.y * inv), std::llround(p.z * inv)};
            auto [it, inserted] = map.try_emplace(k, static_cast<int>(verts_.size()));
            if (inserted) verts_.push_back(p);
            return it->second;
        };
        tris_.reserve(in_.size());
        for (size_t i = 0; i < in_.size(); ++i) {
            const auto& t = in_[i];
            int a = vid(t.p[0]), b = vid(t.p[1]), c = vid(t.p[2]);
            if (a == b || b == c || a == c) continue;
            Vec3 cr = cross(P(b) - P(a), P(c) - P(a));
            double area = length(cr) * 0.5;
            if (area < s_.minTriangleArea) continue;
            Vec3 n = cr / (2 * area);
            if (lengthSq(t.normalHint) > 1e-12 && dot(n, t.normalHint) < 0) {
                std::swap(b, c);
                n = -n;
            }
            tris_.push_back({{a, b, c}, t.surface, n, dot(n, P(a)), area, static_cast<int>(i)});
        }
        out_.stats.triangles += tris_.size();
    }

    void buildEdges() {
        edges_.reserve(tris_.size() * 2);
        for (size_t i = 0; i < tris_.size(); ++i)
            for (int k = 0; k < 3; ++k) edges_[edgeKey(tris_[i].v[k], tris_[i].v[(k + 1) % 3])].push_back(static_cast<int>(i));
    }

    std::vector<std::vector<int>> components() {
        std::vector<int> parent(tris_.size());
        std::iota(parent.begin(), parent.end(), 0);
        auto find = [&](int x) {
            while (parent[static_cast<size_t>(x)] != x) {
                parent[static_cast<size_t>(x)] = parent[static_cast<size_t>(parent[static_cast<size_t>(x)])];
                x = parent[static_cast<size_t>(x)];
            }
            return x;
        };
        for (auto& [k, list] : edges_)
            for (size_t i = 1; i < list.size(); ++i) {
                int a = find(list[0]), b = find(list[i]);
                if (a != b) parent[static_cast<size_t>(a)] = b;
            }
        std::unordered_map<int, size_t> index;
        std::vector<std::vector<int>> comps;
        for (size_t i = 0; i < tris_.size(); ++i) {
            int r = find(static_cast<int>(i));
            auto [it, inserted] = index.try_emplace(r, comps.size());
            if (inserted) comps.emplace_back();
            comps[it->second].push_back(static_cast<int>(i));
        }
        return comps;
    }

    int majoritySurface(const std::vector<int>& comp) const {
        std::map<int, double> area;
        for (int t : comp) area[tris_[static_cast<size_t>(t)].surf] += tris_[static_cast<size_t>(t)].area;
        return std::max_element(area.begin(), area.end(), [](auto& a, auto& b) { return a.second < b.second; })->first;
    }

    // Groups triangle normals into clusters (dot > 0.9995).
    std::vector<int> clusterNormals(const std::vector<int>& comp, std::vector<Vec3>& normals, size_t maxClusters) const {
        std::vector<int> clusterOf(comp.size(), -1);
        for (size_t i = 0; i < comp.size(); ++i) {
            const Vec3& n = tris_[static_cast<size_t>(comp[i])].n;
            for (size_t c = 0; c < normals.size(); ++c)
                if (dot(normals[c], n) > 0.9995) {
                    clusterOf[i] = static_cast<int>(c);
                    break;
                }
            if (clusterOf[i] < 0) {
                if (normals.size() >= maxClusters) return {};
                normals.push_back(n);
                clusterOf[i] = static_cast<int>(normals.size() - 1);
            }
        }
        return clusterOf;
    }

    bool tryBox(const std::vector<int>& comp) {
        if (comp.size() < 12) return false;
        std::vector<Vec3> normals;
        auto clusterOf = clusterNormals(comp, normals, 6);
        if (clusterOf.empty() || normals.size() != 6) return false;
        // Pair opposite clusters
        int opposite[6] = {-1, -1, -1, -1, -1, -1};
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j)
                if (i != j && dot(normals[static_cast<size_t>(i)], normals[static_cast<size_t>(j)]) < -0.9995) opposite[i] = j;
        for (int i = 0; i < 6; ++i)
            if (opposite[i] < 0) return false;
        std::vector<int> axisClusters;
        for (int i = 0; i < 6; ++i)
            if (std::find(axisClusters.begin(), axisClusters.end(), opposite[i]) == axisClusters.end()) axisClusters.push_back(i);
        if (axisClusters.size() != 3) return false;
        Vec3 a0 = normals[static_cast<size_t>(axisClusters[0])];
        Vec3 a1 = normals[static_cast<size_t>(axisClusters[1])];
        Vec3 a2c = normals[static_cast<size_t>(axisClusters[2])];
        if (std::abs(dot(a0, a1)) > 1e-3 || std::abs(dot(a0, a2c)) > 1e-3 || std::abs(dot(a1, a2c)) > 1e-3) return false;
        a1 = normalize(a1 - a0 * dot(a0, a1));
        Vec3 a2 = cross(a0, a1);
        Vec3 axes[3] = {a0, a1, a2};
        double mn[3] = {1e300, 1e300, 1e300}, mx[3] = {-1e300, -1e300, -1e300};
        for (int t : comp)
            for (int k = 0; k < 3; ++k) {
                const Vec3& p = P(tris_[static_cast<size_t>(t)].v[k]);
                for (int a = 0; a < 3; ++a) {
                    double d = dot(p, axes[a]);
                    mn[a] = std::min(mn[a], d);
                    mx[a] = std::max(mx[a], d);
                }
            }
        // Every triangle must lie on its extreme plane.
        double tol = 0.01;
        for (size_t i = 0; i < comp.size(); ++i) {
            const Tri& t = tris_[static_cast<size_t>(comp[i])];
            int axis = -1;
            bool positive = false;
            for (int a = 0; a < 3; ++a) {
                double dd = dot(t.n, axes[a]);
                if (std::abs(dd) > 0.999) {
                    axis = a;
                    positive = dd > 0;
                }
            }
            if (axis < 0) return false;
            double target = positive ? mx[axis] : mn[axis];
            for (int k = 0; k < 3; ++k)
                if (std::abs(dot(P(t.v[k]), axes[axis]) - target) > tol) return false;
        }
        double e[3] = {mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2]};
        double boxArea = 2 * (e[0] * e[1] + e[1] * e[2] + e[0] * e[2]);
        double sum = 0;
        for (int t : comp) sum += tris_[static_cast<size_t>(t)].area;
        if (std::abs(sum - boxArea) > 0.01 * boxArea + 1e-4) return false;

        PartSpec s;
        s.kind = PartSpec::Kind::Block;
        s.solid = true;
        s.surface = majoritySurface(comp);
        s.size = {std::max(e[0], 0.001), std::max(e[1], 0.001), std::max(e[2], 0.001)};
        s.cframe.r = Mat3::fromColumns(a0, a1, a2);
        s.cframe.p = a0 * ((mn[0] + mx[0]) * 0.5) + a1 * ((mn[1] + mx[1]) * 0.5) + a2 * ((mn[2] + mx[2]) * 0.5);
        out_.parts.push_back(s);
        ++out_.stats.boxes;
        return true;
    }

    // A corner counts as square when the angle is within tolerance AND the drift it causes at the far end of either
    // edge stays tiny: a long thin strip that is 0.05 degrees off would otherwise be widened noticeably.
    int rightAngleVertex(const Tri& t, double tol = 1e-3) const {
        for (int k = 0; k < 3; ++k) {
            Vec3 e1 = P(t.v[(k + 1) % 3]) - P(t.v[k]);
            Vec3 e2 = P(t.v[(k + 2) % 3]) - P(t.v[k]);
            double l1 = length(e1), l2 = length(e2);
            if (l1 <= 0 || l2 <= 0) continue;
            double d = std::abs(dot(e1, e2));
            if (d >= tol * l1 * l2) continue;
            double drift = std::max(d / l1, d / l2); // offset of one edge's far end along the other edge
            if (drift <= std::min(0.002, 0.01 * std::min(l1, l2))) return k;
        }
        return -1;
    }

    bool tryPrism(const std::vector<int>& comp) {
        if (comp.size() < 8 || comp.size() > 64) return false;
        std::vector<Vec3> normals;
        auto clusterOf = clusterNormals(comp, normals, 5);
        if (clusterOf.empty() || normals.size() != 5) return false;
        // Find the cap pair (opposite normals), the other three must be perpendicular to it.
        int capA = -1, capB = -1;
        for (int i = 0; i < 5 && capA < 0; ++i)
            for (int j = i + 1; j < 5; ++j)
                if (dot(normals[static_cast<size_t>(i)], normals[static_cast<size_t>(j)]) < -0.9995) {
                    capA = i;
                    capB = j;
                    break;
                }
        if (capA < 0) return false;
        Vec3 cn = normals[static_cast<size_t>(capA)];
        for (int i = 0; i < 5; ++i)
            if (i != capA && i != capB && std::abs(dot(normals[static_cast<size_t>(i)], cn)) > 1e-3) return false;
        // Each cap must be a single triangle with a right angle.
        int capTri = -1, capCount = 0, capBCount = 0;
        for (size_t i = 0; i < comp.size(); ++i) {
            if (clusterOf[i] == capA) {
                capTri = comp[i];
                ++capCount;
            } else if (clusterOf[i] == capB) {
                ++capBCount;
            }
        }
        if (capCount != 1 || capBCount != 1) return false;
        const Tri& cap = tris_[static_cast<size_t>(capTri)];
        int k = rightAngleVertex(cap);
        if (k < 0) return false;
        double dA = dot(cn, P(cap.v[0]));
        double minD = dA, maxD = dA;
        for (int t : comp)
            for (int v = 0; v < 3; ++v) {
                double d = dot(cn, P(tris_[static_cast<size_t>(t)].v[v]));
                minD = std::min(minD, d);
                maxD = std::max(maxD, d);
            }
        double thickness = maxD - minD;
        if (std::abs(maxD - dA) > 0.01 || thickness < 0.001) return false;
        // Area check
        const Vec3& R = P(cap.v[k]);
        const Vec3& A = P(cap.v[(k + 1) % 3]);
        const Vec3& B = P(cap.v[(k + 2) % 3]);
        double perimeter = length(A - R) + length(B - R) + length(A - B);
        double expected = 2 * cap.area + perimeter * thickness;
        double sum = 0;
        for (int t : comp) sum += tris_[static_cast<size_t>(t)].area;
        if (std::abs(sum - expected) > 0.01 * expected + 1e-4) return false;
        PartSpec s = makeWedge(R, A, B, cn, thickness, majoritySurface(comp));
        s.solid = true;
        out_.parts.push_back(s);
        ++out_.stats.prisms;
        return true;
    }

    void processComponent(const std::vector<int>& comp) {
        if (s_.detectSolids && (tryBox(comp) || tryPrism(comp))) return;

        std::vector<PartSpec> parts;
        size_t rects = 0, merged = 0, wedges = 0;
        std::unordered_map<int, int> regionOf;
        regionOf.reserve(comp.size());
        std::vector<std::vector<int>> regions;
        for (int seed : comp) {
            if (regionOf.contains(seed)) continue;
            int rid = static_cast<int>(regions.size());
            regions.emplace_back();
            auto& region = regions.back();
            const Tri& st = tris_[static_cast<size_t>(seed)];
            UvMap seedMap = uvMapOf(in_[static_cast<size_t>(st.src)]);
            std::vector<int> stack{seed};
            regionOf[seed] = rid;
            while (!stack.empty()) {
                int t = stack.back();
                stack.pop_back();
                region.push_back(t);
                const Tri& tt = tris_[static_cast<size_t>(t)];
                for (int k = 0; k < 3; ++k) {
                    auto it = edges_.find(edgeKey(tt.v[k], tt.v[(k + 1) % 3]));
                    if (it == edges_.end()) continue;
                    for (int u : it->second) {
                        if (u == t || regionOf.contains(u)) continue;
                        const Tri& ut = tris_[static_cast<size_t>(u)];
                        if (ut.surf != st.surf || dot(ut.n, st.n) < 0.99995) continue;
                        bool onPlane = true;
                        for (int v = 0; v < 3; ++v)
                            if (std::abs(dot(st.n, P(ut.v[v])) - st.d) > 0.005) onPlane = false;
                        if (!onPlane) continue;
                        if (s_.uvAware && !sameUvMapping(seedMap, uvMapOf(in_[static_cast<size_t>(ut.src)]))) continue;
                        regionOf[u] = rid;
                        stack.push_back(u);
                    }
                }
            }
        }

        std::vector<int> meshTris;
        double keptArea = 0;
        for (size_t rid = 0; rid < regions.size(); ++rid) {
            const auto& region = regions[rid];
            const Tri& st = tris_[static_cast<size_t>(region[0])];
            const UvMap regionMap = s_.uvAware ? uvMapOf(in_[static_cast<size_t>(st.src)]) : UvMap{};
            std::vector<PartSpec> rp;
            size_t rRects = 0, rMerged = 0, rWedges = 0;
            double regionArea = 0;
            for (int t : region) regionArea += tris_[static_cast<size_t>(t)].area;
            std::unordered_map<int, bool> used;
            struct Rect3 { Vec3 o, u, v; };
            std::vector<Rect3> rect3;
            for (int t : region) {
                if (used[t]) continue;
                const Tri& tt = tris_[static_cast<size_t>(t)];
                int k = rightAngleVertex(tt);
                if (k < 0) continue;
                int c = tt.v[k], a = tt.v[(k + 1) % 3], b = tt.v[(k + 2) % 3];
                auto it = edges_.find(edgeKey(a, b));
                if (it == edges_.end()) continue;
                Vec3 expectD = P(a) + P(b) - P(c);
                for (int u : it->second) {
                    if (u == t || used[u] || regionOf[u] != static_cast<int>(rid)) continue;
                    const Tri& ut = tris_[static_cast<size_t>(u)];
                    int m = -1;
                    for (int q = 0; q < 3; ++q)
                        if (ut.v[q] != a && ut.v[q] != b) m = q;
                    // The fourth corner must match within 1% of the shorter side (and never more than 0.01 studs).
                    double shortSide = std::min(length(P(a) - P(c)), length(P(b) - P(c)));
                    if (m < 0 || length(P(ut.v[m]) - expectD) > std::min(0.01, shortSide * 0.01)) continue;
                    used[t] = used[u] = true;
                    rect3.push_back({P(c), P(a) - P(c), P(b) - P(c)});
                    break;
                }
            }
            rRects += rect3.size();

            if (!rect3.empty()) {
                if (s_.mergeRectangles && rect3.size() > 1) {
                    // Group by in-plane orientation, then merge axis-aligned rectangles sharing full edges.
                    Vec3 n = st.n;
                    Vec3 b1 = normalize(std::abs(n.x) < 0.9 ? cross(n, Vec3{1, 0, 0}) : cross(n, Vec3{0, 1, 0}));
                    Vec3 b2 = cross(n, b1);
                    Vec3 origin = P(st.v[0]);
                    std::map<int64_t, std::vector<size_t>> groups;
                    for (size_t i = 0; i < rect3.size(); ++i) {
                        Vec3 A = normalize(rect3[i].u);
                        double th = std::atan2(dot(A, b2), dot(A, b1));
                        double q = std::fmod(th, kPi / 2);
                        if (q < 0) q += kPi / 2;
                        if (q > kPi / 2 - 2e-4) q = 0;
                        groups[std::llround(q / 2e-4)].push_back(i);
                    }
                    for (auto& [key, idx] : groups) {
                        double th = static_cast<double>(key) * 2e-4;
                        Vec3 A = b1 * std::cos(th) + b2 * std::sin(th);
                        Vec3 B = cross(n, A);
                        std::vector<Rect2> r2;
                        for (size_t i : idx) {
                            const auto& r = rect3[i];
                            Vec3 corners[4] = {r.o, r.o + r.u, r.o + r.v, r.o + r.u + r.v};
                            Rect2 q{1e300, -1e300, 1e300, -1e300};
                            for (auto& c : corners) {
                                double a = dot(c - origin, A), b = dot(c - origin, B);
                                q.a0 = std::min(q.a0, a);
                                q.a1 = std::max(q.a1, a);
                                q.b0 = std::min(q.b0, b);
                                q.b1 = std::max(q.b1, b);
                            }
                            r2.push_back(q);
                        }
                        size_t before = r2.size();
                        mergeRects(r2);
                        rMerged += before - r2.size();
                        for (auto& q : r2) {
                            Vec3 o = origin + A * q.a0 + B * q.b0 + n * (st.d - dot(n, origin));
                            emitSlabs(rp, o, A * (q.a1 - q.a0), B * (q.b1 - q.b0), n, st.surf, regionMap);
                        }
                    }
                } else {
                    for (auto& r : rect3) emitSlabs(rp, r.o, r.u, r.v, st.n, st.surf, regionMap);
                }
            }

            for (int t : region) {
                if (used[t]) continue;
                const Tri& tt = tris_[static_cast<size_t>(t)];
                int k = rightAngleVertex(tt);
                if (k >= 0) {
                    rp.push_back(makeWedge(P(tt.v[k]), P(tt.v[(k + 1) % 3]), P(tt.v[(k + 2) % 3]), tt.n, s_.thickness, tt.surf));
                    ++rWedges;
                    continue;
                }
                // Split at the altitude onto the longest edge.
                int li = 0;
                double best = -1;
                for (int e = 0; e < 3; ++e) {
                    double l = lengthSq(P(tt.v[(e + 1) % 3]) - P(tt.v[e]));
                    if (l > best) {
                        best = l;
                        li = e;
                    }
                }
                const Vec3& A = P(tt.v[li]);
                const Vec3& B = P(tt.v[(li + 1) % 3]);
                const Vec3& C = P(tt.v[(li + 2) % 3]);
                double tpar = dot(C - A, B - A) / best;
                Vec3 F = A + (B - A) * tpar;
                if (length(F - A) > 1e-3 && length(C - F) > 1e-3) {
                    rp.push_back(makeWedge(F, C, A, tt.n, s_.thickness, tt.surf));
                    ++rWedges;
                }
                if (length(F - B) > 1e-3 && length(C - F) > 1e-3) {
                    rp.push_back(makeWedge(F, C, B, tt.n, s_.thickness, tt.surf));
                    ++rWedges;
                }
            }
            // Fine detail (small average part area) is cheaper and better looking as a mesh.
            if (s_.meshFallback && !rp.empty() && regionArea / static_cast<double>(rp.size()) < s_.minPartArea) {
                meshTris.insert(meshTris.end(), region.begin(), region.end());
                continue;
            }
            // Self-check: the parts must reproduce the region exactly (same area, faces in the region's plane).
            if (!rp.empty()) {
                double covered = 0;
                for (auto& ps : rp) {
                    covered += faceArea(ps);
                    for (auto& c : visibleFace(ps))
                        if (std::abs(dot(st.n, c) - st.d) > 0.01) {
                            ++out_.stats.partsOffPlane;
                            break;
                        }
                }
                double err = std::abs(covered - regionArea) / std::max(regionArea, 1e-9);
                ++out_.stats.regionsChecked;
                if (err > 0.01 && std::abs(covered - regionArea) > 0.01) {
                    ++out_.stats.regionsAreaMismatch;
                    static std::atomic<int> dumped{0};
                    if (err > 0.05 && std::getenv("S2R_GEO_DEBUG") && dumped++ < 4) {
                        std::string msg = std::format("GEO DEBUG region: {} tris, area {:.4f}, covered {:.4f}, rects {} merged {} wedges {}\n",
                                                      region.size(), regionArea, covered, rRects, rMerged, rWedges);
                        for (int t : region) {
                            const Tri& tt = tris_[static_cast<size_t>(t)];
                            msg += std::format("  tri area {:.4f} rightAngle {}: ", tt.area, rightAngleVertex(tt));
                            for (int k = 0; k < 3; ++k) {
                                Vec3 q = P(tt.v[k]);
                                msg += std::format("({:.3f},{:.3f},{:.3f}) ", q.x, q.y, q.z);
                            }
                            msg += "\n";
                        }
                        for (auto& ps : rp) {
                            msg += std::format("  part {} size ({:.3f},{:.3f},{:.3f}) face:", ps.kind == PartSpec::Kind::Wedge ? "wedge" : "slab", ps.size.x,
                                               ps.size.y, ps.size.z);
                            for (auto& c : visibleFace(ps)) msg += std::format(" ({:.3f},{:.3f},{:.3f})", c.x, c.y, c.z);
                            msg += "\n";
                        }
                        logWarn("{}", msg);
                    }
                }
                out_.stats.worstAreaError = std::max(out_.stats.worstAreaError, regionArea > 0.01 ? err : 0.0);
            }
            for (auto& ps : rp) {
                if (ps.kind == PartSpec::Kind::Wedge) placeTexture(ps, regionMap);
                if (ps.textured) ++out_.stats.texturedParts;
                if (ps.textured && ps.textureSkewed) ++out_.stats.textureSkewedParts;
                if (ps.textured && ps.textureFlip) ++out_.stats.textureFlippedParts;
            }
            keptArea += regionArea;
            rects += rRects;
            merged += rMerged;
            wedges += rWedges;
            parts.insert(parts.end(), rp.begin(), rp.end());
        }

        bool allMesh = s_.meshFallback && static_cast<int>(parts.size()) >= s_.fallbackMinParts &&
                       static_cast<double>(parts.size()) > s_.fallbackRatio * static_cast<double>(comp.size());
        if (allMesh) meshTris = comp;
        if (!meshTris.empty()) {
            std::map<int, MeshFallback> bySurface;
            for (int t : meshTris) {
                const Tri& tt = tris_[static_cast<size_t>(t)];
                auto& m = bySurface[tt.surf];
                m.surface = tt.surf;
                m.triangles.push_back(in_[static_cast<size_t>(tt.src)]);
            }
            for (auto& [key, m] : bySurface) out_.meshes.push_back(std::move(m));
            out_.stats.fallbackTriangles += meshTris.size();
            for (int t : meshTris) out_.stats.meshArea += tris_[static_cast<size_t>(t)].area;
            if (allMesh) return;
        }
        out_.stats.partArea += keptArea;
        out_.stats.rectangles += rects;
        out_.stats.mergedRectangles += merged;
        out_.stats.wedges += wedges;
        out_.parts.insert(out_.parts.end(), parts.begin(), parts.end());
    }

    void emitSlabs(std::vector<PartSpec>& parts, Vec3 o, Vec3 u, Vec3 v, const Vec3& n, int surf, const UvMap& map) {
        // Rotate the rectangle's description (same area, different corner/axes) so the slab's texture U axis (-X)
        // follows the source texture's U direction.
        if (map.valid) {
            const Vec3 cand[4][3] = {{o, u, v}, {o + u, v, -u}, {o + u + v, -u, -v}, {o + v, -v, u}};
            int best = 0;
            double bestScore = -1e300;
            for (int k = 0; k < 4; ++k) {
                Vec3 X = normalize(cand[k][1]);
                double score = dot(-X, normalize(map.gu));
                if (score > bestScore) {
                    bestScore = score;
                    best = k;
                }
            }
            o = cand[best][0];
            u = cand[best][1];
            v = cand[best][2];
        }
        // Roblox parts are limited to 2048 studs per axis.
        const double maxLen = 2000.0;
        int nu = std::max(1, static_cast<int>(std::ceil(length(u) / maxLen)));
        int nv = std::max(1, static_cast<int>(std::ceil(length(v) / maxLen)));
        Vec3 du = u / nu, dv = v / nv;
        for (int i = 0; i < nu; ++i)
            for (int j = 0; j < nv; ++j) {
                PartSpec ps = makeSlab(o + du * i + dv * j, du, dv, n, s_.thickness, surf);
                placeTexture(ps, map);
                parts.push_back(ps);
            }
    }

    static void mergeRects(std::vector<Rect2>& r) {
        const double eps = 2e-3;
        auto near = [&](double a, double b) { return std::abs(a - b) < eps; };
        // Snap to a 1/1000 stud grid so sorting is exact and nearly equal edges compare equal.
        auto snap = [](double v) { return static_cast<double>(std::llround(v * 1000.0)) / 1000.0; };
        for (auto& q : r) {
            q.a0 = snap(q.a0);
            q.a1 = snap(q.a1);
            q.b0 = snap(q.b0);
            q.b1 = snap(q.b1);
        }
        bool changed = true;
        while (changed && r.size() > 1) {
            changed = false;
            // Merge along A (same b-span, touching in a)
            std::sort(r.begin(), r.end(), [](const Rect2& x, const Rect2& y) {
                if (x.b0 != y.b0) return x.b0 < y.b0;
                if (x.b1 != y.b1) return x.b1 < y.b1;
                return x.a0 < y.a0;
            });
            std::vector<Rect2> out;
            for (auto& q : r) {
                if (!out.empty() && near(out.back().b0, q.b0) && near(out.back().b1, q.b1) && near(out.back().a1, q.a0)) {
                    out.back().a1 = q.a1;
                    changed = true;
                } else {
                    out.push_back(q);
                }
            }
            r.swap(out);
            // Merge along B (same a-span, touching in b)
            std::sort(r.begin(), r.end(), [](const Rect2& x, const Rect2& y) {
                if (x.a0 != y.a0) return x.a0 < y.a0;
                if (x.a1 != y.a1) return x.a1 < y.a1;
                return x.b0 < y.b0;
            });
            out.clear();
            for (auto& q : r) {
                if (!out.empty() && near(out.back().a0, q.a0) && near(out.back().a1, q.a1) && near(out.back().b1, q.b0)) {
                    out.back().b1 = q.b1;
                    changed = true;
                } else {
                    out.push_back(q);
                }
            }
            r.swap(out);
        }
    }
};

} // namespace

void placeTextureForTest(PartSpec& ps, const Vec3& origin, const Vec3& gu, const Vec3& gv, double u0, double v0) {
    UvMap m;
    m.valid = true;
    m.origin = origin;
    m.gu = gu;
    m.gv = gv;
    m.u0 = u0;
    m.v0 = v0;
    placeTexture(ps, m);
}

GeoResult buildParts(const std::vector<GeoTriangle>& triangles, const GeoSettings& settings) {
    GeoResult out;
    Builder b(triangles, settings, out);
    b.run();
    return out;
}

} // namespace s2r
