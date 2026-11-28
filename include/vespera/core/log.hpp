#pragma once
// Vespera - logging facade over spdlog.
//
// No global registry / default logger is used: a Logger instance is created
// explicitly (later owned by RuntimeContext) and passed by reference to the
// subsystems that need it. Async loggers own a private thread pool instead of
// spdlog's process-wide pool. A default-constructed Logger discards output.

#include "vespera/core/result.hpp"

#include <spdlog/spdlog.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace spdlog::details {
class thread_pool;
}

namespace vespera {

enum class LogLevel : uint8_t { Trace, Debug, Info, Warn, Error, Critical, Off };

struct LogConfig {
    std::string name{"vespera"};
    std::filesystem::path file_path{};     // empty -> no file sink
    bool truncate_file{true};
    bool console{false};                    // colored stdout sink
    bool debugger_output{false};            // OutputDebugString sink
    bool async{false};                      // private async thread pool
    std::size_t async_queue_size{8192};    // 1 .. 2^24, otherwise create() fails
    LogLevel level{LogLevel::Info};
    LogLevel flush_level{LogLevel::Warn};
    std::string pattern{"[%Y-%m-%d %H:%M:%S.%e] [%n] [%^%l%$] [tid %t] %v"};
};

class Logger {
public:
    Logger() = default; // null logger: every call is a cheap no-op
    ~Logger();
    Logger(Logger&&) noexcept;
    Logger& operator=(Logger&&) noexcept;
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Never throws: spdlog construction errors are reported via Result.
    [[nodiscard]] static Result<Logger> create(const LogConfig& config);

    [[nodiscard]] bool enabled() const noexcept { return static_cast<bool>(logger_); }
    void set_level(LogLevel level) noexcept;
    // Synchronous loggers flush immediately. For async loggers this only queues
    // a flush request; queued messages are guaranteed on disk once the Logger
    // is destroyed (the private pool drains before joining its thread).
    void flush() noexcept;

    template <typename... Args>
    void log(LogLevel level, spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept {
        if (!logger_) {
            return;
        }
        try {
            logger_->log(to_spdlog(level), fmt, std::forward<Args>(args)...);
        } catch (...) {
            // Logging must never take the host process down.
        }
    }

    template <typename... Args>
    void trace(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Trace, fmt, std::forward<Args>(args)...); }
    template <typename... Args>
    void debug(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Debug, fmt, std::forward<Args>(args)...); }
    template <typename... Args>
    void info(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Info, fmt, std::forward<Args>(args)...); }
    template <typename... Args>
    void warn(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Warn, fmt, std::forward<Args>(args)...); }
    template <typename... Args>
    void error(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Error, fmt, std::forward<Args>(args)...); }
    template <typename... Args>
    void critical(spdlog::format_string_t<Args...> fmt, Args&&... args) noexcept { log(LogLevel::Critical, fmt, std::forward<Args>(args)...); }

    [[nodiscard]] static spdlog::level::level_enum to_spdlog(LogLevel level) noexcept;

private:
    // Declaration order matters: the logger must be destroyed before the pool.
    std::shared_ptr<spdlog::details::thread_pool> pool_;
    std::shared_ptr<spdlog::logger> logger_;
};

} // namespace vespera
