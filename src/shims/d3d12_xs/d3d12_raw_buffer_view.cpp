#include "shims/d3d12_xs/d3d12_raw_buffer_view.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"

#include <algorithm>
#include <cstring>

namespace xsx::d3d {

UINT AlignRawBufferView(UINT64& first_dword, UINT& count) noexcept {
    constexpr UINT alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT / sizeof(UINT);
    const auto prefix = static_cast<UINT>(first_dword % alignment);
    first_dword -= prefix;
    count = static_cast<UINT>((std::min)(UINT64(UINT_MAX), UINT64(count) + prefix));
    return prefix * sizeof(UINT);
}

bool MakeRawBufferRange(UINT64 resource_bytes, UINT64 start, UINT64 size,
                        UINT64& first_dword, UINT& count, UINT& displacement) noexcept {
    resource_bytes -= resource_bytes % sizeof(UINT);
    if (start >= resource_bytes) return false;
    const UINT64 end = start + (size ? (std::min)(size, resource_bytes - start) : resource_bytes - start);
    const UINT64 aligned = start - start % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
    const UINT64 end_dword = end / sizeof(UINT) + (end % sizeof(UINT) != 0);
    first_dword = aligned / sizeof(UINT);
    if (end_dword > resource_bytes / sizeof(UINT) || end_dword - first_dword > UINT_MAX) return false;
    count = static_cast<UINT>(end_dword - first_dword);
    displacement = static_cast<UINT>(start - aligned);
    return true;
}

bool ClipBufferView(UINT64 bytes, UINT64 stride, UINT64 first, UINT& count) noexcept {
    if (!stride || first >= bytes / stride) return false;
    const UINT64 available = bytes / stride - first;
    if (!count || count > available)
        count = static_cast<UINT>((std::min)(available, UINT64(0x7FFFFFFF)));
    return true;
}

HRESULT RawBufferOffsets::Initialize(ID3D12Device* device, UINT count) noexcept {
    if (!device || !count) return E_INVALIDARG;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = UINT64(count) * sizeof(UINT);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer_));
    if (FAILED(hr)) return hr;
    TraceGpuResource(device, buffer_.Get(), "descriptor.raw_offsets");
    const D3D12_RANGE no_read{};
    void* data = nullptr;
    hr = buffer_->Map(0, &no_read, &data);
    if (FAILED(hr)) return hr;
    mapped_ = static_cast<UINT*>(data);
    std::memset(mapped_, 0, static_cast<SIZE_T>(desc.Width));
    count_ = count;
#ifdef XSX_ENABLE_TRACE_OP
    if (ProducerUavProbeEnabled()) {
        try { probe_slots = std::make_shared<ProducerUavSlots>(count); }
        catch (const std::bad_alloc&) {} // The GPU heap stays usable if the optional CPU observation cannot allocate.
    }
#endif
    address_ = buffer_->GetGPUVirtualAddress();
    return S_OK;
}

} // namespace xsx::d3d
