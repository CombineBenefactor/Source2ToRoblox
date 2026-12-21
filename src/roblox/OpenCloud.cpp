#include "roblox/OpenCloud.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/Util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <format>
#include <random>
#include <thread>

namespace s2r::rbx {

using json = nlohmann::json;

void RateLimiter::acquire(const std::atomic<bool>* cancel) {
    std::chrono::steady_clock::time_point slot;
    {
        std::lock_guard lock(mutex_);
        auto now = std::chrono::steady_clock::now();
        slot = std::max(now, next_);
        next_ = slot + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(interval_));
    }
    while (std::chrono::steady_clock::now() < slot) {
        if (cancel && cancel->load()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void RateLimiter::onSuccess() {
    std::lock_guard lock(mutex_);
    // Additive increase: after a run of successes, shorten the interval by 5% (never past the documented limit).
    if (++successes_ >= 8 && interval_ > minInterval_) {
        interval_ = std::max(minInterval_, interval_ * 0.95);
        successes_ = 0;
    }
}

void RateLimiter::onThrottled(double retryAfterSeconds) {
    std::lock_guard lock(mutex_);
    ++throttles_;
    successes_ = 0;
    interval_ = std::min(maxInterval_, interval_ * 2.0); // multiplicative decrease
    auto t = std::chrono::steady_clock::now() +
             std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(retryAfterSeconds));
    next_ = std::max(next_, t);
    logInfo("Roblox rate limit reached for {}: pausing {:.0f}s, continuing at {:.0f} per minute", name_, retryAfterSeconds, 60.0 / interval_);
}

void RateLimiter::onServerError() {
    std::lock_guard lock(mutex_);
    successes_ = 0;
    interval_ = std::min(maxInterval_, interval_ * 1.25);
}

namespace {
// "Check now": requests made (by the app) and the last request a check result answered; clients currently waiting.
std::atomic<uint64_t> g_checkRequests{0};
std::atomic<uint64_t> g_checkAnswered{0};
std::atomic<int> g_waitingClients{0};
} // namespace

OpenCloudClient::OpenCloudClient(std::string apiKey) : apiKey_(trim(apiKey)) {}

OpenCloudClient::~OpenCloudClient() {
    if (accountBlocked_.load()) --g_waitingClients; // cancelled while waiting
}

void OpenCloudClient::checkAccountNow() { ++g_checkRequests; }
bool OpenCloudClient::accountWaiting() { return g_waitingClients.load() > 0; }
bool OpenCloudClient::accountCheckPending() { return g_checkRequests.load() != g_checkAnswered.load(); }

void OpenCloudClient::sleepUntilRetry(double seconds) {
    const uint64_t seen = g_checkRequests.load();
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(seconds * 1000));
    while (std::chrono::steady_clock::now() < end) {
        if (cancelled()) throw OpenCloudError(0, "cancelled");
        if (g_checkRequests.load() != seen) {
            logInfo("Checking the Roblox account now (Check now)");
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void OpenCloudClient::sleepFor(double seconds) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(seconds * 1000));
    while (std::chrono::steady_clock::now() < end) {
        if (cancelled()) throw OpenCloudError(0, "cancelled");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

OpenCloudClient::Result OpenCloudClient::send(const std::string& method, const std::string& url,
                                              const std::vector<std::pair<std::string, std::string>>& headers,
                                              const std::vector<uint8_t>& body, RateLimiter& limiter) {
    limiter.acquire(cancel_);
    if (cancelled()) throw OpenCloudError(0, "cancelled");
    HttpRequest req;
    req.method = method;
    req.url = url;
    req.headers = headers;
    req.headers.emplace_back("x-api-key", apiKey_);
    req.body = body;
    HttpResponse r = httpSend(req);
    Result res;
    res.status = r.status;
    res.body = r.text();
    res.retryAfter = r.header("retry-after");
    if (res.retryAfter.empty()) res.retryAfter = r.header("x-ratelimit-reset");
    res.error = r.error;
    return res;
}

namespace {
// Roblox refuses API calls for an account that is warned (until the warning is acknowledged on roblox.com), banned
// or otherwise moderated. Their error text is not documented, so it is recognised by its wording.
bool isAccountModeration(int status, const std::string& body) {
    if (status != 400 && status != 401 && status != 403 && status != 409 && status != 423) return false;
    std::string b = toLower(body);
    auto has = [&](const char* w) { return b.find(w) != std::string::npos; };
    if (has("banned") || has("suspended") || has("terminated") || has("good standing") || has("account is locked") ||
        has("account locked") || has("deleted account"))
        return true;
    // "moderated" alone can also mean an asset's name or description was filtered: that is not about the account.
    bool aboutAccount = has("account") || has("user is") || has("creator is");
    bool aboutAssetText = has("name") || has("description") || has("filter") || has("text");
    return has("moderat") && aboutAccount && !aboutAssetText;
}

std::string shortMessage(const std::string& body) {
    try {
        auto j = json::parse(body);
        if (j.contains("message") && j["message"].is_string()) return j["message"].get<std::string>();
        if (j.contains("errors") && j["errors"].is_array() && !j["errors"].empty()) return j["errors"][0].value("message", body);
    } catch (...) {
    }
    return body.size() > 200 ? body.substr(0, 200) : body;
}
} // namespace

void OpenCloudClient::waitForAccount(const std::string& message) {
    int n;
    {
        std::lock_guard lock(accountMutex_);
        if (!accountBlocked_.exchange(true)) {
            ++g_waitingClients;
            accountWaits_ = 0;
            logWarn("Roblox refuses requests for this account ({}). Waiting until it works again: if you were warned, "
                    "acknowledge the warning on roblox.com; if you were banned, the queue continues when the ban ends.",
                    message);
        }
        n = ++accountWaits_;
    }
    g_checkAnswered.store(g_checkRequests.load()); // Roblox refused again: that answers a pending "Check now"
    double minutes = std::min(10.0, 1.0 + n); // 2, 3, 4 ... 10 minutes between checks
    if (accountHandler_) accountHandler_(true, message, minutes);
    sleepUntilRetry(minutes * 60.0);
}

void OpenCloudClient::accountWorks() {
    if (!accountBlocked_.load()) return;
    std::lock_guard lock(accountMutex_);
    if (accountBlocked_.exchange(false)) {
        --g_waitingClients;
        g_checkAnswered.store(g_checkRequests.load());
        logInfo("Roblox accepts requests for this account again; continuing.");
        if (accountHandler_) accountHandler_(false, {}, 0);
    }
}

OpenCloudClient::Result OpenCloudClient::sendWithRetry(const std::string& method, const std::string& url,
                                                       const std::vector<std::pair<std::string, std::string>>& headers,
                                                       const std::vector<uint8_t>& body, RateLimiter& limiter, int maxAttempts) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    double backoff = 2.0;
    for (int attempt = 1;; ++attempt) {
        Result r = send(method, url, headers, body, limiter);
        if (isAccountModeration(r.status, r.body)) {
            waitForAccount(shortMessage(r.body));
            attempt = 0;
            continue;
        }
        if (r.status >= 200 && r.status < 300) accountWorks();
        bool retryable = r.status == 0 || r.status == 429 || r.status >= 500;
        if (!retryable) limiter.onSuccess();
        if (!retryable || attempt >= maxAttempts) return r;
        double wait = backoff;
        if (r.status == 429) {
            wait = 10.0;
            if (auto ra = parseDouble(r.retryAfter); ra && *ra > 0) wait = std::min(120.0, *ra + 0.5);
            limiter.onThrottled(wait);
        } else {
            limiter.onServerError();
        }
        wait += std::uniform_real_distribution<double>(0, 1.0)(rng);
        logDebug("Open Cloud {} {} -> {} {}; retrying in {:.1f}s", method, url, r.status, r.error, wait);
        sleepFor(wait);
        backoff = std::min(60.0, backoff * 2);
    }
}

namespace {
std::string errorMessage(const std::string& body) {
    try {
        auto j = json::parse(body);
        if (j.contains("message")) return j["message"].get<std::string>();
        if (j.contains("errors") && j["errors"].is_array() && !j["errors"].empty()) return j["errors"][0].value("message", body);
        if (j.contains("error") && j["error"].is_object()) return j["error"].value("message", body);
    } catch (...) {
    }
    return body.size() > 400 ? body.substr(0, 400) : body;
}

std::string idString(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
    return {};
}
} // namespace

std::string OpenCloudClient::createAsset(const std::string& assetType, const std::string& displayName,
                                         const std::string& description, const Creator& creator, const std::vector<uint8_t>& file,
                                         const std::string& fileName, const std::string& contentType, std::string* moderationState) {
    if (apiKey_.empty()) throw OpenCloudError(401, "No Open Cloud API key configured");
    if (noNewAssets_) throw OpenCloudError(0, "not in the upload history (cache-only run, nothing is uploaded)");
    for (;;) { // repeats only when the operation failed because the account is moderated
    if (creator.id.empty()) throw OpenCloudError(400, "No creator (user or group id) configured");
    json request = {
        {"assetType", assetType},
        {"displayName", displayName.substr(0, 50)},
        {"description", description.substr(0, 1000)},
        {"creationContext", {{"creator", creator.isGroup ? json{{"groupId", creator.id}} : json{{"userId", creator.id}}}}},
    };
    MultipartBuilder mp;
    mp.addField("request", request.dump());
    mp.addFile("fileContent", fileName, contentType, file);
    std::string ctype = mp.contentType();
    auto body = mp.finish();

    Result r = sendWithRetry("POST", "https://apis.roblox.com/assets/v1/assets", {{"Content-Type", ctype}}, body, createLimiter_);
    if (r.status < 200 || r.status >= 300)
        throw OpenCloudError(r.status, std::format("Create {} '{}' failed ({}): {}", assetType, displayName, r.status,
                                                   r.status ? errorMessage(r.body) : r.error));
    json op = json::parse(r.body, nullptr, false);
    if (op.is_discarded()) throw OpenCloudError(r.status, "Create asset: invalid JSON response");

    std::string opId = op.value("operationId", "");
    if (opId.empty()) {
        std::string path = op.value("path", "");
        auto slash = path.rfind('/');
        if (slash != std::string::npos) opId = path.substr(slash + 1);
    }
    double wait = 0.5;
    bool retryCreate = false;
    for (int poll = 0; poll < 120; ++poll) {
        if (op.value("done", false)) {
            if (op.contains("error")) {
                std::string err = op["error"].dump();
                if (isAccountModeration(403, err)) {
                    waitForAccount(op["error"].value("message", err));
                    retryCreate = true;
                    break;
                }
                throw OpenCloudError(400, "Asset operation failed: " + err);
            }
            const json& resp = op["response"];
            if (moderationState && resp.contains("moderationResult") && resp["moderationResult"].is_object())
                *moderationState = resp["moderationResult"].value("moderationState", std::string());
            std::string id = resp.contains("assetId") ? idString(resp["assetId"]) : std::string();
            if (id.empty() && resp.contains("path")) {
                std::string p = resp["path"].get<std::string>();
                id = p.substr(p.rfind('/') + 1);
            }
            if (id.empty()) throw OpenCloudError(500, "Asset operation finished without an asset id: " + op.dump());
            return id;
        }
        if (opId.empty()) throw OpenCloudError(500, "Create asset: no operation id in response: " + r.body);
        sleepFor(wait);
        wait = std::min(5.0, wait * 1.5);
        Result pr = sendWithRetry("GET", "https://apis.roblox.com/assets/v1/operations/" + opId, {}, {}, pollLimiter_);
        if (pr.status < 200 || pr.status >= 300)
            throw OpenCloudError(pr.status, std::format("Poll operation failed ({}): {}", pr.status, errorMessage(pr.body)));
        op = json::parse(pr.body, nullptr, false);
        if (op.is_discarded()) throw OpenCloudError(500, "Poll operation: invalid JSON");
    }
    if (retryCreate) continue;
    throw OpenCloudError(504, "Timed out waiting for asset operation " + opId);
    }
}

std::vector<uint8_t> OpenCloudClient::downloadAsset(const std::string& assetId, int attempts) {
    double wait = 2.0;
    for (int a = 1;; ++a) {
        Result r = sendWithRetry("GET", "https://apis.roblox.com/asset-delivery-api/v1/assetId/" + assetId, {}, {}, deliveryLimiter_);
        if (r.status >= 200 && r.status < 300) {
            json j = json::parse(r.body, nullptr, false);
            std::string location = j.is_object() ? j.value("location", "") : "";
            if (!location.empty()) {
                HttpRequest dl;
                dl.url = location;
                dl.headers = {{"Accept-Encoding", "gzip"}};
                HttpResponse d = httpSend(dl);
                if (d.ok() && !d.body.empty()) return d.body;
                logDebug("Asset {} download from CDN failed ({} {})", assetId, d.status, d.error);
            }
        } else if (r.status == 401 || r.status == 403) {
            throw OpenCloudError(r.status, std::format("Asset Delivery denied ({}): {}. The API key needs the legacy-asset:manage scope.",
                                                       r.status, errorMessage(r.body)));
        }
        if (a >= attempts)
            throw OpenCloudError(r.status, std::format("Asset Delivery failed for {} ({}): {}", assetId, r.status, errorMessage(r.body)));
        sleepFor(wait);
        wait = std::min(20.0, wait * 1.6);
    }
}

int64_t OpenCloudClient::publishPlace(const std::string& universeId, const std::string& placeId, const std::vector<uint8_t>& file,
                                      bool xml, bool publish) {
    if (noNewAssets_) throw OpenCloudError(0, "publishing is off in a cache-only run");
    std::string url = std::format("https://apis.roblox.com/universes/v1/{}/places/{}/versions?versionType={}", universeId, placeId,
                                  publish ? "Published" : "Saved");
    Result r = sendWithRetry("POST", url, {{"Content-Type", xml ? "application/xml" : "application/octet-stream"}}, file,
                             publishLimiter_, 4);
    if (r.status < 200 || r.status >= 300)
        throw OpenCloudError(r.status, std::format("Place publish failed ({}): {}", r.status, r.status ? errorMessage(r.body) : r.error));
    json j = json::parse(r.body, nullptr, false);
    if (j.is_object() && j.contains("versionNumber")) return j["versionNumber"].get<int64_t>();
    return 0;
}

std::string OpenCloudClient::checkKey() {
    if (apiKey_.empty()) return "No API key";
    // Introspection endpoint: returns key info for valid keys.
    HttpRequest req;
    req.method = "POST";
    req.url = "https://apis.roblox.com/api-keys/v1/introspect";
    req.headers = {{"Content-Type", "application/json"}};
    std::string body = json{{"apiKey", apiKey_}}.dump();
    req.body.assign(body.begin(), body.end());
    HttpResponse r = httpSend(req);
    if (r.status == 0) return "Network error: " + r.error;
    if (!r.ok()) return std::format("Key check failed ({}): {}", r.status, errorMessage(r.text()));
    try {
        json j = json::parse(r.text());
        std::string scopes;
        if (j.contains("scopes"))
            for (auto& s : j["scopes"]) {
                std::string n = s.value("name", "");
                if (!scopes.empty()) scopes += ", ";
                scopes += n;
            }
        logInfo("API key OK. Scopes: {}", scopes.empty() ? j.dump() : scopes);
    } catch (...) {
    }
    return {};
}

// ============================================================================
// Luau Execution on Team Create game servers
// ============================================================================

namespace {
std::string lastSegment(const std::string& path, const std::string& after) {
    auto i = path.rfind(after);
    if (i == std::string::npos) return {};
    std::string rest = path.substr(i + after.size());
    auto slash = rest.find('/');
    return slash == std::string::npos ? rest : rest.substr(0, slash);
}

OpenCloudClient::GameServer parseServer(const json& j) {
    OpenCloudClient::GameServer g;
    g.jobId = lastSegment(j.value("path", std::string()), "game-servers/");
    g.serverType = j.value("serverType", std::string());
    g.status = j.value("status", std::string());
    if (j.contains("placeVersion") && j["placeVersion"].is_number()) g.placeVersion = j["placeVersion"].get<int64_t>();
    return g;
}

OpenCloudClient::ServerTask parseTask(const json& j) {
    OpenCloudClient::ServerTask t;
    t.id = lastSegment(j.value("path", std::string()), "tasks/");
    t.state = j.value("state", std::string());
    if (j.contains("output") && j["output"].is_object() && j["output"].contains("results"))
        for (auto& r : j["output"]["results"]) t.results.push_back(r.is_string() ? r.get<std::string>() : r.dump());
    if (j.contains("error") && j["error"].is_object()) {
        t.errorCode = j["error"].value("code", std::string());
        t.errorMessage = j["error"].value("message", std::string());
    }
    return t;
}

std::string runtimeBase(const std::string& u, const std::string& p) {
    return std::format("https://apis.roblox.com/game-runtime/v1/universes/{}/places/{}/game-servers", u, p);
}
} // namespace

std::vector<OpenCloudClient::GameServer> OpenCloudClient::listGameServers(const std::string& universeId, const std::string& placeId) {
    std::vector<GameServer> out;
    std::string token;
    for (int page = 0; page < 20; ++page) {
        std::string url = runtimeBase(universeId, placeId) + (token.empty() ? "" : "?pageToken=" + token);
        Result r = sendWithRetry("GET", url, {}, {}, serverLimiter_);
        if (r.status != 200) throw OpenCloudError(r.status, std::format("Listing cloud servers failed ({}): {}", r.status, errorMessage(r.body)));
        json j = json::parse(r.body, nullptr, false);
        if (j.contains("gameServers"))
            for (auto& g : j["gameServers"]) out.push_back(parseServer(g));
        token = j.value("nextPageToken", std::string());
        if (token.empty()) break;
    }
    return out;
}

OpenCloudClient::GameServer OpenCloudClient::createTeamCreateServer(const std::string& universeId, const std::string& placeId) {
    std::string body = json{{"serverType", "TEAM_CREATE"}}.dump();
    Result r = sendWithRetry("POST", runtimeBase(universeId, placeId), {{"Content-Type", "application/json"}},
                             std::vector<uint8_t>(body.begin(), body.end()), serverLimiter_);
    if (r.status < 200 || r.status >= 300)
        throw OpenCloudError(r.status, std::format("Starting a cloud edit server failed ({}): {}", r.status, errorMessage(r.body)));
    return parseServer(json::parse(r.body, nullptr, false));
}

std::optional<OpenCloudClient::GameServer> OpenCloudClient::getGameServer(const std::string& universeId, const std::string& placeId,
                                                                           const std::string& jobId) {
    Result r = sendWithRetry("GET", runtimeBase(universeId, placeId) + "/" + jobId, {}, {}, serverLimiter_);
    if (r.status == 404) return std::nullopt; // still registering
    if (r.status != 200) throw OpenCloudError(r.status, std::format("Reading the cloud server failed ({}): {}", r.status, errorMessage(r.body)));
    return parseServer(json::parse(r.body, nullptr, false));
}

void OpenCloudClient::stopGameServer(const std::string& universeId, const std::string& placeId, const std::string& jobId) {
    Result r = sendWithRetry("DELETE", runtimeBase(universeId, placeId) + "/" + jobId, {}, {}, serverLimiter_);
    if (r.status != 200 && r.status != 204 && r.status != 404)
        logWarn("Stopping the cloud server failed ({}): {}", r.status, errorMessage(r.body));
}

OpenCloudClient::ServerTask OpenCloudClient::submitServerTask(const std::string& universeId, const std::string& placeId,
                                                              const std::string& jobId, const std::string& script, int timeoutSeconds) {
    std::string body = json{{"script", script}, {"timeoutSeconds", timeoutSeconds}}.dump();
    Result r = sendWithRetry("POST", runtimeBase(universeId, placeId) + "/" + jobId + "/tasks", {{"Content-Type", "application/json"}},
                             std::vector<uint8_t>(body.begin(), body.end()), serverLimiter_);
    if (r.status < 200 || r.status >= 300)
        throw OpenCloudError(r.status, std::format("Submitting a cloud task failed ({}): {}", r.status, errorMessage(r.body)));
    return parseTask(json::parse(r.body, nullptr, false));
}

OpenCloudClient::ServerTask OpenCloudClient::getServerTask(const std::string& universeId, const std::string& placeId, const std::string& jobId,
                                                           const std::string& taskId) {
    Result r = sendWithRetry("GET", runtimeBase(universeId, placeId) + "/" + jobId + "/tasks/" + taskId, {}, {}, serverLimiter_);
    if (r.status != 200) throw OpenCloudError(r.status, std::format("Reading a cloud task failed ({}): {}", r.status, errorMessage(r.body)));
    return parseTask(json::parse(r.body, nullptr, false));
}

std::vector<std::string> OpenCloudClient::serverTaskLogs(const std::string& universeId, const std::string& placeId, const std::string& jobId,
                                                         const std::string& taskId) {
    std::vector<std::string> out;
    Result r = sendWithRetry("GET", runtimeBase(universeId, placeId) + "/" + jobId + "/tasks/" + taskId + "/logs", {}, {}, serverLimiter_);
    if (r.status != 200) return out;
    json j = json::parse(r.body, nullptr, false);
    if (j.contains("gameServerLogs"))
        for (auto& e : j["gameServerLogs"]) out.push_back(e.value("message", std::string()));
    return out;
}

} // namespace s2r::rbx
