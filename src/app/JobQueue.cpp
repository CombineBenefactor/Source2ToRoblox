#include "app/JobQueue.h"

#include "core/Log.h"
#include "core/Util.h"

#include <algorithm>
#include <chrono>

namespace s2r {

const char* jobStateName(JobState s) {
    switch (s) {
    case JobState::Queued: return "Queued";
    case JobState::Running: return "Running";
    case JobState::Done: return "Done";
    case JobState::Failed: return "Failed";
    case JobState::Cancelled: return "Cancelled";
    }
    return "?";
}

JobQueue::JobQueue(std::function<ConvertSettings()> settings) : settings_(std::move(settings)) {
    thread_ = std::thread([this] { worker(); });
}

JobQueue::~JobQueue() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
        cancel_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

uint64_t JobQueue::add(const MapJob& job, const std::string& gameName) {
    std::lock_guard lock(mutex_);
    QueueItem item;
    item.id = nextId_++;
    item.job = job;
    item.gameName = gameName;
    items_.push_back(std::move(item));
    cv_.notify_all();
    return items_.back().id;
}

void JobQueue::remove(uint64_t id) {
    std::lock_guard lock(mutex_);
    std::erase_if(items_, [&](const QueueItem& i) { return i.id == id && i.state != JobState::Running; });
}

void JobQueue::move(uint64_t id, int delta) {
    std::lock_guard lock(mutex_);
    auto it = std::find_if(items_.begin(), items_.end(), [&](const QueueItem& i) { return i.id == id; });
    if (it == items_.end()) return;
    auto idx = static_cast<ptrdiff_t>(it - items_.begin());
    auto target = std::clamp<ptrdiff_t>(idx + delta, 0, static_cast<ptrdiff_t>(items_.size()) - 1);
    if (target == idx) return;
    QueueItem item = std::move(items_[static_cast<size_t>(idx)]);
    items_.erase(items_.begin() + idx);
    items_.insert(items_.begin() + target, std::move(item));
}

void JobQueue::retry(uint64_t id) {
    std::lock_guard lock(mutex_);
    for (auto& i : items_)
        if (i.id == id && i.state != JobState::Running && i.state != JobState::Queued) {
            i.state = JobState::Queued;
            i.stage.clear();
            i.progress = 0;
            i.result = {};
        }
    cv_.notify_all();
}

void JobQueue::clearFinished() {
    std::lock_guard lock(mutex_);
    std::erase_if(items_, [](const QueueItem& i) { return i.state == JobState::Done || i.state == JobState::Cancelled; });
}

void JobQueue::setRunning(bool run) {
    running_ = run;
    cv_.notify_all();
}

void JobQueue::cancelCurrent() { cancel_ = true; }

std::vector<QueueItem> JobQueue::snapshot() const {
    std::lock_guard lock(mutex_);
    return items_;
}

size_t JobQueue::pendingCount() const {
    std::lock_guard lock(mutex_);
    return static_cast<size_t>(std::count_if(items_.begin(), items_.end(), [](const QueueItem& i) {
        return i.state == JobState::Queued || i.state == JobState::Running;
    }));
}

void JobQueue::worker() {
    for (;;) {
        uint64_t id = 0;
        MapJob job;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] {
                if (quit_) return true;
                if (!running_) return false;
                return std::any_of(items_.begin(), items_.end(), [](const QueueItem& i) { return i.state == JobState::Queued; });
            });
            if (quit_) return;
            auto it = std::find_if(items_.begin(), items_.end(), [](const QueueItem& i) { return i.state == JobState::Queued; });
            it->state = JobState::Running;
            it->stage = "Starting";
            it->progress = 0;
            id = it->id;
            job = it->job;
            cancel_ = false;
        }
        busy_ = true;
        ConvertSettings settings = settings_();
        ConvertProgress progress;
        progress.cancel = &cancel_;
        progress.report = [&](const std::string& stage, double fraction) {
            std::lock_guard lock(mutex_);
            for (auto& i : items_)
                if (i.id == id) {
                    i.stage = stage;
                    i.progress = std::clamp(fraction, 0.0, 1.0);
                }
        };
        logInfo("=== Converting {} ===", job.map);
        auto t0 = std::chrono::steady_clock::now();
        ConvertResult result;
        try {
            result = convertMap(job, settings, progress);
        } catch (const std::exception& e) {
            result.error = e.what();
        }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        QueueItem finished;
        {
            std::lock_guard lock(mutex_);
            for (auto& i : items_)
                if (i.id == id) {
                    i.result = result;
                    i.seconds = secs;
                    i.state = result.ok ? JobState::Done : (result.cancelled ? JobState::Cancelled : JobState::Failed);
                    i.stage = result.ok ? "Done" : (result.cancelled ? "Cancelled" : result.error);
                    i.progress = result.ok ? 1.0 : i.progress;
                    finished = i;
                }
        }
        busy_ = false;
        if (result.ok)
            logInfo("Finished {} in {:.1f}s: {}", job.map, secs, pathToUtf8(result.placeFile));
        else if (result.cancelled)
            logWarn("Cancelled {}", job.map);
        else
            logError("Failed {}: {}", job.map, result.error);
        if (onJobFinished) onJobFinished(finished);
    }
}

} // namespace s2r
