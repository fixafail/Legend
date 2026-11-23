#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI DStorageGetFactory(REFIID riid, void** ppv) {
    (void)riid;
    XSX_LOG_STUB("XCRDAPI.dll", "DStorageGetFactory");
    if (ppv) {
        *ppv = nullptr;
    }
    return E_NOTIMPL;
}

} // extern "C"
