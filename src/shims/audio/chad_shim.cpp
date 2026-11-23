#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI XDspActivate(void* context) {
    (void)context;
    XSX_LOG_STUB("chad.dll", "XDspActivate");
    return S_OK;
}

HRESULT WINAPI XDspDeactivate(void* context) {
    (void)context;
    XSX_LOG_STUB("chad.dll", "XDspDeactivate");
    return S_OK;
}

HRESULT WINAPI XDspConnectWithMaximumStreamLimit(unsigned int max_streams, void** handle_out) {
    (void)max_streams;
    XSX_LOG_STUB("chad.dll", "XDspConnectWithMaximumStreamLimit");
    if (handle_out) {
        *handle_out = reinterpret_cast<void*>(0x43484144ULL);
    }
    return S_OK;
}

HRESULT WINAPI XDspDisconnect(void* handle) {
    (void)handle;
    XSX_LOG_STUB("chad.dll", "XDspDisconnect");
    return S_OK;
}

HRESULT WINAPI XDspSubmitCommand(void* handle, const void* cmd, unsigned int size) {
    (void)handle;
    (void)cmd;
    (void)size;
    XSX_LOG_STUB("chad.dll", "XDspSubmitCommand");
    return S_OK;
}

} // extern "C"
