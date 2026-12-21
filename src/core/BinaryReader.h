#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace s2r {

class ParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Bounds-checked little-endian reader over an in-memory buffer.
class BinaryReader {
public:
    BinaryReader() = default;
    explicit BinaryReader(std::span<const uint8_t> data) : data_(data) {}
    BinaryReader(const uint8_t* data, size_t size) : data_(data, size) {}

    size_t position() const { return pos_; }
    size_t size() const { return data_.size(); }
    size_t remaining() const { return pos_ <= data_.size() ? data_.size() - pos_ : 0; }
    bool eof() const { return pos_ >= data_.size(); }
    std::span<const uint8_t> data() const { return data_; }

    void seek(size_t pos) {
        if (pos > data_.size()) throw ParseError("seek past end of buffer");
        pos_ = pos;
    }
    void skip(size_t n) { seek(pos_ + n); }

    template <typename T>
    T read() {
        static_assert(std::is_trivially_copyable_v<T>);
        require(sizeof(T));
        T value;
        std::memcpy(&value, data_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return value;
    }

    template <typename T>
    T peek() const {
        if (pos_ + sizeof(T) > data_.size()) throw ParseError("peek past end of buffer");
        T value;
        std::memcpy(&value, data_.data() + pos_, sizeof(T));
        return value;
    }

    uint8_t u8() { return read<uint8_t>(); }
    int8_t i8() { return read<int8_t>(); }
    uint16_t u16() { return read<uint16_t>(); }
    int16_t i16() { return read<int16_t>(); }
    uint32_t u32() { return read<uint32_t>(); }
    int32_t i32() { return read<int32_t>(); }
    uint64_t u64() { return read<uint64_t>(); }
    int64_t i64() { return read<int64_t>(); }
    float f32() { return read<float>(); }
    double f64() { return read<double>(); }

    std::span<const uint8_t> bytes(size_t n) {
        require(n);
        auto s = data_.subspan(pos_, n);
        pos_ += n;
        return s;
    }

    std::vector<uint8_t> bytesCopy(size_t n) {
        auto s = bytes(n);
        return {s.begin(), s.end()};
    }

    std::string cstring() {
        size_t start = pos_;
        while (pos_ < data_.size() && data_[pos_] != 0) ++pos_;
        if (pos_ >= data_.size()) throw ParseError("unterminated string");
        std::string s(reinterpret_cast<const char*>(data_.data() + start), pos_ - start);
        ++pos_;
        return s;
    }

    // Reads a fixed-width, null-padded string.
    std::string fixedString(size_t width) {
        auto s = bytes(width);
        size_t len = 0;
        while (len < width && s[len] != 0) ++len;
        return std::string(reinterpret_cast<const char*>(s.data()), len);
    }

    // Reads a uint32 offset relative to the field position and returns the string it points to.
    std::string offsetString() {
        size_t fieldPos = pos_;
        uint32_t offset = u32();
        if (offset == 0) return {};
        size_t saved = pos_;
        seek(fieldPos + offset);
        std::string s = cstring();
        seek(saved);
        return s;
    }

private:
    void require(size_t n) const {
        if (pos_ + n > data_.size() || pos_ + n < pos_) throw ParseError("read past end of buffer");
    }

    std::span<const uint8_t> data_;
    size_t pos_ = 0;
};

} // namespace s2r
