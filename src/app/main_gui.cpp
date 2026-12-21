// Source2ToRoblox desktop application (Win32 + Direct3D 11 + Dear ImGui).
#include "app/AppSettings.h"
#include "app/GameLibrary.h"
#include "app/JobQueue.h"
#include "app/Edition.h"
#include "app/FlaggedStore.h"
#include "app/Version.h"
#include "convert/CloudFinalize.h"
#include "convert/ContentCheck.h"
#include "convert/ClipGore.h"
#include "convert/AssetCache.h"
#include "convert/Converter.h"
#include "core/Log.h"
#include "core/Util.h"
#include "roblox/OpenCloud.h"

#include "EmbeddedPlugin.h"

#include <Windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <future>
#include <map>
#include <mutex>
#include <set>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using namespace s2r;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Direct3D 11 device
// ---------------------------------------------------------------------------
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
UINT g_resizeWidth = 0, g_resizeHeight = 0;
bool g_closeRequested = false;
float g_pendingDpiScale = 0; // set by WM_DPICHANGED

void createRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

void cleanupRenderTarget() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

bool createDevice(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain,
                                               &g_device, &level, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain, &g_device,
                                           &level, &g_context);
    if (FAILED(hr)) return false;
    createRenderTarget();
    return true;
}

void cleanupDevice() {
    cleanupRenderTarget();
    if (g_swapChain) g_swapChain->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
}

LRESULT WINAPI wndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_resizeWidth = LOWORD(lParam);
        g_resizeHeight = HIWORD(lParam);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize = {900, 600};
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_CLOSE:
        g_closeRequested = true;
        return 0;
    case WM_DPICHANGED: {
        g_pendingDpiScale = static_cast<float>(HIWORD(wParam)) / 96.0f;
        const RECT* r = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hWnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Shell helpers
// ---------------------------------------------------------------------------
std::optional<fs::path> pickFolder(HWND owner, const wchar_t* title) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return std::nullopt;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(title);
    std::optional<fs::path> result;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                result = fs::path(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

void openPath(const fs::path& p) { ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

void showInFolder(const fs::path& file) {
    std::wstring args = L"/select,\"" + file.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

fs::path studioPluginsFolder() { return localAppDataDirectory() / L"Roblox" / L"Plugins"; }

std::string installStudioPlugin() {
    try {
        auto dir = studioPluginsFolder();
        std::error_code ec;
        fs::create_directories(dir, ec);
        auto file = dir / L"S2R_Finalizer.lua";
        writeFileBytes(file, std::span<const uint8_t>(embedded::kStudioPlugin, embedded::kStudioPluginSize));
        logInfo("Installed the Studio plugin to {}", pathToUtf8(file));
        return "Installed to " + pathToUtf8(file) + ". Restart Roblox Studio to load it.";
    } catch (const std::exception& e) {
        logError("Plugin install failed: {}", e.what());
        return std::string("Install failed: ") + e.what();
    }
}

void helpMarker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

template <class T>
bool ready(const std::future<T>& f) {
    return f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

ImVec4 stateColor(JobState s) {
    switch (s) {
    case JobState::Queued: return {0.75f, 0.75f, 0.78f, 1};
    case JobState::Running: return {0.40f, 0.70f, 1.00f, 1};
    case JobState::Done: return {0.45f, 0.85f, 0.45f, 1};
    case JobState::Failed: return {1.00f, 0.45f, 0.40f, 1};
    case JobState::Cancelled: return {0.95f, 0.75f, 0.35f, 1};
    }
    return {1, 1, 1, 1};
}

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------
class App {
public:
    explicit App(HWND hwnd) : hwnd_(hwnd) {
        settings_ = loadAppSettings();
        logInfo("Data folder: {}", pathToUtf8(dataDirectory()));
        queue_ = std::make_unique<JobQueue>([this] {
            std::lock_guard lock(settingsMutex_);
            return editionSettings(settings_.convert);
        });
        queue_->onJobFinished = [this](const QueueItem& item) {
            flagged_.add(item.result.flagged, item.job.map, item.gameName);
            queueChanged_ = true;
        };
        for (auto& q : settings_.pendingQueue) queue_->add(q.job, q.gameName);
        if (!settings_.pendingQueue.empty())
            logInfo("Restored {} queued map(s) from the last session (press Start to continue)", settings_.pendingQueue.size());
        settings_.pendingQueue.clear();
        // "--flagged" opens the Flagged images window at start.
        if (std::wstring(GetCommandLineW()).find(L"--flagged") != std::wstring::npos) showFlagged_ = true;
        scanGames();
    }

    ~App() { saveNow(); }

    bool busy() const { return queue_->busy(); }
    void cancelAll() {
        queue_->setRunning(false);
        queue_->cancelCurrent();
    }

    void saveNow() {
        std::lock_guard lock(settingsMutex_);
        settings_.pendingQueue.clear();
        for (auto& item : queue_->snapshot())
            if (item.state == JobState::Queued || item.state == JobState::Running) settings_.pendingQueue.push_back({item.job, item.gameName});
        saveAppSettings(settings_);
        settings_.pendingQueue.clear();
        dirty_ = false;
    }

    void reloadSettings() {
        AppSettings fresh = loadAppSettings();
        std::lock_guard lock(settingsMutex_);
        fresh.pendingQueue.clear();
        settings_ = std::move(fresh);
        dirty_ = false;
        logInfo("{}", settings_.loadError.empty() ? "Settings reloaded" : "Settings still could not be loaded");
    }

    void markDirty() {
        dirty_ = true;
        dirtyTime_ = ImGui::GetTime();
    }

    void frame();

    bool quitConfirmed = false;

private:
    void scanGames() {
        std::vector<fs::path> extra;
        {
            std::lock_guard lock(settingsMutex_);
            extra = settings_.extraGameFolders;
        }
        gamesFuture_ = std::async(std::launch::async, [extra] { return detectGames(extra); });
    }

    void selectGame(int index, const std::string& mod) {
        selGame_ = index;
        selMod_ = mod;
        maps_.clear();
        selectedMaps_.clear();
        if (index < 0 || index >= static_cast<int>(games_.size())) return;
        GameInstall game = games_[static_cast<size_t>(index)];
        mapsFuture_ = std::async(std::launch::async, [game, mod] { return listMaps(game, mod); });
        {
            std::lock_guard lock(settingsMutex_);
            settings_.lastGameRoot = pathToUtf8(game.gameRoot);
            settings_.lastMod = mod;
        }
        markDirty();
    }

    void addToQueue(const MapEntry& m) {
        if (selGame_ < 0) return;
        const GameInstall& g = games_[static_cast<size_t>(selGame_)];
        MapJob job;
        job.gameRoot = g.gameRoot;
        job.mod = m.mod;
        job.map = m.name;
        job.mapVpk = m.vpk;
        job.addonDir = m.addonDir;
        job.displayName = m.addon.empty() ? m.name : m.addon + "/" + m.name;
        queue_->add(job, g.name);
        markDirty();
    }

    void drawMenu();
    void drawGames();
    void drawMaps();
    void drawQueue();
    void drawSettings();
    void drawLog();
    void drawStatusBar();
    void drawPopups();
    void drawFlaggedWindow();
    ImTextureID thumbnail(const FlaggedEntry& e, ImVec2& size);
    // The app's logo (the S2R_LOGO resource), drawn in the menu bar and the Help menu; textures cached per pixel size.
    ImTextureID logoTexture(int px);
    std::optional<Image> logo_;
    bool logoLoaded_ = false;
    std::map<int, ID3D11ShaderResourceView*> logoTextures_;

    // Flagged images (content check)
    struct ApproveResult {
        bool ok = false;
        bool rejected = false;
        std::string assetId;
        std::string error;
    };
    struct Thumb {
        ID3D11ShaderResourceView* srv = nullptr;
        int w = 0, h = 0;
    };
    FlaggedStore flagged_;
    bool showFlagged_ = false;
    bool flaggedShowAll_ = false;
    // Blood / gore reviews: background jobs (id -> error, empty when saved) and the verdicts shown in the list.
    std::map<std::string, std::future<std::string>> reviewJobs_;
    std::map<std::string, bool> reviewed_;
    bool reviewsDirty_ = true;

    // Teaches the gore check: the image's CLIP fingerprint is saved with your verdict, and later images that look
    // almost the same get that verdict.
    void startGoreReview(const FlaggedEntry& e, bool bad, std::string source = "button") {
        if (reviewJobs_.count(e.id) || e.preview.empty()) return;
        std::string id = e.id, texture = e.texture, category = modelCategory(e);
        fs::path preview = e.preview;
        reviewJobs_[id] = std::async(std::launch::async, [id, texture, preview, bad, source, category]() -> std::string {
            try {
                auto img = decodeImageFile(readFileBytes(preview));
                if (!img) return "the preview image could not be read";
                auto embedding = clipEmbedding(*img, true);
                if (!embedding) return "the image model is not available (" + imageModelStatus() + ")";
                GoreReviews::instance().add({id, texture, bad, std::move(*embedding), 0, source, category});
                return {};
            } catch (const std::exception& ex) {
                return ex.what();
            }
        });
    }
    static bool flaggedByImageModel(const FlaggedEntry& e) { return e.reasons.find("image model") != std::string::npos; }
    // The category of the image model's finding ("gore", "alcohol", ...), from the entry's reasons.
    static std::string modelCategory(const FlaggedEntry& e) {
        for (auto& part : split(e.reasons, ';')) {
            if (part.find("image model") == std::string::npos) continue;
            std::string c = trim(part.substr(0, part.find(':')));
            if (!c.empty() && c.back() == '?') c.pop_back();
            return c;
        }
        return {};
    }
    std::map<std::string, std::future<ApproveResult>> approvals_;
    std::map<std::string, Thumb> thumbs_;
    // Larger view of one flagged image (click its thumbnail).
    std::string bigId_;
    fs::path bigPath_;
    std::string bigTitle_;
    ID3D11ShaderResourceView* bigSrv_ = nullptr;
    int bigW_ = 0, bigH_ = 0, bigSourceW_ = 0, bigSourceH_ = 0;
    bool bigFocus_ = false;
    void openBigPreview(const FlaggedEntry& e);
    void drawBigPreview();
    std::string ocrLanguages_;
    bool ocrLanguagesRead_ = false;

    HWND hwnd_;
    std::mutex settingsMutex_;
    AppSettings settings_;
    bool dirty_ = false;
    double dirtyTime_ = 0;
    std::unique_ptr<JobQueue> queue_;
    std::atomic<bool> queueChanged_{false};

    std::vector<GameInstall> games_;
    std::future<std::vector<GameInstall>> gamesFuture_;
    int selGame_ = -1;
    std::string selMod_;
    bool restoredSelection_ = false;

    std::vector<MapEntry> maps_;
    std::future<std::vector<MapEntry>> mapsFuture_;
    std::set<std::string> selectedMaps_;
    std::string mapFilter_;

    uint64_t selectedJob_ = 0;

    std::vector<LogEntry> log_;
    size_t logIndex_ = 0;
    bool logAutoScroll_ = true;
    bool logShowDebug_ = false;
    std::string logFilter_;

    std::future<std::string> keyCheck_;
    std::future<std::pair<bool, std::string>> placeCheck_;
    std::future<std::string> dataCopy_;
    std::string dataCopyResult_;
    std::string placeCheckResult_;
    bool placeCheckOk_ = false;
    std::string keyCheckResult_;
    bool keyCheckOk_ = false;
    bool showKey_ = false;

    std::string popupMessage_;
    bool openMessagePopup_ = false;
    bool openClearCachePopup_ = false;
    int tabRequest_ = -1;
};

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------
void App::frame() {
    if (ready(gamesFuture_)) {
        games_ = gamesFuture_.get();
        if (!restoredSelection_) {
            restoredSelection_ = true;
            std::string root, mod;
            {
                std::lock_guard lock(settingsMutex_);
                root = settings_.lastGameRoot;
                mod = settings_.lastMod;
            }
            for (size_t i = 0; i < games_.size(); ++i)
                if (iequals(pathToUtf8(games_[i].gameRoot), root)) {
                    bool hasMod = std::any_of(games_[i].mods.begin(), games_[i].mods.end(), [&](const GameMod& m) { return m.dir == mod; });
                    selectGame(static_cast<int>(i), hasMod ? mod : games_[i].mods.front().dir);
                }
            if (selGame_ < 0 && !games_.empty()) selectGame(0, games_[0].mods.front().dir);
        }
    }
    if (ready(mapsFuture_)) maps_ = mapsFuture_.get();
    if (ready(placeCheck_)) {
        auto [ok, msg] = placeCheck_.get();
        placeCheckOk_ = ok;
        placeCheckResult_ = msg;
    }
    if (ready(keyCheck_)) {
        keyCheckResult_ = keyCheck_.get();
        keyCheckOk_ = keyCheckResult_.empty();
        if (keyCheckOk_) keyCheckResult_ = "The API key works.";
    }
    if (queueChanged_.exchange(false)) markDirty();
    if (dirty_ && ImGui::GetTime() - dirtyTime_ > 0.75) saveNow();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::Begin("Source2ToRoblox", nullptr, flags);
    ImGui::PopStyleVar();
    drawMenu();

    {
        std::string loadError;
        {
            std::lock_guard lock(settingsMutex_);
            loadError = settings_.loadError;
        }
        if (!loadError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.4f, 1));
            ImGui::TextWrapped("Your saved settings could not be loaded: %s. They are not being changed. Close other programs that "
                               "might use the file, then reload.", loadError.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::SmallButton("Reload settings")) reloadSettings();
        }
    }
    float statusHeight = ImGui::GetFrameHeightWithSpacing() + 4;
    ImGui::BeginChild("main", ImVec2(0, -statusHeight), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (ImGui::BeginTabBar("tabs")) {
        auto tabFlags = [&](int i) { return tabRequest_ == i ? ImGuiTabItemFlags_SetSelected : 0; };
        if (ImGui::BeginTabItem("Maps & Queue", nullptr, tabFlags(0))) {
            if (ImGui::BeginTable("layout", 3, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV, ImVec2(0, 0))) {
                ImGui::TableSetupColumn("games", ImGuiTableColumnFlags_WidthStretch, 0.22f);
                ImGui::TableSetupColumn("maps", ImGuiTableColumnFlags_WidthStretch, 0.36f);
                ImGui::TableSetupColumn("queue", ImGuiTableColumnFlags_WidthStretch, 0.42f);
                ImGui::TableNextRow();
                float h = ImGui::GetContentRegionAvail().y;
                ImGui::TableNextColumn();
                ImGui::BeginChild("gamesPane", ImVec2(0, h - ImGui::GetStyle().CellPadding.y * 2), ImGuiChildFlags_None, 0);
                drawGames();
                ImGui::EndChild();
                ImGui::TableNextColumn();
                ImGui::BeginChild("mapsPane", ImVec2(0, h - ImGui::GetStyle().CellPadding.y * 2), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
                drawMaps();
                ImGui::EndChild();
                ImGui::TableNextColumn();
                ImGui::BeginChild("queuePane", ImVec2(0, h - ImGui::GetStyle().CellPadding.y * 2), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
                drawQueue();
                ImGui::EndChild();
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Settings", nullptr, tabFlags(1))) {
            drawSettings();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Log", nullptr, tabFlags(2))) {
            drawLog();
            ImGui::EndTabItem();
        }
        tabRequest_ = -1;
        ImGui::EndTabBar();
    }
    ImGui::EndChild();
    drawStatusBar();
    drawPopups();
    ImGui::End();
    drawFlaggedWindow();
    drawBigPreview();
}

void App::drawMenu() {
    if (!ImGui::BeginMenuBar()) return;
    // The app's icon at the left of the menu bar, as tall as the bar's text.
    float side = std::floor(ImGui::GetFontSize() * 1.2f);
    if (ImTextureID logo = logoTexture(static_cast<int>(side))) {
        // Centred on the whole menu bar: the cursor is at the bar's top edge, and the menu text sits FramePadding.y
        // below it (the bar is GetFrameHeight() tall).
        ImVec2 pos = ImGui::GetCursorScreenPos();
        float top = pos.y + (ImGui::GetFrameHeight() - side) * 0.5f;
        ImGui::GetWindowDrawList()->AddImage(logo, ImVec2(pos.x, top), ImVec2(pos.x + side, top + side));
        ImGui::Dummy(ImVec2(side, ImGui::GetFontSize()));
    }
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Add game folder...")) {
            if (auto dir = pickFolder(hwnd_, L"Select a Source 2 game folder")) {
                if (gameFromFolder(*dir)) {
                    {
                        std::lock_guard lock(settingsMutex_);
                        settings_.extraGameFolders.push_back(*dir);
                    }
                    markDirty();
                    scanGames();
                } else {
                    popupMessage_ = "No Source 2 game was found in that folder.\nPick the game's install folder, its 'game' folder or a mod folder containing gameinfo.gi.";
                    openMessagePopup_ = true;
                }
            }
        }
        if (ImGui::MenuItem("Rescan games")) scanGames();
        if (ImGui::MenuItem("Reload settings from disk")) reloadSettings();
        ImGui::Separator();
        if (ImGui::MenuItem("Open output folder")) {
            fs::path out;
            {
                std::lock_guard lock(settingsMutex_);
                out = settings_.convert.outputDir.empty() ? defaultOutputDirectory() : settings_.convert.outputDir;
            }
            std::error_code ec;
            fs::create_directories(out, ec);
            openPath(out);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Exit")) g_closeRequested = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Tools")) {
        if (!kCloudEdition) {
            if (ImGui::MenuItem("Install Roblox Studio plugin")) {
                popupMessage_ = installStudioPlugin();
                openMessagePopup_ = true;
            }
            if (ImGui::MenuItem("Open Studio plugins folder")) {
                std::error_code ec;
                fs::create_directories(studioPluginsFolder(), ec);
                openPath(studioPluginsFolder());
            }
            ImGui::Separator();
        }
        if (ImGui::MenuItem(std::format("Flagged images ({} to review)...", flagged_.pendingCount()).c_str())) showFlagged_ = true;
        ImGui::Separator();
        if (ImGui::MenuItem("Open data folder")) openPath(dataDirectory());
        if (ImGui::MenuItem("Clear caches...")) openClearCachePopup_ = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        float big = std::floor(ImGui::GetFontSize() * 3.2f);
        if (ImTextureID logo = logoTexture(static_cast<int>(big))) {
            ImGui::Image(logo, ImVec2(big, big));
            ImGui::SameLine();
        }
        ImGui::BeginGroup();
        ImGui::Text("%s %s", kAppTitle, S2R_VERSION_TEXT);
        ImGui::TextDisabled("Converts Source 2 maps to Roblox places. Generated with Source2ToRoblox by CombineSupremacy.");
        ImGui::TextDisabled("Made with help from Claude (Anthropic).");
        ImGui::EndGroup();
        ImGui::Separator();
        if (kCloudEdition)
            ImGui::TextWrapped("1. Pick a game and maps, add them to the queue.\n2. In Settings, set your Open Cloud API key, creator, and the "
                               "universe and place to put the map in.\n3. Press Start. The map is converted, uploaded, published to the "
                               "place and finished on Roblox (collisions, SurfaceAppearances, sun), then saved. No Studio plugin is needed.");
        else
            ImGui::TextWrapped("1. Pick a game and maps, add them to the queue.\n2. Set your Open Cloud API key and creator in Settings.\n3. Press Start.\n"
                               "4. Open the .rbxl in Studio and press 'Finalize Map' in the Source2ToRoblox plugin to bake unions.");
        ImGui::EndMenu();
    }
    ImGui::EndMenuBar();
}

void App::drawGames() {
    ImGui::SeparatorText("Games");
    if (gamesFuture_.valid()) {
        ImGui::TextDisabled("Scanning Steam libraries...");
    } else if (games_.empty()) {
        ImGui::TextWrapped("No Source 2 games found. Use File > Add game folder.");
    }
    for (size_t i = 0; i < games_.size(); ++i) {
        const auto& g = games_[i];
        ImGui::PushID(static_cast<int>(i));
        if (g.mods.size() == 1) {
            bool selected = selGame_ == static_cast<int>(i);
            if (ImGui::Selectable(g.name.c_str(), selected)) selectGame(static_cast<int>(i), g.mods[0].dir);
            if (ImGui::BeginItemTooltip()) {
                ImGui::Text("%s", pathToUtf8(g.gameRoot).c_str());
                ImGui::Text("Mod: %s", g.mods[0].dir.c_str());
                ImGui::EndTooltip();
            }
        } else {
            if (ImGui::TreeNodeEx(g.name.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
                for (auto& m : g.mods) {
                    bool selected = selGame_ == static_cast<int>(i) && selMod_ == m.dir;
                    std::string label = m.title == m.dir ? m.dir : std::format("{} ({})", m.title, m.dir);
                    if (ImGui::Selectable(label.c_str(), selected)) selectGame(static_cast<int>(i), m.dir);
                }
                ImGui::TreePop();
            }
        }
        if (g.custom && ImGui::BeginPopupContextItem("gameCtx")) {
            if (ImGui::MenuItem("Remove folder")) {
                {
                    std::lock_guard lock(settingsMutex_);
                    std::erase_if(settings_.extraGameFolders, [&](const fs::path& p) {
                        auto gg = gameFromFolder(p);
                        return gg && gg->gameRoot == g.gameRoot;
                    });
                }
                markDirty();
                selGame_ = -1;
                maps_.clear();
                scanGames();
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    ImGui::Spacing();
    if (ImGui::Button("Add folder...")) {
        if (auto dir = pickFolder(hwnd_, L"Select a Source 2 game folder")) {
            if (gameFromFolder(*dir)) {
                {
                    std::lock_guard lock(settingsMutex_);
                    settings_.extraGameFolders.push_back(*dir);
                }
                markDirty();
                scanGames();
            } else {
                popupMessage_ = "No Source 2 game was found in that folder.";
                openMessagePopup_ = true;
            }
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Rescan")) scanGames();
}

void App::drawMaps() {
    std::string title = "Maps";
    if (selGame_ >= 0 && selGame_ < static_cast<int>(games_.size())) title = std::format("Maps - {} ({})", games_[static_cast<size_t>(selGame_)].name, selMod_);
    ImGui::SeparatorText(title.c_str());
    if (selGame_ < 0) {
        ImGui::TextDisabled("Select a game.");
        return;
    }
    if (mapsFuture_.valid()) {
        ImGui::TextDisabled("Reading maps...");
        return;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##filter", "Search maps", &mapFilter_);
    std::vector<const MapEntry*> visible;
    std::string filter = toLower(mapFilter_);
    for (auto& m : maps_)
        if (filter.empty() || toLower(m.name).find(filter) != std::string::npos || toLower(m.addon).find(filter) != std::string::npos)
            visible.push_back(&m);
    auto keyOf = [](const MapEntry& m) { return m.addon + "|" + m.name; };

    if (ImGui::Button("All")) for (auto* m : visible) selectedMaps_.insert(keyOf(*m));
    ImGui::SameLine();
    if (ImGui::Button("None")) selectedMaps_.clear();
    ImGui::SameLine();
    ImGui::BeginDisabled(selectedMaps_.empty());
    std::string addLabel = std::format("Add {} to queue", selectedMaps_.size());
    if (ImGui::Button(addLabel.c_str())) {
        for (auto& m : maps_)
            if (selectedMaps_.contains(keyOf(m))) addToQueue(m);
        selectedMaps_.clear();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%zu maps", maps_.size());

    if (maps_.empty()) {
        ImGui::TextWrapped("No maps found for this game. Maps are read from <mod>/maps/*.vpk, loose maps/<name>/world.vwrld_c and <mod>_addons.");
        return;
    }
    ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_Resizable |
                         ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("maps", 3, tf, ImVec2(0, 0))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Map", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Addon", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("0000.0 MB").x);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visible.size()));
        while (clipper.Step())
            for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                const MapEntry& m = *visible[static_cast<size_t>(r)];
                std::string key = keyOf(m);
                ImGui::PushID(key.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                bool sel = selectedMaps_.contains(key);
                if (ImGui::Selectable(m.name.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        addToQueue(m);
                    } else if (ImGui::GetIO().KeyCtrl) {
                        if (sel) selectedMaps_.erase(key);
                        else selectedMaps_.insert(key);
                    } else {
                        bool only = sel && selectedMaps_.size() == 1;
                        selectedMaps_.clear();
                        if (!only) selectedMaps_.insert(key);
                    }
                }
                if (ImGui::BeginPopupContextItem("mapCtx")) {
                    if (ImGui::MenuItem("Add to queue")) addToQueue(m);
                    if (!m.vpk.empty() && ImGui::MenuItem("Show file")) showInFolder(m.vpk);
                    ImGui::EndPopup();
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(m.addon.empty() ? "-" : m.addon.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(m.size ? formatBytes(m.size).c_str() : "in pak");
                ImGui::PopID();
            }
        ImGui::EndTable();
    }
}

void App::drawQueue() {
    ImGui::SeparatorText("Queue");
    auto items = queue_->snapshot();
    bool running = queue_->isRunning();
    size_t pending = std::count_if(items.begin(), items.end(), [](const QueueItem& i) { return i.state == JobState::Queued; });

    if (running) {
        if (ImGui::Button("Pause")) queue_->setRunning(false);
        ImGui::SetItemTooltip("Stops after the current map");
    } else {
        ImGui::BeginDisabled(pending == 0);
        if (ImGui::Button("Start")) queue_->setRunning(true);
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!queue_->busy());
    if (ImGui::Button("Cancel current")) queue_->cancelCurrent();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Clear finished")) {
        queue_->clearFinished();
        markDirty();
    }

    {
        std::lock_guard lock(settingsMutex_);
        const auto& c = settings_.convert;
        if (c.upload && (c.apiKey.empty() || c.creator.id.empty())) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.35f, 1));
            ImGui::TextWrapped("Uploading is on, but the API key or creator id is missing. Maps will be converted without uploads.");
            ImGui::PopStyleColor();
            if (ImGui::SmallButton("Open settings")) tabRequest_ = 1;
        } else if (!c.upload) {
            ImGui::TextDisabled("Offline mode: assets are exported next to the place file instead of uploaded.");
        }
    }

    float detailsHeight = ImGui::GetTextLineHeightWithSpacing() * 9;
    ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_Resizable |
                         ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("queue", 4, tf, ImVec2(0, -detailsHeight))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Map", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Cancelled").x + 8);
        ImGui::TableSetupColumn("Progress", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFrameHeight() * 3 + 12);
        ImGui::TableHeadersRow();
        for (auto& it : items) {
            ImGui::PushID(static_cast<int>(it.id));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            std::string label = it.job.displayName.empty() ? it.job.map : it.job.displayName;
            if (ImGui::Selectable(label.c_str(), selectedJob_ == it.id, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                selectedJob_ = it.id;
            if (ImGui::BeginItemTooltip()) {
                ImGui::Text("%s", it.gameName.c_str());
                ImGui::TextDisabled("%s", pathToUtf8(it.job.gameRoot).c_str());
                ImGui::EndTooltip();
            }
            ImGui::TableNextColumn();
            ImGui::TextColored(stateColor(it.state), "%s", jobStateName(it.state));
            ImGui::TableNextColumn();
            std::string overlay = it.state == JobState::Running ? it.stage : (it.state == JobState::Done ? std::format("{:.0f}s", it.seconds) : std::string());
            if (it.state == JobState::Failed) overlay = it.stage;
            ImGui::ProgressBar(static_cast<float>(it.progress), ImVec2(-FLT_MIN, 0), overlay.c_str());
            ImGui::TableNextColumn();
            bool movable = it.state == JobState::Queued;
            ImGui::BeginDisabled(!movable);
            if (ImGui::ArrowButton("up", ImGuiDir_Up)) queue_->move(it.id, -1);
            ImGui::SameLine(0, 2);
            if (ImGui::ArrowButton("down", ImGuiDir_Down)) queue_->move(it.id, 1);
            ImGui::EndDisabled();
            ImGui::SameLine(0, 2);
            ImGui::BeginDisabled(it.state == JobState::Running);
            if (ImGui::Button("x", ImVec2(ImGui::GetFrameHeight(), 0))) {
                queue_->remove(it.id);
                markDirty();
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::BeginChild("details", ImVec2(0, 0), ImGuiChildFlags_Borders);
    const QueueItem* sel = nullptr;
    for (auto& it : items)
        if (it.id == selectedJob_) sel = &it;
    if (!sel) {
        ImGui::TextDisabled(items.empty() ? "Add maps from the list on the left." : "Select a queue entry for details.");
    } else {
        ImGui::Text("%s  -  %s", sel->job.map.c_str(), sel->gameName.c_str());
        const auto& r = sel->result;
        if (sel->state == JobState::Done) {
            ImGui::Text("Parts %zu   Union groups %zu   MeshParts %zu   Lights %zu   Sounds %zu", r.parts, r.unionGroups, r.meshParts, r.lights, r.sounds);
            ImGui::Text("Textures %zu   Uploads %zu (cached %zu, failed %zu)", r.textures, r.uploads, r.cachedUploads, r.failedUploads);
            if (r.publishedVersion > 0) ImGui::Text("Published version %lld", static_cast<long long>(r.publishedVersion));
            if (kCloudEdition && r.publishedVersion > 0)
                ImGui::TextColored(r.cloudFinalized ? ImVec4(0.45f, 0.85f, 0.45f, 1) : ImVec4(1, 0.6f, 0.4f, 1), "%s",
                                   r.cloudFinalized ? "Finished and saved on Roblox" : "Not finished on Roblox (see warnings / Log)");
            if (!r.flagged.empty()) {
                ImGui::TextColored(ImVec4(1, 0.75f, 0.4f, 1), "Content check flagged %zu image(s)", r.flagged.size());
                ImGui::SameLine();
                if (ImGui::SmallButton("Review")) showFlagged_ = true;
            }
            if (ImGui::Button("Open in Studio")) openPath(r.placeFile);
            ImGui::SameLine();
            if (ImGui::Button("Show in folder")) showInFolder(r.placeFile);
            ImGui::SameLine();
        } else if (sel->state == JobState::Failed) {
            ImGui::PushStyleColor(ImGuiCol_Text, stateColor(JobState::Failed));
            ImGui::TextWrapped("%s", r.error.c_str());
            ImGui::PopStyleColor();
        } else if (sel->state == JobState::Running) {
            ImGui::TextWrapped("%s", sel->stage.c_str());
        }
        if (sel->state == JobState::Done || sel->state == JobState::Failed || sel->state == JobState::Cancelled) {
            if (ImGui::Button("Convert again")) queue_->retry(sel->id);
        }
        if (!r.warnings.empty()) {
            ImGui::SeparatorText(std::format("{} warning(s)", r.warnings.size()).c_str());
            for (auto& w : r.warnings) ImGui::BulletText("%s", w.c_str());
        }
    }
    ImGui::EndChild();
}

void App::drawSettings() {
    std::lock_guard lock(settingsMutex_);
    ConvertSettings& c = settings_.convert;
    bool changed = false;
    ImGui::BeginChild("settingsScroll");
    float labelWidth = ImGui::GetFontSize() * 16;
    auto row = [&](const char* label) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(labelWidth);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    };

    if (ImGui::CollapsingHeader("Roblox Open Cloud", ImGuiTreeNodeFlags_DefaultOpen)) {
        changed |= ImGui::Checkbox("Upload textures, meshes and audio", &c.upload);
        helpMarker("Uses the Open Cloud Assets API. Uploaded asset ids are cached, so assets are uploaded only once.");
        ImGui::BeginDisabled(!c.upload);
        row("API key");
        ImGuiInputTextFlags keyFlags = showKey_ ? 0 : ImGuiInputTextFlags_Password;
        if (ImGui::InputText("##apikey", &c.apiKey, keyFlags)) {
            changed = true;
            settings_.apiKeyCleared = c.apiKey.empty();
            // A newly typed key replaces one that could not be decrypted.
            if (!c.apiKey.empty() && startsWith(settings_.loadError, "the saved API key")) settings_.loadError.clear();
        }
        ImGui::SameLine();
        ImGui::Checkbox("Show", &showKey_);
        ImGui::SameLine();
        ImGui::BeginDisabled(c.apiKey.empty() || keyCheck_.valid());
        if (ImGui::Button("Check")) {
            std::string key = c.apiKey;
            keyCheckResult_ = "Checking...";
            keyCheck_ = std::async(std::launch::async, [key] {
                try {
                    rbx::OpenCloudClient client(key);
                    return client.checkKey();
                } catch (const std::exception& e) {
                    return std::string(e.what());
                }
            });
        }
        ImGui::EndDisabled();
        if (!keyCheckResult_.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(keyCheckOk_ ? ImVec4(0.45f, 0.85f, 0.45f, 1) : ImVec4(1, 0.6f, 0.4f, 1), "%s", keyCheckResult_.c_str());
        }
        ImGui::TextDisabled("Create a key at create.roblox.com > Open Cloud > API Keys with: asset:read, asset:write");
        ImGui::TextDisabled("(+ legacy-asset:manage for mesh ids, universe-places:write for publishing). Stored encrypted (DPAPI).");
        if (kCloudEdition)
            ImGui::TextDisabled("Cloud: also universe.place.luau-execution-session:read + :write, universe:write and universe:publish (a key you own, not a group key).");
        row("Creator");
        int creatorType = c.creator.isGroup ? 1 : 0;
        if (ImGui::Combo("##creatorType", &creatorType, "User\0Group\0")) {
            c.creator.isGroup = creatorType == 1;
            changed = true;
        }
        row(c.creator.isGroup ? "Group id" : "User id");
        changed |= ImGui::InputText("##creatorId", &c.creator.id, ImGuiInputTextFlags_CharsDecimal);
        row("Parallel uploads");
        changed |= ImGui::SliderInt("##threads", &c.uploadThreads, 1, 8);
        row("Max new audio uploads per map");
        changed |= ImGui::SliderInt("##audio", &c.maxAudioUploads, 0, 100);
        helpMarker("Roblox limits audio uploads per month (10 without ID verification, 100 with).");
        ImGui::EndDisabled();

        ImGui::Spacing();
        if (kCloudEdition) {
            ImGui::SeparatorText("Place on Roblox");
            ImGui::TextWrapped("Each map is published into this place and finished there. Use an empty place you own: every map in the "
                               "queue overwrites it. In the place's settings, turn on Team Create, and allow API access to save places if "
                               "Roblox asks for it.");
        } else {
            changed |= ImGui::Checkbox("Publish the place after converting", &c.publish);
            helpMarker("Saves the place file into an existing place with the Place Publishing API. Each map in the queue overwrites the same place.");
        }
        ImGui::BeginDisabled(!c.publish && !kCloudEdition);
        row("Universe id");
        changed |= ImGui::InputText("##universe", &c.universeId, ImGuiInputTextFlags_CharsDecimal);
        row("Place id");
        changed |= ImGui::InputText("##place", &c.placeId, ImGuiInputTextFlags_CharsDecimal);
        changed |= ImGui::Checkbox("Publish live (otherwise saved only)", &c.publishLive);
        if (kCloudEdition) {
            changed |= ImGui::Checkbox("Union part groups on Roblox", &c.cloudUnions);
            helpMarker("Bakes each group of world parts into one UnionOperation. Unions cannot keep Textures: with \"Textures on each "
                       "part\" only untextured surfaces are unioned; with MaterialVariants the preview textures are removed and the "
                       "variants take over.");
            ImGui::BeginDisabled(c.apiKey.empty() || c.universeId.empty() || c.placeId.empty() || placeCheck_.valid());
            if (ImGui::Button("Test the place")) {
                ConvertSettings snapshot = c;
                placeCheckResult_ = "Starting a cloud edit server (this takes up to a minute)...";
                placeCheck_ = std::async(std::launch::async, [snapshot]() -> std::pair<bool, std::string> {
                    try {
                        rbx::OpenCloudClient client(snapshot.apiKey);
                        CloudFinalizeOptions o;
                        o.universeId = snapshot.universeId;
                        o.placeId = snapshot.placeId;
                        return {true, "Cloud edit works: " + cloudRunStep(client, o, "probe")};
                    } catch (const std::exception& e) {
                        return {false, e.what()};
                    }
                });
            }
            ImGui::EndDisabled();
            helpMarker("Starts a cloud edit server on the place, checks that it can run the finishing steps, and stops it again. "
                       "Nothing is saved to the place.");
            if (!placeCheckResult_.empty()) {
                ImGui::TextColored(placeCheckOk_ ? ImVec4(0.45f, 0.85f, 0.45f, 1) : ImVec4(1, 0.6f, 0.4f, 1), "%s", placeCheckResult_.c_str());
            }
        }
        ImGui::EndDisabled();
    }

    if (ImGui::CollapsingHeader("Output", ImGuiTreeNodeFlags_DefaultOpen)) {
        row("Data folder");
        std::string data = pathToUtf8(settings_.dataDirectory);
        if (ImGui::InputTextWithHint("##data", pathToUtf8(appDataDirectory()).c_str(), &data)) {
            settings_.dataDirectory = utf8ToPath(data);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Browse...##data")) {
            if (auto dir = pickFolder(hwnd_, L"Data folder (caches, upload history, converted maps)")) {
                settings_.dataDirectory = *dir;
                changed = true;
            }
        }
        helpMarker("Where the texture and scan caches, the upload history (which assets are already on Roblox), converted maps "
                   "and flagged-image previews are kept. Empty = S2R_Data next to the program. Settings and the API key always "
                   "stay in S2R_Data.");
        fs::path wanted = settings_.dataDirectory.empty() ? appDataDirectory() : settings_.dataDirectory;
        std::error_code dec;
        if (!fs::equivalent(wanted, dataDirectory(), dec) && pathToUtf8(wanted) != pathToUtf8(dataDirectory())) {
            ImGui::TextColored(ImVec4(1, 0.75f, 0.4f, 1), "Restart the app to switch to this folder (now using %s).", pathToUtf8(dataDirectory()).c_str());
            ImGui::BeginDisabled(dataCopy_.valid() || queue_->busy());
            if (ImGui::SmallButton("Copy the current data there first")) {
                fs::path from = dataDirectory(), to = wanted;
                dataCopyResult_ = "Copying...";
                dataCopy_ = std::async(std::launch::async, [from, to] {
                    try {
                        return copyDataFolder(from, to);
                    } catch (const std::exception& e) {
                        return std::string("Copy failed: ") + e.what();
                    }
                });
            }
            ImGui::EndDisabled();
        }
        if (ready(dataCopy_)) dataCopyResult_ = dataCopy_.get();
        if (!dataCopyResult_.empty()) ImGui::TextDisabled("%s", dataCopyResult_.c_str());
        row("Output folder");
        std::string out = pathToUtf8(c.outputDir);
        if (ImGui::InputTextWithHint("##out", pathToUtf8(defaultOutputDirectory()).c_str(), &out)) {
            c.outputDir = utf8ToPath(out);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Browse...")) {
            if (auto dir = pickFolder(hwnd_, L"Output folder")) {
                c.outputDir = *dir;
                changed = true;
            }
        }
        changed |= ImGui::Checkbox("Write XML place files (.rbxlx)", &c.xmlOutput);
    }

    if (ImGui::CollapsingHeader("World geometry", ImGuiTreeNodeFlags_DefaultOpen)) {
        row("Source units per stud");
        changed |= ImGui::InputDouble("##ups", &c.unitsPerStud, 1.0, 4.0, "%.2f");
        c.unitsPerStud = std::clamp(c.unitsPerStud, 1.0, 100.0);
        row("Surface part thickness (studs)");
        changed |= ImGui::InputDouble("##thick", &c.partThickness, 0.01, 0.1, "%.3f");
        c.partThickness = std::clamp(c.partThickness, 0.001, 4.0);
        changed |= ImGui::Checkbox("Detect closed boxes and wedges as solid parts", &c.detectSolids);
        changed |= ImGui::Checkbox("Merge coplanar rectangles", &c.mergeRectangles);
        changed |= ImGui::Checkbox("Use MeshParts for fine detail", &c.meshFallback);
        helpMarker("Flat surfaces always become Parts. Finely tessellated or curved detail that would need huge numbers of tiny wedges becomes MeshParts instead.");
        ImGui::BeginDisabled(!c.meshFallback);
        row("Detail threshold (studs^2 per part)");
        changed |= ImGui::InputDouble("##minArea", &c.minPartArea, 0.25, 1.0, "%.2f");
        c.minPartArea = std::clamp(c.minPartArea, 0.0, 1000.0);
        helpMarker("Flat regions whose average part would be smaller than this become meshes. Lower = more parts, higher = more meshes.");
        ImGui::EndDisabled();
        changed |= ImGui::Checkbox("Group world parts into unions", &c.unions);
        helpMarker(kCloudEdition ? "Parts are grouped (tag S2R_Union). With 'Union part groups on Roblox' they are baked into "
                                   "UnionOperations on Roblox; optionally the runtime script unions untextured groups when a server starts."
                                 : "Parts are grouped (tag S2R_Union). The Studio plugin's 'Finalize Map' button bakes them into UnionOperations; "
                                   "optionally the runtime script unions them when the server starts.");
        ImGui::BeginDisabled(!c.unions);
        row("Max parts per union");
        changed |= ImGui::SliderInt("##upu", &c.maxPartsPerUnion, 8, 1000);
        changed |= ImGui::Checkbox(kCloudEdition ? "Build unions at runtime if not finished on Roblox" : "Build unions at runtime if not finalized in Studio",
                                   &c.runtimeUnions);
        ImGui::EndDisabled();
    }

    if (ImGui::CollapsingHeader("Appearance", ImGuiTreeNodeFlags_DefaultOpen)) {
        row("World surfaces");
        // Listed in this order; the saved values are the AppearanceMode numbers.
        static const AppearanceMode modes[] = {AppearanceMode::Textures, AppearanceMode::MaterialVariants, AppearanceMode::Colors};
        int mode = 0;
        for (int i = 0; i < 3; ++i)
            if (modes[i] == c.appearance) mode = i;
        if (ImGui::Combo("##appearance", &mode, "Textures on each part\0MaterialVariants (published places only)\0Average texture colors\0")) {
            c.appearance = modes[mode];
            changed = true;
        }
        helpMarker("Textures: every world part gets a Texture on its visible face, lined up with the original map's UVs. It shows "
                   "right away, in any place, with no texture packs to build; textured parts are not unioned.\n"
                   "MaterialVariants: tiled materials with normal, roughness and metalness maps. They only render in a published "
                   "place after the Studio plugin (or the Cloud edition) has built their texture packs.\n"
                   "Average texture colors: one plain color per part.");
        row("Max texture size");
        int sizes[] = {256, 512, 1024, 2048};
        int idx = 2;
        for (int i = 0; i < 4; ++i)
            if (sizes[i] == c.maxTextureSize) idx = i;
        if (ImGui::Combo("##texsize", &idx, "256\0" "512\0" "1024\0" "2048\0")) {
            c.maxTextureSize = sizes[idx];
            changed = true;
        }
        if (c.appearance == AppearanceMode::MaterialVariants) {
            changed |= ImGui::Checkbox("Preview textures until the variants render", &c.previewTextures);
            helpMarker("Adds an aligned Texture to every world part so the map looks right before it is published. The Studio "
                       "plugin's Finalize Map removes them once the MaterialVariants work.");
        }
        changed |= ImGui::Checkbox("Roughness and metalness maps", &c.uploadPbrMaps);
        helpMarker("Extracted from ORM / RMA / MRA masks (R = occlusion, G = roughness, B = metalness for ORM), dedicated roughness / "
                   "metalness textures, roughness packed into Source 2 normal maps, and Half-Life: Alyx color alpha metalness. "
                   "Used by MaterialVariants (world) and SurfaceAppearances (MeshParts).");
        row("MeshPart PBR (SurfaceAppearance)");
        int saMode = static_cast<int>(c.surfaceAppearance);
        if (kCloudEdition) {
            bool on = c.surfaceAppearance != SurfaceAppearanceMode::Off;
            if (ImGui::Checkbox("Created on Roblox##saCloud", &on)) {
                c.surfaceAppearance = on ? SurfaceAppearanceMode::StudioPlugin : SurfaceAppearanceMode::Off;
                changed = true;
            }
            helpMarker("After publishing, MeshParts get SurfaceAppearances (color, normal, roughness and metalness maps) on Roblox "
                       "with AssetService:CreateSurfaceAppearanceAsync, and the place is saved.");
        } else {
            if (ImGui::Combo("##saMode", &saMode, "Off\0Created by the Studio plugin\0Written into the place file (default)\0")) {
                c.surfaceAppearance = static_cast<SurfaceAppearanceMode>(saMode);
                changed = true;
            }
            helpMarker("Written into the place file: MeshParts get their SurfaceAppearances (color, normal, roughness and metalness "
                       "maps, glow) with the uploaded images right away. Roblox draws the maps from a texture pack that Studio builds "
                       "when the published place opens; the plugin's 'Finalize Map' rebuilds, paced, any that Roblox's rate limit "
                       "refused. Created by the Studio plugin: MeshParts keep their color texture until 'Finalize Map' adds the "
                       "SurfaceAppearances.");
        }
        changed |= ImGui::Checkbox("Normal maps", &c.uploadNormalMaps);
    }

    if (ImGui::CollapsingHeader("Content check (before uploading)", ImGuiTreeNodeFlags_DefaultOpen)) {
        row("Flagged images");
        int cm = static_cast<int>(c.contentCheck);
        if (ImGui::Combo("##contentCheck", &cm, "Off\0Hold back (not uploaded)\0Upload a blurred copy\0Only list them\0")) {
            c.contentCheck = static_cast<ContentCheckMode>(cm);
            changed = true;
        }
        helpMarker("Every image is checked before it is uploaded, because images Roblox rejects can get your account warned or "
                   "banned. Checked: texture and material names (blood, gore, cigarettes, beer, ...), readable text (Windows text "
                   "recognition) for tobacco, alcohol, drugs, gambling, profanity and links, barcodes and QR codes, and red "
                   "splatter on decals. Held back images are not uploaded: world surfaces use the texture's average colour and "
                   "decals are left out. Review them in Tools > Flagged images, where you can approve and upload them.\n\n"
                   "It is a best-effort filter: stylised or tiny text and unusual images can get through.");
        if (!ocrLanguagesRead_) {
            ocrLanguages_ = ContentChecker::ocrLanguages();
            ocrLanguagesRead_ = true;
        }
        ImGui::TextDisabled("Text recognition languages: %s", ocrLanguages_.empty() ? "none installed (text is not checked)" : ocrLanguages_.c_str());
        row("More blocked words");
        changed |= ImGui::InputTextWithHint("##extraWords", "comma separated", &c.extraBlockedWords);
        row("Approved images");
        ImGui::Text("%zu", c.allowedImages.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("Review flagged images")) showFlagged_ = true;
        ImGui::SameLine();
        ImGui::BeginDisabled(c.allowedImages.empty());
        if (ImGui::SmallButton("Forget approvals")) {
            c.allowedImages.clear();
            changed = true;
        }
        ImGui::EndDisabled();
    }

    if (ImGui::CollapsingHeader("Content", ImGuiTreeNodeFlags_DefaultOpen)) {
        changed |= ImGui::Checkbox("Props and models (MeshParts)", &c.includeProps);
        ImGui::SameLine(labelWidth);
        changed |= ImGui::Checkbox("Prop collisions", &c.propCollision);
        changed |= ImGui::Checkbox("Brush entities (func_*)", &c.includeBrushEntities);
        changed |= ImGui::Checkbox("Lights", &c.includeLights);
        ImGui::BeginDisabled(!c.includeLights);
        row("Max lights");
        changed |= ImGui::SliderInt("##maxLights", &c.maxLights, 0, 2000);
        row("Light brightness");
        changed |= ImGui::InputDouble("##lb", &c.lightBrightness, 0.1, 0.5, "%.2f");
        row("Light range scale");
        changed |= ImGui::InputDouble("##lr", &c.lightRange, 0.1, 0.5, "%.2f");
        ImGui::EndDisabled();
        changed |= ImGui::Checkbox("Skybox", &c.includeSky);
        ImGui::SameLine(labelWidth);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
        int skyIdx = c.skyResolution >= 2048 ? 2 : (c.skyResolution >= 1024 ? 1 : 0);
        if (ImGui::Combo("Sky face size", &skyIdx, "512\0" "1024\0" "2048\0")) {
            c.skyResolution = skyIdx == 0 ? 512 : (skyIdx == 1 ? 1024 : 2048);
            changed = true;
        }
        changed |= ImGui::Checkbox("Fog / atmosphere", &c.includeFog);
        changed |= ImGui::Checkbox("Post processing (exposure, bloom)", &c.includePostEffects);
        changed |= ImGui::Checkbox("Soundscapes", &c.includeSoundscapes);
        ImGui::SameLine(labelWidth);
        changed |= ImGui::Checkbox("Upload soundscape audio", &c.uploadAudio);
        changed |= ImGui::Checkbox("Spawn location (info_player_start)", &c.includeSpawn);
    }

    ImGui::Spacing();
    if (ImGui::Button("Reset to defaults")) {
        ConvertSettings d;
        d.apiKey = c.apiKey;
        d.creator = c.creator;
        d.universeId = c.universeId;
        d.placeId = c.placeId;
        d.outputDir = c.outputDir;
        c = d;
        changed = true;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Settings are saved automatically to %s", pathToUtf8(settingsFilePath()).c_str());
    ImGui::EndChild();
    if (changed) {
        dirty_ = true;
        dirtyTime_ = ImGui::GetTime();
    }
}

namespace {
ID3D11ShaderResourceView* createTexture(const Image& img) {
    if (img.empty() || !g_device) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(img.width);
    desc.Height = static_cast<UINT>(img.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub{img.rgba.data(), static_cast<UINT>(img.width * 4), 0};
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&desc, &sub, &tex)) && tex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = desc.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        g_device->CreateShaderResourceView(tex, &sd, &srv);
        tex->Release();
    }
    return srv;
}
} // namespace

ImTextureID App::logoTexture(int px) {
    px = std::clamp(px, 8, 256);
    if (auto it = logoTextures_.find(px); it != logoTextures_.end()) return reinterpret_cast<ImTextureID>(it->second);
    if (!logoLoaded_) {
        logoLoaded_ = true;
        HMODULE module = GetModuleHandleW(nullptr);
        if (HRSRC res = FindResourceW(module, L"S2R_LOGO", RT_RCDATA))
            if (HGLOBAL data = LoadResource(module, res)) {
                auto* bytes = static_cast<const uint8_t*>(LockResource(data));
                DWORD size = SizeofResource(module, res);
                if (bytes && size) logo_ = decodeImageFile(std::vector<uint8_t>(bytes, bytes + size));
            }
    }
    ID3D11ShaderResourceView* srv = nullptr;
    if (logo_) {
        // Shrunk to the exact size with premultiplied alpha, so the transparent edge does not turn dark.
        Image pm = *logo_;
        for (size_t i = 0; i + 3 < pm.rgba.size(); i += 4)
            for (int c = 0; c < 3; ++c) pm.rgba[i + c] = static_cast<uint8_t>((pm.rgba[i + c] * pm.rgba[i + 3] + 127) / 255);
        Image shrunk = pm.resized(px, px);
        for (size_t i = 0; i + 3 < shrunk.rgba.size(); i += 4)
            if (uint8_t a = shrunk.rgba[i + 3])
                for (int c = 0; c < 3; ++c) shrunk.rgba[i + c] = static_cast<uint8_t>(std::min(255, (shrunk.rgba[i + c] * 255 + a / 2) / a));
        srv = createTexture(shrunk);
    }
    logoTextures_[px] = srv; // also when missing, so the resource is not looked up every frame
    return reinterpret_cast<ImTextureID>(srv);
}

ImTextureID App::thumbnail(const FlaggedEntry& e, ImVec2& size) {
    auto it = thumbs_.find(e.id);
    if (it == thumbs_.end()) {
        Thumb t;
        try {
            std::error_code ec;
            if (!e.preview.empty() && fs::exists(e.preview, ec)) {
                if (auto img = decodeImageFile(readFileBytes(e.preview))) {
                    Image thumbImg = img->downscaledToFit(160);
                    t.srv = createTexture(thumbImg);
                    if (t.srv) {
                        t.w = thumbImg.width;
                        t.h = thumbImg.height;
                    }
                }
            }
        } catch (...) {
        }
        it = thumbs_.emplace(e.id, t).first;
    }
    float box = ImGui::GetFontSize() * 6;
    const Thumb& t = it->second;
    if (!t.srv || t.w <= 0 || t.h <= 0) {
        size = ImVec2(box, box);
        return ImTextureID{};
    }
    float scale = box / static_cast<float>(std::max(t.w, t.h));
    size = ImVec2(t.w * scale, t.h * scale);
    return reinterpret_cast<ImTextureID>(t.srv);
}

void App::openBigPreview(const FlaggedEntry& e) {
    if (bigSrv_) bigSrv_->Release();
    bigSrv_ = nullptr;
    bigId_.clear();
    try {
        auto img = decodeImageFile(readFileBytes(e.preview));
        if (!img) return;
        bigSourceW_ = img->width;
        bigSourceH_ = img->height;
        Image shown = img->downscaledToFit(2048);
        bigSrv_ = createTexture(shown);
        if (!bigSrv_) return;
        bigW_ = shown.width;
        bigH_ = shown.height;
        bigId_ = e.id;
        bigPath_ = e.preview;
        bigTitle_ = e.texture.empty() ? pathToUtf8(e.preview.filename()) : e.texture;
        bigFocus_ = true;
    } catch (const std::exception& ex) {
        logWarn("Could not open the image: {}", ex.what());
    }
}

void App::drawBigPreview() {
    if (bigId_.empty() || !bigSrv_) return;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(vp->Size.x * 0.6f, vp->Size.y * 0.85f), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (bigFocus_) {
        ImGui::SetNextWindowFocus();
        bigFocus_ = false;
    }
    bool open = true;
    if (ImGui::Begin(std::format("{}###flaggedBigPreview", bigTitle_).c_str(), &open, ImGuiWindowFlags_NoCollapse)) {
        ImVec2 avail = ImGui::GetContentRegionAvail();
        avail.y -= ImGui::GetFrameHeightWithSpacing();
        float scale = std::max(0.01f, std::min(avail.x / bigW_, avail.y / bigH_));
        ImVec2 size(bigW_ * scale, bigH_ * scale);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - size.x) * 0.5f));
        // Over mid gray, so transparent decals stay visible.
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), IM_COL32(128, 128, 128, 255));
        ImGui::Image(reinterpret_cast<ImTextureID>(bigSrv_), size);
        ImGui::TextDisabled("%d x %d px", bigSourceW_, bigSourceH_);
        ImGui::SameLine();
        if (ImGui::SmallButton("Open in Windows")) openPath(bigPath_);
        ImGui::SameLine();
        if (ImGui::SmallButton("Close")) open = false;
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
    }
    ImGui::End();
    if (!open) {
        bigSrv_->Release();
        bigSrv_ = nullptr;
        bigId_.clear();
    }
}

void App::drawFlaggedWindow() {
    // Finished image-model reviews.
    for (auto it = reviewJobs_.begin(); it != reviewJobs_.end();) {
        if (!ready(it->second)) {
            ++it;
            continue;
        }
        std::string error = it->second.get();
        if (!error.empty()) flagged_.update(it->first, [&](FlaggedEntry& e) { e.note = "Review not saved: " + error; });
        reviewsDirty_ = true;
        it = reviewJobs_.erase(it);
    }
    // Finished approvals (they run in the background).
    for (auto it = approvals_.begin(); it != approvals_.end();) {
        if (!ready(it->second)) {
            ++it;
            continue;
        }
        ApproveResult r = it->second.get();
        std::string id = it->first;
        std::string texture;
        std::optional<FlaggedEntry> approvedEntry;
        flagged_.update(id, [&](FlaggedEntry& e) {
            texture = e.texture;
            if (r.ok && !r.rejected) approvedEntry = e;
            if (r.ok && !r.rejected) {
                e.state = "approved";
                e.assetId = r.assetId;
                e.note.clear();
            } else if (r.rejected) {
                e.state = "rejected";
                e.note = "Roblox moderation rejected it.";
            } else {
                e.note = r.error;
            }
        });
        // Approving an image the gore model flagged also tells it the picture is fine.
        if (approvedEntry && flaggedByImageModel(*approvedEntry) && !reviewed_.count(id)) startGoreReview(*approvedEntry, false, "approve");
        if (r.ok && !r.rejected && !texture.empty()) {
            {
                std::lock_guard lock(settingsMutex_);
                auto& allowed = settings_.convert.allowedImages;
                if (std::find(allowed.begin(), allowed.end(), texture) == allowed.end()) allowed.push_back(texture);
            }
            markDirty();
        }
        it = approvals_.erase(it);
    }
    if (!showFlagged_) return;

    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 62, ImGui::GetFontSize() * 36), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Flagged images", &showFlagged_)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Images the content check held back, blurred or listed, and images Roblox rejected. Conversions do not wait "
                       "for you. Approving an image uploads the original now and remembers it: maps converted from now on use it; "
                       "maps already converted keep what they got. For images the image model flagged (blood / gore, alcohol, "
                       "tobacco, drugs), \"Not a problem\" and \"Is a problem\" teach it: later images that look almost the same get "
                       "your verdict. Approving such an image counts as \"Not a problem\", rejecting it as \"Is a problem\".");
    ImGui::TextDisabled("Image model: %s. Your reviews: %zu.", imageModelStatus().c_str(), GoreReviews::instance().size());
    std::string apiKey;
    rbx::Creator creator;
    {
        std::lock_guard lock(settingsMutex_);
        apiKey = settings_.convert.apiKey;
        creator = settings_.convert.creator;
    }
    bool canUpload = !apiKey.empty() && !creator.id.empty();
    if (!canUpload) ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "Set your API key and creator in Settings to approve images.");
    ImGui::Checkbox("Show approved and rejected too", &flaggedShowAll_);
    ImGui::SameLine();
    if (ImGui::SmallButton("Remove the ones you approved or rejected")) flagged_.removeDismissedAndApproved();

    auto entries = flagged_.snapshot();
    if (reviewsDirty_) {
        reviewed_.clear();
        for (auto& e : entries)
            if (flaggedByImageModel(e))
                if (auto v = GoreReviews::instance().verdict(e.id)) reviewed_[e.id] = *v;
        reviewsDirty_ = false;
    }
    std::sort(entries.begin(), entries.end(), [](const FlaggedEntry& a, const FlaggedEntry& b) { return a.time > b.time; });
    std::vector<const FlaggedEntry*> shown;
    for (auto& e : entries)
        if (flaggedShowAll_ || e.state == "pending") shown.push_back(&e);
    if (shown.empty()) ImGui::TextDisabled("Nothing to review.");

    if (!shown.empty() &&
        ImGui::BeginTable("flagged", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) {
        float rowH = ImGui::GetFontSize() * 6 + ImGui::GetStyle().CellPadding.y * 2;
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Image", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6.4f);
        ImGui::TableSetupColumn("Texture", ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn("Why", ImGuiTableColumnFlags_WidthStretch, 0.4f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 11);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(shown.size()), rowH);
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const FlaggedEntry& e = *shown[static_cast<size_t>(row)];
                ImGui::PushID(e.id.c_str());
                ImGui::TableNextRow(ImGuiTableRowFlags_None, rowH);
                ImGui::TableNextColumn();
                ImVec2 sz;
                ImTextureID tex = thumbnail(e, sz);
                if (tex) {
                    ImGui::Image(tex, sz);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        ImGui::SetTooltip("Click to view larger");
                    }
                    if (ImGui::IsItemClicked()) openBigPreview(e);
                } else {
                    ImGui::TextDisabled("(no preview)");
                }
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", e.texture.c_str());
                ImGui::TextDisabled("%s - %s", e.map.c_str(), e.game.c_str());
                if (!e.materials.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("Materials: %s", e.materials.c_str());
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", e.reasons.c_str());
                ImGui::TextDisabled("Converter: %s", e.action.c_str());
                if (!e.note.empty()) ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "%s", e.note.c_str());
                ImGui::TableNextColumn();
                bool busy = approvals_.count(e.id) > 0;
                if (e.state == "pending") {
                    ImGui::BeginDisabled(!canUpload || busy || e.preview.empty());
                    if (ImGui::Button(busy ? "Uploading..." : "Approve & upload")) {
                        std::string id = e.id, name = e.texture.empty() ? e.id : pathToUtf8(utf8ToPath(e.texture).stem());
                        fs::path preview = e.preview;
                        approvals_[id] = std::async(std::launch::async, [apiKey, creator, preview, name]() {
                            ApproveResult r;
                            try {
                                rbx::OpenCloudClient client(apiKey);
                                auto png = readFileBytes(preview);
                                r.assetId = uploadApprovedImage(client, creator, png, name, r.rejected);
                                r.ok = true;
                            } catch (const std::exception& ex) {
                                r.error = ex.what();
                            }
                            return r;
                        });
                    }
                    ImGui::EndDisabled();
                    // "Reject" keeps the image out; saved as "dismissed" so earlier lists stay valid.
                    if (ImGui::SmallButton("Reject")) {
                        flagged_.update(e.id, [](FlaggedEntry& f) { f.state = "dismissed"; });
                        // Rejecting an image the image model flagged confirms it (unless you already said otherwise).
                        if (flaggedByImageModel(e) && !reviewed_.count(e.id)) startGoreReview(e, true, "reject");
                    }
                    if (flaggedByImageModel(e) && ImGui::IsItemHovered())
                        ImGui::SetTooltip("Keeps the image out, and teaches the image check that it is a problem. Restore undoes both.");
                } else if (e.state == "approved") {
                    ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.45f, 1), "Approved");
                    ImGui::TextDisabled("rbxassetid://%s", e.assetId.c_str());
                } else if (e.state == "rejected") {
                    ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Rejected by Roblox");
                    ImGui::TextDisabled("Not uploaded again");
                } else {
                    ImGui::TextDisabled("Rejected by you");
                    if (ImGui::SmallButton("Restore")) {
                        flagged_.update(e.id, [](FlaggedEntry& f) { f.state = "pending"; });
                        if (flaggedByImageModel(e)) {
                            GoreReviews::instance().remove(e.id, "reject"); // only the review Reject made
                            reviewsDirty_ = true;
                        }
                    }
                }
                if (flaggedByImageModel(e) && !e.preview.empty()) {
                    // Teach the image check (later images that look almost the same get this verdict).
                    if (auto rv = reviewed_.find(e.id); rv != reviewed_.end())
                        ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), rv->second ? "You: a problem" : "You: not a problem");
                    ImGui::BeginDisabled(reviewJobs_.count(e.id) > 0);
                    if (ImGui::SmallButton("Not a problem")) startGoreReview(e, false);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Teaches the image check: images that look almost the same as this one (%.0f%%+ similar) pass "
                                          "it in later conversions.", kReviewMatchSimilarity * 100);
                    if (ImGui::SmallButton("Is a problem")) startGoreReview(e, true);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Teaches the image check: images that look almost the same as this one (%.0f%%+ similar) are "
                                          "held back in later conversions.", kReviewMatchSimilarity * 100);
                    ImGui::EndDisabled();
                }
                if (!e.preview.empty()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Open")) openPath(e.preview);
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

void App::drawLog() {
    logIndex_ = Log::instance().copyEntries(logIndex_, log_);
    if (log_.size() > 20000) log_.erase(log_.begin(), log_.begin() + static_cast<ptrdiff_t>(log_.size() - 20000));
    if (ImGui::Button("Clear")) log_.clear();
    ImGui::SameLine();
    if (ImGui::Button("Copy")) {
        std::string all;
        for (auto& e : log_) all += e.message + "\n";
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SameLine();
    ImGui::Checkbox("Auto-scroll", &logAutoScroll_);
    ImGui::SameLine();
    ImGui::Checkbox("Debug", &logShowDebug_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputTextWithHint("##logFilter", "Filter", &logFilter_);
    ImGui::BeginChild("logScroll", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    std::string filter = toLower(logFilter_);
    for (auto& e : log_) {
        if (e.level == LogLevel::Debug && !logShowDebug_) continue;
        if (!filter.empty() && toLower(e.message).find(filter) == std::string::npos) continue;
        ImVec4 col = e.level == LogLevel::Error ? ImVec4(1, 0.45f, 0.4f, 1)
                     : e.level == LogLevel::Warning ? ImVec4(1, 0.8f, 0.4f, 1)
                     : e.level == LogLevel::Debug ? ImVec4(0.6f, 0.6f, 0.6f, 1)
                                                  : ImVec4(0.9f, 0.9f, 0.9f, 1);
        ImGui::TextColored(col, "%s", e.message.c_str());
    }
    if (logAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

void App::drawStatusBar() {
    ImGui::Separator();
    auto items = queue_->snapshot();
    size_t pending = 0, done = 0, failed = 0;
    const QueueItem* current = nullptr;
    for (auto& i : items) {
        if (i.state == JobState::Queued) ++pending;
        if (i.state == JobState::Done) ++done;
        if (i.state == JobState::Failed) ++failed;
        if (i.state == JobState::Running) current = &i;
    }
    // While Roblox refuses the account (warned / banned), "Check now" retries at once instead of at the next retry.
    if (rbx::OpenCloudClient::accountWaiting()) {
        bool checking = rbx::OpenCloudClient::accountCheckPending();
        ImGui::BeginDisabled(checking);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.75f, 0.4f, 1));
        if (ImGui::SmallButton(checking ? "Checking..." : "Check now")) rbx::OpenCloudClient::checkAccountNow();
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Asks Roblox right away whether your account can upload again (for example after you acknowledged a "
                              "warning on roblox.com), instead of waiting for the next automatic retry. If it is still moderated, "
                              "the map keeps waiting.");
        ImGui::SameLine();
    }
    if (current)
        ImGui::Text("Converting %s: %s (%.0f%%)", current->job.map.c_str(), current->stage.c_str(), current->progress * 100);
    else
        ImGui::TextUnformatted(queue_->isRunning() ? "Waiting for maps" : "Idle");
    if (size_t n = flagged_.pendingCount()) {
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - ImGui::GetFontSize() * 30);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.75f, 0.4f, 1));
        if (ImGui::SmallButton(std::format("{} flagged image(s) to review", n).c_str())) showFlagged_ = true;
        ImGui::PopStyleColor();
        ImGui::SameLine();
    } else {
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - ImGui::GetFontSize() * 18);
    }
    ImGui::TextDisabled("Queued %zu   Done %zu   Failed %zu", pending, done, failed);
}

void App::drawPopups() {
    if (openMessagePopup_) {
        ImGui::OpenPopup("Message");
        openMessagePopup_ = false;
    }
    if (openClearCachePopup_) {
        ImGui::OpenPopup("Clear caches");
        openClearCachePopup_ = false;
    }
    if (g_closeRequested && !quitConfirmed) {
        if (queue_->busy()) ImGui::OpenPopup("Quit");
        else quitConfirmed = true;
    }
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Message", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36);
        ImGui::TextUnformatted(popupMessage_.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button("OK", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Clear caches", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Decoded textures are cached to speed up conversions. Clearing them is safe.");
        if (ImGui::Button("Clear texture cache")) {
            std::error_code ec;
            fs::remove_all(cacheDirectory() / L"textures", ec);
            logInfo("Texture cache cleared");
            ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.75f, 0.4f, 1));
        ImGui::TextWrapped("The upload cache remembers which assets are already on Roblox. Clearing it makes every asset upload again.");
        ImGui::PopStyleColor();
        ImGui::BeginDisabled(queue_->busy());
        if (ImGui::Button("Clear upload cache")) {
            std::error_code ec;
            fs::remove(dataDirectory() / L"upload_cache.json", ec);
            logWarn("Upload cache file removed; restart the app to finish clearing it");
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Quit", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("A map is being converted. Quit anyway?\nQueued maps are kept for the next start.");
        if (ImGui::Button("Quit", ImVec2(120, 0))) {
            cancelAll();
            quitConfirmed = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep running", ImVec2(120, 0))) {
            g_closeRequested = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void applyStyle(float scale) {
    ImGui::GetStyle() = ImGuiStyle();
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    style.WindowRounding = 4;
    style.FrameRounding = 3;
    style.GrabRounding = 3;
    style.TabRounding = 3;
    style.ChildRounding = 3;
    style.PopupRounding = 4;
    style.FramePadding = ImVec2(8, 4);
    style.ItemSpacing = ImVec2(8, 6);
    style.CellPadding = ImVec2(6, 3);
    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.105f, 0.11f, 0.12f, 1);
    c[ImGuiCol_ChildBg] = ImVec4(0.105f, 0.11f, 0.12f, 1);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.13f, 0.14f, 0.15f, 1);
    c[ImGuiCol_Header] = ImVec4(0.20f, 0.36f, 0.58f, 0.55f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.24f, 0.42f, 0.66f, 0.80f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.26f, 0.46f, 0.72f, 1);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.36f, 0.58f, 0.65f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.46f, 0.72f, 1);
    c[ImGuiCol_ButtonActive] = ImVec4(0.18f, 0.32f, 0.52f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.17f, 0.18f, 0.20f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.22f, 0.24f, 0.27f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.15f, 0.16f, 0.18f, 1);
    c[ImGuiCol_TabHovered] = ImVec4(0.26f, 0.46f, 0.72f, 0.8f);
    c[ImGuiCol_TabSelected] = ImVec4(0.20f, 0.36f, 0.58f, 1);
    c[ImGuiCol_PlotHistogram] = ImVec4(0.30f, 0.60f, 0.95f, 1);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    style.ScaleAllSizes(scale);
}

void loadFonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const wchar_t* fontPaths[] = {L"C:\\Windows\\Fonts\\segoeui.ttf", L"C:\\Windows\\Fonts\\arial.ttf"};
    for (auto* fp : fontPaths)
        if (fs::exists(fp)) {
            io.Fonts->AddFontFromFileTTF(pathToUtf8(fp).c_str(), std::round(17.0f * scale), &cfg, io.Fonts->GetGlyphRangesDefault());
            return;
        }
    cfg.SizePixels = std::round(13.0f * scale);
    io.Fonts->AddFontDefault(&cfg);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ImGui_ImplWin32_EnableDpiAwareness();
    float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));

    // File log next to the settings for troubleshooting.
    {
        std::error_code ec;
        fs::create_directories(appDataDirectory(), ec);
        auto logFile = std::make_shared<FILE*>(_wfopen((appDataDirectory() / L"last_run.log").c_str(), L"w"));
        if (*logFile)
            Log::instance().addSink([logFile](const LogEntry& e) {
                std::fprintf(*logFile, "%s\n", e.message.c_str());
                std::fflush(*logFile);
            });
    }

    WNDCLASSEXW wc{sizeof(wc), CS_CLASSDC, wndProc, 0, 0, instance, LoadIconW(instance, L"IDI_APP"), LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr,
                   L"Source2ToRobloxWindow", nullptr};
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, L"IDI_APP", IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&wc);
    int w = static_cast<int>(1400 * scale), h = static_cast<int>(860 * scale);
    HWND hwnd = CreateWindowW(wc.lpszClassName, kAppTitleW, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, w, h, nullptr, nullptr,
                              instance, nullptr);
    // Title bar and taskbar icons in the sizes this monitor's DPI wants (the class icons are 96-DPI sizes).
    if (UINT dpi = GetDpiForWindow(hwnd)) {
        int bigSize = GetSystemMetricsForDpi(SM_CXICON, dpi), smallSize = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        if (auto icon = static_cast<HICON>(LoadImageW(instance, L"IDI_APP", IMAGE_ICON, bigSize, bigSize, 0)))
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        if (auto icon = static_cast<HICON>(LoadImageW(instance, L"IDI_APP", IMAGE_ICON, smallSize, smallSize, 0)))
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
    }
    // Use the DPI of the monitor the window actually opened on.
    if (float actual = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd); actual > 0 && std::abs(actual - scale) > 0.01f) {
        RECT rc;
        GetWindowRect(hwnd, &rc);
        SetWindowPos(hwnd, nullptr, rc.left, rc.top, static_cast<int>(1400 * actual), static_cast<int>(860 * actual), SWP_NOZORDER | SWP_NOACTIVATE);
        scale = actual;
    }
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    if (!createDevice(hwnd)) {
        cleanupDevice();
        MessageBoxW(nullptr, L"Could not create a Direct3D 11 device.", L"Source2ToRoblox", MB_ICONERROR);
        return 1;
    }
    ShowWindow(hwnd, showCmd == SW_HIDE ? SW_SHOWDEFAULT : showCmd);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    static std::string iniPath = pathToUtf8(appDataDirectory() / L"imgui.ini");
    io.IniFilename = iniPath.c_str();
    applyStyle(scale);
    loadFonts(scale);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    logInfo("{} started", kAppTitle);
    {
        App app(hwnd);
        bool done = false;
        while (!done) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (msg.message == WM_QUIT) done = true;
            }
            if (done) break;
            if (app.quitConfirmed) break;
            if (IsIconic(hwnd)) {
                Sleep(50);
                continue;
            }
            if (g_pendingDpiScale > 0 && std::abs(g_pendingDpiScale - scale) > 0.01f) {
                scale = g_pendingDpiScale;
                applyStyle(scale);
                loadFonts(scale);
                ImGui_ImplDX11_InvalidateDeviceObjects(); // font texture is rebuilt on the next frame
            }
            g_pendingDpiScale = 0;
            if (g_resizeWidth != 0 && g_resizeHeight != 0) {
                cleanupRenderTarget();
                g_swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
                g_resizeWidth = g_resizeHeight = 0;
                createRenderTarget();
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            const float clear[4] = {0.08f, 0.08f, 0.09f, 1};
            g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
            g_context->ClearRenderTargetView(g_rtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            g_swapChain->Present(1, 0);
        }
        app.saveNow();
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanupDevice();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    CoUninitialize();
    return 0;
}
