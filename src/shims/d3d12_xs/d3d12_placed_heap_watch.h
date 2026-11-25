#pragma once

#include "shader/scarlett_root_abi.h"

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

namespace xsx::d3d {

struct GuestView;

struct PlacedHeapWatchStats {
    std::uint64_t registered_heaps = 0;
    std::uint64_t write_watch_capable_heaps = 0;
    std::uint64_t sync_calls = 0;
    std::uint64_t idle_fast_exits = 0;
    std::uint64_t dirty_pages_observed = 0;
    std::uint64_t fallback_scans = 0;
    std::uint64_t descriptors_materialized = 0;
};

struct PlacedMaterializeCallbacks {
    void* user_ctx = nullptr;
    ID3D12Device* native_dev = nullptr;
    void (*forget_descriptor)(void* user_ctx, std::uint64_t handle, bool cleared) noexcept = nullptr;
    void (*write_portable_view)(void* ctx, SIZE_T dest, const GuestView& view) = nullptr;
    ID3D12Resource* (*resolve_resource)(std::uint64_t gpu_va, std::uint64_t* byte_offset_out) noexcept = nullptr;
    void (*create_srv)(void* user_ctx,
                       ID3D12Resource* nat_res,
                       const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                       std::uint64_t native_cpu_handle) noexcept = nullptr;
    bool (*resolve_tsharp_srv)(void* user_ctx,
                               const xsx::shader::DecodedGfx10ImageDesc& dimg,
                               std::uint64_t native_cpu_handle,
                               const void* heap_owner,
                               std::uint32_t slot_index) noexcept = nullptr;
};

void RegisterPlacedDescHeapWatched(const void* owner,
                                   D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                                   std::uint64_t placed_base,
                                   std::uint64_t placed_size,
                                   std::uint32_t placed_stride,
                                   std::uint64_t native_cpu_base,
                                   std::uint64_t native_cpu_size,
                                   std::uint32_t native_incr) noexcept;

void UnregisterPlacedDescHeapWatched(const void* owner) noexcept;

std::uint64_t TranslatePlacedDescCpuHandle(std::uint64_t handle_or_va, bool mark_api_written = true) noexcept;

bool LookupPlacedHeapGpuTranslation(const void* owner,
                                    std::uint64_t placed_or_gpu_handle,
                                    std::uint64_t native_gpu_begin,
                                    std::uint64_t native_gpu_end,
                                    std::uint32_t native_incr,
                                    std::uint64_t& out_native_gpu_handle,
                                    std::uint32_t& out_slot_index) noexcept;

void SyncPlacedDescriptorHeapWatched(const void* owner,
                                     D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                                     const PlacedMaterializeCallbacks& cb) noexcept;

bool UseTableRangeSync(const void* owner) noexcept;
void MaterializeRawView(const void* owner, const PlacedMaterializeCallbacks& cb, UINT slot,
                        SIZE_T dest, const std::uint32_t* words) noexcept;

PlacedHeapWatchStats GetPlacedHeapWatchStats() noexcept;
void ResetPlacedHeapWatchStats() noexcept;

} // namespace xsx::d3d
