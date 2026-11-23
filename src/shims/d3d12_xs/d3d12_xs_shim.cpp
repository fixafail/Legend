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
            XSX_LOG_INFO("d3d12_xs.dll", "Loaded System32 d3d12.dll for PKT-01 forwarding");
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
    (void)adapter;
    (void)creation_params;
    (void)riid;
    XSX_LOG_STUB("d3d12_xs.dll", "D3D12XboxCreateDevice");
    if (pp_device) {
        *pp_device = nullptr;
    }
    return E_NOTIMPL;
}

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(void* config) {
    (void)config;
    XSX_LOG_STUB("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX");
    return S_OK;
}

HRESULT WINAPI D3D12SerializeVersionedRootSignature(const void* root_signature,
                                                    void** blob,
                                                    void** error_blob) {
    XSX_LOG_STUB("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature");
    HMODULE d3d12 = GetDesktopD3D12();
    if (!d3d12) {
        return E_FAIL;
    }
    using Fn = HRESULT(WINAPI*)(const void*, void**, void**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature"));
    return fn ? fn(root_signature, blob, error_blob) : E_NOTIMPL;
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer(const void* src_data,
                                                    std::size_t src_data_size,
                                                    REFIID interface_iid,
                                                    void** pp_deserializer) {
    XSX_LOG_STUB("d3d12_xs.dll", "D3D12CreateRootSignatureDeserializer");
    HMODULE d3d12 = GetDesktopD3D12();
    if (!d3d12) {
        return E_FAIL;
    }
    using Fn = HRESULT(WINAPI*)(const void*, std::size_t, REFIID, void**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12CreateRootSignatureDeserializer"));
    return fn ? fn(src_data, src_data_size, interface_iid, pp_deserializer) : E_NOTIMPL;
}

} // extern "C"
