#pragma once
#include "core/Math.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace s2r {

enum class KVFlag : uint8_t { None = 0, Resource = 1, ResourceName = 2, Panorama = 3, SoundEvent = 4, SubClass = 5, EntityName = 6 };

class KVValue;
using KVArray = std::vector<KVValue>;
using KVMember = std::pair<std::string, KVValue>;
using KVObject = std::vector<KVMember>;
using KVBytes = std::vector<uint8_t>;
// Packed numeric typed array (int16/uint16/int32/uint32/float/int64/uint64/double lanes).
struct KVNumbers {
    std::vector<double> values;
    bool integral = false;
};

// A dynamically typed KeyValues (KV1 or KV3) value.
class KVValue {
public:
    enum class Type { Null, Bool, Int, UInt, Double, String, Blob, Numbers, Array, Object };

    KVValue() = default;
    KVValue(bool v) : v_(v) {}
    KVValue(int32_t v) : v_(static_cast<int64_t>(v)) {}
    KVValue(int64_t v) : v_(v) {}
    KVValue(uint32_t v) : v_(static_cast<uint64_t>(v)) {}
    KVValue(uint64_t v) : v_(v) {}
    KVValue(double v) : v_(v) {}
    KVValue(float v) : v_(static_cast<double>(v)) {}
    KVValue(std::string v) : v_(std::move(v)) {}
    KVValue(const char* v) : v_(std::string(v)) {}
    KVValue(KVBytes v) : v_(std::move(v)) {}
    KVValue(KVNumbers v) : v_(std::move(v)) {}
    KVValue(KVArray v) : v_(std::move(v)) {}
    KVValue(KVObject v) : v_(std::move(v)) {}

    static KVValue makeObject() { return KVValue(KVObject{}); }
    static KVValue makeArray() { return KVValue(KVArray{}); }

    Type type() const { return static_cast<Type>(v_.index()); }
    bool isNull() const { return type() == Type::Null; }
    bool isObject() const { return type() == Type::Object; }
    bool isArray() const { return type() == Type::Array || type() == Type::Numbers || type() == Type::Blob; }
    bool isString() const { return type() == Type::String; }
    bool isNumber() const {
        auto t = type();
        return t == Type::Int || t == Type::UInt || t == Type::Double || t == Type::Bool;
    }

    KVFlag flag = KVFlag::None;

    // ---- scalar conversions (lenient) ----
    int64_t asInt(int64_t def = 0) const;
    uint64_t asUInt(uint64_t def = 0) const;
    double asDouble(double def = 0) const;
    float asFloat(float def = 0) const { return static_cast<float>(asDouble(def)); }
    bool asBool(bool def = false) const;
    std::string asString(std::string_view def = {}) const;
    const std::string& str() const;

    // ---- object access ----
    const KVValue* find(std::string_view key) const;
    KVValue* find(std::string_view key);
    const KVValue& operator[](std::string_view key) const;
    bool contains(std::string_view key) const { return find(key) != nullptr; }
    const KVObject& members() const;
    KVObject& members();
    void set(std::string key, KVValue value);
    void add(std::string key, KVValue value); // allows duplicate keys (KV1)

    std::string getString(std::string_view key, std::string_view def = {}) const;
    int64_t getInt(std::string_view key, int64_t def = 0) const;
    double getDouble(std::string_view key, double def = 0) const;
    float getFloat(std::string_view key, float def = 0) const { return static_cast<float>(getDouble(key, def)); }
    bool getBool(std::string_view key, bool def = false) const;

    // ---- array access (works for Array, Numbers and Blob) ----
    size_t size() const;
    KVValue at(size_t i) const; // returns a copy for packed arrays
    const KVValue& item(size_t i) const; // only valid for Type::Array
    const KVArray& items() const;
    KVArray& items();
    void push(KVValue v);
    std::vector<double> toNumbers() const;
    std::vector<std::string> toStrings() const;
    KVBytes toBytes() const;   // Blob, packed numbers or array of ints
    const KVBytes* blob() const;
    Vec3 toVec3(Vec3 def = {}) const;
    Vec4 toVec4(Vec4 def = {}) const;

    // Debug text in a KV3-like syntax.
    std::string toText(int indent = 0, size_t maxItems = 256) const;

private:
    std::variant<std::monostate, bool, int64_t, uint64_t, double, std::string, KVBytes, KVNumbers, KVArray, KVObject> v_;
};

// Parses binary KV3 (VKV3 legacy and KV3 versions 1-5). `data` is the full block contents.
KVValue parseBinaryKV3(std::span<const uint8_t> data);
bool isBinaryKV3(std::span<const uint8_t> data);

// Parses KeyValues1 text ("key" "value" / "key" { ... }). Duplicate keys are preserved.
KVValue parseKV1Text(std::string_view text);

// Parses Valve's legacy binary entity keyvalues (EntityKeyValues blob, version 1).
// Keys are returned as their murmur hash in hex unless a name is resolvable.
std::vector<std::pair<uint32_t, KVValue>> parseLegacyEntityKeyValues(std::span<const uint8_t> data);

uint32_t murmurHash2LowerCase(std::string_view key, uint32_t seed = 0x31415926);

} // namespace s2r
