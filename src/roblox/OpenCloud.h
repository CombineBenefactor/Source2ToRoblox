#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace s2r::rbx {

struct Creator {
    bool isGroup = false;
    std::string id; // decimal user or group id
    std::string key() const { return (isGroup ? "g" : "u") + id; }
};

class OpenCloudError : public std::runtime_error {
public:
    OpenCloudError(int status, const std::string& msg) : std::runtime_error(msg), status_(status) {}
    int status() const { return status_; }

private:
    int status_;
};

// Simple pacing limiter: at most `perMinute` calls per minute.
// Request queue pacing with additive-increase / multiplicative-decrease: starts below the documented limit, speeds up
// slowly while requests succeed and halves its rate (plus Roblox's retry-after) whenever Roblox answers 429.
class RateLimiter {
public:
    RateLimiter(const char* name, double maxPerMinute, double startPerMinute)
        : name_(name), minInterval_(60.0 / maxPerMinute), interval_(60.0 / startPerMinute) {}
    void acquire(const std::atomic<bool>* cancel = nullptr);
    void onSuccess();
    void onThrottled(double retryAfterSeconds); // 429: slow down and wait
    void onServerError();                       // 5xx / transport error: slow down a little
    double perMinute() const { return 60.0 / interval_; }
    size_t throttles() const { return throttles_; }

private:
    std::mutex mutex_;
    const char* name_;
    double minInterval_;
    double interval_;
    const double maxInterval_ = 30.0;
    int successes_ = 0;
    size_t throttles_ = 0;
    std::chrono::steady_clock::time_point next_ = std::chrono::steady_clock::now();
};

class OpenCloudClient {
public:
    explicit OpenCloudClient(std::string apiKey);
    ~OpenCloudClient();

    void setCancelFlag(const std::atomic<bool>* cancel) { cancel_ = cancel; }
    // Test runs: refuse every call that creates an asset or publishes, so nothing new reaches the account.
    void setNoNewAssets(bool on) { noNewAssets_ = on; }

    // While Roblox refuses requests because the account is warned, banned or otherwise moderated, every request waits
    // and retries (indefinitely, until it works or is cancelled) instead of failing. The handler is told when waiting
    // starts (with Roblox's message and the retry interval in minutes) and when requests work again.
    using AccountWaitHandler = std::function<void(bool waiting, const std::string& message, double retryMinutes)>;
    void setAccountWaitHandler(AccountWaitHandler handler) { accountHandler_ = std::move(handler); }

    // "Check now" (the app's button): every client waiting for the account retries its refused request at once instead
    // of at the next scheduled retry. accountWaiting(): some client is waiting; accountCheckPending(): a requested check
    // has not been answered yet (by Roblox refusing again, or accepting).
    static void checkAccountNow();
    static bool accountWaiting();
    static bool accountCheckPending();

    // Creates an asset (Image, Audio, Model, ...) and waits for the operation. Returns the asset id.
    // moderationState (optional) receives Roblox's moderation state of the new asset (e.g. "Approved", "Reviewing",
    // "Rejected"), when the response includes it.
    std::string createAsset(const std::string& assetType, const std::string& displayName, const std::string& description,
                            const Creator& creator, const std::vector<uint8_t>& file, const std::string& fileName,
                            const std::string& contentType, std::string* moderationState = nullptr);

    // Asset Delivery: downloads the content of an asset (needs legacy-asset:manage). Retries while it is processing.
    std::vector<uint8_t> downloadAsset(const std::string& assetId, int attempts = 12);

    // Publishes a place file. Returns the new version number (or 0 when unknown).
    int64_t publishPlace(const std::string& universeId, const std::string& placeId, const std::vector<uint8_t>& file, bool xml,
                         bool publish);

    // Quick credential check: returns an empty string on success, else an error message.
    std::string checkKey();

    // ---- Luau Execution on Roblox-hosted Team Create servers (Open Cloud "game-runtime") ----
    struct GameServer {
        std::string jobId;
        std::string serverType;
        std::string status;
        int64_t placeVersion = 0;
    };
    struct ServerTask {
        std::string id;
        std::string state;                // QUEUED, PROCESSING, COMPLETE, FAILED, CANCELLED
        std::vector<std::string> results; // the script's return values
        std::string errorCode, errorMessage;
        bool finished() const { return state == "COMPLETE" || state == "FAILED" || state == "CANCELLED"; }
    };
    std::vector<GameServer> listGameServers(const std::string& universeId, const std::string& placeId);
    GameServer createTeamCreateServer(const std::string& universeId, const std::string& placeId);
    std::optional<GameServer> getGameServer(const std::string& universeId, const std::string& placeId, const std::string& jobId);
    void stopGameServer(const std::string& universeId, const std::string& placeId, const std::string& jobId);
    ServerTask submitServerTask(const std::string& universeId, const std::string& placeId, const std::string& jobId,
                                const std::string& script, int timeoutSeconds);
    ServerTask getServerTask(const std::string& universeId, const std::string& placeId, const std::string& jobId, const std::string& taskId);
    std::vector<std::string> serverTaskLogs(const std::string& universeId, const std::string& placeId, const std::string& jobId,
                                            const std::string& taskId);

private:
    struct Result {
        int status = 0;
        std::string body;
        std::string retryAfter;
        std::string error;
    };
    Result send(const std::string& method, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
                const std::vector<uint8_t>& body, RateLimiter& limiter);
    Result sendWithRetry(const std::string& method, const std::string& url,
                         const std::vector<std::pair<std::string, std::string>>& headers, const std::vector<uint8_t>& body,
                         RateLimiter& limiter, int maxAttempts = 6);
    void sleepFor(double seconds);
    void sleepUntilRetry(double seconds); // like sleepFor, but "Check now" ends it early
    bool cancelled() const { return cancel_ && cancel_->load(); }
    void waitForAccount(const std::string& message);
    void accountWorks();

    AccountWaitHandler accountHandler_;
    std::mutex accountMutex_;
    std::atomic<bool> accountBlocked_{false};
    int accountWaits_ = 0;

    std::string apiKey_;
    const std::atomic<bool>* cancel_ = nullptr;
    bool noNewAssets_ = false;
    // Documented limits: asset creation 60/min, operations 300/min, asset delivery 1000/min, place publishing 30/min.
    RateLimiter createLimiter_{"asset uploads", 55, 30};
    RateLimiter pollLimiter_{"upload status", 240, 120};
    RateLimiter deliveryLimiter_{"asset downloads", 600, 200};
    RateLimiter publishLimiter_{"place publishing", 25, 10};
    RateLimiter serverLimiter_{"cloud servers", 40, 20};
};

} // namespace s2r::rbx
