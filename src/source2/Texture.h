#pragma once
#include "source2/Resource.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace s2r {

// 8-bit RGBA image.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;

    bool empty() const { return width <= 0 || height <= 0; }
    Image resized(int newWidth, int newHeight) const; // box/bilinear filter
    Image downscaledToFit(int maxDim) const;
    Image rotated90(int quarterTurnsClockwise) const;
    Image flippedHorizontal() const;
    Image flippedVertical() const;
    bool hasTransparency(uint8_t threshold = 250) const;
    // Average color in sRGB 0..1 (alpha-weighted).
    void averageColor(double& r, double& g, double& b) const;
    // channels: 4 = RGBA, 3 = RGB, 1 = grayscale (red channel), 0 = RGB or RGBA depending on transparency.
    std::vector<uint8_t> encodePng(int channels = 4) const;
};

std::optional<Image> decodeImageFile(const std::vector<uint8_t>& bytes); // PNG/JPEG/TGA/BMP via stb_image

// A decoded Source 2 texture (.vtex_c).
class Texture {
public:
    enum Format : uint8_t {
        UNKNOWN = 0, DXT1 = 1, DXT5 = 2, I8 = 3, RGBA8888 = 4, R16 = 5, RG1616 = 6, RGBA16161616 = 7, R16F = 8,
        RG1616F = 9, RGBA16161616F = 10, R32F = 11, RG3232F = 12, RGB323232F = 13, RGBA32323232F = 14,
        JPEG_RGBA8888 = 15, PNG_RGBA8888 = 16, JPEG_DXT5 = 17, PNG_DXT5 = 18, BC6H = 19, BC7 = 20, ATI2N = 21,
        IA88 = 22, ETC2 = 23, ETC2_EAC = 24, R11_EAC = 25, RG11_EAC = 26, ATI1N = 27, BGRA8888 = 28,
        WEBP_RGBA8888 = 29, WEBP_DXT5 = 30, R32_UINT = 31, A8 = 32, R8_UNORM = 33,
    };
    enum Flags : uint16_t {
        CUBE_TEXTURE = 1 << 4,
        VOLUME_TEXTURE = 1 << 5,
        TEXTURE_ARRAY = 1 << 6,
    };

    explicit Texture(const Resource& res);

    int width() const { return width_; }
    int height() const { return height_; }
    int depth() const { return depth_; }
    int mipCount() const { return mips_; }
    Format format() const { return format_; }
    bool isCubemap() const { return (flags_ & CUBE_TEXTURE) != 0; }
    bool isHdr() const;
    bool isYCoCg() const { return ycocg_; }
    bool isHemiOctNormal() const { return hemiOct_; }
    bool isNormalMap() const { return normalMap_; }

    // Decodes a mip level of one face (cubemaps: 0..5 = +X,-X,+Y,-Y,+Z,-Z) to 8-bit RGBA.
    // HDR textures are tone-mapped. Picks the largest mip that fits `maxDim` when maxDim > 0.
    Image decode(int face = 0, int maxDim = 0) const;
    // Decodes without codec post-processing (no YCoCg / normal reconstruction), for reading packed mask channels.
    Image decodeRaw(int face = 0, int maxDim = 0) const;
    // Roughness packed into a normal map by the texture compiler: channel index (2 = B), 4 = average of B and A
    // (anisotropic), -1 when the texture has no packed roughness.
    int packedRoughnessChannel() const { return roughnessChannel_; }
    // Compiler identifiers and processor names from the edit info, for diagnostics.
    const std::string& codecHints() const { return hints_; }
    // Decodes a face to linear float RGB (HDR formats keep their range; LDR is converted from sRGB).
    std::vector<float> decodeLinear(int face, int maxDim, int& outWidth, int& outHeight) const;

private:
    int mipWidth(int mip) const { return std::max(1, width_ >> mip); }
    int mipHeight(int mip) const { return std::max(1, height_ >> mip); }
    int mipDepth(int mip) const;
    size_t mipSize(int mip) const;
    size_t blockBytes() const;
    bool blockCompressed() const;
    std::vector<uint8_t> readMip(int mip) const;
    Image decodeSurface(const uint8_t* data, size_t size, int w, int h, bool raw = false) const;

    const Resource& res_;
    uint16_t flags_ = 0;
    int width_ = 0, height_ = 0, depth_ = 1, mips_ = 1;
    Format format_ = UNKNOWN;
    size_t dataOffset_ = 0;
    std::vector<int32_t> compressedMips_;
    int mipCompression_ = 0; // 0 none, 1 lz4, 2 zstd
    bool ycocg_ = false, hemiOct_ = false, normalMap_ = false, dxt5nm_ = false;
    int roughnessChannel_ = -1;
    std::string hints_;
    Image decodeImpl(int face, int maxDim, bool raw) const;
};

} // namespace s2r
