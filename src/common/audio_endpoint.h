#pragma once

#include "common/logger.h"
#include <mmdeviceapi.h>

namespace xsx::audio {
HRESULT WINAPI AudioCoCreateInstance(REFCLSID clsid, IUnknown* outer, DWORD context, REFIID iid, void** result);
XSX_CORE_API HRESULT CreateSoftwareAudioEndpoint(IMMDevice** result) noexcept;
HRESULT CreateSoftwareSpatialClient(REFIID iid, void** result) noexcept;
}
