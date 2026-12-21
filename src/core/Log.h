#pragma once
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace s2r {

enum class LogLevel { Debug, Info, Warning, Error };

struct LogEntry {
    LogLevel level;
    std::string message;
    double timeSeconds;
};

// Thread-safe log with an in-memory ring buffer (for the UI) and optional sinks.
class Log {
public:
    using Sink = std::function<void(const LogEntry&)>;

    static Log& instance();

    void write(LogLevel level, std::string message);
    void addSink(Sink sink);
    void setMinimumLevel(LogLevel level) { minLevel_ = level; }

    // Copies entries newer than `sinceIndex` (absolute index) into `out`; returns the next index.
    size_t copyEntries(size_t sinceIndex, std::vector<LogEntry>& out);
    void clear();

private:
    Log();
    std::mutex mutex_;
    std::vector<LogEntry> entries_;
    size_t dropped_ = 0;
    std::vector<Sink> sinks_;
    LogLevel minLevel_ = LogLevel::Debug;
    double start_;
};

template <typename... Args>
void logDebug(std::format_string<Args...> fmt, Args&&... args) {
    Log::instance().write(LogLevel::Debug, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void logInfo(std::format_string<Args...> fmt, Args&&... args) {
    Log::instance().write(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void logWarn(std::format_string<Args...> fmt, Args&&... args) {
    Log::instance().write(LogLevel::Warning, std::format(fmt, std::forward<Args>(args)...));
}
template <typename... Args>
void logError(std::format_string<Args...> fmt, Args&&... args) {
    Log::instance().write(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...));
}

} // namespace s2r
