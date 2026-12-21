#include "roblox/PlaceFile.h"

#include "core/BinaryReader.h"
#include "core/Util.h"

#include <lz4.h>
#include <zstd.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <unordered_map>

namespace s2r::rbx {

// ============================================================================
// Binary writer
// ============================================================================

namespace {

enum TypeId : uint8_t {
    T_String = 0x01, T_Bool = 0x02, T_Int = 0x03, T_Float = 0x04, T_Double = 0x05, T_Color3 = 0x0C, T_Vector3 = 0x0E,
    T_CFrame = 0x10, T_Enum = 0x12, T_Ref = 0x13, T_NumberSequence = 0x15, T_ColorSequence = 0x16, T_NumberRange = 0x17,
    T_Color3u8 = 0x1A, T_Int64 = 0x1B, T_Content = 0x22,
};

uint8_t typeIdOf(const Value& v) {
    switch (v.index()) {
    case 0: return T_String;
    case 1: return T_Bool;
    case 2: return T_Int;
    case 3: return T_Float;
    case 4: return T_Double;
    case 5: return T_Int64;
    case 6: return T_Color3;
    case 7: return T_Color3u8;
    case 8: return T_Vector3;
    case 9: return T_CFrame;
    case 10: return T_Enum;
    case 11: case 12: case 13: return T_String;
    case 14: return T_NumberRange;
    case 15: return T_NumberSequence;
    case 16: return T_ColorSequence;
    case 17: return T_Ref;
    case 18: return T_Content;
    default: return T_String;
    }
}

struct Buf {
    std::vector<uint8_t> d;
    void u8(uint8_t v) { d.push_back(v); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) d.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
    void f32(float f) { uint32_t u; std::memcpy(&u, &f, 4); u32(u); }
    void f64(double f) { uint64_t u; std::memcpy(&u, &f, 8); for (int i = 0; i < 8; ++i) d.push_back(static_cast<uint8_t>(u >> (8 * i))); }
    void str(std::string_view s) { u32(static_cast<uint32_t>(s.size())); d.insert(d.end(), s.begin(), s.end()); }
    void bytes(const std::vector<uint8_t>& b) { u32(static_cast<uint32_t>(b.size())); d.insert(d.end(), b.begin(), b.end()); }
    void raw(const void* p, size_t n) { auto* b = static_cast<const uint8_t*>(p); d.insert(d.end(), b, b + n); }

    // Byte-interleaved big-endian arrays
    void interleaved32(const std::vector<uint32_t>& v) {
        size_t n = v.size();
        size_t base = d.size();
        d.resize(base + n * 4);
        for (size_t i = 0; i < n; ++i)
            for (int b = 0; b < 4; ++b) d[base + b * n + i] = static_cast<uint8_t>(v[i] >> (8 * (3 - b)));
    }
    void interleaved64(const std::vector<uint64_t>& v) {
        size_t n = v.size();
        size_t base = d.size();
        d.resize(base + n * 8);
        for (size_t i = 0; i < n; ++i)
            for (int b = 0; b < 8; ++b) d[base + b * n + i] = static_cast<uint8_t>(v[i] >> (8 * (7 - b)));
    }
    void ints(const std::vector<int32_t>& v) {
        std::vector<uint32_t> t(v.size());
        for (size_t i = 0; i < v.size(); ++i) t[i] = (static_cast<uint32_t>(v[i]) << 1) ^ static_cast<uint32_t>(v[i] >> 31);
        interleaved32(t);
    }
    void floats(const std::vector<float>& v) {
        std::vector<uint32_t> t(v.size());
        for (size_t i = 0; i < v.size(); ++i) {
            uint32_t u;
            std::memcpy(&u, &v[i], 4);
            t[i] = (u << 1) | (u >> 31);
        }
        interleaved32(t);
    }
    void refs(const std::vector<int32_t>& v) {
        std::vector<int32_t> delta(v.size());
        int32_t prev = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            delta[i] = v[i] - prev;
            prev = v[i];
        }
        ints(delta);
    }
};

void writeChunk(Buf& out, const char name[4], const std::vector<uint8_t>& data, bool compress) {
    out.raw(name, 4);
    if (compress && !data.empty()) {
        std::vector<uint8_t> comp(static_cast<size_t>(LZ4_compressBound(static_cast<int>(data.size()))));
        int n = LZ4_compress_default(reinterpret_cast<const char*>(data.data()), reinterpret_cast<char*>(comp.data()),
                                     static_cast<int>(data.size()), static_cast<int>(comp.size()));
        if (n > 0) {
            out.u32(static_cast<uint32_t>(n));
            out.u32(static_cast<uint32_t>(data.size()));
            out.u32(0);
            out.raw(comp.data(), static_cast<size_t>(n));
            return;
        }
    }
    out.u32(0);
    out.u32(static_cast<uint32_t>(data.size()));
    out.u32(0);
    out.raw(data.data(), data.size());
}

void collect(const Instance& node, std::vector<const Instance*>& out) {
    for (auto& c : node.children()) {
        out.push_back(c.get());
        collect(*c, out);
    }
}

Value defaultFor(uint8_t type) {
    switch (type) {
    case T_Bool: return false;
    case T_Int: return int32_t{0};
    case T_Float: return 0.0f;
    case T_Double: return 0.0;
    case T_Int64: return int64_t{0};
    case T_Color3: return Color3{};
    case T_Color3u8: return Color3u8{};
    case T_Vector3: return Vector3f{};
    case T_CFrame: return CFrameF{};
    case T_Enum: return EnumValue{};
    case T_NumberRange: return NumberRange{};
    case T_NumberSequence: return NumberSequence{{{0, 0, 0}, {1, 0, 0}}};
    case T_ColorSequence: return ColorSequence{{{0, Color3{}}, {1, Color3{}}}};
    case T_Ref: return Ref{};
    case T_Content: return ContentUri{};
    default: return std::string();
    }
}

std::string stringOf(const Value& v) {
    if (auto* s = std::get_if<std::string>(&v)) return *s;
    if (auto* c = std::get_if<ContentId>(&v)) return c->url;
    if (auto* p = std::get_if<ProtectedString>(&v)) return p->text;
    if (auto* b = std::get_if<BinaryString>(&v)) return std::string(b->bytes.begin(), b->bytes.end());
    return {};
}

} // namespace

std::vector<uint8_t> writeBinary(const Instance& root) {
    std::vector<const Instance*> all;
    collect(root, all);
    std::unordered_map<const Instance*, int32_t> refOf;
    for (size_t i = 0; i < all.size(); ++i) refOf[all[i]] = static_cast<int32_t>(i);

    // Group by class (sorted by name like Roblox does).
    std::map<std::string, std::vector<const Instance*>> classes;
    for (auto* inst : all) classes[inst->className()].push_back(inst);

    Buf out;
    out.raw("<roblox!", 8);
    const uint8_t sig[6] = {0x89, 0xFF, 0x0D, 0x0A, 0x1A, 0x0A};
    out.raw(sig, 6);
    out.d.push_back(0);
    out.d.push_back(0); // version
    out.i32(static_cast<int32_t>(classes.size()));
    out.i32(static_cast<int32_t>(all.size()));
    out.u32(0);
    out.u32(0);

    {
        Buf meta;
        meta.u32(1);
        meta.str("ExplicitAutoJoints");
        meta.str("true");
        writeChunk(out, "META", meta.d, false);
    }

    int32_t classId = 0;
    std::vector<std::pair<int32_t, const std::vector<const Instance*>*>> classList;
    for (auto& [name, insts] : classes) {
        Buf c;
        c.i32(classId);
        c.str(name);
        bool service = insts.front()->isService();
        c.u8(service ? 1 : 0);
        c.i32(static_cast<int32_t>(insts.size()));
        std::vector<int32_t> refs;
        for (auto* i : insts) refs.push_back(refOf[i]);
        c.refs(refs);
        if (service)
            for (size_t i = 0; i < insts.size(); ++i) c.u8(1);
        writeChunk(out, "INST", c.d, true);
        classList.emplace_back(classId, &insts);
        ++classId;
    }

    for (auto& [cid, instsPtr] : classList) {
        const auto& insts = *instsPtr;
        // Property names and their types (first occurrence wins).
        std::map<std::string, uint8_t> propTypes;
        bool anyAttrs = false, anyTags = false;
        for (auto* i : insts) {
            for (auto& [k, v] : i->properties()) propTypes.try_emplace(k, typeIdOf(v));
            anyAttrs |= !i->attributes().empty();
            anyTags |= !i->tags().empty();
        }
        auto valueOf = [&](const Instance* i, const std::string& prop, uint8_t type) -> Value {
            auto* v = i->get(prop);
            if (v && typeIdOf(*v) == type) return *v;
            return defaultFor(type);
        };
        for (auto& [prop, type] : propTypes) {
            Buf p;
            p.i32(cid);
            p.str(prop);
            p.u8(type);
            std::vector<Value> vals;
            vals.reserve(insts.size());
            for (auto* i : insts) vals.push_back(valueOf(i, prop, type));
            switch (type) {
            case T_String:
                for (auto& v : vals) p.str(stringOf(v));
                break;
            case T_Bool:
                for (auto& v : vals) p.u8(std::get<bool>(v) ? 1 : 0);
                break;
            case T_Int: {
                std::vector<int32_t> a;
                for (auto& v : vals) a.push_back(std::get<int32_t>(v));
                p.ints(a);
                break;
            }
            case T_Float: {
                std::vector<float> a;
                for (auto& v : vals) a.push_back(std::get<float>(v));
                p.floats(a);
                break;
            }
            case T_Double:
                for (auto& v : vals) p.f64(std::get<double>(v));
                break;
            case T_Int64: {
                std::vector<uint64_t> a;
                for (auto& v : vals) {
                    int64_t x = std::get<int64_t>(v);
                    a.push_back((static_cast<uint64_t>(x) << 1) ^ static_cast<uint64_t>(x >> 63));
                }
                p.interleaved64(a);
                break;
            }
            case T_Color3: {
                std::vector<float> r, g, b;
                for (auto& v : vals) {
                    auto& c = std::get<Color3>(v);
                    r.push_back(c.r); g.push_back(c.g); b.push_back(c.b);
                }
                p.floats(r); p.floats(g); p.floats(b);
                break;
            }
            case T_Color3u8: {
                for (auto& v : vals) p.u8(std::get<Color3u8>(v).r);
                for (auto& v : vals) p.u8(std::get<Color3u8>(v).g);
                for (auto& v : vals) p.u8(std::get<Color3u8>(v).b);
                break;
            }
            case T_Vector3: {
                std::vector<float> x, y, z;
                for (auto& v : vals) {
                    auto& c = std::get<Vector3f>(v);
                    x.push_back(c.x); y.push_back(c.y); z.push_back(c.z);
                }
                p.floats(x); p.floats(y); p.floats(z);
                break;
            }
            case T_CFrame: {
                std::vector<float> x, y, z;
                for (auto& v : vals) {
                    auto& c = std::get<CFrameF>(v);
                    p.u8(0);
                    for (float f : c.r) p.f32(f);
                    x.push_back(c.p.x); y.push_back(c.p.y); z.push_back(c.p.z);
                }
                p.floats(x); p.floats(y); p.floats(z);
                break;
            }
            case T_Enum: {
                std::vector<uint32_t> a;
                for (auto& v : vals) a.push_back(std::get<EnumValue>(v).value);
                p.interleaved32(a);
                break;
            }
            case T_Ref: {
                std::vector<int32_t> a;
                for (auto& v : vals) {
                    auto* t = std::get<Ref>(v).target;
                    auto it = t ? refOf.find(t) : refOf.end();
                    a.push_back(it != refOf.end() ? it->second : -1);
                }
                p.refs(a);
                break;
            }
            case T_NumberRange:
                for (auto& v : vals) { p.f32(std::get<NumberRange>(v).min); p.f32(std::get<NumberRange>(v).max); }
                break;
            case T_Content: {
                // Layout read back from Studio's own serializer: the source types (0 none, 1 URI, 2 object) as
                // interleaved ints, then the URIs, then the (here empty) object and external object lists.
                std::vector<int32_t> source;
                std::vector<const std::string*> uris;
                for (auto& v : vals) {
                    const std::string& u = std::get<ContentUri>(v).uri;
                    source.push_back(u.empty() ? 0 : 1);
                    if (!u.empty()) uris.push_back(&u);
                }
                p.ints(source);
                p.u32(static_cast<uint32_t>(uris.size()));
                for (auto* u : uris) p.str(*u);
                p.u32(0);
                p.u32(0);
                break;
            }
            case T_NumberSequence:
                for (auto& v : vals) {
                    auto& s = std::get<NumberSequence>(v);
                    p.u32(static_cast<uint32_t>(s.keys.size()));
                    for (auto& k : s.keys) { p.f32(k.time); p.f32(k.value); p.f32(k.envelope); }
                }
                break;
            case T_ColorSequence:
                for (auto& v : vals) {
                    auto& s = std::get<ColorSequence>(v);
                    p.u32(static_cast<uint32_t>(s.keys.size()));
                    for (auto& k : s.keys) { p.f32(k.time); p.f32(k.color.r); p.f32(k.color.g); p.f32(k.color.b); p.f32(0); }
                }
                break;
            }
            writeChunk(out, "PROP", p.d, true);
        }
        if (anyAttrs) {
            Buf p;
            p.i32(cid);
            p.str("AttributesSerialize");
            p.u8(T_String);
            for (auto* i : insts) p.bytes(i->serializeAttributes());
            writeChunk(out, "PROP", p.d, true);
        }
        if (anyTags) {
            Buf p;
            p.i32(cid);
            p.str("Tags");
            p.u8(T_String);
            for (auto* i : insts) p.bytes(i->serializeTags());
            writeChunk(out, "PROP", p.d, true);
        }
    }

    {
        Buf p;
        p.u8(0);
        p.i32(static_cast<int32_t>(all.size()));
        std::vector<int32_t> kids, parents;
        for (auto* i : all) {
            kids.push_back(refOf[i]);
            auto it = i->parent() ? refOf.find(i->parent()) : refOf.end();
            parents.push_back(it != refOf.end() ? it->second : -1);
        }
        p.refs(kids);
        p.refs(parents);
        writeChunk(out, "PRNT", p.d, true);
    }
    {
        std::string end = "</roblox>";
        writeChunk(out, "END\0", std::vector<uint8_t>(end.begin(), end.end()), false);
    }
    return std::move(out.d);
}

// ============================================================================
// XML writer
// ============================================================================

namespace {

std::string fmtF(double v) {
    if (std::isnan(v)) return "NAN";
    if (std::isinf(v)) return v > 0 ? "INF" : "-INF";
    return std::format("{}", v);
}

std::string cdata(const std::string& s) {
    std::string out = "<![CDATA[";
    out += replaceAll(s, "]]>", "]]]]><![CDATA[>");
    out += "]]>";
    return out;
}

void xmlProp(std::string& o, const std::string& name, const Value& v, const std::unordered_map<const Instance*, int>& refs) {
    std::string n = xmlEscape(name);
    std::visit(
        [&](auto&& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::string>) o += std::format("<string name=\"{}\">{}</string>", n, xmlEscape(x));
            else if constexpr (std::is_same_v<T, bool>) o += std::format("<bool name=\"{}\">{}</bool>", n, x ? "true" : "false");
            else if constexpr (std::is_same_v<T, int32_t>) o += std::format("<int name=\"{}\">{}</int>", n, x);
            else if constexpr (std::is_same_v<T, float>) o += std::format("<float name=\"{}\">{}</float>", n, fmtF(x));
            else if constexpr (std::is_same_v<T, double>) o += std::format("<double name=\"{}\">{}</double>", n, fmtF(x));
            else if constexpr (std::is_same_v<T, int64_t>) o += std::format("<int64 name=\"{}\">{}</int64>", n, x);
            else if constexpr (std::is_same_v<T, Color3>)
                o += std::format("<Color3 name=\"{}\"><R>{}</R><G>{}</G><B>{}</B></Color3>", n, fmtF(x.r), fmtF(x.g), fmtF(x.b));
            else if constexpr (std::is_same_v<T, Color3u8>)
                o += std::format("<Color3uint8 name=\"{}\">{}</Color3uint8>", n,
                                 0xFF000000u | (static_cast<uint32_t>(x.r) << 16) | (static_cast<uint32_t>(x.g) << 8) | x.b);
            else if constexpr (std::is_same_v<T, Vector3f>)
                o += std::format("<Vector3 name=\"{}\"><X>{}</X><Y>{}</Y><Z>{}</Z></Vector3>", n, fmtF(x.x), fmtF(x.y), fmtF(x.z));
            else if constexpr (std::is_same_v<T, CFrameF>) {
                o += std::format("<CoordinateFrame name=\"{}\"><X>{}</X><Y>{}</Y><Z>{}</Z>", n, fmtF(x.p.x), fmtF(x.p.y), fmtF(x.p.z));
                static const char* names[9] = {"R00", "R01", "R02", "R10", "R11", "R12", "R20", "R21", "R22"};
                for (int i = 0; i < 9; ++i) o += std::format("<{0}>{1}</{0}>", names[i], fmtF(x.r[i]));
                o += "</CoordinateFrame>";
            } else if constexpr (std::is_same_v<T, EnumValue>) o += std::format("<token name=\"{}\">{}</token>", n, x.value);
            else if constexpr (std::is_same_v<T, ContentId>) {
                if (x.url.empty()) o += std::format("<Content name=\"{}\"><null></null></Content>", n);
                else o += std::format("<Content name=\"{}\"><url>{}</url></Content>", n, xmlEscape(x.url));
            } else if constexpr (std::is_same_v<T, ContentUri>) {
                if (x.uri.empty()) o += std::format("<Content name=\"{}\"><null></null></Content>", n);
                else o += std::format("<Content name=\"{}\"><uri>{}</uri></Content>", n, xmlEscape(x.uri));
            } else if constexpr (std::is_same_v<T, ProtectedString>)
                o += std::format("<ProtectedString name=\"{}\">{}</ProtectedString>", n, cdata(x.text));
            else if constexpr (std::is_same_v<T, BinaryString>)
                o += std::format("<BinaryString name=\"{}\">{}</BinaryString>", n, base64Encode(x.bytes));
            else if constexpr (std::is_same_v<T, NumberRange>)
                o += std::format("<NumberRange name=\"{}\">{} {} </NumberRange>", n, fmtF(x.min), fmtF(x.max));
            else if constexpr (std::is_same_v<T, NumberSequence>) {
                o += std::format("<NumberSequence name=\"{}\">", n);
                for (auto& k : x.keys) o += std::format("{} {} {} ", fmtF(k.time), fmtF(k.value), fmtF(k.envelope));
                o += "</NumberSequence>";
            } else if constexpr (std::is_same_v<T, ColorSequence>) {
                o += std::format("<ColorSequence name=\"{}\">", n);
                for (auto& k : x.keys) o += std::format("{} {} {} {} 0 ", fmtF(k.time), fmtF(k.color.r), fmtF(k.color.g), fmtF(k.color.b));
                o += "</ColorSequence>";
            } else if constexpr (std::is_same_v<T, Ref>) {
                auto it = x.target ? refs.find(x.target) : refs.end();
                if (it == refs.end()) o += std::format("<Ref name=\"{}\">null</Ref>", n);
                else o += std::format("<Ref name=\"{}\">RBX{}</Ref>", n, it->second);
            }
        },
        v);
}

void xmlItem(std::string& o, const Instance& inst, const std::unordered_map<const Instance*, int>& refs) {
    o += std::format("<Item class=\"{}\" referent=\"RBX{}\"><Properties>", xmlEscape(inst.className()), refs.at(&inst));
    for (auto& [k, v] : inst.properties()) xmlProp(o, k, v, refs);
    if (!inst.attributes().empty())
        o += std::format("<BinaryString name=\"AttributesSerialize\">{}</BinaryString>", base64Encode(inst.serializeAttributes()));
    if (!inst.tags().empty()) o += std::format("<BinaryString name=\"Tags\">{}</BinaryString>", base64Encode(inst.serializeTags()));
    o += "</Properties>\n";
    for (auto& c : inst.children()) xmlItem(o, *c, refs);
    o += "</Item>\n";
}

} // namespace

std::string writeXml(const Instance& root) {
    std::vector<const Instance*> all;
    collect(root, all);
    std::unordered_map<const Instance*, int> refs;
    for (size_t i = 0; i < all.size(); ++i) refs[all[i]] = static_cast<int>(i);
    std::string o;
    o.reserve(all.size() * 600);
    o += "<roblox xmlns:xmime=\"http://www.w3.org/2005/05/xmlmime\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
         "xsi:noNamespaceSchemaLocation=\"http://www.roblox.com/roblox.xsd\" version=\"4\">\n";
    o += "<Meta name=\"ExplicitAutoJoints\">true</Meta>\n<External>null</External>\n<External>nil</External>\n";
    for (auto& c : root.children()) xmlItem(o, *c, refs);
    o += "</roblox>\n";
    return o;
}

// ============================================================================
// Binary reader (minimal)
// ============================================================================

namespace {

std::vector<uint8_t> chunkData(BinaryReader& r, std::string& name) {
    auto nm = r.bytes(4);
    name.assign(nm.begin(), nm.end());
    uint32_t comp = r.u32();
    uint32_t uncomp = r.u32();
    r.u32();
    if (comp == 0) {
        auto d = r.bytes(uncomp);
        return {d.begin(), d.end()};
    }
    auto src = r.bytes(comp);
    std::vector<uint8_t> out(uncomp);
    if (comp >= 4 && src[0] == 0x28 && src[1] == 0xB5 && src[2] == 0x2F && src[3] == 0xFD) {
        size_t n = ZSTD_decompress(out.data(), out.size(), src.data(), src.size());
        if (ZSTD_isError(n)) throw ParseError("rbxm chunk ZSTD decompression failed");
    } else {
        int n = LZ4_decompress_safe(reinterpret_cast<const char*>(src.data()), reinterpret_cast<char*>(out.data()),
                                    static_cast<int>(src.size()), static_cast<int>(out.size()));
        if (n < 0) throw ParseError("rbxm chunk LZ4 decompression failed");
    }
    return out;
}

std::vector<uint32_t> readInterleaved32(BinaryReader& r, size_t n) {
    auto raw = r.bytes(n * 4);
    std::vector<uint32_t> v(n);
    for (size_t i = 0; i < n; ++i)
        for (int b = 0; b < 4; ++b) v[i] |= static_cast<uint32_t>(raw[b * n + i]) << (8 * (3 - b));
    return v;
}

std::vector<int32_t> readRefs(BinaryReader& r, size_t n) {
    auto u = readInterleaved32(r, n);
    std::vector<int32_t> out(n);
    int32_t acc = 0;
    for (size_t i = 0; i < n; ++i) {
        int32_t v = static_cast<int32_t>((u[i] >> 1) ^ (~(u[i] & 1) + 1));
        acc += v;
        out[i] = acc;
    }
    return out;
}

std::vector<float> readFloats(BinaryReader& r, size_t n) {
    auto u = readInterleaved32(r, n);
    std::vector<float> out(n);
    for (size_t i = 0; i < n; ++i) {
        uint32_t b = (u[i] >> 1) | (u[i] << 31);
        std::memcpy(&out[i], &b, 4);
    }
    return out;
}

bool isUri(std::string_view s) {
    return startsWith(s, "rbxassetid://") || startsWith(s, "http://") || startsWith(s, "https://") || startsWith(s, "rbxasset://");
}

} // namespace

std::vector<ReadInstance> readBinaryModel(const std::vector<uint8_t>& bytes) {
    BinaryReader r(bytes);
    auto magic = r.bytes(8);
    if (std::string(magic.begin(), magic.end()) != "<roblox!") throw ParseError("not a binary Roblox file");
    r.skip(6 + 2);
    r.i32(); // classes
    int32_t instanceCount = r.i32();
    r.skip(8);
    std::vector<ReadInstance> out(static_cast<size_t>(std::max(0, instanceCount)));
    std::map<int32_t, std::vector<int32_t>> classInstances;
    std::map<int32_t, std::string> classNames;

    while (r.remaining() >= 16) {
        std::string name;
        auto data = chunkData(r, name);
        BinaryReader c(data);
        if (name == "INST") {
            int32_t cid = c.i32();
            uint32_t len = c.u32();
            auto cn = c.bytes(len);
            std::string cls(cn.begin(), cn.end());
            c.u8();
            int32_t count = c.i32();
            auto refs = readRefs(c, static_cast<size_t>(count));
            classInstances[cid] = refs;
            classNames[cid] = cls;
            for (auto ref : refs)
                if (ref >= 0 && ref < instanceCount) {
                    out[static_cast<size_t>(ref)].className = cls;
                    out[static_cast<size_t>(ref)].referent = ref;
                }
        } else if (name == "PROP") {
            int32_t cid = c.i32();
            uint32_t len = c.u32();
            auto pn = c.bytes(len);
            std::string prop(pn.begin(), pn.end());
            uint8_t type = c.u8();
            auto it = classInstances.find(cid);
            if (it == classInstances.end()) continue;
            const auto& refs = it->second;
            size_t n = refs.size();
            auto target = [&](size_t i) -> ReadInstance* {
                int32_t ref = refs[i];
                return (ref >= 0 && ref < instanceCount) ? &out[static_cast<size_t>(ref)] : nullptr;
            };
            if (type == 0x01 && (prop == "Name" || prop == "MeshId" || prop == "TextureID")) {
                for (size_t i = 0; i < n; ++i) {
                    uint32_t l = c.u32();
                    auto s = c.bytes(l);
                    std::string v(s.begin(), s.end());
                    if (auto* t = target(i)) {
                        if (prop == "Name") t->name = v;
                        else if (prop == "MeshId") { if (!v.empty()) t->meshId = v; }
                        else t->textureId = v;
                    }
                }
            } else if (type == 0x0E && (prop == "InitialSize" || prop == "size" || prop == "Size")) {
                auto x = readFloats(c, n), y = readFloats(c, n), z = readFloats(c, n);
                for (size_t i = 0; i < n; ++i)
                    if (auto* t = target(i)) {
                        Vector3f v{x[i], y[i], z[i]};
                        if (prop == "InitialSize") t->initialSize = v;
                        else t->size = v;
                    }
            } else if ((prop == "MeshContent" || prop == "TextureContent") && type != 0x01) {
                // Content type: scan for length-prefixed URI strings, assigned in instance order.
                std::vector<std::string> uris;
                const auto& d = data;
                for (size_t i = c.position(); i + 4 < d.size();) {
                    uint32_t l;
                    std::memcpy(&l, d.data() + i, 4);
                    if (l >= 8 && l < 1024 && i + 4 + l <= d.size()) {
                        std::string s(reinterpret_cast<const char*>(d.data() + i + 4), l);
                        if (isUri(s)) {
                            uris.push_back(s);
                            i += 4 + l;
                            continue;
                        }
                    }
                    ++i;
                }
                for (size_t i = 0; i < n && i < uris.size(); ++i)
                    if (auto* t = target(i)) {
                        if (prop == "MeshContent") { if (t->meshId.empty()) t->meshId = uris[i]; }
                        else if (t->textureId.empty()) t->textureId = uris[i];
                    }
            }
        } else if (name == "PRNT") {
            c.u8();
            int32_t count = c.i32();
            auto kids = readRefs(c, static_cast<size_t>(count));
            auto parents = readRefs(c, static_cast<size_t>(count));
            for (int32_t i = 0; i < count; ++i)
                if (kids[static_cast<size_t>(i)] >= 0 && kids[static_cast<size_t>(i)] < instanceCount)
                    out[static_cast<size_t>(kids[static_cast<size_t>(i)])].parent = parents[static_cast<size_t>(i)];
        } else if (name.starts_with("END")) {
            break;
        }
    }
    return out;
}

} // namespace s2r::rbx
