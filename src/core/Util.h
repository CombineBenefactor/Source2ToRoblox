#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace s2r {

namespace fs = std::filesystem;

// ---- strings ----
std::string toLower(std::string_view s);
bool iequals(std::string_view a, std::string_view b);
bool startsWith(std::string_view s, std::string_view prefix);
bool endsWith(std::string_view s, std::string_view suffix);
bool istartsWith(std::string_view s, std::string_view prefix);
bool iendsWith(std::string_view s, std::string_view suffix);
std::string trim(std::string_view s);
std::vector<std::string> split(std::string_view s, char delim, bool skipEmpty = true);
std::vector<std::string> splitWhitespace(std::string_view s);
std::string replaceAll(std::string s, std::string_view from, std::string_view to);

// Normalizes a Source resource path: lower case, forward slashes, no leading slash.
std::string normalizeResourcePath(std::string_view path);
// Appends "_c" for compiled lookups when missing ("materials/x.vmat" -> "materials/x.vmat_c").
std::string compiledPath(std::string_view path);
std::string stripExtension(std::string_view path);
std::string fileNameOf(std::string_view path);
std::string extensionOf(std::string_view path);

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);
std::string pathToUtf8(const fs::path& p);
fs::path utf8ToPath(std::string_view s);

// ---- numbers ----
std::optional<double> parseDouble(std::string_view s);
std::optional<int64_t> parseInt(std::string_view s);
std::vector<float> parseFloatList(std::string_view s);

// ---- files ----
std::vector<uint8_t> readFileBytes(const fs::path& path);
std::optional<std::string> readFileText(const fs::path& path);
void writeFileBytes(const fs::path& path, std::span<const uint8_t> data);
void writeFileText(const fs::path& path, std::string_view text);

// ---- hashing ----
std::string sha256Hex(std::span<const uint8_t> data);
std::string sha256Hex(std::string_view data);
uint64_t fnv1a64(std::span<const uint8_t> data, uint64_t seed = 0xcbf29ce484222325ull);
uint64_t fnv1a64(std::string_view data, uint64_t seed = 0xcbf29ce484222325ull);
std::string hex64(uint64_t v);

// ---- encoding ----
std::string base64Encode(std::span<const uint8_t> data);
std::string xmlEscape(std::string_view s);
std::string jsonEscape(std::string_view s);

// ---- environment ----
fs::path executableDirectory();
fs::path localAppDataDirectory();
std::string formatBytes(uint64_t bytes);

} // namespace s2r
