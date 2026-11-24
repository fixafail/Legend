#include "shims/xcrdapi/dstorage_runtime.h"
#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI DStorageGetFactory(REFIID riid, void** ppv) {
    XSX_LOG_INFO("XCRDAPI.dll", "DStorageGetFactory called");
    return xsx::ds::GetFactorySingleton(riid, ppv);
}

} // extern "C"
