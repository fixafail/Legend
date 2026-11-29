#pragma once

#include <d3d12.h>

namespace xsx::d3d {

enum class AllocationStorage { Committed, Placed, Reserved, External };

bool ColorTraceEnabled() noexcept;
bool ReadColorGuestDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc) noexcept;
void TraceColorView(const char* kind, ID3D12Resource* resource, const D3D12_RESOURCE_DESC& native_desc,
                    DXGI_FORMAT requested, DXGI_FORMAT effective, UINT64 handle) noexcept;
bool GpuAllocationTraceEnabled() noexcept;
void FlushGpuAllocationTrace() noexcept;
struct TracedTexturePlacement {
    UINT64 address{}, bytes{};
    UINT layout{}, flags{};
};
bool ReadTracedTexturePlacement(ID3D12Resource* resource, TracedTexturePlacement& placement) noexcept;
void TraceGpuResource(ID3D12Device* device, ID3D12Resource* resource, const char* source,
                      AllocationStorage storage = AllocationStorage::Committed,
                      UINT64 guest_va = 0, UINT64 guest_bytes = 0, ID3D12Heap* heap = nullptr, UINT64 heap_offset = 0,
                      const D3D12_RESOURCE_DESC* guest_desc = nullptr) noexcept;
void TraceGpuHeap(ID3D12Device* device, ID3D12Heap* heap, const char* source) noexcept;
void TraceGuestResourceRelease(ID3D12Resource* resource) noexcept;
void TraceGuestAliasingBarrier(ID3D12Resource* before, ID3D12Resource* after) noexcept;

} // namespace xsx::d3d
