#include "loader/veh_handler.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdio>

namespace xsx::veh {

namespace {

PVOID g_veh_handle = nullptr;

LONG CALLBACK ExceptionFilter(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord || !info->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // Handle CPUID / illegal instruction traps (e.g., CLWB on non-CLWB hosts) cleanly when live execution starts in PKT-02+.
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION && info->ContextRecord->Rip != 0) {
        const auto* ip = reinterpret_cast<const unsigned char*>(info->ContextRecord->Rip);
        // CLWB: 66 0F AE /6 (ModRM reg == 6)
        if (ip[0] == 0x66 && ip[1] == 0x0F && ip[2] == 0xAE && ((ip[3] & 0x38u) == 0x30u)) {
            info->ContextRecord->Rip += 4;
            XSX_LOG_WARN("VEH", "Emulated no-op CLWB instruction");
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf), "Unhandled exception 0x%08lX at RIP=0x%016llX",
                      code, static_cast<unsigned long long>(info->ContextRecord->Rip));
        XSX_LOG_ERROR("VEH", buf);
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void InstallVectoredExceptionHandler() {
    if (!g_veh_handle) {
        g_veh_handle = AddVectoredExceptionHandler(1, ExceptionFilter);
        XSX_LOG_INFO("VEH", "Vectored exception handler installed");
    }
}

void UninstallVectoredExceptionHandler() {
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
}

} // namespace xsx::veh
