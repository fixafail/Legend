#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>
#include <mutex>

namespace {

HMODULE GetDesktopD3D12() {
    static std::once_flag once;
    static HMODULE hmod = nullptr;
    std::call_once(once, []() {
        hmod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (hmod) {
            XSX_LOG_INFO("d3d12_xs.dll", "Loaded System32 d3d12.dll");
        } else {
            XSX_LOG_ERROR("d3d12_xs.dll", "Failed to load System32 d3d12.dll");
        }
    });
    return hmod;
}

} // namespace

extern "C" {

HRESULT WINAPI D3D12XboxCreateDevice(void* adapter,
                                     const void* creation_params,
                                     REFIID riid,
                                     void** pp_device) {
    return xsx::d3d::CreateXboxDeviceObject(
        adapter,
        static_cast<const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*>(creation_params),
        riid,
        pp_device);
}

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(void* config) {
    if (!config) {
        return E_INVALIDARG;
    }
    const auto* cfg = static_cast<const xsx::d3d::D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION*>(config);
    xsx::d3d::SetVirtualMemoryConfig(*cfg);
    XSX_LOG_INFO("d3d12_xs.dll",
                 "D3D12ConfigureVirtualMemoryX num_page_tables=" + std::to_string(cfg->num_page_tables));
    return S_OK;
}

HRESULT WINAPI D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* root_signature,
                                                    ID3DBlob** blob,
                                                    ID3DBlob** error_blob) {
    HMODULE d3d12 = GetDesktopD3D12();
    if (!d3d12) {
        return E_FAIL;
    }
    using Fn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature"));
    return fn ? fn(root_signature, blob, error_blob) : E_NOTIMPL;
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer(LPCVOID src_data,
                                                    SIZE_T src_data_size,
                                                    REFIID interface_iid,
                                                    void** pp_deserializer) {
    HMODULE d3d12 = GetDesktopD3D12();
    if (!d3d12) {
        return E_FAIL;
    }
    using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12CreateRootSignatureDeserializer"));
    return fn ? fn(src_data, src_data_size, interface_iid, pp_deserializer) : E_NOTIMPL;
}

} // extern "C"
