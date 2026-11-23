#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI XApuConnect(void** handle_out) {
    XSX_LOG_STUB("xapu.dll", "XApuConnect");
    if (handle_out) {
        *handle_out = reinterpret_cast<void*>(0x58415055ULL);
    }
    return S_OK;
}

HRESULT WINAPI XApuDisconnect(void* handle) {
    (void)handle;
    XSX_LOG_STUB("xapu.dll", "XApuDisconnect");
    return S_OK;
}

HRESULT WINAPI XApuEnqueueCommand(void* handle, const void* cmd, unsigned int size) {
    (void)handle;
    (void)cmd;
    (void)size;
    XSX_LOG_STUB("xapu.dll", "XApuEnqueueCommand");
    return S_OK;
}

HRESULT WINAPI XApuGetResultCount(void* handle, unsigned int* count_out) {
    (void)handle;
    XSX_LOG_STUB("xapu.dll", "XApuGetResultCount");
    if (count_out) {
        *count_out = 0;
    }
    return S_OK;
}

HRESULT WINAPI XApuDequeueResult(void* handle, void* result_out, unsigned int* size_out) {
    (void)handle;
    (void)result_out;
    XSX_LOG_STUB("xapu.dll", "XApuDequeueResult");
    if (size_out) {
        *size_out = 0;
    }
    return S_FALSE;
}

} // extern "C"
