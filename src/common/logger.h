#pragma once

#ifdef XSX_CORE_EXPORTS
#define XSX_CORE_API __declspec(dllexport)
#else
#define XSX_CORE_API __declspec(dllimport)
#endif

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace xsx {

enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
    Stub = 4,
};

XSX_CORE_API void SetLogConsoleEnabled(bool enabled);
XSX_CORE_API void SetLogFilePath(std::wstring_view path);
XSX_CORE_API void LogMessage(LogLevel level, std::string_view module, std::string_view message);
XSX_CORE_API void FlushLogFile() noexcept;
XSX_CORE_API bool ShouldLogStub(std::atomic<std::uint64_t>& hit_counter,
                                std::uint64_t max_verbose_hits = 5,
                                std::uint64_t summary_interval = 1000);

} // namespace xsx

#define XSX_LOG_INFO(mod, msg)  ::xsx::LogMessage(::xsx::LogLevel::Info, (mod), (msg))
#define XSX_LOG_WARN(mod, msg)  ::xsx::LogMessage(::xsx::LogLevel::Warn, (mod), (msg))
#define XSX_LOG_ERROR(mod, msg) ::xsx::LogMessage(::xsx::LogLevel::Error, (mod), (msg))
#define XSX_LOG_STUB(mod, fn)                                                                      \
    do {                                                                                           \
        static ::std::atomic<::std::uint64_t> xsx_stub_hits_{0};                                   \
        if (::xsx::ShouldLogStub(xsx_stub_hits_)) {                                                \
            const auto n_ = xsx_stub_hits_.load(::std::memory_order_relaxed);                      \
            ::xsx::LogMessage(::xsx::LogLevel::Stub, (mod),                                        \
                              ::std::string(fn) + " [STUB hit #" + ::std::to_string(n_) + "]");    \
        }                                                                                          \
    } while (0)
