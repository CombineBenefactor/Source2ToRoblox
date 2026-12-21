#include "source2/Vpk.h"

#include "core/BinaryReader.h"

#include <Windows.h>

#include <format>
#include <stdexcept>

namespace s2r {

namespace {
constexpr uint32_t kVpkSignature = 0x55AA1234;
constexpr uint16_t kDirArchive = 0x7FFF;

HANDLE openRead(const fs::path& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    return h;
}
} // namespace

VpkArchive::VpkArchive(const fs::path& path) : path_(path) {
    // Read the header and directory tree. The tree is at the start of the file; read it in one go.
    HANDLE h = openRead(path);
    if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open VPK " + pathToUtf8(path));
    handles_[kDirArchive] = h;

    uint8_t header[28] = {};
    readAt(h, 0, header, 12);
    BinaryReader hr(header, 12);
    uint32_t sig = hr.u32();
    if (sig != kVpkSignature) throw std::runtime_error("not a VPK file: " + pathToUtf8(path));
    version_ = hr.u32();
    uint32_t treeSize = hr.u32();
    uint64_t headerSize = 12;
    if (version_ == 2) headerSize = 28;
    else if (version_ != 1) throw std::runtime_error(std::format("unsupported VPK version {}", version_));

    std::vector<uint8_t> tree(treeSize);
    readAt(h, headerSize, tree.data(), treeSize);
    dataBase_ = headerSize + treeSize;
    isDirFile_ = iendsWith(pathToUtf8(path.filename()), "_dir.vpk");

    BinaryReader r(tree);
    while (true) {
        std::string ext = r.cstring();
        if (ext.empty()) break;
        while (true) {
            std::string dir = r.cstring();
            if (dir.empty()) break;
            while (true) {
                std::string name = r.cstring();
                if (name.empty()) break;
                Entry e;
                e.crc = r.u32();
                e.preloadLength = r.u16();
                e.archiveIndex = r.u16();
                e.offset = r.u32();
                e.length = r.u32();
                uint16_t terminator = r.u16();
                if (terminator != 0xFFFF) throw std::runtime_error("corrupt VPK directory entry");
                if (e.preloadLength) {
                    e.preloadOffset = static_cast<uint32_t>(preload_.size());
                    auto pre = r.bytes(e.preloadLength);
                    preload_.insert(preload_.end(), pre.begin(), pre.end());
                }
                std::string full;
                if (dir != " ") full = dir + "/";
                full += name;
                if (ext != " ") full += "." + ext;
                entries_.emplace(normalizeResourcePath(full), e);
            }
        }
    }
}

VpkArchive::~VpkArchive() {
    for (auto& [idx, h] : handles_)
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(static_cast<HANDLE>(h));
}

const VpkArchive::Entry* VpkArchive::find(const std::string& normalizedPath) const {
    auto it = entries_.find(normalizedPath);
    return it == entries_.end() ? nullptr : &it->second;
}

void* VpkArchive::archiveHandle(uint16_t index) const {
    std::lock_guard lock(handleMutex_);
    auto it = handles_.find(index);
    if (it != handles_.end()) return it->second;
    std::wstring base = path_.wstring();
    // pak01_dir.vpk -> pak01_000.vpk
    auto pos = base.rfind(L"_dir.vpk");
    if (pos == std::wstring::npos) throw std::runtime_error("VPK entry references an archive but file is not a _dir.vpk");
    std::wstring archive = base.substr(0, pos) + std::format(L"_{:03}.vpk", index);
    HANDLE h = openRead(archive);
    if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open VPK archive " + narrow(archive));
    handles_[index] = h;
    return h;
}

void VpkArchive::readAt(void* handle, uint64_t offset, uint8_t* out, size_t size) const {
    size_t done = 0;
    while (done < size) {
        OVERLAPPED ov{};
        uint64_t off = offset + done;
        ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - done, 64u << 20));
        DWORD read = 0;
        if (!ReadFile(static_cast<HANDLE>(handle), out + done, chunk, &read, &ov) || read == 0)
            throw std::runtime_error("VPK read failed in " + pathToUtf8(path_));
        done += read;
    }
}

std::vector<uint8_t> VpkArchive::read(const Entry& e) const {
    std::vector<uint8_t> out(e.totalSize());
    if (e.preloadLength) std::memcpy(out.data(), preload_.data() + e.preloadOffset, e.preloadLength);
    if (e.length) {
        if (e.archiveIndex == kDirArchive) {
            readAt(archiveHandle(kDirArchive), dataBase_ + e.offset, out.data() + e.preloadLength, e.length);
        } else {
            readAt(archiveHandle(e.archiveIndex), e.offset, out.data() + e.preloadLength, e.length);
        }
    }
    return out;
}

std::optional<std::vector<uint8_t>> VpkArchive::read(const std::string& normalizedPath) const {
    auto* e = find(normalizedPath);
    if (!e) return std::nullopt;
    return read(*e);
}

} // namespace s2r
