#pragma once

#include "shader/scarlett_root_abi.h"
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include <array>

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

enum class ResourceDataOrigin : std::uint8_t {
    Unknown = 0,
    UmaCpuOrStreamed = 1,
    GpuAuthoritative = 2
};

struct PlacedTextureRegistration {
    const void* owner_tag = nullptr;
    std::uint64_t base_va = 0ULL;   // 64-KiB/4-KiB-bereinigt
    std::uint64_t exact_va = 0ULL;
    std::uint64_t byte_size = 0ULL;
    ID3D12Resource* native_res = nullptr;
    D3D12_RESOURCE_FLAGS guest_orig_flags = D3D12_RESOURCE_FLAG_NONE;
    std::uint32_t guest_swizzle_mode = 0u;
};

void RegisterPlacedTextureVa(const PlacedTextureRegistration& reg,
                             ResourceDataOrigin initial_origin) noexcept;
void UnregisterPlacedTextureVa(const void* owner_tag) noexcept;
void MarkTextureGpuAuthoritative(const void* owner_tag,
                                 ID3D12Resource* native_res = nullptr) noexcept;
bool LookupPlacedTextureByVa(std::uint64_t image_base_va,
                             Microsoft::WRL::ComPtr<ID3D12Resource>* out_native_res,
                             ResourceDataOrigin* out_origin,
                             D3D12_RESOURCE_FLAGS* out_guest_flags = nullptr) noexcept;

struct UmaTextureCacheStats {
    std::uint64_t textures_cached = 0;
    std::uint64_t mips_detiled = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t gpu_authoritative_binds = 0;
    std::uint64_t sfs_clamped_views = 0;
    std::uint64_t vram_bytes_allocated = 0;
};

class UmaTextureCache {
public:
    UmaTextureCache() = default;
    ~UmaTextureCache();

    UmaTextureCache(const UmaTextureCache&) = delete;
    UmaTextureCache& operator=(const UmaTextureCache&) = delete;

    void Shutdown() noexcept;
    void AdvanceFrame(std::uint64_t frame_index) noexcept;

    bool ResolveTSharpAndCreateSrv(ID3D12Device* native_dev,
                                   D3D12Gfx10Detiler* detiler,
                                   const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                   std::uint64_t native_cpu_handle,
                                   const void* heap_owner = nullptr,
                                   std::uint32_t heap_slot = 0u,
                                   Microsoft::WRL::ComPtr<ID3D12Resource>* resident = nullptr) noexcept;

    // Prueft gecachte UMA-Texturen bei erhoehter XMem-Epoche auf nachgestreamte SFS-Mips
    // und aktualisiert gebundene SRV-Deskriptoren inkrementell.
    void RefreshDirtyBoundDescriptors(ID3D12Device* native_dev,
                                      D3D12Gfx10Detiler* detiler) noexcept;

    void OnPlacedHeapUnregistered(const void* heap_owner) noexcept;
    bool ForgetDescriptor(std::uint64_t handle, ID3D12Device* write_null = nullptr) noexcept;

    UmaTextureCacheStats GetStats() const noexcept;

private:
    struct UmaTextureKey {
        std::uint64_t image_base_va = 0ULL;
        std::uint32_t width0 = 1u;
        std::uint32_t height0 = 1u;
        std::uint16_t depth_or_array = 1u;
        std::uint8_t total_mips = 1u;
        std::uint8_t dimension = 0u;
        std::uint8_t swizzle_mode = 0u;
        std::uint8_t pipe_bank_xor = 0u;
        DXGI_FORMAT typeless_format = DXGI_FORMAT_UNKNOWN;

        bool operator==(const UmaTextureKey&) const noexcept = default;
    };

    struct UmaTextureKeyHash {
        std::size_t operator()(const UmaTextureKey& k) const noexcept;
    };

    struct BoundSlot {
        const void* heap_owner = nullptr;
        std::uint32_t heap_slot = 0u;
        std::uint64_t native_cpu_handle = 0ULL;
        xsx::shader::DecodedGfx10ImageDesc dimg{};
    };

    struct UmaTextureEntry {
        UmaTextureKey key{};
        Gfx10SurfaceLayout layout{};
        ID3D12Resource* native_tex = nullptr;
        std::uint16_t valid_mip_mask = 0u;
        std::uint8_t first_valid_mip = 0u;
        std::uint64_t mip_synced_epoch[16]{};
        std::uint64_t mip_spot_hashes[16]{};
        std::array<std::uint64_t, 64> resident_pages{};
        std::uint64_t last_validated_epoch = 0;
        bool xmem_tracked = false;
        std::uint64_t last_used_frame = 0ULL;
        std::uint64_t vram_bytes = 0ULL;
        std::vector<BoundSlot> bound_slots;
    };

    bool SyncEntryMipsLocked(ID3D12Device* native_dev,
                             D3D12Gfx10Detiler* detiler,
                             UmaTextureEntry& entry,
                             bool* out_residency_changed) noexcept;

    void WriteClampedSrvLocked(ID3D12Device* native_dev,
                               const UmaTextureEntry& entry,
                               const xsx::shader::DecodedGfx10ImageDesc& dimg,
                               std::uint64_t native_cpu_handle) noexcept;

    void EvictOverBudgetLocked() noexcept;
    void RememberBindingLocked(UmaTextureEntry& entry, const BoundSlot& slot);

    mutable std::mutex mutex_;
    std::unordered_map<UmaTextureKey, UmaTextureEntry, UmaTextureKeyHash> entries_;
    std::unordered_map<std::uint64_t, UmaTextureKey> bound_images_;
    std::atomic<bool> has_bound_images_{false};
    std::uint64_t last_refresh_epoch_ = 0;
    bool all_bindings_tracked_ = true;
    std::vector<std::pair<ID3D12Resource*, std::uint64_t>> retired_textures_;
    std::uint64_t current_frame_ = 1ULL;
    std::uint64_t total_vram_bytes_ = 0ULL;
    std::uint64_t budget_bytes_ = 6ULL * 1024ULL * 1024ULL * 1024ULL; // 6 GiB Standardbudget

    std::atomic<std::uint64_t> stat_cached_{0};
    std::atomic<std::uint64_t> stat_mips_detiled_{0};
    std::atomic<std::uint64_t> stat_cache_hits_{0};
    std::atomic<std::uint64_t> stat_gpu_auth_binds_{0};
    std::atomic<std::uint64_t> stat_sfs_clamped_{0};
};

} // namespace xsx::d3d
