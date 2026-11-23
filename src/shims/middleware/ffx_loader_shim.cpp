#include "common/logger.h"

#include <cstdint>

extern "C" {

std::uint32_t ffxConfigure(void* desc) {
    (void)desc;
    XSX_LOG_STUB("amd_fidelityfx_loader_xbox.dll", "ffxConfigure");
    return 1; // FFX_API_RETURN_ERROR
}

std::uint32_t ffxCreateContext(void** context, void* desc, const void* mem_cb) {
    (void)desc; (void)mem_cb;
    XSX_LOG_STUB("amd_fidelityfx_loader_xbox.dll", "ffxCreateContext");
    if (context) {
        *context = nullptr;
    }
    return 1;
}

std::uint32_t ffxDestroyContext(void** context, const void* mem_cb) {
    (void)context; (void)mem_cb;
    XSX_LOG_STUB("amd_fidelityfx_loader_xbox.dll", "ffxDestroyContext");
    return 0;
}

std::uint32_t ffxDispatch(void** context, const void* desc) {
    (void)context; (void)desc;
    XSX_LOG_STUB("amd_fidelityfx_loader_xbox.dll", "ffxDispatch");
    return 1;
}

std::uint32_t ffxQuery(void** context, void* desc) {
    (void)context; (void)desc;
    XSX_LOG_STUB("amd_fidelityfx_loader_xbox.dll", "ffxQuery");
    return 1;
}

} // extern "C"
