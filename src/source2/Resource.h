#pragma once
#include "source2/KeyValues.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace s2r {

constexpr uint32_t fourcc(const char (&s)[5]) {
    return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) | (static_cast<uint32_t>(s[2]) << 16) |
           (static_cast<uint32_t>(s[3]) << 24);
}

struct ResourceBlock {
    uint32_t type = 0;
    size_t offset = 0;
    size_t size = 0;
    std::string typeName() const;
};

struct ExternalReference {
    uint64_t id = 0;
    std::string name;
};

// A compiled Source 2 resource file ("*_c"): header, block table, external references, DATA block.
class Resource {
public:
    static constexpr uint16_t kHeaderVersion = 12;

    Resource() = default;
    explicit Resource(std::vector<uint8_t> bytes) { load(std::move(bytes)); }
    void load(std::vector<uint8_t> bytes);

    uint16_t version() const { return version_; }
    const std::vector<uint8_t>& bytes() const { return bytes_; }
    const std::vector<ResourceBlock>& blocks() const { return blocks_; }
    const ResourceBlock* findBlock(uint32_t type) const;
    const ResourceBlock* blockAt(size_t index) const { return index < blocks_.size() ? &blocks_[index] : nullptr; }
    std::span<const uint8_t> blockData(const ResourceBlock& b) const;

    const std::vector<ExternalReference>& externalRefs() const { return refs_; }
    std::string externalRef(uint64_t id) const;

    // DATA block parsed as KV3 (cached). Returns null value when DATA is not KV3.
    const KVValue& data() const;
    bool dataIsKV3() const;
    KVValue parseBlockKV3(const ResourceBlock& block) const;

private:
    std::vector<uint8_t> bytes_;
    uint16_t version_ = 0;
    std::vector<ResourceBlock> blocks_;
    std::vector<ExternalReference> refs_;
    mutable std::unique_ptr<KVValue> data_;
};

} // namespace s2r
