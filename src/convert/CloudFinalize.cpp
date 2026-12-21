#include "convert/CloudFinalize.h"

#include "core/Log.h"
#include "EmbeddedCloudFinalize.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>
#include <thread>

namespace s2r {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kStepBudgetSeconds = 230;  // work per task; tasks may run for at most 5 minutes
constexpr int kMaxRoundsPerStep = 60;

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("Cancelled") {}
};

std::string library() {
    return std::string(reinterpret_cast<const char*>(embedded::kCloudFinalizeScript), embedded::kCloudFinalizeScriptSize);
}

std::string luaString(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n' || c == '\r') continue;
        out += c;
    }
    return out + "\"";
}

// One Team Create server of the place, used for a series of tasks.
class Session {
public:
    Session(rbx::OpenCloudClient& cloud, const CloudFinalizeOptions& o) : cloud_(cloud), o_(o) {}
    ~Session() {
        try {
            close();
        } catch (...) {
        }
    }

    bool startedHere() const { return started_; }

    void open() {
        for (auto& s : cloud_.listGameServers(o_.universeId, o_.placeId)) {
            if (s.serverType == "TEAM_CREATE" && !s.jobId.empty()) {
                jobId_ = s.jobId;
                logInfo("Using the Team Create server that is already running on place {} ({})", o_.placeId, s.status);
                return;
            }
        }
        auto s = cloud_.createTeamCreateServer(o_.universeId, o_.placeId);
        if (s.jobId.empty()) throw std::runtime_error("Roblox did not return an id for the new cloud edit server");
        jobId_ = s.jobId;
        started_ = true;
        startTime_ = Clock::now();
        logInfo("Started a cloud edit server on place {} ({})", o_.placeId, s.status);
        // It can take a few seconds before the server is known.
        for (int i = 0; i < 30; ++i) {
            if (auto g = cloud_.getGameServer(o_.universeId, o_.placeId, jobId_)) {
                logInfo("Cloud edit server is {}", g->status.empty() ? "registered" : g->status);
                return;
            }
            sleep(3);
        }
    }

    void close() {
        if (started_ && !jobId_.empty()) {
            cloud_.stopGameServer(o_.universeId, o_.placeId, jobId_);
            logInfo("Stopped the cloud edit server");
        }
        started_ = false;
        jobId_.clear();
    }

    json run(const std::string& step, int budgetSeconds) {
        std::string script = library() + std::format("\nreturn S2R_Run({}, {}, {{ buildId = {}, live = {}, unions = {} }})\n",
                                                     luaString(step), budgetSeconds, luaString(o_.buildId),
                                                     o_.publishLive ? "true" : "false", o_.unions ? "true" : "false");
        int timeout = std::min(300, budgetSeconds + 60);
        rbx::OpenCloudClient::ServerTask task;
        auto submitDeadline = Clock::now() + std::chrono::seconds(180);
        for (;;) {
            checkCancel();
            try {
                task = cloud_.submitServerTask(o_.universeId, o_.placeId, jobId_, script, timeout);
                break;
            } catch (const rbx::OpenCloudError& e) {
                // A server that was just started may not accept tasks yet.
                bool fresh = started_ && Clock::now() - startTime_ < std::chrono::seconds(240);
                bool transient = e.status() == 404 || e.status() == 409 || e.status() == 423 || e.status() == 425 || e.status() >= 500 ||
                                 (e.status() == 400 && fresh);
                if (!transient || Clock::now() > submitDeadline) throw;
                logInfo("Waiting for the cloud edit server ({})", e.what());
                sleep(5);
            }
        }
        if (task.id.empty()) throw std::runtime_error("Roblox did not return an id for the cloud task");
        auto end = Clock::now() + std::chrono::seconds(timeout + 180);
        while (!task.finished()) {
            sleep(2.5);
            task = cloud_.getServerTask(o_.universeId, o_.placeId, jobId_, task.id);
            if (Clock::now() > end) throw std::runtime_error(std::format("Cloud step '{}' did not finish in time", step));
        }
        if (task.state != "COMPLETE") {
            std::string detail = task.errorMessage.empty() ? task.errorCode : task.errorMessage;
            auto logs = cloud_.serverTaskLogs(o_.universeId, o_.placeId, jobId_, task.id);
            for (size_t i = logs.size() > 5 ? logs.size() - 5 : 0; i < logs.size(); ++i) detail += "\n  " + logs[i];
            throw std::runtime_error(std::format("Cloud step '{}' {}: {}", step, task.state, detail));
        }
        if (task.results.empty()) throw std::runtime_error(std::format("Cloud step '{}' returned nothing", step));
        json j = json::parse(task.results[0], nullptr, false);
        if (j.is_discarded() || !j.is_object())
            throw std::runtime_error(std::format("Cloud step '{}' returned unexpected output: {}", step, task.results[0].substr(0, 300)));
        return j;
    }

    void sleep(double seconds) {
        auto end = Clock::now() + std::chrono::milliseconds(static_cast<int64_t>(seconds * 1000));
        while (Clock::now() < end) {
            checkCancel();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    void checkCancel() const {
        if (o_.cancel && o_.cancel->load()) throw Cancelled();
    }

private:
    rbx::OpenCloudClient& cloud_;
    const CloudFinalizeOptions& o_;
    std::string jobId_;
    bool started_ = false;
    Clock::time_point startTime_ = Clock::now();
};

int number(const json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<int>() : 0;
}

std::string text(const json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

} // namespace

CloudFinalizeResult cloudFinalize(rbx::OpenCloudClient& cloud, const CloudFinalizeOptions& o) {
    CloudFinalizeResult result;
    auto report = [&](const std::string& stage, double f) {
        if (o.report) o.report(stage, f);
    };
    try {
        report("Starting a cloud edit server", 0.0);
        Session session(cloud, o);
        session.open();

        // The server must have loaded the version that was just published.
        json info = session.run("info", 60);
        if (!o.buildId.empty() && !info.value("matches", false)) {
            if (!session.startedHere())
                throw std::runtime_error(
                    "A Team Create session is open on this place and it still has an older version loaded. Close the place in "
                    "Studio (everyone in Team Create), wait a minute and convert again.");
            // A freshly started server should have the new version; give Roblox a moment and try once more.
            session.close();
            session.sleep(15);
            session.open();
            info = session.run("info", 60);
            if (!info.value("matches", false))
                throw std::runtime_error(std::format("The cloud edit server loaded a different version of the place (map '{}'), "
                                                     "not the one just published.", text(info, "map")));
        }
        logInfo("Cloud edit server has {} loaded: {} union groups, {} MeshParts waiting for PBR, {} for collision",
                text(info, "map"), number(info, "unionGroups"), number(info, "pendingAppearances"), number(info, "pendingCollision"));

        struct Step {
            const char* name;
            const char* label;
            double from, to;
            bool enabled;
        };
        const Step steps[] = {
            {"sun", "Aligning the sun", 0.05, 0.08, true},
            {"meshes", "Resolving meshes", 0.08, 0.15, true},
            {"collisions", "Building mesh collisions", 0.15, 0.35, true},
            {"pbr", "Creating SurfaceAppearances", 0.35, 0.65, o.pbr},
            {"unions", "Building unions", 0.65, 0.92, true},
        };
        for (const Step& s : steps) {
            if (!s.enabled) continue;
            int first = -1;
            json last;
            for (int round = 0; round < kMaxRoundsPerStep; ++round) {
                double done = 0;
                if (first > 0) done = 1.0 - std::clamp(number(last, "remaining") / static_cast<double>(first), 0.0, 1.0);
                report(s.label, s.from + (s.to - s.from) * done);
                last = session.run(s.name, kStepBudgetSeconds);
                if (!text(last, "error").empty()) logWarn("Cloud step '{}': {}", s.name, text(last, "error"));
                if (first < 0) first = number(last, "remaining") + std::max(1, number(last, "fixed") + number(last, "created") + number(last, "made"));
                if (last.value("done", false)) break;
            }
            std::string note = std::format("{}: {}", s.name, last.dump());
            logInfo("Cloud {}", note);
            result.notes.push_back(note);
            if (!text(last, "lastError").empty()) logWarn("Cloud step '{}' last error: {}", s.name, text(last, "lastError"));
        }

        report("Saving the place", 0.94);
        json saved = session.run("save", 120);
        result.saved = saved.value("saved", false);
        if (!result.saved) {
            std::string err = text(saved, "error");
            throw std::runtime_error("SavePlaceAsync failed: " + err +
                                     (err.find("403") != std::string::npos || err.find("ermission") != std::string::npos
                                          ? " (the API key needs the universe:write and universe:publish scopes)"
                                          : ""));
        }
        logInfo("Saved the finished place to place {} as a {} version", o.placeId, o.publishLive ? "published" : "saved");
        session.close();
        result.ok = true;
        report("Finished on Roblox", 1.0);
    } catch (const Cancelled&) {
        result.error = "Cancelled";
    } catch (const std::exception& e) {
        result.error = e.what();
    }
    return result;
}

std::string cloudRunStep(rbx::OpenCloudClient& cloud, const CloudFinalizeOptions& o, const std::string& step) {
    Session session(cloud, o);
    session.open();
    json j = session.run(step, step == "info" || step == "probe" ? 90 : kStepBudgetSeconds);
    session.close();
    return j.dump(2);
}

} // namespace s2r
