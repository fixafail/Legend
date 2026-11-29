#pragma once

// PKT-27 (RA P1-02) made every GPU address the title passes through its command lists a title address: it resolves to
// the host buffer that holds it, or it is bound as a null view with a safety-net report. Tests that bind a buffer
// through a title command list therefore create it on the title device and bind its title address (as a title
// does); barriers, copies and Map use the native resource behind it.

#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>

namespace xsx::test {

struct TitleBuffer {
    void* xbox = nullptr;
    ID3D12Resource* native = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS va = 0ULL;
};

inline TitleBuffer CreateTitleBuffer(void* title_device, xsx::d3d::IXsxD3D12Diagnostics* diag, D3D12_HEAP_TYPE heap,
                                     UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    TitleBuffer t{};
    if (!title_device || !diag) return t;
    using CreateFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using VaFn = D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*);
    D3D12_HEAP_PROPERTIES hp{heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u},
                          D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    void** vt = *static_cast<void***>(title_device);
    if (FAILED(reinterpret_cast<CreateFn>(vt[0xD8 / sizeof(void*)])(title_device, &hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                                                     xsx::d3d::kIidID3D12Resource, &t.xbox)) || !t.xbox) {
        return {};
    }
    t.native = diag->UnwrapResourceNative(t.xbox);
    t.va = reinterpret_cast<VaFn>((*static_cast<void***>(t.xbox))[0x58 / sizeof(void*)])(t.xbox);
    return t;
}

inline void ReleaseTitleBuffer(TitleBuffer& t) {
    if (t.xbox) {
        using ReleaseFn = ULONG(WINAPI*)(void*);
        reinterpret_cast<ReleaseFn>((*static_cast<void***>(t.xbox))[0x10 / sizeof(void*)])(t.xbox);
    }
    t = {};
}

} // namespace xsx::test
