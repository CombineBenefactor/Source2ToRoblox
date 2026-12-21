#include "source2/Resource.h"

#include "core/BinaryReader.h"

#include <format>

namespace s2r {

std::string ResourceBlock::typeName() const {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) s[static_cast<size_t>(i)] = static_cast<char>((type >> (i * 8)) & 0xFF);
    return s;
}

void Resource::load(std::vector<uint8_t> bytes) {
    bytes_ = std::move(bytes);
    blocks_.clear();
    refs_.clear();
    data_.reset();

    BinaryReader r(bytes_);
    uint32_t fileSize = r.u32();
    (void)fileSize;
    uint16_t headerVersion = r.u16();
    if (headerVersion != kHeaderVersion) throw ParseError(std::format("not a Source 2 resource (header version {})", headerVersion));
    version_ = r.u16();
    size_t blockOffsetField = r.position();
    uint32_t blockOffset = r.u32();
    uint32_t blockCount = r.u32();
    r.seek(blockOffsetField + blockOffset);
    for (uint32_t i = 0; i < blockCount; ++i) {
        ResourceBlock b;
        b.type = r.u32();
        size_t pos = r.position();
        b.offset = pos + r.u32();
        b.size = r.u32();
        if (b.offset + b.size > bytes_.size()) b.size = b.offset < bytes_.size() ? bytes_.size() - b.offset : 0;
        blocks_.push_back(b);
    }

    if (auto* rerl = findBlock(fourcc("RERL"))) {
        BinaryReader br(bytes_);
        br.seek(rerl->offset);
        size_t fieldPos = br.position();
        uint32_t offset = br.u32();
        uint32_t count = br.u32();
        if (count) {
            br.seek(fieldPos + offset);
            for (uint32_t i = 0; i < count; ++i) {
                ExternalReference ref;
                ref.id = br.u64();
                size_t strField = br.position();
                ref.name = br.offsetString();
                br.seek(strField + 8);
                refs_.push_back(std::move(ref));
            }
        }
    }
}

const ResourceBlock* Resource::findBlock(uint32_t type) const {
    for (auto& b : blocks_)
        if (b.type == type) return &b;
    return nullptr;
}

std::span<const uint8_t> Resource::blockData(const ResourceBlock& b) const {
    return std::span<const uint8_t>(bytes_).subspan(b.offset, b.size);
}

std::string Resource::externalRef(uint64_t id) const {
    for (auto& r : refs_)
        if (r.id == id) return r.name;
    return {};
}

bool Resource::dataIsKV3() const {
    auto* b = findBlock(fourcc("DATA"));
    return b && isBinaryKV3(blockData(*b));
}

const KVValue& Resource::data() const {
    if (!data_) {
        data_ = std::make_unique<KVValue>();
        if (auto* b = findBlock(fourcc("DATA"))) {
            auto span = blockData(*b);
            if (isBinaryKV3(span)) *data_ = parseBinaryKV3(span);
        }
    }
    return *data_;
}

KVValue Resource::parseBlockKV3(const ResourceBlock& block) const { return parseBinaryKV3(blockData(block)); }

} // namespace s2r
