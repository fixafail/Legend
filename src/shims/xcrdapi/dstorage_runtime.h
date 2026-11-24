#pragma once

#include "shims/xcrdapi/dstorage_types.h"

namespace xsx::ds {

HRESULT GetFactorySingleton(REFIID riid, void** ppv);
void ShutdownDirectStorageRuntime();

} // namespace xsx::ds
