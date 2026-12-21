#pragma once
// Sequential map conversion queue running on a background thread.
#include "convert/Converter.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace s2r {

enum class JobState { Queued, Running, Done, Failed, Cancelled };
const char* jobStateName(JobState s);

struct QueueItem {
    uint64_t id = 0;
    MapJob job;
    std::string gameName;
    JobState state = JobState::Queued;
    std::string stage;
    double progress = 0;
    double seconds = 0;
    ConvertResult result;
};

class JobQueue {
public:
    // `settings` is called when a job starts; the job uses that snapshot.
    explicit JobQueue(std::function<ConvertSettings()> settings);
    ~JobQueue();
    JobQueue(const JobQueue&) = delete;
    JobQueue& operator=(const JobQueue&) = delete;

    uint64_t add(const MapJob& job, const std::string& gameName);
    void remove(uint64_t id);          // removes a job that is not running
    void move(uint64_t id, int delta); // reorders queued jobs
    void retry(uint64_t id);           // re-queues a finished/failed/cancelled job
    void clearFinished();

    void setRunning(bool run);         // start/pause processing (the current job finishes)
    bool isRunning() const { return running_; }
    void cancelCurrent();
    bool busy() const { return busy_; }

    std::vector<QueueItem> snapshot() const;
    size_t pendingCount() const;

    // Called on the worker thread after each job.
    std::function<void(const QueueItem&)> onJobFinished;

private:
    void worker();

    std::function<ConvertSettings()> settings_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<QueueItem> items_;
    uint64_t nextId_ = 1;
    std::atomic<bool> running_{false};
    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_{false};
    bool quit_ = false;
    std::thread thread_;
};

} // namespace s2r
