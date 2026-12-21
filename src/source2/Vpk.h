#pragma once
#include "core/Util.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace s2r {

// Reader for Valve Pak files (VPK v1 and v2), both "_dir.vpk" multi-archive sets and single-file paks.
class VpkArchive {
public:
    struct Entry {
        uint32_t crc = 0;
        uint16_t archiveIndex = 0;
        uint32_t offset = 0;
        uint32_t length = 0;
        uint32_t preloadOffset = 0; // into preload_
        uint16_t preloadLength = 0;
        uint64_t totalSize() const { return static_cast<uint64_t>(length) + preloadLength; }
    };

    explicit VpkArchive(const fs::path& path);
    ~VpkArchive();
    VpkArchive(const VpkArchive&) = delete;
    VpkArchive& operator=(const VpkArchive&) = delete;

    const fs::path& path() const { return path_; }
    bool contains(const std::string& normalizedPath) const { return entries_.count(normalizedPath) != 0; }
    const Entry* find(const std::string& normalizedPath) const;
    std::optional<std::vector<uint8_t>> read(const std::string& normalizedPath) const;
    std::vector<uint8_t> read(const Entry& entry) const;
    const std::unordered_map<std::string, Entry>& entries() const { return entries_; }

private:
    void* archiveHandle(uint16_t index) const;
    void readAt(void* handle, uint64_t offset, uint8_t* out, size_t size) const;

    fs::path path_;
    uint32_t version_ = 0;
    uint64_t dataBase_ = 0; // offset of embedded data in the dir file
    bool isDirFile_ = false;
    std::unordered_map<std::string, Entry> entries_;
    std::vector<uint8_t> preload_;
    mutable std::mutex handleMutex_;
    mutable std::unordered_map<uint16_t, void*> handles_;
};

} // namespace s2r
