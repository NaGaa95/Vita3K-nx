// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <util/log.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/dup_filter_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#ifdef __ANDROID__
#include <spdlog/sinks/android_sink.h>
#else
#include <spdlog/sinks/stdout_color_sinks.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <vector>

namespace logging {

#ifdef VITA3K_SWITCH32
static const fs::path &LOG_FILE_NAME = "vista.log"; // Vista's own folder, its own name
#else
static const fs::path &LOG_FILE_NAME = "vita3k.log";
#endif
static const char *LOG_PATTERN = "%^[%H:%M:%S.%e] |%L| [%!]: %v%$";
static constexpr size_t ASYNC_LOG_QUEUE_SIZE = 65536;
static std::vector<spdlog::sink_ptr> sinks;
static std::vector<spdlog::sink_ptr> file_sinks;
static std::shared_ptr<spdlog::sinks::dup_filter_sink_mt> s_root_sink;
static std::mutex s_logging_mutex;
static fs::path primary_log_path;
// Only ever holds a string literal, so reading it needs no allocation and stays
// valid however badly the heap has been damaged by the time terminate runs.
static std::atomic<const char *> g_crash_breadcrumb{ nullptr };
static bool file_logging_enabled = true;
static std::once_flag s_async_logging_once;
static std::once_flag s_terminate_handler_once;
static std::terminate_handler s_previous_terminate = nullptr;

static std::function<void(std::string, int)> s_log_callback;
static std::mutex s_log_callback_mutex;

static void register_log_exception_handler();
static void rebuild_default_logger();
static ExitCode add_sink_locked(const fs::path &log_path);

static void flush() {
    spdlog::details::registry::instance().flush_all();
}

static void terminate_handler() {
    try {
        auto eptr = std::current_exception();
        if (eptr) {
            std::rethrow_exception(eptr);
        } else {
            LOG_CRITICAL("Unhandled 'std::terminate()' call");
        }
    } catch (const std::exception &e) {
        LOG_CRITICAL("Unhandled C++ exception. {}", e.what());
    } catch (...) {
        LOG_CRITICAL("Unhandled C++ exception. UNKNOWN");
    }
    if (const char *stage = g_crash_breadcrumb.load(std::memory_order_relaxed))
        LOG_CRITICAL("Last recorded stage: {}", stage);
    flush();
    if (s_previous_terminate)
        s_previous_terminate();
    std::abort();
}

template <typename Mutex>
class callback_sink final : public spdlog::sinks::base_sink<Mutex> {
protected:
    void sink_it_(const spdlog::details::log_msg &msg) override {
        std::function<void(std::string, int)> callback;
        {
            const std::lock_guard<std::mutex> lock(s_log_callback_mutex);
            callback = s_log_callback;
        }

        if (!callback)
            return;

        spdlog::memory_buf_t formatted;
        spdlog::sinks::base_sink<Mutex>::formatter_->format(msg, formatted);
        callback(fmt::to_string(formatted), static_cast<int>(msg.level));
    }

    void flush_() override {};
};

using callback_sink_mt = callback_sink<std::mutex>;

void set_crash_breadcrumb(const char *stage) {
    g_crash_breadcrumb.store(stage, std::memory_order_relaxed);
}

void set_log_callback(std::function<void(std::string, int)> cb) {
    const std::lock_guard<std::mutex> lock(s_log_callback_mutex);
    s_log_callback = std::move(cb);
}

ExitCode init(const Root &root_paths, bool use_stdout) {
    {
        const std::lock_guard<std::mutex> lock(s_logging_mutex);
        s_root_sink.reset();
        sinks.clear();
        file_sinks.clear();
        primary_log_path = root_paths.get_log_path() / LOG_FILE_NAME;
        if (use_stdout)
#ifdef __ANDROID__
            sinks.push_back(std::make_shared<spdlog::sinks::android_sink_mt>("Vita3K"));
#else
            sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
#endif

#ifndef __ANDROID__
        sinks.push_back(std::make_shared<callback_sink_mt>());
#endif

        if (add_sink_locked(primary_log_path) != Success)
            return InitConfigFailed;
    }

    spdlog::set_error_handler([](const std::string &msg) {
        std::cerr << "spdlog error: " << msg << std::endl;
        assert(0);
    });

#ifdef _WIN32
    // set console codepage to UTF-8
    SetConsoleOutputCP(65001);
    SetConsoleTitle("Vita3K PSVita Emulator");
#endif

    std::call_once(s_terminate_handler_once, []() {
        register_log_exception_handler();
        // Publish the predecessor before making our handler callable.
        s_previous_terminate = std::get_terminate();
        std::set_terminate(terminate_handler);
    });
    return Success;
}

void set_level(spdlog::level::level_enum log_level) {
    spdlog::set_level(log_level);
}

static ExitCode add_sink_locked(const fs::path &log_path) {
    if (!file_logging_enabled) {
        if (!s_root_sink)
            rebuild_default_logger();
        return Success;
    }

    spdlog::sink_ptr file_sink;
    try {
        file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(log_path.native(), true);
    } catch (const spdlog::spdlog_ex &ex) {
        std::cerr << "File log initialization failed: " << ex.what() << std::endl;
        return InitConfigFailed;
    }
    file_sink->set_pattern(LOG_PATTERN);
    sinks.push_back(file_sink);
    file_sinks.push_back(file_sink);

    if (s_root_sink) {
        // Update the existing dup_filter_sink_mt in place (under its internal mutex)
        // instead of replacing and destroying the default logger while worker threads log.
        s_root_sink->add_sink(std::move(file_sink));
        return Success;
    }

#ifdef _MSC_VER
    sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#endif

    rebuild_default_logger();
    return Success;
}

ExitCode add_sink(const fs::path &log_path) {
    const std::lock_guard<std::mutex> lock(s_logging_mutex);
    return add_sink_locked(log_path);
}

ExitCode set_file_logging_enabled(bool enabled) {
    const std::lock_guard<std::mutex> lock(s_logging_mutex);
    if (file_logging_enabled == enabled)
        return Success;

    file_logging_enabled = enabled;
    if (enabled) {
        if (primary_log_path.empty())
            return Success;
        const ExitCode rc = add_sink_locked(primary_log_path);
        if (rc != Success)
            file_logging_enabled = false;
        return rc;
    }

    for (const auto &file_sink : file_sinks) {
        if (s_root_sink)
            s_root_sink->remove_sink(file_sink);
        sinks.erase(std::remove(sinks.begin(), sinks.end(), file_sink), sinks.end());
    }
    file_sinks.clear();
    if (!s_root_sink)
        rebuild_default_logger();
    return Success;
}

void rebuild_default_logger() {
#ifndef __SWITCH__
    // The Switch logger is synchronous (below); building the async pool there
    // would park an unused worker on a ~16 MB preallocated ring, dead weight on
    // a heap whose failure mode is fragmentation.
    std::call_once(s_async_logging_once, []() {
        spdlog::init_thread_pool(ASYNC_LOG_QUEUE_SIZE, 1);
    });
#endif

    auto duplicate_filter = std::make_shared<spdlog::sinks::dup_filter_sink_mt>(std::chrono::seconds(2));
    for (const auto &sink : sinks)
        duplicate_filter->add_sink(sink);
    s_root_sink = duplicate_filter;

#ifdef __SWITCH__
    // On Horizon a guest fault is delivered as a process-killing exception with no
    // chance to drain the async logging queue, so the last (and most important)
    // lines before a crash are lost. Keep logging synchronous, but flush only on
    // errors and once a second: flushing every line performs heavy SD-card I/O and
    // can race process teardown. An error flush also commits all earlier buffered lines.
    auto logger = std::make_shared<spdlog::logger>("vita3k logger", duplicate_filter);
#ifdef VITA3K_SWITCH32
    // A flush is an SD card write of a few ms, and a game that logs an error
    // per file it probes (Asphalt: Injection, thousands per load) stalled for
    // most of a minute flushing every line. Flush critical lines at once and
    // the rest once a second; the exit paths in main_switch.cpp flush as well,
    // so a crash loses at most the last second.
    logger->flush_on(spdlog::level::critical);
    static std::once_flag s_flush_every_once;
    std::call_once(s_flush_every_once, []() { spdlog::flush_every(std::chrono::seconds(1)); });
#else
    logger->flush_on(spdlog::level::err);
    static std::once_flag s_flush_every_once;
    std::call_once(s_flush_every_once, []() { spdlog::flush_every(std::chrono::seconds(1)); });
#endif
#else
    auto logger = std::make_shared<spdlog::async_logger>(
        "vita3k logger",
        duplicate_filter,
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
#endif
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_pattern(LOG_PATTERN);
#ifndef __SWITCH__
    spdlog::flush_on(spdlog::level::trace);
#endif
}

// log exceptions and flush log file on exceptions
#ifdef _WIN32
static LONG WINAPI exception_handler(PEXCEPTION_POINTERS pExp) noexcept {
    const unsigned ec = pExp->ExceptionRecord->ExceptionCode;
    switch (ec) {
    case EXCEPTION_ACCESS_VIOLATION:
        LOG_CRITICAL("Exception EXCEPTION_ACCESS_VIOLATION ({}). ", log_hex(ec));
        switch (pExp->ExceptionRecord->ExceptionInformation[0]) {
        case 0:
            LOG_CRITICAL("Read violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        case 1:
            LOG_CRITICAL("Write violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        case 8:
            LOG_CRITICAL("DEP violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        default:
            break;
        }
        break;
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        LOG_CRITICAL("Exception EXCEPTION_ARRAY_BOUNDS_EXCEEDED ({}). ", log_hex(ec));
        break;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        LOG_CRITICAL("Exception EXCEPTION_DATATYPE_MISALIGNMENT ({}). ", log_hex(ec));
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        LOG_CRITICAL("Exception EXCEPTION_FLT_DIVIDE_BY_ZERO ({}). ", log_hex(ec));
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        LOG_CRITICAL("Exception EXCEPTION_ILLEGAL_INSTRUCTION ({}). ", log_hex(ec));
        break;
    case EXCEPTION_IN_PAGE_ERROR:
        LOG_CRITICAL("Exception EXCEPTION_IN_PAGE_ERROR ({}). ", log_hex(ec));
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        LOG_CRITICAL("Exception EXCEPTION_INT_DIVIDE_BY_ZERO ({}). ", log_hex(ec));
        break;
    case EXCEPTION_PRIV_INSTRUCTION:
        LOG_CRITICAL("Exception EXCEPTION_PRIV_INSTRUCTION ({}). ", log_hex(ec));
        break;
    case EXCEPTION_STACK_OVERFLOW:
        LOG_CRITICAL("Exception EXCEPTION_STACK_OVERFLOW ({}). ", log_hex(ec));
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
    flush();
    return EXCEPTION_CONTINUE_SEARCH;
}

void register_log_exception_handler() {
    if (!AddVectoredExceptionHandler(0, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#else
void register_log_exception_handler() {}
#endif
} // namespace logging
