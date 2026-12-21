#include "core/Log.h"

#include <chrono>

namespace s2r {

namespace {
double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
constexpr size_t kMaxEntries = 20000;
} // namespace

Log& Log::instance() {
    static Log log;
    return log;
}

Log::Log() : start_(nowSeconds()) {}

void Log::write(LogLevel level, std::string message) {
    if (level < minLevel_) return;
    LogEntry entry{level, std::move(message), nowSeconds() - start_};
    std::vector<Sink> sinks;
    {
        std::lock_guard lock(mutex_);
        if (entries_.size() >= kMaxEntries) {
            size_t drop = kMaxEntries / 4;
            entries_.erase(entries_.begin(), entries_.begin() + drop);
            dropped_ += drop;
        }
        entries_.push_back(entry);
        sinks = sinks_;
    }
    for (auto& sink : sinks) sink(entry);
}

void Log::addSink(Sink sink) {
    std::lock_guard lock(mutex_);
    sinks_.push_back(std::move(sink));
}

size_t Log::copyEntries(size_t sinceIndex, std::vector<LogEntry>& out) {
    std::lock_guard lock(mutex_);
    size_t first = sinceIndex < dropped_ ? dropped_ : sinceIndex;
    for (size_t i = first - dropped_; i < entries_.size(); ++i) out.push_back(entries_[i]);
    return dropped_ + entries_.size();
}

void Log::clear() {
    std::lock_guard lock(mutex_);
    dropped_ += entries_.size();
    entries_.clear();
}

} // namespace s2r
