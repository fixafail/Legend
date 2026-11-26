#include "common/logger.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace xsx {

namespace {

struct LoggerState {
    std::mutex mutex;
    std::ofstream file;
    bool file_initialized = false;
    bool console_enabled = true;
    std::wstring custom_path;
};

LoggerState& GetState() {
    static LoggerState state;
    return state;
}

const char* LevelToTag(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DBG ";
        case LogLevel::Info:  return "INFO";
        case LogLevel::Warn:  return "WARN";
        case LogLevel::Error: return "ERR ";
        case LogLevel::Stub:  return "STUB";
    }
    return "INFO";
}

void EnsureFileOpened(LoggerState& st) {
    if (st.file_initialized) {
        return;
    }
    st.file_initialized = true;

    std::filesystem::path target;
    if (!st.custom_path.empty()) {
        target = std::filesystem::path(st.custom_path);
    } else {
        wchar_t env_buf[MAX_PATH * 4]{};
        const DWORD env_n = GetEnvironmentVariableW(L"XSX_LOG_FILE", env_buf, static_cast<DWORD>(std::size(env_buf)));
        if (env_n > 0u && env_n < std::size(env_buf)) {
            target = std::filesystem::path(std::wstring(env_buf, env_n));
        } else {
            const DWORD sb_n = GetEnvironmentVariableW(L"XSX_SANDBOX_DIR", env_buf, static_cast<DWORD>(std::size(env_buf)));
            if (sb_n > 0u && sb_n < std::size(env_buf)) {
                target = std::filesystem::path(std::wstring(env_buf, sb_n)) / L"logs" / L"xsx_runtime.log";
            } else {
                HMODULE self_mod = nullptr;
                wchar_t mod_buf[MAX_PATH]{};
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(&EnsureFileOpened), &self_mod) &&
                    GetModuleFileNameW(self_mod, mod_buf, MAX_PATH) > 0u) {
                    target = std::filesystem::path(mod_buf).parent_path() / L"logs" / L"xsx_runtime.log";
                } else {
                    target = std::filesystem::current_path() / L"logs" / L"xsx_runtime.log";
                }
            }
        }
    }

    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    st.file.open(target, std::ios::out | std::ios::app);
}

} // namespace

XSX_CORE_API void SetLogConsoleEnabled(bool enabled) {
    auto& st = GetState();
    std::lock_guard lock(st.mutex);
    st.console_enabled = enabled;
}

XSX_CORE_API void SetLogFilePath(std::wstring_view path) {
    auto& st = GetState();
    std::lock_guard lock(st.mutex);
    if (st.file.is_open()) {
        st.file.close();
    }
    st.custom_path.assign(path);
    st.file_initialized = false;
}

XSX_CORE_API void LogMessage(LogLevel level, std::string_view module, std::string_view message) {
    const auto now = std::chrono::system_clock::now();
    const auto tt = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;

    std::tm tm_now{};
    localtime_s(&tm_now, &tt);

    std::ostringstream oss;
    oss << std::put_time(&tm_now, "%H:%M:%S")
        << '.' << std::setw(3) << std::setfill('0') << ms.count()
        << " [" << LevelToTag(level) << "]"
        << " [T" << std::setw(5) << std::setfill('0') << GetCurrentThreadId() << "]"
        << " [" << module << "] " << message << '\n';

    const std::string line = oss.str();

    auto& st = GetState();
    std::lock_guard lock(st.mutex);
    EnsureFileOpened(st);
    if (st.file.is_open()) {
        st.file << line;
        st.file.flush();
    }
    if (st.console_enabled) {
        std::fwrite(line.data(), 1, line.size(), stdout);
    }
}

XSX_CORE_API void FlushLogFile() noexcept {
    auto& st = GetState();
    std::lock_guard lock(st.mutex);
    if (st.file.is_open()) {
        st.file.flush();
    }
    if (st.console_enabled) {
        std::fflush(stdout);
    }
}

XSX_CORE_API bool ShouldLogStub(std::atomic<std::uint64_t>& hit_counter,
                                std::uint64_t max_verbose_hits,
                                std::uint64_t summary_interval) {
    const std::uint64_t hit = hit_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= max_verbose_hits) {
        return true;
    }
    return summary_interval > 0 && (hit % summary_interval) == 0;
}

} // namespace xsx
