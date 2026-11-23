#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI XGCreateTextureComputer(const void* desc, void** computer_out) {
    (void)desc;
    XSX_LOG_STUB("xg_xs.dll", "XGCreateTextureComputer");
    if (computer_out) {
        *computer_out = nullptr;
    }
    return E_NOTIMPL;
}

HRESULT WINAPI XGSuggestSwizzleMode(const void* desc, unsigned int* mode_out) {
    (void)desc;
    XSX_LOG_STUB("xg_xs.dll", "XGSuggestSwizzleMode");
    if (mode_out) {
        *mode_out = 0; // XG_SWIZZLE_MODE_LINEAR
    }
    return S_OK;
}

} // extern "C"
