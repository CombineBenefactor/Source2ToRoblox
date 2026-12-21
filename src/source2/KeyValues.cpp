#include "source2/KeyValues.h"

#include "core/BinaryReader.h"
#include "core/Util.h"

#include <lz4.h>
#include <zstd.h>

#include <cctype>
#include <cstring>
#include <format>

namespace s2r {

// ============================================================================
// KVValue
// ============================================================================

namespace {
const KVValue kNullValue;
const std::string kEmptyString;
const KVObject kEmptyObject;
const KVArray kEmptyArray;
} // namespace

int64_t KVValue::asInt(int64_t def) const {
    switch (type()) {
    case Type::Bool: return std::get<bool>(v_) ? 1 : 0;
    case Type::Int: return std::get<int64_t>(v_);
    case Type::UInt: return static_cast<int64_t>(std::get<uint64_t>(v_));
    case Type::Double: return static_cast<int64_t>(std::get<double>(v_));
    case Type::String: return parseInt(std::get<std::string>(v_)).value_or(def);
    default: return def;
    }
}

uint64_t KVValue::asUInt(uint64_t def) const {
    switch (type()) {
    case Type::UInt: return std::get<uint64_t>(v_);
    case Type::String: {
        const auto& s = std::get<std::string>(v_);
        try {
            return std::stoull(s, nullptr, 0);
        } catch (...) {
            return def;
        }
    }
    default: return static_cast<uint64_t>(asInt(static_cast<int64_t>(def)));
    }
}

double KVValue::asDouble(double def) const {
    switch (type()) {
    case Type::Bool: return std::get<bool>(v_) ? 1.0 : 0.0;
    case Type::Int: return static_cast<double>(std::get<int64_t>(v_));
    case Type::UInt: return static_cast<double>(std::get<uint64_t>(v_));
    case Type::Double: return std::get<double>(v_);
    case Type::String: return parseDouble(std::get<std::string>(v_)).value_or(def);
    default: return def;
    }
}

bool KVValue::asBool(bool def) const {
    switch (type()) {
    case Type::Bool: return std::get<bool>(v_);
    case Type::Int:
    case Type::UInt:
    case Type::Double: return asDouble() != 0.0;
    case Type::String: {
        auto s = toLower(trim(std::get<std::string>(v_)));
        if (s == "true" || s == "yes") return true;
        if (s == "false" || s == "no" || s.empty()) return false;
        return parseDouble(s).value_or(def ? 1 : 0) != 0.0;
    }
    default: return def;
    }
}

std::string KVValue::asString(std::string_view def) const {
    switch (type()) {
    case Type::String: return std::get<std::string>(v_);
    case Type::Bool: return std::get<bool>(v_) ? "1" : "0";
    case Type::Int: return std::to_string(std::get<int64_t>(v_));
    case Type::UInt: return std::to_string(std::get<uint64_t>(v_));
    case Type::Double: return std::format("{}", std::get<double>(v_));
    case Type::Numbers:
    case Type::Array: {
        std::string out;
        for (size_t i = 0; i < size(); ++i) {
            if (i) out += ' ';
            out += at(i).asString();
        }
        return out;
    }
    default: return std::string(def);
    }
}

const std::string& KVValue::str() const {
    if (auto* s = std::get_if<std::string>(&v_)) return *s;
    return kEmptyString;
}

const KVValue* KVValue::find(std::string_view key) const {
    if (auto* obj = std::get_if<KVObject>(&v_)) {
        for (auto& [k, v] : *obj)
            if (k == key) return &v;
        for (auto& [k, v] : *obj)
            if (iequals(k, key)) return &v;
    }
    return nullptr;
}

KVValue* KVValue::find(std::string_view key) {
    return const_cast<KVValue*>(static_cast<const KVValue*>(this)->find(key));
}

const KVValue& KVValue::operator[](std::string_view key) const {
    auto* v = find(key);
    return v ? *v : kNullValue;
}

const KVObject& KVValue::members() const {
    if (auto* obj = std::get_if<KVObject>(&v_)) return *obj;
    return kEmptyObject;
}

KVObject& KVValue::members() {
    if (!std::holds_alternative<KVObject>(v_)) v_ = KVObject{};
    return std::get<KVObject>(v_);
}

void KVValue::set(std::string key, KVValue value) {
    auto& obj = members();
    for (auto& [k, v] : obj)
        if (k == key) {
            v = std::move(value);
            return;
        }
    obj.emplace_back(std::move(key), std::move(value));
}

void KVValue::add(std::string key, KVValue value) { members().emplace_back(std::move(key), std::move(value)); }

std::string KVValue::getString(std::string_view key, std::string_view def) const {
    auto* v = find(key);
    return v && !v->isNull() ? v->asString(def) : std::string(def);
}
int64_t KVValue::getInt(std::string_view key, int64_t def) const {
    auto* v = find(key);
    return v ? v->asInt(def) : def;
}
double KVValue::getDouble(std::string_view key, double def) const {
    auto* v = find(key);
    return v ? v->asDouble(def) : def;
}
bool KVValue::getBool(std::string_view key, bool def) const {
    auto* v = find(key);
    return v ? v->asBool(def) : def;
}

size_t KVValue::size() const {
    switch (type()) {
    case Type::Array: return std::get<KVArray>(v_).size();
    case Type::Numbers: return std::get<KVNumbers>(v_).values.size();
    case Type::Blob: return std::get<KVBytes>(v_).size();
    case Type::Object: return std::get<KVObject>(v_).size();
    default: return 0;
    }
}

KVValue KVValue::at(size_t i) const {
    switch (type()) {
    case Type::Array: {
        auto& a = std::get<KVArray>(v_);
        return i < a.size() ? a[i] : KVValue();
    }
    case Type::Numbers: {
        auto& n = std::get<KVNumbers>(v_);
        if (i >= n.values.size()) return {};
        return n.integral ? KVValue(static_cast<int64_t>(n.values[i])) : KVValue(n.values[i]);
    }
    case Type::Blob: {
        auto& b = std::get<KVBytes>(v_);
        return i < b.size() ? KVValue(static_cast<int64_t>(b[i])) : KVValue();
    }
    default: return {};
    }
}

const KVValue& KVValue::item(size_t i) const {
    if (auto* a = std::get_if<KVArray>(&v_))
        if (i < a->size()) return (*a)[i];
    return kNullValue;
}

const KVArray& KVValue::items() const {
    if (auto* a = std::get_if<KVArray>(&v_)) return *a;
    return kEmptyArray;
}

KVArray& KVValue::items() {
    if (!std::holds_alternative<KVArray>(v_)) v_ = KVArray{};
    return std::get<KVArray>(v_);
}

void KVValue::push(KVValue v) { items().push_back(std::move(v)); }

std::vector<double> KVValue::toNumbers() const {
    switch (type()) {
    case Type::Numbers: return std::get<KVNumbers>(v_).values;
    case Type::Blob: {
        auto& b = std::get<KVBytes>(v_);
        return {b.begin(), b.end()};
    }
    case Type::Array: {
        std::vector<double> out;
        for (auto& v : std::get<KVArray>(v_)) out.push_back(v.asDouble());
        return out;
    }
    case Type::String: {
        std::vector<double> out;
        for (float f : parseFloatList(std::get<std::string>(v_))) out.push_back(f);
        return out;
    }
    default: return {};
    }
}

std::vector<std::string> KVValue::toStrings() const {
    std::vector<std::string> out;
    if (auto* a = std::get_if<KVArray>(&v_))
        for (auto& v : *a) out.push_back(v.asString());
    return out;
}

KVBytes KVValue::toBytes() const {
    switch (type()) {
    case Type::Blob: return std::get<KVBytes>(v_);
    case Type::Numbers: {
        KVBytes out;
        for (double d : std::get<KVNumbers>(v_).values) out.push_back(static_cast<uint8_t>(static_cast<int64_t>(d)));
        return out;
    }
    case Type::Array: {
        KVBytes out;
        for (auto& v : std::get<KVArray>(v_)) out.push_back(static_cast<uint8_t>(v.asInt()));
        return out;
    }
    default: return {};
    }
}

const KVBytes* KVValue::blob() const { return std::get_if<KVBytes>(&v_); }

Vec3 KVValue::toVec3(Vec3 def) const {
    auto n = toNumbers();
    if (n.size() < 3) return def;
    return {n[0], n[1], n[2]};
}

Vec4 KVValue::toVec4(Vec4 def) const {
    auto n = toNumbers();
    if (n.size() < 4) return def;
    return {n[0], n[1], n[2], n[3]};
}

std::string KVValue::toText(int indent, size_t maxItems) const {
    std::string pad(static_cast<size_t>(indent) * 2, ' ');
    std::string pad2(static_cast<size_t>(indent + 1) * 2, ' ');
    switch (type()) {
    case Type::Null: return "null";
    case Type::Bool: return std::get<bool>(v_) ? "true" : "false";
    case Type::Int: return std::to_string(std::get<int64_t>(v_));
    case Type::UInt: return std::to_string(std::get<uint64_t>(v_));
    case Type::Double: return std::format("{}", std::get<double>(v_));
    case Type::String: return "\"" + jsonEscape(std::get<std::string>(v_)) + "\"";
    case Type::Blob: return std::format("#[blob {} bytes]", std::get<KVBytes>(v_).size());
    case Type::Numbers: {
        auto& n = std::get<KVNumbers>(v_).values;
        std::string out = "[";
        for (size_t i = 0; i < n.size() && i < std::min<size_t>(64, maxItems); ++i) out += (i ? ", " : "") + std::format("{}", n[i]);
        if (n.size() > 64) out += std::format(", ... ({} total)", n.size());
        return out + "]";
    }
    case Type::Array: {
        auto& a = std::get<KVArray>(v_);
        if (a.empty()) return "[]";
        std::string out = "[\n";
        size_t limit = maxItems;
        for (size_t i = 0; i < a.size() && i < limit; ++i) out += pad2 + a[i].toText(indent + 1, maxItems) + ",\n";
        if (a.size() > limit) out += pad2 + std::format("... ({} total)\n", a.size());
        return out + pad + "]";
    }
    case Type::Object: {
        auto& o = std::get<KVObject>(v_);
        if (o.empty()) return "{}";
        std::string out = "{\n";
        for (auto& [k, v] : o) out += pad2 + k + " = " + v.toText(indent + 1, maxItems) + "\n";
        return out + pad + "}";
    }
    }
    return {};
}

// ============================================================================
// Binary KV3
// ============================================================================

namespace {

constexpr uint32_t kMagicLegacy = 0x03564B56; // "VKV\x03"
constexpr uint32_t kTrailer = 0xFFEEDD00;

enum NodeType : uint8_t {
    NT_NULL = 1, NT_BOOLEAN = 2, NT_INT64 = 3, NT_UINT64 = 4, NT_DOUBLE = 5, NT_STRING = 6, NT_BINARY_BLOB = 7,
    NT_ARRAY = 8, NT_OBJECT = 9, NT_ARRAY_TYPED = 10, NT_INT32 = 11, NT_UINT32 = 12, NT_BOOLEAN_TRUE = 13,
    NT_BOOLEAN_FALSE = 14, NT_INT64_ZERO = 15, NT_INT64_ONE = 16, NT_DOUBLE_ZERO = 17, NT_DOUBLE_ONE = 18,
    NT_FLOAT = 19, NT_INT16 = 20, NT_UINT16 = 21, NT_INT8 = 22, NT_UINT8 = 23, NT_ARRAY_TYPE_BYTE_LENGTH = 24,
    NT_ARRAY_TYPE_AUXILIARY_BUFFER = 25, NT_UINT32_ZERO = 26, NT_UINT32_ONE = 27,
};

// GUIDs (as raw bytes) of the legacy VKV3 encodings.
constexpr uint8_t kGuidBinaryBC[16] = {0x46, 0x1A, 0x79, 0x95, 0xBC, 0x95, 0x6C, 0x4F, 0xA7, 0x0B, 0x05, 0xBC, 0xA1, 0xB7, 0xDF, 0xD2};
constexpr uint8_t kGuidBinaryLZ4[16] = {0x8A, 0x34, 0x47, 0x68, 0xA1, 0x63, 0x5C, 0x4F, 0xA1, 0x97, 0x53, 0x80, 0x6F, 0xD9, 0xB1, 0x19};

KVFlag convertLegacyFlags(uint8_t flags) {
    if (flags & 1) return KVFlag::Resource;
    if (flags & 2) return KVFlag::ResourceName;
    if (flags & 8) return KVFlag::Panorama;
    if (flags & 16) return KVFlag::SoundEvent;
    if (flags & 32) return KVFlag::SubClass;
    return KVFlag::None;
}

// A cursor over one of the typed lanes (1/2/4/8 byte values) of a KV3 buffer.
struct Lane {
    const uint8_t* p = nullptr;
    size_t n = 0;
    template <typename T>
    T read() {
        if (n < sizeof(T)) throw ParseError("KV3 lane underflow");
        T v;
        std::memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        n -= sizeof(T);
        return v;
    }
    std::span<const uint8_t> take(size_t count) {
        if (n < count) throw ParseError("KV3 lane underflow");
        std::span<const uint8_t> s(p, count);
        p += count;
        n -= count;
        return s;
    }
};

struct Lanes {
    Lane b1, b2, b4, b8;
};

struct Context {
    int version = 0;
    Lane types;
    Lane objectLengths;
    std::vector<std::string> strings;
    std::vector<KVBytes> blobs;
    size_t nextBlob = 0;
    Lanes* buffer = nullptr;    // main lanes
    Lanes* auxiliary = nullptr; // auxiliary lanes (buffer 1 in v5)
};

void align(size_t& offset, size_t alignment) { offset = (offset + alignment - 1) / alignment * alignment; }

const std::string& getString(Context& ctx, int32_t id) {
    static const std::string empty;
    return (id >= 0 && static_cast<size_t>(id) < ctx.strings.size()) ? ctx.strings[static_cast<size_t>(id)] : empty;
}

std::pair<uint8_t, KVFlag> readType(Context& ctx) {
    uint8_t b = ctx.types.read<uint8_t>();
    KVFlag flag = KVFlag::None;
    if (ctx.version >= 3) {
        if (b & 0x80) flag = static_cast<KVFlag>(ctx.types.read<uint8_t>());
        if (b & 0x40) ctx.types.read<uint8_t>();
        b &= 0x3F;
    } else {
        if (b & 0x80) flag = convertLegacyFlags(ctx.types.read<uint8_t>());
        b &= 0x7F;
    }
    return {b, flag};
}

KVValue readValue(Context& ctx, uint8_t type, Lanes& lane);

void parseMember(Context& ctx, KVValue& parent, bool isArray) {
    auto [type, flag] = readType(ctx);
    if (isArray) {
        KVValue v = readValue(ctx, type, *ctx.buffer);
        v.flag = flag;
        parent.items().push_back(std::move(v));
        return;
    }
    const std::string& name = getString(ctx, ctx.buffer->b4.read<int32_t>());
    KVValue v = readValue(ctx, type, *ctx.buffer);
    v.flag = flag;
    parent.members().emplace_back(name, std::move(v));
}

template <typename T>
KVNumbers packNumbers(Lane& lane, size_t count, bool integral) {
    KVNumbers n;
    n.integral = integral;
    n.values.resize(count);
    for (size_t i = 0; i < count; ++i) n.values[i] = static_cast<double>(lane.read<T>());
    return n;
}

KVValue readValue(Context& ctx, uint8_t type, Lanes& lane) {
    Lanes& buffer = *ctx.buffer;
    switch (type) {
    case NT_NULL: return {};
    case NT_BOOLEAN_TRUE: return KVValue(true);
    case NT_BOOLEAN_FALSE: return KVValue(false);
    case NT_INT64_ZERO: return KVValue(int64_t(0));
    case NT_INT64_ONE: return KVValue(int64_t(1));
    case NT_DOUBLE_ZERO: return KVValue(0.0);
    case NT_DOUBLE_ONE: return KVValue(1.0);
    case NT_UINT32_ZERO: return KVValue(uint64_t(0));
    case NT_UINT32_ONE: return KVValue(uint64_t(1));
    case NT_BOOLEAN: return KVValue(lane.b1.read<uint8_t>() != 0);
    case NT_INT8: return KVValue(int64_t(lane.b1.read<int8_t>()));
    case NT_UINT8: return KVValue(uint64_t(lane.b1.read<uint8_t>()));
    case NT_INT16: return KVValue(int64_t(lane.b2.read<int16_t>()));
    case NT_UINT16: return KVValue(uint64_t(lane.b2.read<uint16_t>()));
    case NT_INT32: return KVValue(int64_t(lane.b4.read<int32_t>()));
    case NT_UINT32: return KVValue(uint64_t(lane.b4.read<uint32_t>()));
    case NT_FLOAT: return KVValue(double(lane.b4.read<float>()));
    case NT_INT64: return KVValue(lane.b8.read<int64_t>());
    case NT_UINT64: return KVValue(lane.b8.read<uint64_t>());
    case NT_DOUBLE: return KVValue(lane.b8.read<double>());
    case NT_STRING: return KVValue(getString(ctx, buffer.b4.read<int32_t>()));
    case NT_BINARY_BLOB: {
        if (ctx.version < 2) {
            int32_t len = buffer.b4.read<int32_t>();
            if (len <= 0) return KVValue(KVBytes{});
            auto s = buffer.b1.take(static_cast<size_t>(len));
            return KVValue(KVBytes(s.begin(), s.end()));
        }
        if (ctx.nextBlob >= ctx.blobs.size()) throw ParseError("KV3 blob index out of range");
        return KVValue(std::move(ctx.blobs[ctx.nextBlob++]));
    }
    case NT_ARRAY: {
        int32_t len = buffer.b4.read<int32_t>();
        KVValue arr = KVValue::makeArray();
        arr.items().reserve(static_cast<size_t>(std::max(len, 0)));
        for (int32_t i = 0; i < len; ++i) parseMember(ctx, arr, true);
        return arr;
    }
    case NT_ARRAY_TYPED:
    case NT_ARRAY_TYPE_BYTE_LENGTH:
    case NT_ARRAY_TYPE_AUXILIARY_BUFFER: {
        size_t len = type == NT_ARRAY_TYPED ? static_cast<size_t>(buffer.b4.read<int32_t>()) : buffer.b1.read<uint8_t>();
        auto [sub, subFlag] = readType(ctx);
        Lanes& el = type == NT_ARRAY_TYPE_AUXILIARY_BUFFER ? *ctx.auxiliary : buffer;
        switch (sub) {
        case NT_BOOLEAN:
        case NT_UINT8: {
            auto s = el.b1.take(len);
            KVValue v(KVBytes(s.begin(), s.end()));
            return v;
        }
        case NT_INT8: {
            KVNumbers n;
            n.integral = true;
            for (size_t i = 0; i < len; ++i) n.values.push_back(el.b1.read<int8_t>());
            return KVValue(std::move(n));
        }
        case NT_INT16: return KVValue(packNumbers<int16_t>(el.b2, len, true));
        case NT_UINT16: return KVValue(packNumbers<uint16_t>(el.b2, len, true));
        case NT_INT32: return KVValue(packNumbers<int32_t>(el.b4, len, true));
        case NT_UINT32: return KVValue(packNumbers<uint32_t>(el.b4, len, true));
        case NT_FLOAT: return KVValue(packNumbers<float>(el.b4, len, false));
        case NT_INT64: return KVValue(packNumbers<int64_t>(el.b8, len, true));
        case NT_UINT64: return KVValue(packNumbers<uint64_t>(el.b8, len, true));
        case NT_DOUBLE: return KVValue(packNumbers<double>(el.b8, len, false));
        default: {
            KVValue arr = KVValue::makeArray();
            arr.items().reserve(len);
            for (size_t i = 0; i < len; ++i) {
                KVValue v = readValue(ctx, sub, el);
                v.flag = subFlag;
                arr.items().push_back(std::move(v));
            }
            return arr;
        }
        }
    }
    case NT_OBJECT: {
        int32_t len = ctx.version >= 5 ? ctx.objectLengths.read<int32_t>() : buffer.b4.read<int32_t>();
        KVValue obj = KVValue::makeObject();
        obj.members().reserve(static_cast<size_t>(std::max(len, 0)));
        for (int32_t i = 0; i < len; ++i) parseMember(ctx, obj, false);
        return obj;
    }
    default: throw ParseError(std::format("unknown KV3 node type {}", type));
    }
}

size_t readStrings(const uint8_t* p, size_t avail, std::vector<std::string>& out) {
    size_t off = 0;
    for (auto& s : out) {
        size_t start = off;
        while (off < avail && p[off] != 0) ++off;
        if (off >= avail) throw ParseError("KV3 string table truncated");
        s.assign(reinterpret_cast<const char*>(p + start), off - start);
        ++off;
    }
    return off;
}

void decompressLZ4(std::span<const uint8_t> in, uint8_t* out, size_t outSize) {
    int r = LZ4_decompress_safe(reinterpret_cast<const char*>(in.data()), reinterpret_cast<char*>(out),
                                static_cast<int>(in.size()), static_cast<int>(outSize));
    if (r < 0 || static_cast<size_t>(r) != outSize) throw ParseError("LZ4 decompression failed");
}

void decompressZstd(std::span<const uint8_t> in, uint8_t* out, size_t outSize) {
    if (in.empty() && outSize == 0) return;
    size_t r = ZSTD_decompress(out, outSize, in.data(), in.size());
    if (ZSTD_isError(r) || r != outSize) throw ParseError(std::string("ZSTD decompression failed: ") + ZSTD_getErrorName(r));
}

// ---- legacy VKV3 (version 0) ----

std::vector<uint8_t> blockDecompress(BinaryReader& r) {
    uint32_t sizeField = r.u32();
    if (sizeField & 0x80000000u) {
        auto s = r.bytes(sizeField & 0x7FFFFFFFu);
        return {s.begin(), s.end()};
    }
    size_t size = sizeField;
    std::vector<uint8_t> out(size);
    size_t pos = 0;
    uint16_t mask = 0;
    int bits = 0;
    while (pos < size) {
        if (bits == 0) {
            mask = r.u16();
            bits = 16;
        }
        if (mask & 1) {
            uint16_t offsetSize = r.u16();
            size_t offset = (offsetSize >> 4) + 1;
            size_t len = (offsetSize & 0xF) + 3;
            if (offset > pos || len > size - pos) throw ParseError("block decompress out of range");
            for (size_t j = 0; j < len; ++j) out[pos + j] = out[pos - offset + j];
            pos += len;
        } else {
            out[pos++] = r.u8();
        }
        mask >>= 1;
        --bits;
    }
    return out;
}

KVValue legacyReadValue(BinaryReader& r, std::vector<std::string>& strings, uint8_t type);

std::pair<uint8_t, KVFlag> legacyReadType(BinaryReader& r) {
    uint8_t b = r.u8();
    KVFlag flag = KVFlag::None;
    if (b & 0x80) flag = convertLegacyFlags(r.u8());
    return {static_cast<uint8_t>(b & 0x7F), flag};
}

const std::string& legacyString(std::vector<std::string>& strings, int32_t id) {
    static const std::string empty;
    return (id >= 0 && static_cast<size_t>(id) < strings.size()) ? strings[static_cast<size_t>(id)] : empty;
}

KVValue legacyReadValue(BinaryReader& r, std::vector<std::string>& strings, uint8_t type) {
    switch (type) {
    case NT_NULL: return {};
    case NT_BOOLEAN: return KVValue(r.u8() != 0);
    case NT_BOOLEAN_TRUE: return KVValue(true);
    case NT_BOOLEAN_FALSE: return KVValue(false);
    case NT_INT64_ZERO: return KVValue(int64_t(0));
    case NT_INT64_ONE: return KVValue(int64_t(1));
    case NT_INT64: return KVValue(r.i64());
    case NT_UINT64: return KVValue(r.u64());
    case NT_INT32: return KVValue(int64_t(r.i32()));
    case NT_UINT32: return KVValue(uint64_t(r.u32()));
    case NT_DOUBLE: return KVValue(r.f64());
    case NT_DOUBLE_ZERO: return KVValue(0.0);
    case NT_DOUBLE_ONE: return KVValue(1.0);
    case NT_STRING: return KVValue(legacyString(strings, r.i32()));
    case NT_BINARY_BLOB: {
        int32_t len = r.i32();
        return KVValue(r.bytesCopy(static_cast<size_t>(std::max(len, 0))));
    }
    case NT_ARRAY: {
        int32_t len = r.i32();
        KVValue arr = KVValue::makeArray();
        for (int32_t i = 0; i < len; ++i) {
            auto [t, f] = legacyReadType(r);
            KVValue v = legacyReadValue(r, strings, t);
            v.flag = f;
            arr.items().push_back(std::move(v));
        }
        return arr;
    }
    case NT_ARRAY_TYPED: {
        int32_t len = r.i32();
        auto [t, f] = legacyReadType(r);
        KVValue arr = KVValue::makeArray();
        for (int32_t i = 0; i < len; ++i) {
            KVValue v = legacyReadValue(r, strings, t);
            v.flag = f;
            arr.items().push_back(std::move(v));
        }
        return arr;
    }
    case NT_OBJECT: {
        int32_t len = r.i32();
        KVValue obj = KVValue::makeObject();
        for (int32_t i = 0; i < len; ++i) {
            std::string name = legacyString(strings, r.i32());
            auto [t, f] = legacyReadType(r);
            KVValue v = legacyReadValue(r, strings, t);
            v.flag = f;
            obj.members().emplace_back(std::move(name), std::move(v));
        }
        return obj;
    }
    default: throw ParseError(std::format("unknown legacy KV3 type {}", type));
    }
}

KVValue parseLegacy(BinaryReader& r) {
    auto encoding = r.bytes(16);
    r.skip(16); // format guid
    std::vector<uint8_t> data;
    if (std::memcmp(encoding.data(), kGuidBinaryBC, 16) == 0) {
        data = blockDecompress(r);
    } else if (std::memcmp(encoding.data(), kGuidBinaryLZ4, 16) == 0) {
        uint32_t size = r.u32();
        auto in = r.bytes(r.remaining());
        data.resize(size);
        decompressLZ4(in, data.data(), size);
    } else {
        auto s = r.bytes(r.remaining());
        data.assign(s.begin(), s.end());
    }
    BinaryReader d(data);
    uint32_t count = d.u32();
    std::vector<std::string> strings(count);
    for (auto& s : strings) s = d.cstring();
    auto [t, f] = legacyReadType(d);
    KVValue root = legacyReadValue(d, strings, t);
    root.flag = f;
    return root;
}

// ---- KV3 versions 1-5 ----

struct Header {
    int version = 0;
    uint32_t compression = 0;
    uint16_t frameSize = 0;
    int32_t countBytes1 = 0, countBytes2 = 0, countBytes4 = 0, countBytes8 = 0, countTypes = 0;
    int32_t sizeUncompressedTotal = 0, sizeCompressedTotal = 0, countBlocks = 0, sizeBinaryBlobs = 0;
    int32_t sizeBlockCompressedSizes = 0;
    int32_t sizeUncompressedBuffer1 = 0, sizeCompressedBuffer1 = 0, sizeUncompressedBuffer2 = 0, sizeCompressedBuffer2 = 0;
    int32_t countBytes1B2 = 0, countBytes2B2 = 0, countBytes4B2 = 0, countBytes8B2 = 0, countObjectsB2 = 0;
    size_t decompressedBuffer1() const {
        return static_cast<size_t>(version < 5 && compression == 2 ? sizeUncompressedBuffer1 + sizeBinaryBlobs
                                                                     : sizeUncompressedBuffer1);
    }
};

Header readHeader(int version, BinaryReader& r) {
    Header h;
    h.version = version;
    r.skip(16); // format guid
    h.compression = r.u32();
    if (h.compression > 2) throw ParseError(std::format("unsupported KV3 compression method {}", h.compression));
    if (version == 1) {
        h.countBytes1 = r.i32();
        h.countBytes4 = r.i32();
        h.countBytes8 = r.i32();
        h.sizeUncompressedTotal = r.i32();
        h.sizeCompressedTotal = static_cast<int32_t>(r.remaining());
    } else {
        uint16_t dictId = r.u16();
        if (dictId != 0) throw ParseError("KV3 compression dictionaries are not supported");
        h.frameSize = r.u16();
        h.countBytes1 = r.i32();
        h.countBytes4 = r.i32();
        h.countBytes8 = r.i32();
        h.countTypes = r.i32();
        r.u16(); // countObjects
        r.u16(); // countArrays
        h.sizeUncompressedTotal = r.i32();
        h.sizeCompressedTotal = r.i32();
        h.countBlocks = r.i32();
        h.sizeBinaryBlobs = r.i32();
    }
    if (version >= 4) {
        h.countBytes2 = r.i32();
        h.sizeBlockCompressedSizes = r.i32();
    }
    if (version >= 5) {
        h.sizeUncompressedBuffer1 = r.i32();
        h.sizeCompressedBuffer1 = r.i32();
        h.sizeUncompressedBuffer2 = r.i32();
        h.sizeCompressedBuffer2 = r.i32();
        h.countBytes1B2 = r.i32();
        h.countBytes2B2 = r.i32();
        h.countBytes4B2 = r.i32();
        h.countBytes8B2 = r.i32();
        r.i32(); // countNodes
        h.countObjectsB2 = r.i32();
        r.i32(); // countArrays
        r.i32(); // countArrayElements
    } else {
        h.sizeCompressedBuffer1 = h.sizeCompressedTotal;
        h.sizeUncompressedBuffer1 = h.sizeUncompressedTotal;
    }
    return h;
}

void readBufferData(BinaryReader& r, uint32_t compression, uint8_t* out, size_t outSize, size_t compressedSize) {
    switch (compression) {
    case 0: {
        auto s = r.bytes(outSize);
        std::memcpy(out, s.data(), outSize);
        break;
    }
    case 1: decompressLZ4(r.bytes(compressedSize), out, outSize); break;
    case 2: decompressZstd(r.bytes(compressedSize), out, outSize); break;
    }
}

KVValue parseVersioned(int version, BinaryReader& r) {
    Header h = readHeader(version, r);
    Context ctx;
    ctx.version = version;

    std::vector<uint8_t> buf1(h.decompressedBuffer1());
    std::vector<uint8_t> buf2;
    Lanes lanes1, lanes2;
    const uint8_t* blobSizesPtr = nullptr;
    size_t blobSizesAvail = 0;

    // Buffer 1
    readBufferData(r, h.compression, buf1.data(), buf1.size(), static_cast<size_t>(h.sizeCompressedBuffer1));
    {
        const uint8_t* base = buf1.data();
        size_t size1 = static_cast<size_t>(h.sizeUncompressedBuffer1);
        size_t offset = 0;
        auto lane = [&](Lane& l, int32_t count, size_t width) {
            if (count > 0) {
                align(offset, width);
                l.p = base + offset;
                l.n = static_cast<size_t>(count) * width;
                offset += l.n;
                if (offset > size1) throw ParseError("KV3 buffer 1 lanes overflow");
            }
        };
        lane(lanes1.b1, h.countBytes1, 1);
        lane(lanes1.b2, h.countBytes2, 2);
        lane(lanes1.b4, h.countBytes4, 4);
        lane(lanes1.b8, h.countBytes8, 8);
        if (h.countBytes8 <= 0 && version < 5) align(offset, 8);

        int32_t countStrings = lanes1.b4.read<int32_t>();
        ctx.strings.resize(static_cast<size_t>(std::max(countStrings, 0)));
        ctx.auxiliary = &lanes1;
        if (version >= 5) {
            size_t used = readStrings(lanes1.b1.p, lanes1.b1.n, ctx.strings);
            lanes1.b1.p += used;
            lanes1.b1.n -= used;
        } else {
            ctx.buffer = &lanes1;
            size_t stringsStart = offset;
            offset += readStrings(base + offset, size1 - offset, ctx.strings);
            size_t typesLength = version == 1 ? static_cast<size_t>(h.sizeUncompressedTotal) - offset - 4
                                              : static_cast<size_t>(h.countTypes) - offset + stringsStart;
            ctx.types.p = base + offset;
            ctx.types.n = typesLength;
            offset += typesLength;
            if (h.countBlocks == 0) {
                uint32_t trailer;
                std::memcpy(&trailer, base + offset, 4);
                if (trailer != kTrailer) throw ParseError("KV3 trailer mismatch");
            } else {
                blobSizesPtr = base + offset;
                blobSizesAvail = size1 - offset;
            }
        }
    }

    // Buffer 2 (v5)
    if (version >= 5) {
        buf2.resize(static_cast<size_t>(h.sizeUncompressedBuffer2));
        readBufferData(r, h.compression, buf2.data(), buf2.size(), static_cast<size_t>(h.sizeCompressedBuffer2));
        const uint8_t* base = buf2.data();
        size_t size2 = buf2.size();
        size_t offset = static_cast<size_t>(h.countObjectsB2) * 4;
        ctx.objectLengths.p = base;
        ctx.objectLengths.n = offset;
        auto lane = [&](Lane& l, int32_t count, size_t width) {
            if (count > 0) {
                align(offset, width);
                l.p = base + offset;
                l.n = static_cast<size_t>(count) * width;
                offset += l.n;
                if (offset > size2) throw ParseError("KV3 buffer 2 lanes overflow");
            }
        };
        lane(lanes2.b1, h.countBytes1B2, 1);
        lane(lanes2.b2, h.countBytes2B2, 2);
        lane(lanes2.b4, h.countBytes4B2, 4);
        lane(lanes2.b8, h.countBytes8B2, 8);
        ctx.buffer = &lanes2;
        ctx.types.p = base + offset;
        ctx.types.n = static_cast<size_t>(h.countTypes);
        offset += static_cast<size_t>(h.countTypes);
        if (h.countBlocks == 0) {
            uint32_t trailer;
            std::memcpy(&trailer, base + offset, 4);
            if (trailer != kTrailer) throw ParseError("KV3 v5 trailer mismatch");
        } else {
            blobSizesPtr = base + offset;
            blobSizesAvail = size2 - offset;
        }
    }

    // Binary blobs (v2+)
    if (h.countBlocks > 0) {
        Lane sizes{blobSizesPtr, blobSizesAvail};
        std::vector<int32_t> lengths(static_cast<size_t>(h.countBlocks));
        size_t total = 0;
        for (auto& l : lengths) {
            l = sizes.read<int32_t>();
            total += static_cast<size_t>(l);
        }
        if (sizes.read<uint32_t>() != kTrailer) throw ParseError("KV3 blob table trailer mismatch");

        std::vector<uint8_t> all(total);
        if (h.compression == 0) {
            auto s = r.bytes(total);
            std::memcpy(all.data(), s.data(), total);
        } else if (h.compression == 1) {
            LZ4_streamDecode_t stream;
            LZ4_setStreamDecode(&stream, nullptr, 0);
            size_t out = 0;
            for (auto len : lengths) {
                size_t blobEnd = out + static_cast<size_t>(len);
                while (out < blobEnd) {
                    uint16_t compressedLen = sizes.read<uint16_t>();
                    auto in = r.bytes(compressedLen);
                    int maxOut = static_cast<int>(std::min<size_t>(blobEnd - out, h.frameSize ? h.frameSize : 16384));
                    int dec = LZ4_decompress_safe_continue(&stream, reinterpret_cast<const char*>(in.data()),
                                                           reinterpret_cast<char*>(all.data() + out), compressedLen, maxOut);
                    if (dec <= 0) throw ParseError("LZ4 blob frame decompression failed");
                    out += static_cast<size_t>(dec);
                }
            }
        } else if (h.compression == 2) {
            if (version >= 5) {
                size_t compressed = static_cast<size_t>(h.sizeCompressedTotal - h.sizeCompressedBuffer1 - h.sizeCompressedBuffer2);
                decompressZstd(r.bytes(compressed), all.data(), total);
            } else {
                std::memcpy(all.data(), buf1.data() + h.sizeUncompressedBuffer1, total);
            }
        }
        ctx.blobs.resize(lengths.size());
        size_t off = 0;
        for (size_t i = 0; i < lengths.size(); ++i) {
            ctx.blobs[i].assign(all.begin() + static_cast<ptrdiff_t>(off), all.begin() + static_cast<ptrdiff_t>(off + lengths[i]));
            off += static_cast<size_t>(lengths[i]);
        }
        if (r.remaining() >= 4 && r.u32() != kTrailer) throw ParseError("KV3 blob trailer mismatch");
    }

    auto [rootType, rootFlag] = readType(ctx);
    KVValue root = readValue(ctx, rootType, *ctx.buffer);
    root.flag = rootFlag;
    return root;
}

} // namespace

bool isBinaryKV3(std::span<const uint8_t> data) {
    if (data.size() < 4) return false;
    uint32_t magic;
    std::memcpy(&magic, data.data(), 4);
    if (magic == kMagicLegacy) return true;
    return (magic & 0xFFFFFF00u) == 0x4B563300u && (magic & 0xFF) >= 1 && (magic & 0xFF) <= 5;
}

KVValue parseBinaryKV3(std::span<const uint8_t> data) {
    BinaryReader r(data);
    uint32_t magic = r.u32();
    if (magic == kMagicLegacy) return parseLegacy(r);
    if ((magic & 0xFFFFFF00u) != 0x4B563300u) throw ParseError(std::format("not a binary KV3 block (magic {:08x})", magic));
    int version = static_cast<int>(magic & 0xFF);
    if (version < 1 || version > 5) throw ParseError(std::format("unsupported KV3 version {}", version));
    return parseVersioned(version, r);
}

// ============================================================================
// KeyValues1 text
// ============================================================================

namespace {

struct KV1Lexer {
    std::string_view s;
    size_t i = 0;

    void skipWs() {
        while (i < s.size()) {
            char c = s[i];
            if (std::isspace(static_cast<unsigned char>(c))) {
                ++i;
            } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
                while (i < s.size() && s[i] != '\n') ++i;
            } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) ++i;
                i = std::min(s.size(), i + 2);
            } else {
                break;
            }
        }
    }

    // Returns false at end of input. `quoted` tells whether the token was a quoted string.
    bool next(std::string& tok, bool& quoted) {
        skipWs();
        if (i >= s.size()) return false;
        quoted = false;
        tok.clear();
        char c = s[i];
        if (c == '{' || c == '}') {
            tok = c;
            ++i;
            return true;
        }
        if (c == '"') {
            quoted = true;
            ++i;
            while (i < s.size() && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    char e = s[i + 1];
                    if (e == 'n') tok += '\n';
                    else if (e == 't') tok += '\t';
                    else if (e == '\\') tok += '\\';
                    else if (e == '"') tok += '"';
                    else {
                        tok += '\\';
                        tok += e;
                    }
                    i += 2;
                    continue;
                }
                tok += s[i++];
            }
            ++i;
            return true;
        }
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])) && s[i] != '{' && s[i] != '}' &&
               s[i] != '"')
            tok += s[i++];
        return true;
    }

    // Skips a trailing conditional like [$WIN32] on the same line.
    void skipConditional() {
        size_t save = i;
        while (save < s.size() && (s[save] == ' ' || s[save] == '\t')) ++save;
        if (save < s.size() && s[save] == '[') {
            while (save < s.size() && s[save] != ']' && s[save] != '\n') ++save;
            if (save < s.size() && s[save] == ']') i = save + 1;
        }
    }
};

void parseKV1Block(KV1Lexer& lx, KVValue& parent, int depth) {
    std::string key, val;
    bool q1 = false, q2 = false;
    while (lx.next(key, q1)) {
        if (!q1 && key == "}") return;
        if (!q1 && key == "{") {
            // anonymous block; parse and discard into parent as ""
            KVValue child = KVValue::makeObject();
            parseKV1Block(lx, child, depth + 1);
            parent.add("", std::move(child));
            continue;
        }
        if (!lx.next(val, q2)) {
            parent.add(key, KVValue(std::string()));
            return;
        }
        if (!q2 && val == "{") {
            KVValue child = KVValue::makeObject();
            if (depth < 256) parseKV1Block(lx, child, depth + 1);
            parent.add(key, std::move(child));
        } else if (!q2 && val == "}") {
            parent.add(key, KVValue(std::string()));
            return;
        } else {
            lx.skipConditional();
            parent.add(key, KVValue(val));
        }
    }
}

} // namespace

KVValue parseKV1Text(std::string_view text) {
    KV1Lexer lx{text};
    KVValue root = KVValue::makeObject();
    parseKV1Block(lx, root, 0);
    return root;
}

// ============================================================================
// Legacy binary entity keyvalues
// ============================================================================

uint32_t murmurHash2LowerCase(std::string_view key, uint32_t seed) {
    const uint32_t m = 0x5bd1e995;
    const int r = 24;
    uint32_t len = static_cast<uint32_t>(key.size());
    uint32_t h = seed ^ len;
    auto lower = [](char c) -> uint8_t { return static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(c))); };
    size_t i = 0;
    while (len - i >= 4) {
        uint32_t k = lower(key[i]) | (lower(key[i + 1]) << 8) | (lower(key[i + 2]) << 16) | (static_cast<uint32_t>(lower(key[i + 3])) << 24);
        k *= m;
        k ^= k >> r;
        k *= m;
        h *= m;
        h ^= k;
        i += 4;
    }
    switch (len - i) {
    case 3: h ^= static_cast<uint32_t>(lower(key[i + 2])) << 16; [[fallthrough]];
    case 2: h ^= static_cast<uint32_t>(lower(key[i + 1])) << 8; [[fallthrough]];
    case 1:
        h ^= lower(key[i]);
        h *= m;
    }
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return h;
}

std::vector<std::pair<uint32_t, KVValue>> parseLegacyEntityKeyValues(std::span<const uint8_t> data) {
    std::vector<std::pair<uint32_t, KVValue>> out;
    BinaryReader r(data);
    uint32_t version = r.u32();
    if (version != 1) throw ParseError(std::format("unsupported entity keyvalues version {}", version));
    uint32_t count = r.u32();
    uint32_t attributes = r.u32();
    auto readTyped = [&]() -> KVValue {
        uint32_t type = r.u32();
        switch (type) {
        case 0x06: return KVValue(r.u8() != 0);
        case 0x01: return KVValue(double(r.f32()));
        case 0x22: return KVValue(r.f64());
        case 0x09: {
            auto b = r.bytes(4);
            return KVValue(std::format("{} {} {} {}", b[0], b[1], b[2], b[3]));
        }
        case 0x05: return KVValue(int64_t(r.i32()));
        case 0x25: return KVValue(uint64_t(r.u32()));
        case 0x1a: return KVValue(r.i64());
        case 0x21: return KVValue(r.u64());
        case 0x03:
        case 0x27: {
            float x = r.f32(), y = r.f32(), z = r.f32();
            return KVValue(std::format("{} {} {}", x, y, z));
        }
        case 0x1e: return KVValue(r.cstring());
        default: throw ParseError(std::format("unknown entity field type {}", type));
        }
    };
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t hash = r.u32();
        out.emplace_back(hash, readTyped());
    }
    for (uint32_t i = 0; i < attributes; ++i) {
        uint32_t hash = r.u32();
        r.cstring(); // attribute name
        KVValue v = readTyped();
        (void)hash;
        (void)v;
    }
    return out;
}

} // namespace s2r
