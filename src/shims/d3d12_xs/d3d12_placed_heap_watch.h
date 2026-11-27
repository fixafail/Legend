#pragma once

#include "shader/scarlett_root_abi.h"

#include <d3d12.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace xsx::d3d {

struct GuestView;
struct TextureDescriptorUses;

inline constexpr std::uint64_t kPlacedHeapEffectiveCap = 960000ULL;
inline constexpr std::uint64_t kPlacedHeapRetailKeep = 393216ULL;

inline std::uint64_t PlacedDescriptorEffectiveCap(std::uint64_t native_count) noexcept {
    return (native_count >= kPlacedHeapEffectiveCap) ? kPlacedHeapEffectiveCap : native_count;
}

inline std::uint64_t PlacedDescriptorFoldKeep(std::uint64_t cap) noexcept {
    return (cap >= kPlacedHeapEffectiveCap) ? kPlacedHeapRetailKeep : (cap / 2ULL);
}

inline std::uint32_t FoldPlacedDescriptorSlot(std::uint64_t logical_slot,
                                              std::uint64_t native_count) noexcept {
    const std::uint64_t cap = PlacedDescriptorEffectiveCap(native_count);
    if (cap == 0ULL) return 0u;
    if (logical_slot < cap) return static_cast<std::uint32_t>(logical_slot);
    // Preserve persistent bindless slots [0, keep) strictly 1:1 and keep
    // [960000, 1000000) free for _xsx_va_dir on 1M retail heaps.
    const std::uint64_t keep = PlacedDescriptorFoldKeep(cap);
    const std::uint64_t window = cap - keep;
    if (window == 0ULL) return 0u;
    return static_cast<std::uint32_t>(keep + ((logical_slot - keep) % window));
}

template <typename Fn>
inline void ForEachFoldedNativeRange(std::uint64_t logical_begin,
                                     std::uint64_t logical_end,
                                     std::uint64_t native_count,
                                     Fn&& fn) {
    const std::uint64_t cap = PlacedDescriptorEffectiveCap(native_count);
    if (cap == 0ULL || logical_begin >= logical_end) return;
    if (logical_begin < cap) {
        const std::uint64_t direct_end = (std::min)(logical_end, cap);
        fn(logical_begin, direct_end);
        logical_begin = direct_end;
        if (logical_begin >= logical_end) return;
    }
    const std::uint64_t keep = PlacedDescriptorFoldKeep(cap);
    const std::uint64_t window = cap - keep;
    if (window == 0ULL) {
        fn(0ULL, cap);
        return;
    }
    const std::uint64_t len = logical_end - logical_begin;
    if (len >= window) {
        fn(keep, cap);
        return;
    }
    const std::uint64_t off = (logical_begin - keep) % window;
    const std::uint64_t first = keep + off;
    const std::uint64_t first_end = (std::min)(cap, first + len);
    fn(first, first_end);
    if (off + len > window) {
        fn(keep, keep + (off + len - window));
    }
}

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
                       std::uint64_t native_cpu_handle, UINT displacement,
                       const std::uint32_t* vsharp_words, UINT64 guest_address) noexcept = nullptr;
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

std::uint64_t TranslatePlacedDescCpuHandle(std::uint64_t handle_or_va, bool api_destination = true,
                                         UINT count = 1, const std::uint32_t* sampler_words = nullptr) noexcept;

bool LookupPlacedHeapGpuTranslation(const void* owner,
                                    std::uint64_t placed_or_gpu_handle,
                                    std::uint64_t native_gpu_begin,
                                    std::uint64_t native_gpu_end,
                                    std::uint32_t native_incr,
                                    std::uint64_t& out_native_gpu_handle,
                                    std::uint32_t& out_slot_index,
                                    std::uint64_t* logical_slot = nullptr) noexcept;

void SyncPlacedDescriptorHeapWatched(const void* owner,
                                     D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                                     const PlacedMaterializeCallbacks& cb) noexcept;

bool UseTableRangeSync(const void* owner) noexcept;
#ifdef XSX_ENABLE_TRACE_OP
struct PlacedMirrorSpan { UINT64 address{}; UINT stride{}, count{}; };
PlacedMirrorSpan UniquePlacedMirror(const void* owner, UINT64 native_cpu_base, UINT native_count,
                                  UINT physical, UINT requested) noexcept;
#endif
void RememberPlacedTableBytes(const void* owner, std::uint64_t logical_slot, UINT native_slot, UINT count,
                              const std::uint8_t* bytes) noexcept;
void NotePlacedSlotResident(const void* owner, std::uint64_t logical_slot, UINT native_slot) noexcept;
void SyncPlacedTableRanges(const void* owner, const TextureDescriptorUses& logical_slots, UINT covered_slots,
                           const PlacedMaterializeCallbacks& cb, bool force_evicted_resident = false) noexcept;
void MaterializeRawView(const void* owner, const PlacedMaterializeCallbacks& cb, UINT slot,
                        SIZE_T dest, const std::uint32_t* words) noexcept;

PlacedHeapWatchStats GetPlacedHeapWatchStats() noexcept;
void ResetPlacedHeapWatchStats() noexcept;

} // namespace xsx::d3d
