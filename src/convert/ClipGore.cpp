#include "convert/ClipGore.h"

#include "convert/ClipGorePrompts.h"
#include "core/Log.h"
#include "core/Util.h"

#include <Windows.h>
#include <onnxruntime_c_api.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <mutex>

namespace s2r {

namespace {

constexpr int kSize = 224; // CLIP ViT-B/32 input
constexpr int kDim = 512;  // embedding size
constexpr const wchar_t* kModelFile = L"clip-vit-b32-vision-int8.onnx";
constexpr float kMean[3] = {0.48145466f, 0.4578275f, 0.40821073f};
constexpr float kStd[3] = {0.26862954f, 0.26130258f, 0.27577711f};

struct Model {
    std::once_flag once;
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtSession* session = nullptr;
    OrtMemoryInfo* memory = nullptr;
    bool ok = false;
    std::string status = "not loaded";
    std::atomic<bool> warned{false};
};

Model& model() {
    static Model m; // lives as long as the process (ONNX Runtime objects are not released at exit)
    return m;
}

bool ortOk(const OrtApi* api, OrtStatus* status, std::string& error) {
    if (!status) return true;
    error = api->GetErrorMessage(status);
    api->ReleaseStatus(status);
    return false;
}

void load(Model& m) {
    std::filesystem::path dir = executableDirectory();
    std::filesystem::path dll = dir / L"onnxruntime.dll";
    std::filesystem::path file = dir / L"models" / kModelFile;
    std::error_code ec;
    if (!std::filesystem::exists(dll, ec) || !std::filesystem::exists(file, ec)) {
        m.status = "not installed (onnxruntime.dll or models\\clip-vit-b32-vision-int8.onnx is missing next to the program)";
        logInfo("Image model: {}", m.status);
        return;
    }
    // Full path: never pick up another onnxruntime.dll (Windows can ship an older one in System32).
    HMODULE h = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) {
        m.status = std::format("onnxruntime.dll could not be loaded (Windows error {})", GetLastError());
        logWarn("Image model: {}", m.status);
        return;
    }
    using GetApiBase = const OrtApiBase*(ORT_API_CALL*)();
    auto getBase = reinterpret_cast<GetApiBase>(GetProcAddress(h, "OrtGetApiBase"));
    const OrtApiBase* base = getBase ? getBase() : nullptr;
    const OrtApi* api = base ? base->GetApi(ORT_API_VERSION) : nullptr;
    if (!api) {
        m.status = std::format("onnxruntime.dll {} is not the expected version", base ? base->GetVersionString() : "?");
        logWarn("Image model: {}", m.status);
        return;
    }
    std::string error;
    OrtSessionOptions* options = nullptr;
    bool ok = ortOk(api, api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "s2r", &m.env), error) &&
              ortOk(api, api->DisableTelemetryEvents(m.env), error) && ortOk(api, api->CreateSessionOptions(&options), error) &&
              // One thread per call: textures are scanned on several threads already.
              ortOk(api, api->SetIntraOpNumThreads(options, 1), error) && ortOk(api, api->SetInterOpNumThreads(options, 1), error) &&
              ortOk(api, api->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL), error) &&
              ortOk(api, api->CreateSession(m.env, file.c_str(), options, &m.session), error) &&
              ortOk(api, api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &m.memory), error);
    if (options) api->ReleaseSessionOptions(options);
    if (!ok) {
        m.status = "the model could not be loaded: " + error;
        logWarn("Image model: {}", m.status);
        return;
    }
    m.api = api;
    m.ok = true;
    m.status = std::format("CLIP ViT-B/32 (int8) on ONNX Runtime {}", base->GetVersionString());
    logInfo("Image model: {}", m.status);
}

// Source pixel ranges and weights for an area (box) resample from n to kSize samples.
struct Tap {
    int index;
    float weight;
};
std::vector<std::vector<Tap>> areaTaps(int n) {
    std::vector<std::vector<Tap>> taps(kSize);
    double scale = static_cast<double>(n) / kSize;
    for (int d = 0; d < kSize; ++d) {
        double a0 = d * scale, a1 = (d + 1) * scale;
        for (int s = static_cast<int>(std::floor(a0)); s < static_cast<int>(std::ceil(a1)) && s < n; ++s) {
            double cover = std::min(a1, s + 1.0) - std::max(a0, static_cast<double>(s));
            if (cover > 1e-9) taps[d].push_back({s, static_cast<float>(cover / scale)});
        }
    }
    return taps;
}

// Alpha over mid-gray (when alpha is opacity), area resize to 224x224, CLIP normalization, planar RGB.
std::vector<float> preprocess(const Image& img, bool alphaIsOpacity) {
    const int w = img.width, h = img.height;
    auto tx = areaTaps(w), ty = areaTaps(h);
    // Horizontal pass straight from the 8-bit pixels: kSize x h x 3.
    std::vector<float> rows(static_cast<size_t>(kSize) * h * 3, 0.0f);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = img.rgba.data() + static_cast<size_t>(y) * w * 4;
        float* out = rows.data() + static_cast<size_t>(y) * kSize * 3;
        for (int x = 0; x < kSize; ++x) {
            float r = 0, g = 0, b = 0;
            for (const Tap& t : tx[x]) {
                const uint8_t* p = row + static_cast<size_t>(t.index) * 4;
                float a = alphaIsOpacity ? p[3] / 255.0f : 1.0f;
                r += t.weight * (p[0] / 255.0f * a + 0.5f * (1 - a));
                g += t.weight * (p[1] / 255.0f * a + 0.5f * (1 - a));
                b += t.weight * (p[2] / 255.0f * a + 0.5f * (1 - a));
            }
            out[x * 3] = r;
            out[x * 3 + 1] = g;
            out[x * 3 + 2] = b;
        }
    }
    std::vector<float> input(static_cast<size_t>(3) * kSize * kSize);
    const size_t plane = static_cast<size_t>(kSize) * kSize;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            float c[3] = {0, 0, 0};
            for (const Tap& t : ty[y]) {
                const float* p = rows.data() + (static_cast<size_t>(t.index) * kSize + x) * 3;
                for (int k = 0; k < 3; ++k) c[k] += t.weight * p[k];
            }
            for (int k = 0; k < 3; ++k) input[k * plane + static_cast<size_t>(y) * kSize + x] = (c[k] - kMean[k]) / kStd[k];
        }
    return input;
}

} // namespace

static_assert(clipgore::kCategories == kImageCategories && clipgore::kGroups == kImageGroups, "regenerate ClipGorePrompts.h");

const char* ImageScore::topText() const { return topPrompt >= 0 && topPrompt < clipgore::kPrompts ? clipgore::kPromptText[topPrompt] : ""; }

int ImageScore::leadingCategory(int g) const {
    int best = -1;
    for (int c = 0; c < kImageCategories; ++c)
        if (clipgore::kGroupOfCategory[c] == g && (best < 0 || category[c] > category[best])) best = c;
    return best;
}

const char* imageCategoryName(int c) { return c >= 0 && c < kImageCategories ? clipgore::kCategoryName[c] : "image"; }

const char* imageCategoryWhat(int c) {
    static const char* what[] = {"blood / gore", "alcohol", "tobacco", "drugs"};
    return c >= 0 && c < kImageCategories ? what[c] : "a problem";
}

const char* imageGroupWhat(int g) {
    static const char* what[] = {"blood / gore", "alcohol or tobacco", "drugs"};
    return g >= 0 && g < kImageGroups ? what[g] : "";
}

float imageGroupHard(int g) { return g >= 0 && g < kImageGroups ? clipgore::kGroupHard[g] : 1.0f; }
float imageGroupSoft(int g) { return g >= 0 && g < kImageGroups ? clipgore::kGroupSoft[g] : 1.0f; }

bool imageModelAvailable() {
    Model& m = model();
    std::call_once(m.once, [&] { load(m); });
    return m.ok;
}

std::string imageModelStatus() {
    imageModelAvailable();
    return model().status;
}

std::optional<std::vector<float>> clipEmbedding(const Image& image, bool alphaIsOpacity) {
    if (image.empty() || !imageModelAvailable()) return std::nullopt;
    Model& m = model();
    const OrtApi* api = m.api;
    std::vector<float> input = preprocess(image, alphaIsOpacity);
    const int64_t shape[4] = {1, 3, kSize, kSize};
    const char* inNames[] = {"pixel_values"};
    const char* outNames[] = {"image_embeds"};
    OrtValue* in = nullptr;
    OrtValue* out = nullptr;
    std::string error;
    float* data = nullptr;
    bool ok = ortOk(api, api->CreateTensorWithDataAsOrtValue(m.memory, input.data(), input.size() * sizeof(float), shape, 4,
                                                             ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
                    error) &&
              ortOk(api, api->Run(m.session, nullptr, inNames, &in, 1, outNames, 1, &out), error) &&
              ortOk(api, api->GetTensorMutableData(out, reinterpret_cast<void**>(&data)), error);
    std::vector<float> embedding;
    if (ok && data) embedding.assign(data, data + kDim);
    if (in) api->ReleaseValue(in);
    if (out) api->ReleaseValue(out);
    if (!ok || embedding.empty()) {
        if (!m.warned.exchange(true)) logWarn("Image model failed on an image: {}", error);
        return std::nullopt;
    }
    double norm = 0;
    for (float v : embedding) norm += static_cast<double>(v) * v;
    float inv = norm > 0 ? static_cast<float>(1.0 / std::sqrt(norm)) : 0.0f;
    for (float& v : embedding) v *= inv;
    return embedding;
}

ImageScore scoreFromEmbedding(std::vector<float> embedding) {
    ImageScore s;
    s.embedding = std::move(embedding);
    if (s.embedding.size() != kDim) return s;
    // Softmax over every description; a category's score is the share of its descriptions.
    constexpr int n = clipgore::kPrompts;
    float logits[n];
    float best = -1e30f;
    for (int i = 0; i < n; ++i) {
        float dot = 0;
        for (int k = 0; k < kDim; ++k) dot += s.embedding[k] * clipgore::kPromptEmbeddings[i][k];
        logits[i] = clipgore::kLogitScale * dot;
        if (logits[i] > best) {
            best = logits[i];
            s.topPrompt = i;
        }
    }
    double sum = 0, cat[kImageCategories] = {};
    for (int i = 0; i < n; ++i) {
        double e = std::exp(static_cast<double>(logits[i] - best));
        sum += e;
        if (int c = clipgore::kPromptCategory[i]; c >= 0) cat[c] += e;
    }
    for (int c = 0; c < kImageCategories; ++c) {
        s.category[c] = static_cast<float>(cat[c] / sum);
        s.group[clipgore::kGroupOfCategory[c]] += s.category[c];
    }
    return s;
}

std::optional<ImageScore> scoreImage(const Image& image, bool alphaIsOpacity) {
    auto e = clipEmbedding(image, alphaIsOpacity);
    if (!e) return std::nullopt;
    return scoreFromEmbedding(std::move(*e));
}

float embeddingSimilarity(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) return 0;
    float dot = 0;
    for (size_t i = 0; i < a.size(); ++i) dot += a[i] * b[i];
    return dot;
}

} // namespace s2r
