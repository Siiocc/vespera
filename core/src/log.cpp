#include "vespera/core/log.hpp"

#include <spdlog/async.h>
#include <spdlog/async_logger.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <exception>
#include <string>
#include <vector>

namespace vespera {
namespace {
constexpr std::size_t kMaxAsyncQueue = std::size_t{1} << 24;
}

Logger::~Logger() {
    if (logger_) {
        try {
            logger_->flush();
        } catch (...) {
        }
    }
    logger_.reset(); // logger before pool (pool joins its worker thread)
    pool_.reset();
}

Logger::Logger(Logger&& other) noexcept
    : pool_(std::move(other.pool_)), logger_(std::move(other.logger_)) {}

Logger& Logger::operator=(Logger&& other) noexcept {
    if (this != &other) {
        logger_.reset();
        pool_.reset();
        pool_ = std::move(other.pool_);
        logger_ = std::move(other.logger_);
    }
    return *this;
}

spdlog::level::level_enum Logger::to_spdlog(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace: return spdlog::level::trace;
    case LogLevel::Debug: return spdlog::level::debug;
    case LogLevel::Info: return spdlog::level::info;
    case LogLevel::Warn: return spdlog::level::warn;
    case LogLevel::Error: return spdlog::level::err;
    case LogLevel::Critical: return spdlog::level::critical;
    case LogLevel::Off: return spdlog::level::off;
    }
    return spdlog::level::info;
}

void Logger::set_level(LogLevel level) noexcept {
    if (logger_) {
        logger_->set_level(to_spdlog(level));
    }
}

void Logger::flush() noexcept {
    if (!logger_) {
        return;
    }
    try {
        logger_->flush();
    } catch (...) {
    }
}

Result<Logger> Logger::create(const LogConfig& config) {
    try {
        std::vector<spdlog::sink_ptr> sinks;
        if (!config.file_path.empty()) {
            // filename_t is std::wstring (SPDLOG_WCHAR_FILENAMES) -> lossless Unicode paths.
            const spdlog::filename_t file_name =
                config.file_path.template string<spdlog::filename_t::value_type>();
            sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(file_name, config.truncate_file));
        }
        if (config.console) {
            sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
        }
        if (config.debugger_output) {
            sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
        }

        Logger out;
        if (config.async) {
            if (config.async_queue_size == 0 || config.async_queue_size > kMaxAsyncQueue) {
                return make_error(ErrorCode::InvalidArgument, "async_queue_size must be in [1, 2^24]");
            }
            const std::size_t queue = config.async_queue_size;
            out.pool_ = std::make_shared<spdlog::details::thread_pool>(queue, 1U);
            out.logger_ = std::make_shared<spdlog::async_logger>(
                config.name, sinks.begin(), sinks.end(), out.pool_, spdlog::async_overflow_policy::block);
        } else {
            out.logger_ = std::make_shared<spdlog::logger>(config.name, sinks.begin(), sinks.end());
        }
        out.logger_->set_pattern(config.pattern);
        out.logger_->set_level(to_spdlog(config.level));
        out.logger_->flush_on(to_spdlog(config.flush_level));
        return out;
    } catch (const std::exception& ex) {
        return make_error(ErrorCode::InternalError, std::string("logger creation failed: ") + ex.what());
    } catch (...) {
        return make_error(ErrorCode::InternalError, "logger creation failed");
    }
}

} // namespace vespera
