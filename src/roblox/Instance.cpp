#include "roblox/Instance.h"

#include <algorithm>
#include <cstring>

namespace s2r::rbx {

Instance::Instance(std::string className, std::string name) : className_(std::move(className)) {
    set("Name", name.empty() ? className_ : std::move(name));
}

const std::string& Instance::name() const {
    static const std::string empty;
    auto* v = get("Name");
    if (v && std::holds_alternative<std::string>(*v)) return std::get<std::string>(*v);
    return empty;
}

Instance* Instance::add(std::unique_ptr<Instance> child) {
    child->parent_ = this;
    children_.push_back(std::move(child));
    return children_.back().get();
}

Instance* Instance::add(std::string className, std::string name) {
    return add(std::make_unique<Instance>(std::move(className), std::move(name)));
}

Instance* Instance::findChild(std::string_view name) const {
    for (auto& c : children_)
        if (c->name() == name) return c.get();
    return nullptr;
}

std::unique_ptr<Instance> Instance::remove(Instance* child) {
    for (auto it = children_.begin(); it != children_.end(); ++it)
        if (it->get() == child) {
            auto out = std::move(*it);
            children_.erase(it);
            out->parent_ = nullptr;
            return out;
        }
    return nullptr;
}

void Instance::set(std::string prop, Value v) { props_[std::move(prop)] = std::move(v); }

const Value* Instance::get(std::string_view prop) const {
    auto it = props_.find(prop);
    return it != props_.end() ? &it->second : nullptr;
}

void Instance::setAttribute(std::string name, AttributeValue v) { attrs_[std::move(name)] = std::move(v); }

void Instance::addTag(std::string tag) {
    if (std::find(tags_.begin(), tags_.end(), tag) == tags_.end()) tags_.push_back(std::move(tag));
}

namespace {
void putU32(std::vector<uint8_t>& o, uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void putF32(std::vector<uint8_t>& o, float f) { uint32_t u; std::memcpy(&u, &f, 4); putU32(o, u); }
void putStr(std::vector<uint8_t>& o, const std::string& s) {
    putU32(o, static_cast<uint32_t>(s.size()));
    o.insert(o.end(), s.begin(), s.end());
}
} // namespace

std::vector<uint8_t> Instance::serializeAttributes() const {
    std::vector<uint8_t> o;
    if (attrs_.empty()) return o;
    putU32(o, static_cast<uint32_t>(attrs_.size()));
    for (auto& [name, v] : attrs_) {
        putStr(o, name);
        std::visit(
            [&](auto&& x) {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T, std::string>) { o.push_back(0x02); putStr(o, x); }
                else if constexpr (std::is_same_v<T, bool>) { o.push_back(0x03); o.push_back(x ? 1 : 0); }
                else if constexpr (std::is_same_v<T, double>) {
                    o.push_back(0x06);
                    uint64_t u;
                    std::memcpy(&u, &x, 8);
                    for (int i = 0; i < 8; ++i) o.push_back(static_cast<uint8_t>(u >> (8 * i)));
                } else if constexpr (std::is_same_v<T, Vector3f>) { o.push_back(0x11); putF32(o, x.x); putF32(o, x.y); putF32(o, x.z); }
                else if constexpr (std::is_same_v<T, Color3>) { o.push_back(0x0F); putF32(o, x.r); putF32(o, x.g); putF32(o, x.b); }
            },
            v);
    }
    return o;
}

std::vector<uint8_t> Instance::serializeTags() const {
    std::vector<uint8_t> o;
    for (size_t i = 0; i < tags_.size(); ++i) {
        if (i) o.push_back(0);
        o.insert(o.end(), tags_[i].begin(), tags_[i].end());
    }
    return o;
}

size_t Instance::descendantCount() const {
    size_t n = children_.size();
    for (auto& c : children_) n += c->descendantCount();
    return n;
}

CFrameF toCFrame(const CFrame& cf) {
    CFrameF o;
    o.p = toV3(cf.p);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) o.r[r * 3 + c] = static_cast<float>(cf.r.m[r][c]);
    return o;
}

Color3 toColor3(double r, double g, double b) {
    return {static_cast<float>(clamp01(r)), static_cast<float>(clamp01(g)), static_cast<float>(clamp01(b))};
}

Color3u8 toColor3u8(double r, double g, double b) {
    auto c = [](double v) { return static_cast<uint8_t>(std::clamp(v * 255.0 + 0.5, 0.0, 255.0)); };
    return {c(r), c(g), c(b)};
}

const char* materialName(uint32_t m) {
    using namespace enums;
    switch (m) {
    case Plastic: return "Plastic"; case SmoothPlastic: return "SmoothPlastic"; case Neon: return "Neon";
    case Wood: return "Wood"; case WoodPlanks: return "WoodPlanks"; case Marble: return "Marble"; case Basalt: return "Basalt";
    case Slate: return "Slate"; case CrackedLava: return "CrackedLava"; case Concrete: return "Concrete";
    case Limestone: return "Limestone"; case Granite: return "Granite"; case Pavement: return "Pavement";
    case Brick: return "Brick"; case Pebble: return "Pebble"; case Cobblestone: return "Cobblestone"; case Rock: return "Rock";
    case Sandstone: return "Sandstone"; case CorrodedMetal: return "CorrodedMetal"; case DiamondPlate: return "DiamondPlate";
    case Foil: return "Foil"; case Metal: return "Metal"; case Grass: return "Grass"; case LeafyGrass: return "LeafyGrass";
    case Sand: return "Sand"; case Fabric: return "Fabric"; case Snow: return "Snow"; case Mud: return "Mud";
    case Ground: return "Ground"; case Asphalt: return "Asphalt"; case Salt: return "Salt"; case Ice: return "Ice";
    case Glacier: return "Glacier"; case Glass: return "Glass"; case ForceField: return "ForceField";
    default: return "Plastic";
    }
}

} // namespace s2r::rbx
