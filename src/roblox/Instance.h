#pragma once
#include "core/Math.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace s2r::rbx {

struct Color3 {
    float r = 1, g = 1, b = 1;
};
struct Color3u8 {
    uint8_t r = 255, g = 255, b = 255;
};
struct Vector3f {
    float x = 0, y = 0, z = 0;
};
struct CFrameF {
    Vector3f p;
    float r[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // row-major
};
struct EnumValue {
    uint32_t value = 0;
};
struct ContentId {
    std::string url;
};
// The newer Content property type (e.g. Texture.EmissiveMaskContent); only URIs (or none) are written.
struct ContentUri {
    std::string uri;
};
struct ProtectedString {
    std::string text;
};
struct BinaryString {
    std::vector<uint8_t> bytes;
};
struct NumberRange {
    float min = 0, max = 0;
};
struct NumberSequence {
    struct Key { float time, value, envelope; };
    std::vector<Key> keys;
};
struct ColorSequence {
    struct Key { float time; Color3 color; };
    std::vector<Key> keys;
};

class Instance;
struct Ref {
    Instance* target = nullptr;
};

using Value = std::variant<std::string, bool, int32_t, float, double, int64_t, Color3, Color3u8, Vector3f, CFrameF, EnumValue,
                           ContentId, ProtectedString, BinaryString, NumberRange, NumberSequence, ColorSequence, Ref, ContentUri>;

// Attribute values supported by AttributesSerialize.
using AttributeValue = std::variant<std::string, bool, double, Vector3f, Color3>;

class Instance {
public:
    explicit Instance(std::string className, std::string name = {});
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    const std::string& className() const { return className_; }
    const std::string& name() const;
    bool isService() const { return service_; }
    void setService(bool s) { service_ = s; }

    Instance* parent() const { return parent_; }
    const std::vector<std::unique_ptr<Instance>>& children() const { return children_; }
    Instance* add(std::unique_ptr<Instance> child);
    Instance* add(std::string className, std::string name = {});
    Instance* findChild(std::string_view name) const;
    std::unique_ptr<Instance> remove(Instance* child);

    void set(std::string prop, Value v);
    const Value* get(std::string_view prop) const;
    const std::map<std::string, Value, std::less<>>& properties() const { return props_; }

    void setAttribute(std::string name, AttributeValue v);
    const std::map<std::string, AttributeValue>& attributes() const { return attrs_; }
    void addTag(std::string tag);
    const std::vector<std::string>& tags() const { return tags_; }

    // Serialized forms of attributes/tags (AttributesSerialize / Tags binary strings).
    std::vector<uint8_t> serializeAttributes() const;
    std::vector<uint8_t> serializeTags() const;

    size_t descendantCount() const;

private:
    std::string className_;
    bool service_ = false;
    Instance* parent_ = nullptr;
    std::vector<std::unique_ptr<Instance>> children_;
    std::map<std::string, Value, std::less<>> props_;
    std::map<std::string, AttributeValue> attrs_;
    std::vector<std::string> tags_;
};

// Converts double-precision math types to Roblox property values.
inline Vector3f toV3(const Vec3& v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
CFrameF toCFrame(const CFrame& cf);
Color3 toColor3(double r, double g, double b);
Color3u8 toColor3u8(double r, double g, double b);

// Enum values used by the converter.
namespace enums {
enum Material : uint32_t {
    Plastic = 256, SmoothPlastic = 272, Neon = 288, Wood = 512, WoodPlanks = 528, Marble = 784, Basalt = 788, Slate = 800,
    CrackedLava = 804, Concrete = 816, Limestone = 820, Granite = 832, Pavement = 836, Brick = 848, Pebble = 864,
    Cobblestone = 880, Rock = 896, Sandstone = 912, CorrodedMetal = 1040, DiamondPlate = 1056, Foil = 1072, Metal = 1088,
    Grass = 1280, LeafyGrass = 1284, Sand = 1296, Fabric = 1312, Snow = 1328, Mud = 1344, Ground = 1360, Asphalt = 1376,
    Salt = 1392, Ice = 1536, Glacier = 1552, Glass = 1568, ForceField = 1584,
};
enum PartType : uint32_t { Ball = 0, Block = 1, Cylinder = 2 };
enum NormalId : uint32_t { Right = 0, Top = 1, Back = 2, Left = 3, Bottom = 4, Front = 5 };
enum SurfaceType : uint32_t { Smooth = 0 };
enum CollisionFidelity : uint32_t { CF_Default = 0, CF_Hull = 1, CF_Box = 2, CF_Precise = 3 };
enum RenderFidelity : uint32_t { RF_Automatic = 0, RF_Precise = 1, RF_Performance = 2 };
enum Technology : uint32_t { Tech_Legacy = 0, Tech_Voxel = 1, Tech_Compatibility = 2, Tech_ShadowMap = 3, Tech_Future = 4 };
enum RollOffMode : uint32_t { RollOff_Inverse = 0, RollOff_Linear = 1, RollOff_LinearSquare = 2, RollOff_InverseTapered = 3 };
enum RunContext : uint32_t { RunContext_Legacy = 0, RunContext_Server = 1, RunContext_Client = 2 };
enum MaterialPattern : uint32_t { Pattern_Regular = 0, Pattern_Organic = 1 };
enum AlphaMode : uint32_t { Alpha_Overlay = 0, Alpha_Transparency = 1, Alpha_TintMask = 2 };
} // namespace enums

const char* materialName(uint32_t material);

} // namespace s2r::rbx
