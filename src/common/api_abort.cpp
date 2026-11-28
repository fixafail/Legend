#include "common/api_abort.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

namespace xsx {

std::size_t FormatUnimplementedApi(char* out, std::size_t capacity, std::string_view interface_name,
                                   unsigned slot, std::string_view method, const void* caller) noexcept {
    if (!out || !capacity) return 0;
    char module[MAX_PATH] = "<unknown>";
    std::uintptr_t rva = reinterpret_cast<std::uintptr_t>(caller);
    HMODULE owner = nullptr;
    if (caller && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     static_cast<LPCWSTR>(caller), &owner) && owner) {
        char path[MAX_PATH]{};
        if (const auto n = GetModuleFileNameA(owner, path, MAX_PATH); n && n < MAX_PATH) {
            const char* name = path;
            for (const char* p = path; *p; ++p) {
                if (*p == '\\' || *p == '/') name = p + 1;
            }
            std::snprintf(module, sizeof(module), "%s", name);
        }
        rva -= reinterpret_cast<std::uintptr_t>(owner);
    }
    const int written = std::snprintf(out, capacity,
        "Unimplemented guest API: %.*s slot %u (+0x%X) %.*s, called from %s+0x%llX",
        static_cast<int>(interface_name.size()), interface_name.data(), slot, slot * 8u,
        static_cast<int>(method.size()), method.data(), module, static_cast<unsigned long long>(rva));
    if (written < 0) {
        out[0] = '\0';
        return 0;
    }
    return static_cast<std::size_t>(written) < capacity ? static_cast<std::size_t>(written) : capacity - 1;
}

void AbortUnimplementedApi(std::string_view interface_name, unsigned slot, std::string_view method,
                           const void* caller) noexcept {
    char message[512];
    FormatUnimplementedApi(message, sizeof(message), interface_name, slot, method, caller);
    LogMessage(LogLevel::Error, "ABI", message);
    FlushLogFile();
    OutputDebugStringA(message);
    // The stop stays visible when the log console is disabled.
    if (const HANDLE err = GetStdHandle(STD_ERROR_HANDLE); err && err != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const auto length = static_cast<DWORD>(std::strlen(message));
        WriteFile(err, message, length, &written, nullptr);
        WriteFile(err, "\r\n", 2, &written, nullptr);
    }
    TerminateProcess(GetCurrentProcess(), kUnimplementedApiExit);
    // TerminateProcess does not return for the current process.
    for (;;) Sleep(INFINITE);
}

} // namespace xsx
