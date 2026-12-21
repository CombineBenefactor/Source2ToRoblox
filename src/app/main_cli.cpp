// Command line front-end: game/map listing, conversion queue and developer dump tools.
#include "app/AppSettings.h"
#include "app/GameLibrary.h"
#include "app/JobQueue.h"
#include "convert/AssetCache.h"
#include "convert/Glb.h"
#include "roblox/OpenCloud.h"
#include "core/Log.h"
#include "core/Util.h"
#include "source2/FileSystem.h"
#include "source2/Resource.h"
#include "source2/Model.h"
#include "source2/Texture.h"
#include "source2/World.h"
#include "source2/Sound.h"
#include "convert/Converter.h"
#include "convert/CloudFinalize.h"
#include "convert/ContentCheck.h"
#include "convert/ClipGore.h"
#include "convert/WorldGeometry.h"
#include "roblox/Instance.h"
#include "roblox/PlaceFile.h"
#include "app/Edition.h"
#include "app/FlaggedStore.h"
#include "app/Version.h"

#include "EmbeddedPlugin.h"

#include <Windows.h>

#include <chrono>
#include <format>
#include <map>
#include <set>

#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <array>
#include <atomic>
#include <thread>

using namespace s2r;

static int dumpResource(const std::string& vpkOrDir, const std::string& path, size_t maxChars) {
    GameFileSystem fsys;
    fs::path p = utf8ToPath(vpkOrDir);
    if (iendsWith(vpkOrDir, ".vpk")) fsys.mountVpk(p);
    else fsys.mountDirectory(p);
    auto bytes = fsys.read(path);
    if (!bytes) {
        std::cerr << "not found: " << path << "\n";
        return 1;
    }
    Resource res(std::move(*bytes));
    std::cout << "version " << res.version() << "\n";
    for (auto& b : res.blocks()) std::cout << "block " << b.typeName() << " @" << b.offset << " size " << b.size << "\n";
    for (auto& r : res.externalRefs()) std::cout << "ref " << hex64(r.id) << " " << r.name << "\n";
    for (auto& b : res.blocks()) {
        auto span = res.blockData(b);
        if (isBinaryKV3(span)) {
            std::string text = res.parseBlockKV3(b).toText(0, maxChars > 1000000 ? 100000000 : 256);
            if (text.size() > maxChars) text = text.substr(0, maxChars) + "\n...";
            std::cout << "=== " << b.typeName() << " ===\n" << text << "\n";
        }
    }
    return 0;
}

static int mapInfo(const std::string& gameRoot, const std::string& mod, const std::string& map) {
    GameFileSystem fsys;
    fsys.mountVpk(utf8ToPath(gameRoot) / utf8ToPath(mod) / L"maps" / utf8ToPath(map + ".vpk"));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    auto data = loadMap(fsys, map);
    if (!data) return 1;
    std::map<std::string, int> classes;
    for (auto& e : data->entities) classes[e.classname()]++;
    for (auto& [k, v] : classes) std::cout << v << "  " << k << "\n";
    // Scene objects by model path pattern (digits as #), with the flags seen: tells world meshes from baked props.
    std::map<std::string, std::pair<int, std::set<int64_t>>> patterns;
    for (auto& so : data->sceneObjects) {
        std::string m = toLower(so.model), pat;
        if (!startsWith(m, "maps/")) pat = "models/... (" + m.substr(0, m.find('/', 7) == std::string::npos ? m.size() : m.find('/', 7)) + ")";
        else
            for (char c : m) pat += std::isdigit(static_cast<unsigned char>(c)) ? '#' : c;
        auto& e = patterns[pat];
        ++e.first;
        e.second.insert(so.flags);
    }
    std::cout << "== scene objects by model pattern (count, flags)\n";
    for (auto& [k, v] : patterns) {
        std::string flags;
        for (auto f : v.second) flags += std::format("{}{:#x}", flags.empty() ? "" : " ", f);
        std::cout << std::format("{:6}  {}   [{}]\n", v.first, k, flags);
    }
    size_t tris = 0, models = 0;
    std::map<std::string, int> uniq;
    for (auto& so : data->sceneObjects) uniq[so.model]++;
    auto t0 = std::chrono::steady_clock::now();
    for (auto& [m, n] : uniq) {
        auto mi = loadModel(fsys, m);
        if (mi) {
            tris += mi->triangleCount() * n;
            ++models;
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    // Triangles by material origin: materials from model folders (props baked into the world) vs world materials,
    // per world-node model kind.
    {
        std::map<std::string, std::array<size_t, 2>> byKind; // kind -> {world tris, prop-material tris}
        std::map<std::string, size_t> propMats, worldMats;
        for (auto& [m, n] : uniq) {
            auto mi = loadModel(fsys, m);
            if (!mi) continue;
            std::string lm = toLower(m);
            std::string kind = lm.find("_agg_merge_") != std::string::npos ? "agg_merge" : lm.find("_agg_prop_") != std::string::npos ? "agg_prop"
                             : lm.find("mesh_overlay") != std::string::npos ? "overlay" : lm.find("_mt_") != std::string::npos ? "mt_(material)"
                             : lm.find("mesh_mat") != std::string::npos ? "mesh_mat" : startsWith(lm, "maps/") ? "other maps/" : "models/";
            for (auto& mesh : mi->meshes)
                for (auto& sm : mesh.subMeshes) {
                    std::string mat = toLower(sm.material);
                    bool fromModel = mat.find("/models/") != std::string::npos || startsWith(mat, "models/");
                    size_t t = sm.triangleCount() * n;
                    byKind[kind][fromModel ? 1 : 0] += t;
                    (fromModel ? propMats : worldMats)[mat] += t;
                }
        }
        std::cout << "== triangles by world-node kind: world materials / model materials\n";
        for (auto& [k, v] : byKind) std::cout << std::format("  {:16} {:>9} / {:>9}\n", k, v[0], v[1]);
        auto top = [](const std::map<std::string, size_t>& m, const char* what) {
            std::vector<std::pair<size_t, std::string>> v;
            for (auto& [k, c] : m) v.push_back({c, k});
            std::sort(v.rbegin(), v.rend());
            std::cout << "== top " << what << "\n";
            for (size_t i = 0; i < v.size() && i < 8; ++i) std::cout << std::format("  {:>8}  {}\n", v[i].first, v[i].second);
        };
        top(propMats, "model-folder materials");
        top(worldMats, "world materials");
    }
    std::cout << "unique models " << uniq.size() << " loaded " << models << " total tris " << tris << " in "
              << std::chrono::duration<double>(t1 - t0).count() << "s\n";
    // decode a few textures
    int decoded = 0;
    for (auto& [m, n] : uniq) {
        auto mi = loadModel(fsys, m);
        if (!mi || mi->meshes.empty()) continue;
        for (auto& sm : mi->meshes[0].subMeshes) {
            auto mat = loadMaterial(fsys, sm.material);
            if (!mat) continue;
            auto tex = mat->colorTexture();
            auto tb = fsys.readResource(tex);
            if (!tb) continue;
            Resource tr(std::move(*tb));
            Texture t(tr);
            Image img = t.decode(0, 256);
            double r, g, b;
            img.averageColor(r, g, b);
            std::cout << tex << " fmt " << int(t.format()) << " " << t.width() << "x" << t.height() << " avg " << r << "," << g << "," << b << "\n";
            if (decoded == 0) writeFileBytes("test_texture.png", img.encodePng());
            if (++decoded >= 6) break;
        }
        if (decoded >= 6) break;
    }
    return 0;
}

static int dumpEntities(const std::string& gameRoot, const std::string& mod, const std::string& map, const std::string& classFilter) {
    GameFileSystem fsys;
    fsys.mountVpk(utf8ToPath(gameRoot) / utf8ToPath(mod) / L"maps" / utf8ToPath(map + ".vpk"));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    registerEntityKeyNamesFromFgds({utf8ToPath(gameRoot) / L"core", utf8ToPath(gameRoot) / utf8ToPath(mod)});
    auto data = loadMap(fsys, map);
    if (!data) return 1;
    auto filters = split(classFilter, ',');
    for (auto& e : data->entities) {
        std::string cls = e.classname();
        bool match = false;
        for (auto& f : filters) match |= (f == "*" || cls == f || (f.back() == '*' && startsWith(cls, f.substr(0, f.size() - 1))));
        if (!match) continue;
        std::cout << "== " << cls << "\n";
        for (auto& [h, v] : e.values) {
            std::string n = entityKeyName(h);
            std::cout << "  " << (n.empty() ? std::format("#{:08x}", h) : n) << " = " << v.toText(0, 32) << "\n";
        }
    }
    return 0;
}

static int dumpTexture(const std::string& vpk, const std::string& path, const std::string& outPrefix) {
    GameFileSystem fsys;
    fsys.mountVpk(utf8ToPath(vpk));
    auto bytes = fsys.readResource(path);
    if (!bytes) return 1;
    Resource res(std::move(*bytes));
    Texture t(res);
    std::cout << "format " << int(t.format()) << " " << t.width() << "x" << t.height() << "x" << t.depth() << " mips " << t.mipCount()
              << " cube " << t.isCubemap() << " ycocg " << t.isYCoCg() << " hemioct " << t.isHemiOctNormal() << "\n";
    int faces = t.isCubemap() ? 6 : 1;
    for (int f = 0; f < faces; ++f) writeFileBytes(utf8ToPath(outPrefix + std::to_string(f) + ".png"), t.decode(f, 512).encodePng());
    return 0;
}

static int eventsCommand(const std::string& gameRoot, const std::string& mod, const std::string& filter, const std::string& mapVpk) {
    GameFileSystem fsys;
    if (!mapVpk.empty()) fsys.mountVpk(utf8ToPath(mapVpk));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    SoundEventDatabase db;
    db.load(fsys);
    std::string f = toLower(filter);
    int shown = 0;
    for (auto& name : db.names()) {
        if (toLower(name).find(f) == std::string::npos) continue;
        std::cout << name << "\n";
        if (shown++ < 3)
            if (const KVValue* v = db.raw(name)) std::cout << v->toText(2, 40) << "\n";
    }
    return 0;
}

static int selfTestCommand() {
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::cout << (ok ? "PASS " : "FAIL ") << what << "\n";
        if (!ok) ++failures;
    };
    std::string secret = "dummy-not-a-real-key-0123456789";
    std::string sealed = protectSecret(secret);
    check(!sealed.empty() && sealed.find(secret) == std::string::npos, "DPAPI protect hides the secret");
    check(unprotectSecret(sealed) == secret, "DPAPI round trip");
    check(unprotectSecret("bm90LWRwYXBp").empty(), "DPAPI rejects foreign data");
    ConvertSettings a;
    a.unitsPerStud = 16;
    a.minPartArea = 0.75;
    a.creator.isGroup = true;
    a.creator.id = "12345";
    a.apiKey = secret;
    ConvertSettings b;
    settingsFromJson(settingsToJson(a, false), b);
    check(b.unitsPerStud == 16 && b.minPartArea == 0.75 && b.creator.isGroup && b.creator.id == "12345", "settings JSON round trip");
    check(b.apiKey.empty() && settingsToJson(a, false).find(secret) == std::string::npos, "settings JSON omits the API key");
    return failures == 0 ? 0 : 1;
}

// Dev tool: shader / texture slot statistics for every material a map uses.
// Dev: writes a small model with the Texture / SurfaceAppearance properties the converter sets (place writer test).
// With asset ids it also adds a plate whose Top Texture has those maps but no texture pack (as in a converted place).
static int writeTestModelCommand(int argc, char** argv) {
    using namespace rbx;
    const char* out = argv[2];
    Instance root("DataModel");
    Instance* model = root.add("Model", "S2R_WriterTest");
    if (argc >= 7) {
        Instance* part = model->add("Part", "PbrPlate");
        part->set("Anchored", true);
        part->set("size", Vector3f{16, 0.4f, 16});
        CFrameF cf;
        cf.p = {0, 5, 140};
        part->set("CFrame", cf);
        Instance* t = part->add("Texture", "Texture");
        t->set("Face", EnumValue{enums::Top});
        t->set("Texture", ContentId{argv[3]});
        t->set("NormalMap", ContentId{argv[4]});
        t->set("RoughnessMap", ContentId{argv[5]});
        t->set("MetalnessMap", ContentId{argv[6]});
        t->set("StudsPerTileU", 8.0f);
        t->set("StudsPerTileV", 8.0f);
        t->setAttribute("S2R_Pbr", true);
    }
    for (int i = 0; i < 3; ++i) {
        Instance* t = model->add("Texture", std::format("T{}", i));
        t->set("Texture", ContentId{"rbxassetid://76208147260101"});
        t->set("Rotation", 33.5f);
        if (i != 1) {
            t->set("NormalMap", ContentId{"rbxassetid://111"});
            t->set("RoughnessMap", ContentId{"rbxassetid://222"});
            t->set("MetalnessMap", ContentId{"rbxassetid://333"});
            t->set("EmissiveMaskContent", ContentUri{std::format("rbxassetid://44{}", i)});
            t->set("EmissiveStrength", 2.5f);
            t->set("EmissiveTint", toColor3(1, 0.5, 0.25));
            t->setAttribute("S2R_Pbr", true);
        }
    }
    Instance* sa = model->add("SurfaceAppearance", "SA");
    sa->set("ColorMap", ContentId{"rbxassetid://76208147260101"});
    sa->set("EmissiveMaskContent", ContentUri{"rbxassetid://555"});
    sa->set("EmissiveStrength", 3.0f);
    writeFileBytes(utf8ToPath(out), writeBinary(root));
    std::cout << "wrote " << out << "\n";
    return 0;
}

// Dev: one mesh twice, with only its TextureID and with a SurfaceAppearance written into the file (no texture pack).
// write-test-sa <out> <mesh> <color> <normal> <rough> <metal> <sx> <sy> <sz>
static int writeTestSaCommand(char** a) {
    using namespace rbx;
    Instance root("DataModel");
    Instance* model = root.add("Model", "S2R_SaTest");
    Vector3f size{std::stof(a[8]), std::stof(a[9]), std::stof(a[10])};
    for (int withSa = 0; withSa < 2; ++withSa) {
        Instance* p = model->add("MeshPart", withSa ? "WithSurfaceAppearance" : "TextureIdOnly");
        p->set("Anchored", true);
        CFrameF cf;
        cf.p = {withSa ? 8.0f : -8.0f, size.y / 2 + 1, 170};
        p->set("CFrame", cf);
        p->set("size", size);
        p->set("InitialSize", size);
        p->set("MeshId", ContentId{a[3]});
        p->set("TextureID", ContentId{a[4]});
        if (withSa) {
            Instance* sa = p->add("SurfaceAppearance", "SurfaceAppearance");
            sa->set("ColorMap", ContentId{a[4]});
            sa->set("NormalMap", ContentId{a[5]});
            sa->set("RoughnessMap", ContentId{a[6]});
            sa->set("MetalnessMap", ContentId{a[7]});
            sa->set("AlphaMode", EnumValue{enums::Alpha_Overlay});
        }
    }
    writeFileBytes(utf8ToPath(a[2]), writeBinary(root));
    std::cout << "wrote " << a[2] << "\n";
    return 0;
}

// Dev: Texture settings for a part at the origin (identity rotation) and a source UV mapping (texture placement test).
// texplace slab|wedge sx sy sz gux guy guz gvx gvy gvz u0 v0
static int texPlaceCommand(char** a) {
    PartSpec ps;
    ps.kind = std::string(a[2]) == "wedge" ? PartSpec::Kind::Wedge : PartSpec::Kind::Block;
    ps.size = {std::stod(a[3]), std::stod(a[4]), std::stod(a[5])};
    Vec3 gu{std::stod(a[6]), std::stod(a[7]), std::stod(a[8])}, gv{std::stod(a[9]), std::stod(a[10]), std::stod(a[11])};
    placeTextureForTest(ps, {0, 0, 0}, gu, gv, std::stod(a[12]), std::stod(a[13]));
    std::cout << std::format("{} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {}\n", ps.textured ? 1 : 0, ps.studsPerTileU, ps.studsPerTileV, ps.offsetU,
                             ps.offsetV, ps.textureRotation, static_cast<int>(ps.textureFlip));
    return 0;
}

// Dev: every self-illuminated material of a map, with its self-illum textures and parameters.
static int selfIllumCommand(const std::string& gameRoot, const std::string& mod, const std::string& map, const std::string& mapVpk) {
    GameFileSystem fsys;
    if (!mapVpk.empty()) fsys.mountVpk(utf8ToPath(mapVpk));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    auto data = loadMap(fsys, map);
    if (!data) return 1;
    std::set<std::string> modelPaths, matPaths;
    for (auto& so : data->sceneObjects) modelPaths.insert(normalizeResourcePath(so.model));
    for (auto& e : data->entities)
        if (!e.get("model").empty()) modelPaths.insert(normalizeResourcePath(e.get("model")));
    for (auto& mp : modelPaths)
        if (auto m = loadModel(fsys, mp))
            for (auto& mesh : m->meshes)
                for (auto& sm : mesh.subMeshes) matPaths.insert(normalizeResourcePath(sm.material));
    for (auto& mp : matPaths) {
        auto mat = loadMaterial(fsys, mp);
        if (!mat || !mat->selfIllum()) continue;
        std::cout << mp << "  [" << mat->shader << "]\n";
        auto illum = [](const std::string& k) { return toLower(k).find("illum") != std::string::npos || toLower(k).find("emiss") != std::string::npos; };
        for (auto& [k, v] : mat->textures)
            if (illum(k) || k == "g_tColor") std::cout << "    " << k << " = " << v << "\n";
        for (auto& [k, v] : mat->floats)
            if (illum(k)) std::cout << std::format("    {} = {}\n", k, v);
        for (auto& [k, v] : mat->vectors)
            if (illum(k)) std::cout << std::format("    {} = {} {} {} {}\n", k, v.x, v.y, v.z, v.w);
    }
    return 0;
}

static int materialsCommand(const std::string& gameRoot, const std::string& mod, const std::string& map, const std::string& mapVpk) {
    GameFileSystem fsys;
    if (!mapVpk.empty()) fsys.mountVpk(utf8ToPath(mapVpk));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    auto data = loadMap(fsys, map);
    if (!data) return 1;
    std::set<std::string> modelPaths;
    for (auto& so : data->sceneObjects) modelPaths.insert(normalizeResourcePath(so.model));
    for (auto& e : data->entities)
        if (!e.get("model").empty()) modelPaths.insert(normalizeResourcePath(e.get("model")));
    std::set<std::string> matPaths;
    for (auto& mp : modelPaths)
        if (auto m = loadModel(fsys, mp))
            for (auto& mesh : m->meshes)
                for (auto& sm : mesh.subMeshes) matPaths.insert(normalizeResourcePath(sm.material));
    std::map<std::string, int> shaders, slots;
    std::map<std::string, std::string> slotExample;
    std::map<std::string, int> flags;
    for (auto& mp : matPaths) {
        auto mat = loadMaterial(fsys, mp);
        if (!mat) continue;
        shaders[mat->shader]++;
        for (auto& [k, v] : mat->textures) {
            std::string key = mat->shader + " " + k;
            slots[key]++;
            if (!slotExample.contains(key)) slotExample[key] = v;
        }
        for (auto& [k, v] : mat->ints)
            if (startsWith(k, "F_") && v != 0) flags[mat->shader + " " + k]++;
    }
    std::cout << matPaths.size() << " materials\n== shaders\n";
    for (auto& [k, v] : shaders) std::cout << std::format("{:6} {}\n", v, k);
    std::cout << "== texture slots (count, shader slot, example)\n";
    for (auto& [k, v] : slots) std::cout << std::format("{:6} {}   {}\n", v, k, slotExample[k]);
    std::cout << "== enabled feature flags\n";
    for (auto& [k, v] : flags) std::cout << std::format("{:6} {}\n", v, k);
    return 0;
}

// Dev tool: codec hints and raw channel statistics of textures.
static int texInfoCommand(const std::string& gameRoot, const std::string& mod, const std::string& mapVpk, const std::vector<std::string>& paths) {
    GameFileSystem fsys;
    if (!mapVpk.empty()) fsys.mountVpk(utf8ToPath(mapVpk));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    for (auto& path : paths) {
        auto bytes = fsys.readResource(path);
        if (!bytes) {
            std::cout << path << ": not found\n";
            continue;
        }
        Resource res(std::move(*bytes));
        Texture t(res);
        Image img = t.decodeRaw(0, 256);
        double mean[4] = {}, sq[4] = {};
        size_t n = img.rgba.size() / 4;
        for (size_t i = 0; i < n; ++i)
            for (int c = 0; c < 4; ++c) {
                double v = img.rgba[i * 4 + c] / 255.0;
                mean[c] += v;
                sq[c] += v * v;
            }
        std::cout << std::format("{}\n  format {} {}x{} roughnessChannel {}\n  raw mean/std:", path, static_cast<int>(t.format()), t.width(), t.height(),
                                 t.packedRoughnessChannel());
        for (int c = 0; c < 4; ++c) {
            double m = mean[c] / n;
            std::cout << std::format("  {}={:.2f}/{:.2f}", "RGBA"[c], m, std::sqrt(std::max(0.0, sq[c] / n - m * m)));
        }
        std::cout << "\n";
        for (auto& line : split(t.codecHints(), '\n'))
            if (line.find("Roughness") != std::string::npos || line.find("Hemi") != std::string::npos || line.find("Metal") != std::string::npos ||
                line.find("Compiler") != std::string::npos || line.find("Channel") != std::string::npos || line.find("YCoCg") != std::string::npos ||
                line.find("Normal") != std::string::npos || line.find("Gloss") != std::string::npos)
                std::cout << "    " << line << "\n";
    }
    return 0;
}

// Uploads one PNG with the saved API key and creator; prints the asset id (dev tool, e.g. for sky orientation tests).
static int uploadImageCommand(const std::string& file, const std::string& name) {
    AppSettings app = loadAppSettings();
    if (app.convert.apiKey.empty() || app.convert.creator.id.empty()) {
        std::cerr << "No API key / creator saved in the app settings.\n";
        return 1;
    }
    auto bytes = readFileBytes(utf8ToPath(file));
    rbx::OpenCloudClient client(app.convert.apiKey);
    std::string id = client.createAsset("Image", name, kUploadDescription, app.convert.creator, bytes, fileNameOf(file), "image/png");
    std::cout << name << " rbxassetid://" << id << "\n";
    return 0;
}

// Dev tool: per-draw-call UV statistics of a model (to spot unreadable texture coordinates).
static int meshInfoCommand(const std::string& gameRoot, const std::string& mod, const std::string& mapVpk, const std::string& model) {
    GameFileSystem fsys;
    if (!mapVpk.empty()) fsys.mountVpk(utf8ToPath(mapVpk));
    fsys.mountGame(utf8ToPath(gameRoot), mod);
    auto m = loadModel(fsys, model);
    if (!m) {
        std::cout << "model not found\n";
        return 1;
    }
    for (auto& mesh : m->meshes)
        for (auto& sm : mesh.subMeshes) {
            float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
            std::set<std::pair<float, float>> distinct;
            for (auto& uv : sm.uvs) {
                umin = std::min(umin, uv.x); umax = std::max(umax, uv.x);
                vmin = std::min(vmin, uv.y); vmax = std::max(vmax, uv.y);
                if (distinct.size() < 1000) distinct.insert({uv.x, uv.y});
            }
            size_t agree = 0, disagree = 0, noNormal = 0;
            for (size_t t = 0; t + 2 < sm.indices.size(); t += 3) {
                Vec3 a = toVec3(sm.positions[sm.indices[t]]), b = toVec3(sm.positions[sm.indices[t + 1]]), c = toVec3(sm.positions[sm.indices[t + 2]]);
                Vec3 gn = cross(b - a, c - a);
                if (sm.normals.size() != sm.positions.size()) { ++noNormal; continue; }
                Vec3 vn = toVec3(sm.normals[sm.indices[t]]) + toVec3(sm.normals[sm.indices[t + 1]]) + toVec3(sm.normals[sm.indices[t + 2]]);
                if (lengthSq(vn) < 1e-12) { ++noNormal; continue; }
                (dot(gn, vn) >= 0 ? agree : disagree)++;
            }
            if (!sm.colors.empty()) {
                float amin = 1e9f, amax = -1e9f;
                size_t partial = 0;
                for (auto& c : sm.colors) {
                    amin = std::min(amin, c.w);
                    amax = std::max(amax, c.w);
                    if (c.w < 0.99f) ++partial;
                }
                std::cout << std::format("    vertex colors {}: alpha [{:.2f},{:.2f}], {} vertices below 1\n", sm.colors.size(), amin, amax, partial);
            }
            std::cout << std::format("{}  verts {} tris {} uvs {}  u [{:.3f},{:.3f}] v [{:.3f},{:.3f}] distinct {}  winding vs normals: agree {} disagree {} none {}\n",
                                     sm.material, sm.positions.size(), sm.indices.size() / 3, sm.uvs.size(), umin, umax, vmin, vmax, distinct.size(),
                                     agree, disagree, noNormal);
        }
    return 0;
}

// Dev tool: uploads an asymmetric test mesh (arms of 8 / 4 / 2 studs along +X / +Y / +Z) as a GLB Model, to check
// the axis convention of Roblox's mesh import.
static int glbTestCommand() {
    AppSettings app = loadAppSettings();
    if (app.convert.apiKey.empty() || app.convert.creator.id.empty()) {
        std::cerr << "No API key / creator saved in the app settings.\n";
        return 1;
    }
    GlbMesh m;
    m.name = "axis_test";
    auto box = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
        float c[8][3] = {{x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0}, {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}};
        // outward-facing (counter-clockwise seen from outside) quads
        int q[6][4] = {{0, 3, 2, 1}, {4, 5, 6, 7}, {0, 1, 5, 4}, {2, 3, 7, 6}, {1, 2, 6, 5}, {0, 4, 7, 3}};
        for (auto& f : q) {
            uint32_t base = static_cast<uint32_t>(m.positions.size() / 3);
            for (int k = 0; k < 4; ++k) m.positions.insert(m.positions.end(), {c[f[k]][0], c[f[k]][1], c[f[k]][2]});
            m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        }
    };
    box(0, 0, 0, 8, 1, 1);  // long arm  +X
    box(0, 0, 0, 1, 4, 1);  // medium    +Y
    box(0, 0, 0, 1, 1, 2);  // short     +Z
    auto glb = writeGlb({m});
    rbx::OpenCloudClient client(app.convert.apiKey);
    std::string id = client.createAsset("Model", "S2R axis test", kUploadDescription, app.convert.creator, glb, "axis_test.glb",
                                        "model/gltf-binary");
    std::cout << "model rbxassetid://" << id << "\n";
    for (auto& [name, mesh] : meshIdsInModel(client.downloadAsset(id))) std::cout << "mesh " << name << " " << mesh << "\n";
    return 0;
}

// Shows what the saved settings load as (never prints the API key itself).
// Dev: CLIP blood / gore scores for image files or folders of PNGs (used to calibrate the thresholds).
// Alpha counts as opacity except for files named *_o_v2.png (opaque texture cache entries) or matching --opaque.
static int goreScanCommand(int argc, char** argv) {
    std::vector<fs::path> files, inputs;
    std::vector<std::string> opaque, match;
    std::string save;
    size_t top = 0;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--top" && i + 1 < argc) top = std::stoul(argv[++i]);
        else if (a == "--opaque" && i + 1 < argc) opaque = split(argv[++i], ',', false);
        else if (a == "--match" && i + 1 < argc) match = split(argv[++i], ',', false); // only files whose name contains one of these
        else if (a == "--save" && i + 1 < argc) save = argv[++i];                       // name, score, embedding per line
        else inputs.push_back(utf8ToPath(a));
    }
    for (const fs::path& p : inputs) {
        std::error_code ec;
        if (!fs::is_directory(p, ec)) {
            files.push_back(p);
            continue;
        }
        for (auto& e : fs::directory_iterator(p, ec)) {
            std::string n = pathToUtf8(e.path().filename());
            bool wanted = match.empty();
            for (auto& m : match)
                if (!m.empty() && n.find(m) != std::string::npos) wanted = true;
            if (wanted && e.is_regular_file() && toLower(pathToUtf8(e.path().extension())) == ".png") files.push_back(e.path());
        }
    }
    if (!imageModelAvailable()) {
        std::cerr << "Image model unavailable: " << imageModelStatus() << "\n";
        return 1;
    }
    std::cout << imageModelStatus() << "\n";
    struct Row {
        float p = -1; // highest group score
        std::string top, file;
        std::vector<float> embedding;
        float group[kImageGroups] = {};
    };
    std::vector<Row> rows(files.size());
    std::atomic<size_t> next{0};
    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); ++t)
        pool.emplace_back([&] {
            for (size_t i; (i = next++) < files.size();) {
                std::string name = pathToUtf8(files[i].filename());
                bool alpha = !name.ends_with("_o_v2.png");
                for (auto& o : opaque)
                    if (!o.empty() && name.find(o) != std::string::npos) alpha = false;
                rows[i].file = name;
                try {
                    auto img = decodeImageFile(readFileBytes(files[i]));
                    auto s = img ? scoreImage(*img, alpha) : std::nullopt;
                    if (s) {
                        rows[i] = {*std::max_element(std::begin(s->group), std::end(s->group)), s->topText(), pathToUtf8(files[i]),
                                   std::move(s->embedding)};
                        std::copy(std::begin(s->group), std::end(s->group), rows[i].group);
                    } else {
                        rows[i].top = img ? "model failed" : "not an image";
                    }
                } catch (const std::exception& e) {
                    rows[i].top = e.what();
                }
            }
        });
    for (auto& t : pool) t.join();
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.p > b.p; });
    size_t hard[kImageGroups] = {}, soft[kImageGroups] = {};
    for (auto& r : rows)
        for (int g = 0; g < kImageGroups; ++g) {
            if (r.group[g] >= imageGroupHard(g)) ++hard[g];
            else if (r.group[g] >= imageGroupSoft(g)) ++soft[g];
        }
    if (!rows.empty()) std::cout << "  max   gore  alc/tob drugs  file                                                  closest description\n";
    for (size_t i = 0; i < rows.size() && (top == 0 || i < top); ++i)
        std::cout << std::format("{:6.3f} {:5.2f} {:6.2f} {:6.2f}  {:<52}  {}\n", rows[i].p, rows[i].group[0], rows[i].group[1], rows[i].group[2],
                                 pathToUtf8(utf8ToPath(rows[i].file).filename()).substr(0, 52), rows[i].top);
    if (!save.empty()) {
        std::string out;
        for (auto& r : rows) {
            if (r.embedding.empty()) continue;
            out += std::format("{}\t{:.4f}", r.file, r.p);
            for (float v : r.embedding) out += std::format("\t{:.6g}", v);
            out += "\n";
        }
        writeFileText(utf8ToPath(save), out);
    }
    std::cout << std::format("{} images in {:.1f} s.", rows.size(), secs);
    for (int g = 0; g < kImageGroups; ++g)
        std::cout << std::format(" {}: {} held, {} listed.", imageGroupWhat(g), hard[g], soft[g]);
    std::cout << "\n";
    return 0;
}

// Dev: what the text recognizer reads from an image, whole, downscaled and in overlapping tiles.
static int ocrTestCommand(const std::string& file, int tile) {
    auto img = decodeImageFile(readFileBytes(utf8ToPath(file)));
    if (!img) return 1;
    auto crop = [&](int x0, int y0, int w, int h) {
        Image c;
        c.width = w;
        c.height = h;
        c.rgba.resize(static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y)
            std::memcpy(&c.rgba[static_cast<size_t>(y) * w * 4], &img->rgba[(static_cast<size_t>(y0 + y) * img->width + x0) * 4], static_cast<size_t>(w) * 4);
        return c;
    };
    auto run = [](const char* what, const Image& i) {
        auto t0 = std::chrono::steady_clock::now();
        std::wstring t = ContentChecker::ocrText(i);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::string s = narrow(t);
        for (char& c : s)
            if (c == '\n') c = '|';
        std::cout << std::format("[{} {}x{}, {:.0f} ms] {}\n", what, i.width, i.height, ms, s);
    };
    std::cout << file << " (" << img->width << "x" << img->height << ")\n";
    run("whole", *img);
    run("downscaled", img->downscaledToFit(1024));
    int stride = tile / 2;
    for (int y = 0; y + stride < img->height; y += stride)
        for (int x = 0; x + stride < img->width; x += stride) {
            int w = std::min(tile, img->width - x), h = std::min(tile, img->height - y);
            run(std::format("tile {},{}", x, y).c_str(), crop(x, y, w, h));
        }
    return 0;
}

// Dev: records an image-model review for an image file, like the Flagged images window's buttons.
// bad|ok [source]: adds a review ("gore" also means bad; source as the app records it: button, approve, reject;
// default cli).
// undo <source>: removes the image's review if it came from that source (like Restore after Reject).
static int goreReviewCommand(const std::string& file, const std::string& verdict, const std::string& source) {
    std::string id = "cli:" + sha256Hex(readFileBytes(utf8ToPath(file))).substr(0, 24);
    if (verdict == "undo") {
        GoreReviews::instance().remove(id, source);
        std::cout << "Undone if it came from '" << source << "' (" << GoreReviews::instance().size() << " reviews)\n";
        return 0;
    }
    auto img = decodeImageFile(readFileBytes(utf8ToPath(file)));
    if (!img) {
        std::cerr << "not an image\n";
        return 1;
    }
    auto embedding = clipEmbedding(*img, true);
    if (!embedding) {
        std::cerr << "Image model unavailable: " << imageModelStatus() << "\n";
        return 1;
    }
    bool bad = verdict == "bad" || verdict == "gore";
    GoreReviews::instance().add({id, file, bad, std::move(*embedding), 0, source});
    std::cout << "Saved: " << file << " = " << (bad ? "a problem" : "not a problem") << " ("
              << GoreReviews::instance().size() << " reviews)\n";
    return 0;
}

static int showSettingsCommand() {
    AppSettings a = loadAppSettings();
    std::cout << std::format("settings file: {}\napi key loaded: {} ({} chars)\ncreator: {} {}\nupload {} xml {} maxAudioUploads {} maxTextureSize {}\n",
                             pathToUtf8(settingsFilePath()), !a.convert.apiKey.empty(), a.convert.apiKey.size(), a.convert.creator.isGroup ? "group" : "user",
                             a.convert.creator.id.empty() ? "(empty)" : "(set)", a.convert.upload, a.convert.xmlOutput, a.convert.maxAudioUploads,
                             a.convert.maxTextureSize);
    std::cout << std::format("data folder in use: {}\nupload history: {}\ncontent check mode: {}\n", pathToUtf8(dataDirectory()),
                             pathToUtf8(dataDirectory() / L"upload_cache.json"), static_cast<int>(a.convert.contentCheck));
    return 0;
}

static void printUsage() {
    std::cerr << kAppTitle << " " S2R_VERSION_TEXT " command line\n"
        "\n"
        "  s2r-cli games                               List detected Source 2 games\n"
        "  s2r-cli maps <game> [mod]                   List maps of a game (name, app id or folder)\n"
        "  s2r-cli convert <game> <map>... [options]   Convert maps one after another\n"
        << (kCloudEdition ?
        "  s2r-cli cloud-test                          Check that the saved place can be finished on Roblox (saves nothing)\n"
        "  s2r-cli cloud-step <step>                   Run one finishing step on the saved place (info, probe, sun, meshes,\n"
        "                                              collisions, pbr, unions, save)\n"
        "  s2r-cli cloud-finish                        Finish and save the map that is currently published to the place\n" :
        "  s2r-cli install-plugin                      Install the Roblox Studio finalizer plugin\n") <<
        "\n"
        "Options for convert (defaults come from the app's saved settings):\n"
        "  --mod <dir>            mod folder (default: the game's first mod with that map)\n"
        "  --out <dir>            output folder\n"
        "  --offline              do not upload; export assets next to the place file\n"
        "  --upload               upload with the saved API key and creator\n"
        "  --cache-only           use assets from the upload history only; upload and publish nothing\n"
        "  --publish              publish to the saved universe/place after converting\n"
        "  --xml                  write .rbxlx\n"
        "  --textures             world parts get aligned Textures (default)\n"
        "  --variants             world parts use MaterialVariants (published places only)\n"
        "  --colors               world parts get their average texture color\n"
        "  --no-props --no-unions --no-lights --no-sky --no-soundscapes --no-pbr --no-audio\n"
        "  --min-part-area <a>    detail threshold in studs^2 (default 2)\n"
        "  --units-per-stud <u>   Source units per stud (default 12)\n"
        "\n"
        "The API key is never taken from the command line; set it in the app (stored encrypted).\n"
        "\n"
        "Developer tools: dump <vpk|dir> <path> [maxChars] | mapinfo <gameRoot> <mod> <map> |\n"
        "                 ents <gameRoot> <mod> <map> <classes> | tex <vpk> <path> <outPrefix>\n"
        "                 gore-scan <png|folder>... [--top N] [--match a,b] [--opaque a,b] [--save file] |\n"
        "                 gore-review <png> bad|ok [source] | gore-review <png> undo <source>\n";
}

static std::optional<GameInstall> findGame(const std::string& query) {
    std::error_code ec;
    if (fs::is_directory(utf8ToPath(query), ec)) return gameFromFolder(utf8ToPath(query));
    auto settings = loadAppSettings();
    auto games = detectGames(settings.extraGameFolders);
    for (auto& g : games)
        if (g.appId == query || iequals(g.name, query)) return g;
    for (auto& g : games)
        if (toLower(g.name).find(toLower(query)) != std::string::npos) return g;
    for (auto& g : games)
        for (auto& m : g.mods)
            if (iequals(m.dir, query)) return g;
    return std::nullopt;
}

static int gamesCommand() {
    auto settings = loadAppSettings();
    auto games = detectGames(settings.extraGameFolders);
    if (games.empty()) {
        std::cout << "No Source 2 games found.\n";
        return 1;
    }
    for (auto& g : games) {
        std::cout << std::format("{}{}\n    {}\n", g.name, g.appId.empty() ? "" : " (app " + g.appId + ")", pathToUtf8(g.gameRoot));
        for (auto& m : g.mods) std::cout << std::format("    mod: {}  \"{}\"\n", m.dir, m.title);
    }
    return 0;
}

static int mapsCommand(const std::string& gameQuery, const std::string& mod) {
    auto game = findGame(gameQuery);
    if (!game) {
        std::cerr << "Game not found: " << gameQuery << "\n";
        return 1;
    }
    for (auto& m : game->mods) {
        if (!mod.empty() && m.dir != mod) continue;
        auto maps = listMaps(*game, m.dir);
        std::cout << std::format("{} / {}: {} maps\n", game->name, m.dir, maps.size());
        for (auto& e : maps)
            std::cout << std::format("  {:<40} {:>10}  {}\n", e.addon.empty() ? e.name : e.addon + "/" + e.name, e.size ? formatBytes(e.size) : "in pak",
                                     e.vpk.empty() ? "" : pathToUtf8(e.vpk.filename()));
    }
    return 0;
}

static int installPluginCommand() {
    auto dir = localAppDataDirectory() / L"Roblox" / L"Plugins";
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto file = dir / L"S2R_Finalizer.lua";
    writeFileBytes(file, std::span<const uint8_t>(embedded::kStudioPlugin, embedded::kStudioPluginSize));
    std::cout << "Installed " << pathToUtf8(file) << "\n";
    return 0;
}

static int convertCommand(int argc, char** argv) {
    auto game = findGame(argv[2]);
    if (!game) {
        std::cerr << "Game not found: " << argv[2] << " (run 's2r-cli games')\n";
        return 1;
    }
    AppSettings app = loadAppSettings();
    ConvertSettings settings = editionSettings(app.convert);
    std::string mod;
    std::vector<std::string> mapNames;
    for (int i = 3; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing value for " + a);
            return argv[++i];
        };
        if (a == "--mod") mod = next();
        else if (a == "--out") settings.outputDir = utf8ToPath(next());
        else if (a == "--offline") settings.upload = false;
        else if (a == "--upload") settings.upload = true;
        else if (a == "--cache-only") settings.upload = settings.cacheOnly = true;
        else if (a == "--publish") settings.publish = true;
        else if (a == "--xml") settings.xmlOutput = true;
        else if (a == "--colors") settings.appearance = AppearanceMode::Colors;
        else if (a == "--textures") settings.appearance = AppearanceMode::Textures;
        else if (a == "--variants") settings.appearance = AppearanceMode::MaterialVariants;
        else if (a == "--no-props") settings.includeProps = false;
        else if (a == "--no-unions") settings.unions = false;
        else if (a == "--no-lights") settings.includeLights = false;
        else if (a == "--no-sky") settings.includeSky = false;
        else if (a == "--no-soundscapes") settings.includeSoundscapes = false;
        else if (a == "--no-pbr") settings.uploadPbrMaps = false;
        else if (a == "--no-audio") settings.uploadAudio = false;
        else if (a == "--min-part-area") settings.minPartArea = std::stod(next());
        else if (a == "--units-per-stud") settings.unitsPerStud = std::stod(next());
        else if (startsWith(a, "--")) throw std::runtime_error("unknown option " + a);
        else mapNames.push_back(a);
    }
    if (mapNames.empty()) {
        std::cerr << "No maps given.\n";
        return 2;
    }
    if (settings.upload && (settings.apiKey.empty() || settings.creator.id.empty())) {
        std::cerr << "Uploading needs an API key and creator id; set them in the app. Converting offline.\n";
        settings.upload = false;
    }

    JobQueue queue([&] { return settings; });
    for (auto& name : mapNames) {
        std::optional<MapEntry> found;
        for (auto& m : game->mods) {
            if (!mod.empty() && m.dir != mod) continue;
            for (auto& e : listMaps(*game, m.dir))
                if (iequals(e.name, name) || iequals(e.addon + "/" + e.name, name)) {
                    found = e;
                    break;
                }
            if (found) break;
        }
        if (!found) {
            std::cerr << "Map not found: " << name << " (run 's2r-cli maps \"" << game->name << "\"')\n";
            continue;
        }
        MapJob job;
        job.gameRoot = game->gameRoot;
        job.mod = found->mod;
        job.map = found->name;
        job.mapVpk = found->vpk;
        job.addonDir = found->addonDir;
        job.displayName = name;
        queue.add(job, game->name);
    }
    if (queue.pendingCount() == 0) return 1;
    std::mutex doneMutex;
    std::condition_variable doneCv;
    int failures = 0;
    size_t remaining = queue.pendingCount();
    queue.onJobFinished = [&](const QueueItem& item) {
        const auto& r = item.result;
        if (r.ok) {
            std::cout << std::format("OK  {} in {:.1f}s -> {}\n    parts {}, union groups {}, mesh parts {}, lights {}, sounds {}, textures {}, uploads {} (cached {}, failed {}), warnings {}\n",
                                     item.job.map, item.seconds, pathToUtf8(r.placeFile), r.parts, r.unionGroups, r.meshParts, r.lights, r.sounds,
                                     r.textures, r.uploads, r.cachedUploads, r.failedUploads, r.warnings.size());
            if (r.publishedVersion >= 0) std::cout << std::format("    published version {}\n", r.publishedVersion);
            if (kCloudEdition) std::cout << (r.cloudFinalized ? "    finished and saved on Roblox\n" : "    NOT finished on Roblox\n");
            for (auto& w : r.warnings) std::cout << "    warning: " << w << "\n";
            for (auto& f : r.flagged) std::cout << "    flagged (" << f.action << "): " << f.texture << " - " << f.reasons << "\n";
            if (!r.flagged.empty()) FlaggedStore().add(r.flagged, item.job.map, item.gameName);
        }
        else
            std::cout << std::format("ERR {}: {}\n", item.job.map, r.error);
        std::lock_guard lock(doneMutex);
        if (!r.ok) ++failures;
        --remaining;
        doneCv.notify_all();
    };
    queue.setRunning(true);
    std::unique_lock lock(doneMutex);
    doneCv.wait(lock, [&] { return remaining == 0; });
    return failures == 0 ? 0 : 1;
}

// Cloud finishing against the universe / place saved in the app's settings.
static int cloudCommand(const std::string& step) {
    AppSettings app = loadAppSettings();
    const ConvertSettings& c = app.convert;
    if (c.apiKey.empty() || c.universeId.empty() || c.placeId.empty()) {
        std::cerr << "Set the API key, universe id and place id in the app first.\n";
        return 1;
    }
    rbx::OpenCloudClient client(c.apiKey);
    CloudFinalizeOptions o;
    o.universeId = c.universeId;
    o.placeId = c.placeId;
    o.publishLive = c.publishLive;
    o.unions = c.cloudUnions;
    o.pbr = c.surfaceAppearance != SurfaceAppearanceMode::Off;
    if (!step.empty()) {
        std::cout << cloudRunStep(client, o, step) << "\n";
        return 0;
    }
    o.report = [](const std::string& stage, double f) { std::cerr << std::format("[{:3.0f}%] {}\n", f * 100, stage); };
    auto r = cloudFinalize(client, o);
    if (!r.ok) {
        std::cerr << "error: " << r.error << "\n";
        return 1;
    }
    std::cout << "Finished and saved on Roblox\n";
    return 0;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    Log::instance().addSink([](const LogEntry& e) {
        if (e.level != LogLevel::Debug) std::fprintf(stderr, "%s\n", e.message.c_str());
    });
    if (argc < 2) {
        printUsage();
        return 2;
    }
    std::string cmd = argv[1];
    try {
        if (cmd == "games") return gamesCommand();
        if (cmd == "maps" && argc >= 3) return mapsCommand(argv[2], argc >= 4 ? argv[3] : "");
        if (cmd == "convert" && argc >= 4) return convertCommand(argc, argv);
        if (cmd == "install-plugin" && !kCloudEdition) return installPluginCommand();
        if (cmd == "check-key") {
            AppSettings app = loadAppSettings();
            std::string err = rbx::OpenCloudClient(app.convert.apiKey).checkKey();
            if (!err.empty()) std::cerr << err << "\n";
            return err.empty() ? 0 : 1;
        }
        if (cmd == "set-data-dir" && argc >= 3) {
            // Data folder for caches, upload history, maps; --copy copies the current one's contents there.
            AppSettings app = loadAppSettings();
            if (!app.loadError.empty()) {
                std::cerr << "Settings could not be loaded: " << app.loadError << "\n";
                return 1;
            }
            fs::path from = dataDirectory();
            fs::path to = fs::absolute(utf8ToPath(argv[2]));
            bool copy = argc >= 4 && std::string(argv[3]) == "--copy";
            if (copy) std::cout << copyDataFolder(from, to) << "\n";
            app.dataDirectory = to;
            if (!saveAppSettings(app)) return 1;
            std::cout << "Data folder set to " << pathToUtf8(to) << " (was " << pathToUtf8(from) << ")\n";
            return 0;
        }
        if (cmd == "gore-scan" && argc >= 3) return goreScanCommand(argc, argv);
        if (cmd == "ocr-test" && argc >= 3) return ocrTestCommand(argv[2], argc >= 4 ? std::stoi(argv[3]) : 1024);
        if (cmd == "gore-review" && argc >= 4) return goreReviewCommand(argv[2], argv[3], argc >= 5 ? argv[4] : "cli");
        if (cmd == "scan-image" && argc >= 3) {
            // Dev: content-check image files (no cache), on all cores. "@list.txt" reads one path per line;
            // --flagged-only prints only images with findings.
            std::vector<std::string> files;
            bool flaggedOnly = false;
            for (int i = 2; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--flagged-only") flaggedOnly = true;
                else if (a.starts_with("@")) {
                    if (auto t = readFileText(utf8ToPath(a.substr(1))))
                        for (auto& line : split(*t, '\n'))
                            if (auto l = trim(line); !l.empty()) files.push_back(std::string(l));
                } else files.push_back(a);
            }
            ContentChecker checker({}, "");
            std::vector<std::string> results(files.size());
            std::atomic<size_t> next{0}, done{0};
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < std::max(1u, std::thread::hardware_concurrency()); ++t)
                pool.emplace_back([&] {
                    for (size_t i; (i = next++) < files.size();) {
                        try {
                            auto img = decodeImageFile(readFileBytes(utf8ToPath(files[i])));
                            if (!img) results[i] = "not an image";
                            else if (auto f = checker.check(*img, "", {files[i]}, true); !f.empty()) results[i] = describeFindings(f);
                        } catch (const std::exception& e) {
                            results[i] = std::string("error: ") + e.what();
                        }
                        if (size_t d = ++done; files.size() > 50 && d % 50 == 0) std::cerr << d << "/" << files.size() << "\n";
                    }
                });
            for (auto& t : pool) t.join();
            size_t flagged = 0;
            for (size_t i = 0; i < files.size(); ++i) {
                if (!results[i].empty()) ++flagged;
                if (!results[i].empty() || !flaggedOnly) std::cout << files[i] << ": " << (results[i].empty() ? "ok" : results[i]) << "\n";
            }
            std::cerr << flagged << " of " << files.size() << " images flagged\n";
            return 0;
        }
        if (cmd == "cloud-test") return cloudCommand("probe");
        if (cmd == "cloud-step" && argc >= 3) return cloudCommand(argv[2]);
        if (cmd == "cloud-finish") return cloudCommand("");
        if (cmd == "selftest") return selfTestCommand();
        if (cmd == "show-settings") return showSettingsCommand();
        if (cmd == "glbtest") return glbTestCommand();
        if (cmd == "upload-image" && argc >= 4) return uploadImageCommand(argv[2], argv[3]);
        if (cmd == "texinfo" && argc >= 6) {
            std::vector<std::string> paths(argv + 5, argv + argc);
            return texInfoCommand(argv[2], argv[3], argv[4], paths);
        }
        if (cmd == "meshinfo" && argc >= 6) return meshInfoCommand(argv[2], argv[3], argv[4], argv[5]);
        if (cmd == "materials" && argc >= 5) return materialsCommand(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : "");
        if (cmd == "texplace" && argc >= 14) return texPlaceCommand(argv);
        if (cmd == "write-test-model" && argc >= 3) return writeTestModelCommand(argc, argv);
        if (cmd == "write-test-sa" && argc >= 11) return writeTestSaCommand(argv);
        if (cmd == "selfillum" && argc >= 5) return selfIllumCommand(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : "");
        if (cmd == "events" && argc >= 5) return eventsCommand(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : "");
        if (cmd == "tex" && argc >= 5) return dumpTexture(argv[2], argv[3], argv[4]);
        if (cmd == "ents" && argc >= 6) return dumpEntities(argv[2], argv[3], argv[4], argv[5]);
        if (cmd == "mapinfo" && argc >= 5) return mapInfo(argv[2], argv[3], argv[4]);
        if (cmd == "dump" && argc >= 4) return dumpResource(argv[2], argv[3], argc >= 5 ? std::stoul(argv[4]) : 200000);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    printUsage();
    return 2;
}
