#include "source2/Texture.h"

#include "core/BinaryReader.h"
#include "core/Log.h"

#include <lz4.h>
#include <zstd.h>

#define BCDEC_IMPLEMENTATION
#include <bcdec.h>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace s2r {

// ============================================================================
// Image
// ============================================================================

Image Image::resized(int nw, int nh) const {
    Image out;
    out.width = std::max(1, nw);
    out.height = std::max(1, nh);
    out.rgba.resize(static_cast<size_t>(out.width) * out.height * 4);
    if (empty()) return out;
    double sx = static_cast<double>(width) / out.width;
    double sy = static_cast<double>(height) / out.height;
    for (int y = 0; y < out.height; ++y) {
        double y0 = y * sy, y1 = (y + 1) * sy;
        for (int x = 0; x < out.width; ++x) {
            double x0 = x * sx, x1 = (x + 1) * sx;
            double acc[4] = {0, 0, 0, 0};
            double wsum = 0;
            // Area average over the source footprint (good for downscaling).
            int iy0 = static_cast<int>(std::floor(y0)), iy1 = std::min(height, static_cast<int>(std::ceil(y1)));
            int ix0 = static_cast<int>(std::floor(x0)), ix1 = std::min(width, static_cast<int>(std::ceil(x1)));
            if (iy1 <= iy0) iy1 = std::min(height, iy0 + 1);
            if (ix1 <= ix0) ix1 = std::min(width, ix0 + 1);
            for (int yy = iy0; yy < iy1; ++yy) {
                double wy = std::min<double>(yy + 1, y1) - std::max<double>(yy, y0);
                if (wy <= 0) wy = 1e-3;
                for (int xx = ix0; xx < ix1; ++xx) {
                    double wx = std::min<double>(xx + 1, x1) - std::max<double>(xx, x0);
                    if (wx <= 0) wx = 1e-3;
                    double w = wx * wy;
                    const uint8_t* p = &rgba[(static_cast<size_t>(yy) * width + xx) * 4];
                    for (int c = 0; c < 4; ++c) acc[c] += p[c] * w;
                    wsum += w;
                }
            }
            uint8_t* o = &out.rgba[(static_cast<size_t>(y) * out.width + x) * 4];
            for (int c = 0; c < 4; ++c) o[c] = static_cast<uint8_t>(std::clamp(acc[c] / wsum + 0.5, 0.0, 255.0));
        }
    }
    return out;
}

Image Image::downscaledToFit(int maxDim) const {
    if (maxDim <= 0 || (width <= maxDim && height <= maxDim)) return *this;
    double s = static_cast<double>(maxDim) / std::max(width, height);
    return resized(std::max(1, static_cast<int>(std::lround(width * s))), std::max(1, static_cast<int>(std::lround(height * s))));
}

Image Image::rotated90(int turns) const {
    turns = ((turns % 4) + 4) % 4;
    if (turns == 0) return *this;
    Image out;
    bool swap = turns % 2 == 1;
    out.width = swap ? height : width;
    out.height = swap ? width : height;
    out.rgba.resize(rgba.size());
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            int nx, ny;
            switch (turns) {
            case 1: nx = height - 1 - y; ny = x; break;
            case 2: nx = width - 1 - x; ny = height - 1 - y; break;
            default: nx = y; ny = width - 1 - x; break;
            }
            std::memcpy(&out.rgba[(static_cast<size_t>(ny) * out.width + nx) * 4], &rgba[(static_cast<size_t>(y) * width + x) * 4], 4);
        }
    return out;
}

Image Image::flippedHorizontal() const {
    Image out = *this;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            std::memcpy(&out.rgba[(static_cast<size_t>(y) * width + (width - 1 - x)) * 4], &rgba[(static_cast<size_t>(y) * width + x) * 4], 4);
    return out;
}

Image Image::flippedVertical() const {
    Image out = *this;
    size_t row = static_cast<size_t>(width) * 4;
    for (int y = 0; y < height; ++y) std::memcpy(&out.rgba[(height - 1 - y) * row], &rgba[y * row], row);
    return out;
}

bool Image::hasTransparency(uint8_t threshold) const {
    for (size_t i = 3; i < rgba.size(); i += 4)
        if (rgba[i] < threshold) return true;
    return false;
}

void Image::averageColor(double& r, double& g, double& b) const {
    double ar = 0, ag = 0, ab = 0, w = 0;
    size_t step = std::max<size_t>(1, rgba.size() / 4 / 65536) * 4;
    for (size_t i = 0; i + 3 < rgba.size(); i += step) {
        double a = rgba[i + 3] / 255.0;
        ar += rgba[i] * a;
        ag += rgba[i + 1] * a;
        ab += rgba[i + 2] * a;
        w += a;
    }
    if (w <= 0) {
        r = g = b = 1;
        return;
    }
    r = ar / w / 255.0;
    g = ag / w / 255.0;
    b = ab / w / 255.0;
}

std::vector<uint8_t> Image::encodePng(int channels) const {
    std::vector<uint8_t> out;
    if (empty()) return out;
    if (channels <= 0) channels = hasTransparency(255) ? 4 : 3; // auto: drop alpha when fully opaque
    channels = std::clamp(channels, 1, 4);
    std::vector<uint8_t> packed;
    const uint8_t* src = rgba.data();
    if (channels != 4) {
        size_t n = static_cast<size_t>(width) * height;
        packed.resize(n * static_cast<size_t>(channels));
        for (size_t i = 0; i < n; ++i)
            for (int c = 0; c < channels; ++c) packed[i * channels + c] = rgba[i * 4 + (channels == 1 ? 0 : c)];
        src = packed.data();
    }
    stbi_write_png_compression_level = 6;
    stbi_write_png_to_func(
        [](void* ctx, void* data, int size) {
            auto* v = static_cast<std::vector<uint8_t>*>(ctx);
            v->insert(v->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
        },
        &out, width, height, channels, src, width * channels);
    return out;
}

std::optional<Image> decodeImageFile(const std::vector<uint8_t>& bytes) {
    int w = 0, h = 0, n = 0;
    stbi_uc* px = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &n, 4);
    if (!px) return std::nullopt;
    Image img;
    img.width = w;
    img.height = h;
    img.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
    stbi_image_free(px);
    return img;
}

// ============================================================================
// Texture
// ============================================================================

namespace {

float halfToFloat(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    uint32_t f;
    if (exp == 0) {
        if (mant == 0) f = sign << 31;
        else {
            exp = 127 - 15 + 1;
            while ((mant & 0x400) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FF;
            f = (sign << 31) | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f = (sign << 31) | 0x7F800000 | (mant << 13);
    } else {
        f = (sign << 31) | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    float out;
    std::memcpy(&out, &f, 4);
    return out;
}

uint8_t linearToSrgb8(float v) {
    v = std::max(0.0f, v);
    float s = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    return static_cast<uint8_t>(std::clamp(s * 255.0f + 0.5f, 0.0f, 255.0f));
}

// Filmic-ish tone map for HDR content (sky boxes), output in sRGB.
uint8_t toneMap(float v) {
    v = std::max(0.0f, v);
    float mapped = 1.0f - std::exp(-v * 1.2f);
    return linearToSrgb8(mapped);
}

bool containsText(std::span<const uint8_t> data, std::string_view needle) {
    if (needle.empty() || data.size() < needle.size()) return false;
    auto it = std::search(data.begin(), data.end(), needle.begin(), needle.end());
    return it != data.end();
}

} // namespace

Texture::Texture(const Resource& res) : res_(res) {
    auto* data = res.findBlock(fourcc("DATA"));
    if (!data) throw ParseError("texture has no DATA block");
    if (res.version() == 0) throw ParseError("legacy (version 0) textures are not supported");
    BinaryReader r(res.bytes());
    r.seek(data->offset);
    uint16_t version = r.u16();
    if (version != 1) throw ParseError(std::format("unknown vtex version {}", version));
    flags_ = r.u16();
    r.skip(16); // reflectivity
    width_ = r.u16();
    height_ = r.u16();
    depth_ = std::max<int>(1, r.u16());
    format_ = static_cast<Format>(r.u8());
    mips_ = std::max<int>(1, r.u8());
    r.u32(); // picmip0
    size_t extraField = r.position();
    uint32_t extraOffset = r.u32();
    uint32_t extraCount = r.u32();
    if (extraCount > 0) {
        size_t base = extraField + extraOffset;
        for (uint32_t i = 0; i < extraCount; ++i) {
            BinaryReader er(res.bytes());
            er.seek(base + i * 12);
            uint32_t type = er.u32();
            size_t offField = er.position();
            uint32_t off = er.u32();
            uint32_t size = er.u32();
            size_t pos = offField + off;
            (void)size;
            if (type == 4) { // COMPRESSED_MIP_SIZE
                BinaryReader cr(res.bytes());
                cr.seek(pos);
                uint32_t method = cr.u32();
                size_t mipsField = cr.position();
                uint32_t mipsOff = cr.u32();
                uint32_t count = cr.u32();
                mipCompression_ = static_cast<int>(method);
                cr.seek(mipsField + mipsOff);
                compressedMips_.resize(count);
                for (auto& c : compressedMips_) c = cr.i32();
            }
        }
    }
    dataOffset_ = data->offset + data->size;

    // Codec hints from edit info (REDI / RED2) compiler identifiers.
    for (auto& b : res.blocks()) {
        if (b.type != fourcc("REDI") && b.type != fourcc("RED2")) continue;
        auto span = res.blockData(b);
        std::vector<uint8_t> text(span.begin(), span.end());
        if (b.type == fourcc("RED2") && isBinaryKV3(span)) {
            try {
                std::string t = parseBinaryKV3(span).toText(0, 100000);
                text.assign(t.begin(), t.end());
            } catch (...) {
            }
        }
        if (containsText(text, "YCoCg Conversion")) ycocg_ = true;
        if (containsText(text, "HemiOctNormal") || containsText(text, "HemiOctIsoRoughness") || containsText(text, "HemiOctAniso"))
            hemiOct_ = true;
        if (containsText(text, "NormalizeNormals")) normalMap_ = true;
        if (containsText(text, "HemiOctIsoRoughness")) roughnessChannel_ = 2;
        else if (containsText(text, "HemiOctAnisoRoughness")) roughnessChannel_ = 4;
        // Keep printable identifier strings for diagnostics.
        std::string cur;
        for (uint8_t c : text) {
            if (c >= 32 && c < 127) {
                cur += static_cast<char>(c);
            } else {
                if (cur.size() >= 6 && hints_.size() < 4000) hints_ += cur + "\n";
                cur.clear();
            }
        }
        if (cur.size() >= 6 && hints_.size() < 4000) hints_ += cur + "\n";
    }
    if (normalMap_ && format_ == DXT5) dxt5nm_ = true;
}

bool Texture::isHdr() const {
    switch (format_) {
    case BC6H: case R16F: case RG1616F: case RGBA16161616F: case R32F: case RG3232F: case RGB323232F: case RGBA32323232F:
        return true;
    default: return false;
    }
}

int Texture::mipDepth(int mip) const { return (flags_ & VOLUME_TEXTURE) ? std::max(1, depth_ >> mip) : depth_; }

bool Texture::blockCompressed() const {
    switch (format_) {
    case DXT1: case DXT5: case BC6H: case BC7: case ETC2: case ETC2_EAC: case R11_EAC: case RG11_EAC: case ATI1N: case ATI2N:
        return true;
    default: return false;
    }
}

size_t Texture::blockBytes() const {
    switch (format_) {
    case DXT1: case ATI1N: case ETC2: case R11_EAC: return 8;
    case DXT5: case BC6H: case BC7: case ATI2N: case ETC2_EAC: case RG11_EAC: return 16;
    case RGBA8888: case BGRA8888: case RG1616: case R32F: case RG1616F: case R32_UINT: return 4;
    case R16: case R16F: case IA88: return 2;
    case RGBA16161616: case RGBA16161616F: case RG3232F: return 8;
    case RGB323232F: return 12;
    case RGBA32323232F: return 16;
    default: return 1;
    }
}

size_t Texture::mipSize(int mip) const {
    int w = mipWidth(mip), h = mipHeight(mip), d = mipDepth(mip);
    if (flags_ & CUBE_TEXTURE) d *= 6;
    if (blockCompressed()) {
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        return static_cast<size_t>(bw) * bh * d * blockBytes();
    }
    return static_cast<size_t>(w) * h * d * blockBytes();
}

std::vector<uint8_t> Texture::readMip(int mip) const {
    size_t offset = dataOffset_;
    for (int j = mips_ - 1; j > mip; --j) {
        size_t size = mipSize(j);
        if (!compressedMips_.empty() && j < static_cast<int>(compressedMips_.size()))
            size = std::min<size_t>(size, static_cast<size_t>(compressedMips_[static_cast<size_t>(j)]));
        offset += size;
    }
    size_t size = mipSize(mip);
    const auto& bytes = res_.bytes();
    std::vector<uint8_t> out(size);
    size_t stored = size;
    if (!compressedMips_.empty() && mip < static_cast<int>(compressedMips_.size()))
        stored = std::min<size_t>(size, static_cast<size_t>(compressedMips_[static_cast<size_t>(mip)]));
    if (offset + stored > bytes.size()) throw ParseError("texture data truncated");
    if (stored == size || mipCompression_ == 0) {
        std::memcpy(out.data(), bytes.data() + offset, size);
    } else if (mipCompression_ == 1) {
        int r = LZ4_decompress_safe(reinterpret_cast<const char*>(bytes.data() + offset), reinterpret_cast<char*>(out.data()),
                                    static_cast<int>(stored), static_cast<int>(size));
        if (r != static_cast<int>(size)) throw ParseError("texture mip LZ4 decompression failed");
    } else {
        size_t r = ZSTD_decompress(out.data(), size, bytes.data() + offset, stored);
        if (ZSTD_isError(r) || r != size) throw ParseError("texture mip ZSTD decompression failed");
    }
    return out;
}

Image Texture::decodeSurface(const uint8_t* data, size_t size, int w, int h, bool raw) const {
    Image img;
    img.width = w;
    img.height = h;
    img.rgba.assign(static_cast<size_t>(w) * h * 4, 255);
    auto px = [&](int x, int y) { return &img.rgba[(static_cast<size_t>(y) * w + x) * 4]; };

    if (blockCompressed()) {
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        size_t bb = blockBytes();
        if (static_cast<size_t>(bw) * bh * bb > size) throw ParseError("texture surface too small");
        uint8_t block[4 * 4 * 4];
        float fblock[4 * 4 * 3];
        for (int by = 0; by < bh; ++by)
            for (int bx = 0; bx < bw; ++bx) {
                const uint8_t* src = data + (static_cast<size_t>(by) * bw + bx) * bb;
                bool hdr = false;
                switch (format_) {
                case DXT1: bcdec_bc1(src, block, 16); break;
                case DXT5: bcdec_bc3(src, block, 16); break;
                case BC7: bcdec_bc7(src, block, 16); break;
                case ATI1N: {
                    uint8_t r1[16];
                    bcdec_bc4(src, r1, 4);
                    for (int i = 0; i < 16; ++i) {
                        block[i * 4] = block[i * 4 + 1] = block[i * 4 + 2] = r1[i];
                        block[i * 4 + 3] = 255;
                    }
                    break;
                }
                case ATI2N: {
                    uint8_t rg[32];
                    bcdec_bc5(src, rg, 8);
                    for (int i = 0; i < 16; ++i) {
                        block[i * 4] = rg[i * 2];
                        block[i * 4 + 1] = rg[i * 2 + 1];
                        block[i * 4 + 2] = 255;
                        block[i * 4 + 3] = 255;
                    }
                    break;
                }
                case BC6H:
                    bcdec_bc6h_float(src, fblock, 12, 0);
                    hdr = true;
                    break;
                default:
                    std::memset(block, 128, sizeof(block));
                    break;
                }
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 4; ++x) {
                        int ix = bx * 4 + x, iy = by * 4 + y;
                        if (ix >= w || iy >= h) continue;
                        uint8_t* o = px(ix, iy);
                        if (hdr) {
                            const float* f = &fblock[(y * 4 + x) * 3];
                            o[0] = toneMap(f[0]);
                            o[1] = toneMap(f[1]);
                            o[2] = toneMap(f[2]);
                            o[3] = 255;
                        } else {
                            std::memcpy(o, &block[(y * 4 + x) * 4], 4);
                        }
                    }
            }
    } else {
        size_t need = static_cast<size_t>(w) * h * blockBytes();
        if (need > size) throw ParseError("texture surface too small");
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                size_t i = static_cast<size_t>(y) * w + x;
                uint8_t* o = px(x, y);
                const uint8_t* s = data + i * blockBytes();
                switch (format_) {
                case RGBA8888: std::memcpy(o, s, 4); break;
                case BGRA8888: o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = s[3]; break;
                case I8: case R8_UNORM: o[0] = o[1] = o[2] = s[0]; break;
                case A8: o[0] = o[1] = o[2] = 255; o[3] = s[0]; break;
                case IA88: o[0] = o[1] = o[2] = s[0]; o[3] = s[1]; break;
                case R16: { uint16_t v; std::memcpy(&v, s, 2); o[0] = o[1] = o[2] = static_cast<uint8_t>(v >> 8); break; }
                case RG1616: { uint16_t v[2]; std::memcpy(v, s, 4); o[0] = v[0] >> 8; o[1] = v[1] >> 8; o[2] = 0; break; }
                case RGBA16161616: { uint16_t v[4]; std::memcpy(v, s, 8); for (int c = 0; c < 4; ++c) o[c] = v[c] >> 8; break; }
                case R16F: { uint16_t v; std::memcpy(&v, s, 2); o[0] = o[1] = o[2] = toneMap(halfToFloat(v)); break; }
                case RG1616F: { uint16_t v[2]; std::memcpy(v, s, 4); o[0] = toneMap(halfToFloat(v[0])); o[1] = toneMap(halfToFloat(v[1])); o[2] = 0; break; }
                case RGBA16161616F: {
                    uint16_t v[4];
                    std::memcpy(v, s, 8);
                    for (int c = 0; c < 3; ++c) o[c] = toneMap(halfToFloat(v[c]));
                    o[3] = static_cast<uint8_t>(std::clamp(halfToFloat(v[3]), 0.0f, 1.0f) * 255.0f);
                    break;
                }
                case R32F: { float v; std::memcpy(&v, s, 4); o[0] = o[1] = o[2] = toneMap(v); break; }
                case RG3232F: { float v[2]; std::memcpy(v, s, 8); o[0] = toneMap(v[0]); o[1] = toneMap(v[1]); o[2] = 0; break; }
                case RGB323232F: { float v[3]; std::memcpy(v, s, 12); for (int c = 0; c < 3; ++c) o[c] = toneMap(v[c]); break; }
                case RGBA32323232F: {
                    float v[4];
                    std::memcpy(v, s, 16);
                    for (int c = 0; c < 3; ++c) o[c] = toneMap(v[c]);
                    o[3] = static_cast<uint8_t>(std::clamp(v[3], 0.0f, 1.0f) * 255.0f);
                    break;
                }
                default: o[0] = o[1] = o[2] = 128; break;
                }
            }
    }

    // Post conversions
    if (raw) return img;
    if (dxt5nm_) {
        for (size_t i = 0; i < img.rgba.size(); i += 4) {
            std::swap(img.rgba[i], img.rgba[i + 3]);
            img.rgba[i + 3] = 255;
        }
    }
    if (ycocg_) {
        for (size_t i = 0; i < img.rgba.size(); i += 4) {
            float co = img.rgba[i] / 255.0f, cg = img.rgba[i + 1] / 255.0f, sc = img.rgba[i + 2] / 255.0f, y = img.rgba[i + 3] / 255.0f;
            float scale = sc * (255.0f / 8.0f) + 1.0f;
            co = (co - 128.0f / 255.0f) / scale;
            cg = (cg - 128.0f / 255.0f) / scale;
            float r = y + co - cg, g = y + cg, b = y - co - cg;
            img.rgba[i] = static_cast<uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
            img.rgba[i + 1] = static_cast<uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
            img.rgba[i + 2] = static_cast<uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
            img.rgba[i + 3] = 255;
        }
    }
    if (hemiOct_) {
        for (size_t i = 0; i < img.rgba.size(); i += 4) {
            float x = (img.rgba[i] + img.rgba[i + 1]) / 255.0f - 1.003922f;
            float y = (static_cast<float>(img.rgba[i]) - img.rgba[i + 1]) / 255.0f;
            float z = 1.0f - std::abs(x) - std::abs(y);
            float len = std::sqrt(x * x + y * y + z * z);
            if (len > 0) { x /= len; y /= len; z /= len; }
            img.rgba[i] = static_cast<uint8_t>(std::clamp(x * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f);
            img.rgba[i + 1] = static_cast<uint8_t>(std::clamp(y * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f);
            img.rgba[i + 2] = static_cast<uint8_t>(std::clamp(z * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f);
            img.rgba[i + 3] = 255;
        }
    } else if (normalMap_ && (format_ == ATI2N || dxt5nm_)) {
        for (size_t i = 0; i < img.rgba.size(); i += 4) {
            float x = img.rgba[i] / 255.0f * 2 - 1, y = img.rgba[i + 1] / 255.0f * 2 - 1;
            float z = std::sqrt(std::max(0.0f, 1 - x * x - y * y));
            img.rgba[i + 2] = static_cast<uint8_t>((z * 0.5f + 0.5f) * 255.0f);
        }
    }
    return img;
}

Image Texture::decode(int face, int maxDim) const { return decodeImpl(face, maxDim, false); }

Image Texture::decodeRaw(int face, int maxDim) const { return decodeImpl(face, maxDim, true); }

Image Texture::decodeImpl(int face, int maxDim, bool raw) const {
    if (format_ == PNG_RGBA8888 || format_ == PNG_DXT5 || format_ == JPEG_RGBA8888 || format_ == JPEG_DXT5) {
        std::vector<uint8_t> raw(res_.bytes().begin() + static_cast<ptrdiff_t>(dataOffset_), res_.bytes().end());
        auto img = decodeImageFile(raw);
        if (!img) throw ParseError("failed to decode embedded image texture");
        return img->downscaledToFit(maxDim);
    }
    if (format_ == WEBP_RGBA8888 || format_ == WEBP_DXT5 || format_ == ETC2 || format_ == ETC2_EAC || format_ == R11_EAC ||
        format_ == RG11_EAC)
        throw ParseError(std::format("texture format {} is not supported", static_cast<int>(format_)));

    int mip = 0;
    if (maxDim > 0)
        while (mip + 1 < mips_ && (mipWidth(mip) > maxDim || mipHeight(mip) > maxDim)) ++mip;
    auto data = readMip(mip);
    int w = mipWidth(mip), h = mipHeight(mip);
    int faces = isCubemap() ? 6 : 1;
    size_t faceSize = data.size() / static_cast<size_t>(faces * mipDepth(mip));
    face = std::clamp(face, 0, faces - 1);
    size_t off = faceSize * static_cast<size_t>(face);
    Image img = decodeSurface(data.data() + off, faceSize, w, h, raw);
    return img.downscaledToFit(maxDim);
}

std::vector<float> Texture::decodeLinear(int face, int maxDim, int& outW, int& outH) const {
    auto srgbToLinear = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    int mip = 0;
    if (maxDim > 0)
        while (mip + 1 < mips_ && (mipWidth(mip) > maxDim || mipHeight(mip) > maxDim)) ++mip;
    int w = mipWidth(mip), h = mipHeight(mip);
    std::vector<float> out(static_cast<size_t>(w) * h * 3, 0.0f);
    outW = w;
    outH = h;
    if (format_ == BC6H || format_ == RGBA16161616F || format_ == RGBA32323232F || format_ == RGB323232F) {
        auto data = readMip(mip);
        int faces = isCubemap() ? 6 : 1;
        size_t faceSize = data.size() / static_cast<size_t>(faces * mipDepth(mip));
        face = std::clamp(face, 0, faces - 1);
        const uint8_t* src = data.data() + faceSize * static_cast<size_t>(face);
        if (format_ == BC6H) {
            int bw = (w + 3) / 4, bh = (h + 3) / 4;
            float block[16 * 3];
            for (int by = 0; by < bh; ++by)
                for (int bx = 0; bx < bw; ++bx) {
                    bcdec_bc6h_float(src + (static_cast<size_t>(by) * bw + bx) * 16, block, 12, 0);
                    for (int y = 0; y < 4; ++y)
                        for (int x = 0; x < 4; ++x) {
                            int ix = bx * 4 + x, iy = by * 4 + y;
                            if (ix >= w || iy >= h) continue;
                            std::memcpy(&out[(static_cast<size_t>(iy) * w + ix) * 3], &block[(y * 4 + x) * 3], 12);
                        }
                }
        } else {
            size_t bb = blockBytes();
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                const uint8_t* p = src + i * bb;
                for (int c = 0; c < 3; ++c) {
                    if (format_ == RGBA16161616F) {
                        uint16_t v;
                        std::memcpy(&v, p + c * 2, 2);
                        out[i * 3 + static_cast<size_t>(c)] = halfToFloat(v);
                    } else {
                        float v;
                        std::memcpy(&v, p + c * 4, 4);
                        out[i * 3 + static_cast<size_t>(c)] = v;
                    }
                }
            }
        }
        for (auto& v : out)
            if (!std::isfinite(v) || v < 0) v = 0;
        return out;
    }
    Image img = decode(face, maxDim);
    outW = img.width;
    outH = img.height;
    out.assign(static_cast<size_t>(img.width) * img.height * 3, 0.0f);
    for (size_t i = 0; i < static_cast<size_t>(img.width) * img.height; ++i)
        for (int c = 0; c < 3; ++c) out[i * 3 + static_cast<size_t>(c)] = srgbToLinear(img.rgba[i * 4 + static_cast<size_t>(c)] / 255.0f);
    return out;
}

} // namespace s2r
