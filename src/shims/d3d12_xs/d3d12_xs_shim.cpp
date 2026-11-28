#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace {

std::string HrToHex(HRESULT hr) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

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
    // Scarlett-only root signature flags (bits >= 0x1000) have no desktop counterpart and make the
    // desktop serializer fail with E_INVALIDARG. Values in the GDKX ABI:
    //   0x01000000  root arguments through memory instead of user SGPRs (also the raytracing value)
    //   0x02000000  the second compute spill area for root arguments
    //   0x03000000  both, the console's internal DXR root signatures (XboxBvhBuilder.dll passes it)
    // They choose how the console hands root arguments to its own shader code. The translated shaders
    // read them through the desktop root signature, so only the desktop-defined bits are serialized.
    constexpr UINT kDesktopRootSignatureFlags = 0xFFFu;
    constexpr UINT kMemoryBasedRootAbi = 0x01000000u, kComputeSpillArea2 = 0x02000000u;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desktop_desc{};
    if (root_signature) {
        desktop_desc = *root_signature;
        UINT flags = 0u;
        switch (desktop_desc.Version) {
            case D3D_ROOT_SIGNATURE_VERSION_1_0: flags = static_cast<UINT>(desktop_desc.Desc_1_0.Flags); break;
            case D3D_ROOT_SIGNATURE_VERSION_1_1: flags = static_cast<UINT>(desktop_desc.Desc_1_1.Flags); break;
            case D3D_ROOT_SIGNATURE_VERSION_1_2: flags = static_cast<UINT>(desktop_desc.Desc_1_2.Flags); break;
            default: break;
        }
        if ((flags & ~kDesktopRootSignatureFlags) != 0u) {
            const auto kept = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(flags & kDesktopRootSignatureFlags);
            switch (desktop_desc.Version) {
                case D3D_ROOT_SIGNATURE_VERSION_1_0: desktop_desc.Desc_1_0.Flags = kept; break;
                case D3D_ROOT_SIGNATURE_VERSION_1_1: desktop_desc.Desc_1_1.Flags = kept; break;
                case D3D_ROOT_SIGNATURE_VERSION_1_2: desktop_desc.Desc_1_2.Flags = kept; break;
                default: break;
            }
            static std::atomic<std::uint32_t> console_flag_logs{0};
            if (console_flag_logs.fetch_add(1u, std::memory_order_relaxed) < 8u) {
                const UINT console = flags & ~kDesktopRootSignatureFlags;
                const UINT unknown = console & ~(kMemoryBasedRootAbi | kComputeSpillArea2);
                XSX_LOG_INFO("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature: console flags " +
                                                 HrToHex(static_cast<HRESULT>(console)) +
                                                 ((console & kMemoryBasedRootAbi) ? " (memory-based root ABI)" : "") +
                                                 ((console & kComputeSpillArea2) ? " (compute spill area 2)" : "") +
                                                 (unknown ? " (unknown bits " + HrToHex(static_cast<HRESULT>(unknown)) + ")" : std::string()) +
                                                 " not serialized for the desktop runtime");
            }
            root_signature = &desktop_desc;
        }
    }
    ID3DBlob* local_err = nullptr;
    HRESULT hr = xsx::d3d::SerializeRootSignatureWithAgility(
        root_signature, blob, error_blob ? error_blob : &local_err);
    if (hr == E_NOTIMPL) {
        HMODULE d3d12 = GetDesktopD3D12();
        if (!d3d12) {
            return E_FAIL;
        }
        using Fn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
        const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature"));
        if (!fn) {
            return E_NOTIMPL;
        }
        hr = fn(root_signature, blob, error_blob ? error_blob : &local_err);
        // Fallback nur falls kein Agility SDK verfuegbar ist und System-D3D12Core (z. B. 19041) 0xC00 ablehnt.
        constexpr UINT kDirectlyIndexedFlags = 0x400u | 0x800u;
        if (hr == E_INVALIDARG && root_signature &&
            (root_signature->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 ||
             root_signature->Version == D3D_ROOT_SIGNATURE_VERSION_1_2) &&
            (static_cast<UINT>(root_signature->Desc_1_1.Flags) & kDirectlyIndexedFlags) != 0u) {
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC stripped = *root_signature;
            if (stripped.Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
                stripped.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
                    static_cast<UINT>(stripped.Desc_1_1.Flags) & ~kDirectlyIndexedFlags);
            } else {
                stripped.Desc_1_2.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
                    static_cast<UINT>(stripped.Desc_1_2.Flags) & ~kDirectlyIndexedFlags);
            }
            if (error_blob && *error_blob) {
                (*error_blob)->Release();
                *error_blob = nullptr;
            }
            if (local_err) {
                local_err->Release();
                local_err = nullptr;
            }
            hr = fn(&stripped, blob, error_blob ? error_blob : &local_err);
            static std::atomic<std::uint32_t> strip_logs{0};
            if (strip_logs.fetch_add(1u, std::memory_order_relaxed) < 8u) {
                XSX_LOG_WARN("d3d12_xs.dll",
                             "D3D12SerializeVersionedRootSignature: HEAP_DIRECTLY_INDEXED-Flags vom System-Runtime abgelehnt, "
                             "Retry ohne Flags hr=" + HrToHex(hr));
            }
        }
    }
    if (FAILED(hr)) {
        static std::atomic<std::uint32_t> fail_logs{0};
        if (fail_logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
            ID3DBlob* err = error_blob ? *error_blob : local_err;
            std::string text = "D3D12SerializeVersionedRootSignature failed hr=" + HrToHex(hr);
            if (root_signature) {
                text += " ver=" + std::to_string(static_cast<unsigned>(root_signature->Version));
                if (root_signature->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
                    const auto& d = root_signature->Desc_1_1;
                    text += " params=" + std::to_string(d.NumParameters) + " samplers=" +
                            std::to_string(d.NumStaticSamplers) + " flags=" + HrToHex(static_cast<HRESULT>(d.Flags));
                }
            }
            if (err && err->GetBufferPointer() && err->GetBufferSize() > 0u) {
                text += " :: ";
                text.append(static_cast<const char*>(err->GetBufferPointer()),
                            strnlen(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize()));
            }
            XSX_LOG_WARN("d3d12_xs.dll", text);
        }
    }
    if (local_err) {
        local_err->Release();
    }
    return hr;
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer(LPCVOID src_data,
                                                    SIZE_T src_data_size,
                                                    REFIID interface_iid,
                                                    void** pp_deserializer) {
    const HRESULT ahr = xsx::d3d::CreateRootSignatureDeserializerWithAgility(
        src_data, src_data_size, interface_iid, pp_deserializer);
    if (ahr != E_NOTIMPL) {
        return ahr;
    }
    HMODULE d3d12 = GetDesktopD3D12();
    if (!d3d12) {
        return E_FAIL;
    }
    using Fn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    const auto fn = reinterpret_cast<Fn>(GetProcAddress(d3d12, "D3D12CreateRootSignatureDeserializer"));
    return fn ? fn(src_data, src_data_size, interface_iid, pp_deserializer) : E_NOTIMPL;
}

} // extern "C"
