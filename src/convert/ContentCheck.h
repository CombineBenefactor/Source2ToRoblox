#pragma once
#include "source2/Texture.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace s2r {

// Pre-upload content check. Roblox's image moderation rejects images with barcodes or QR codes, readable references
// to tobacco, alcohol or drugs, profanity, off-platform links and gore, and rejected uploads can get the uploading
// account warned or banned. Every image is checked before it is uploaded:
//   * names: the texture and material paths (e.g. "decals/blood_splat01", "props/cigarette_pack"),
//   * text: words read with Windows' built-in OCR (Windows.Media.Ocr) against a blocked word list,
//   * barcodes (1D, rows or columns) and QR codes (finder patterns),
//   * blood / gore: OpenAI's CLIP image model (see ClipGore.h) compares the picture with descriptions of blood and gore
//     and of harmless look-alikes, and images you reviewed in the Flagged images window decide for very similar
//     ones. Without the model files, dark-red splatter on decals is listed as a hint instead.
// This is a best-effort filter, not a replacement for Roblox moderation: stylised or tiny text, unusual barcodes and
// unusual gore can get through.

struct ContentFinding {
    std::string category; // gore, tobacco, alcohol, drugs, gambling, nudity, profanity, link, barcode, qr code, number
    std::string detail;   // what was found, e.g. "text 'BEER'" or "name 'blood'"
    bool soft = false;    // a hint to look at (e.g. red splatter that may be paint): listed, but not held back
};

struct PixelScan {
    bool qrCode = false;
    bool barcode = false;
    double bloodFraction = 0;   // share of opaque pixels that are blood-red (decals only)
    std::wstring text;          // OCR text, one line per line
};

class ContentChecker {
public:
    // extraWords: additional blocked words (comma, semicolon or whitespace separated).
    ContentChecker(std::filesystem::path cacheDir, const std::string& extraWords);

    // contentHash identifies the pixels (results of the pixel scan are cached under it).
    std::vector<ContentFinding> check(const Image& image, const std::string& contentHash, const std::vector<std::string>& names,
                                      bool decal);

    // Checks names only (no pixels).
    std::vector<ContentFinding> checkNames(const std::vector<std::string>& names) const;

    static bool ocrAvailable();
    static std::wstring ocrText(const Image& image); // dev: the text recognizer's raw output for one image
    static std::string ocrLanguages();

private:
    PixelScan scanPixels(const Image& image, bool decal) const;
    void evaluateText(const std::wstring& text, std::vector<ContentFinding>& out) const;

    std::filesystem::path cacheDir_;
    std::vector<std::wstring> extraWords_;
};

std::string describeFindings(const std::vector<ContentFinding>& findings);
bool hasHardFinding(const std::vector<ContentFinding>& findings);

// A heavily blurred copy (keeps the average colours, makes text and codes unreadable).
Image blurredForUpload(const Image& image);

} // namespace s2r
