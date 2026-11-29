#pragma once

#include "shader/scarlett_root_abi.h"
#include "shims/d3d12_xs/d3d12_gpu_retirement.h"
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include "shims/d3d12_xs/linear_texture_input.h"
#include <array>

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <mutex>
#include <optional>
#include <shared_mutex>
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
    std::shared_ptr<LinearTextureSource> linear_input;
};
std::shared_ptr<LinearTextureSource> LookupLinearTextureInput(ID3D12Resource* resource);

void RegisterPlacedTextureVa(const PlacedTextureRegistration& reg,
                             ResourceDataOrigin initial_origin) noexcept;
void UnregisterPlacedTextureVa(const void* owner_tag) noexcept;
void AttachPlacedTextureNative(const void* owner_tag,
                               ID3D12Resource* native_res) noexcept;
void ActivatePlacedTextureOwner(const void* owner_tag,
                                ResourceDataOrigin origin) noexcept;
void MarkTextureGpuAuthoritative(const void* owner_tag,
                                 ID3D12Resource* native_res = nullptr) noexcept;
// The data origin of a registered native texture (PKT-27). GpuAuthoritative once GPU work may have written
// it; title memory under such a texture is stale, so a buffer binding there cannot be served from it.
ResourceDataOrigin LookupTextureOrigin(ID3D12Resource* native_res) noexcept;
bool LookupPlacedTextureByVa(std::uint64_t image_base_va,
                             Microsoft::WRL::ComPtr<ID3D12Resource>* out_native_res,
                             ResourceDataOrigin* out_origin,
                             D3D12_RESOURCE_FLAGS* out_guest_flags = nullptr,
                             const void** out_owner_tag = nullptr) noexcept;

struct UmaTextureCacheStats {
    std::uint64_t textures_cached = 0;
    std::uint64_t mips_detiled = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t gpu_authoritative_binds = 0;
    std::uint64_t sfs_clamped_views = 0;
    std::uint64_t vram_bytes_allocated = 0;
    // DEC-200 budget enforcement.
    std::uint64_t budget_bytes = 0;
    std::uint64_t evictions = 0;             // unbound textures given up while over budget
    std::uint64_t trims = 0;                 // bound textures whose storage lost its top mip
    std::uint64_t promotions = 0;            // trimmed textures whose storage got a mip back
    std::uint64_t cancelled_transitions = 0; // replacements given up before they took over
    std::uint64_t pending_transitions = 0;   // replacements uploading now
};

// Native CPU descriptor ranges reachable during one command-list recording.
struct TextureDescriptorUses {
    struct Range { std::uint64_t begin, end; };
    std::vector<Range> ranges;
    bool unrestricted = false;
    bool may_sample = false;
    std::uint64_t largest_slots = 0; // Only collected for opt-in slow-submission diagnostics.
    std::shared_ptr<const std::string> largest_origin;
    void Include(std::uint64_t begin, std::uint64_t end);
    void Include(const TextureDescriptorUses& other);
    void MergeRanges();
    void Clear() { ranges.clear(); unrestricted = false; may_sample = false; largest_slots = 0; largest_origin.reset(); }
};

class UmaTextureCache {
public:
    // Textures that GPU work may still read are released through retirement.
    explicit UmaTextureCache(bool typed_color_casts, GpuRetirement& retirement = GlobalGpuRetirement()) noexcept;
    ~UmaTextureCache();

    UmaTextureCache(const UmaTextureCache&) = delete;
    UmaTextureCache& operator=(const UmaTextureCache&) = delete;

    void Shutdown() noexcept;
    // The VRAM the cached textures may take (XSX_UMA_TEX_BUDGET_MB, 6 GiB by default).
    void SetBudgetBytes(std::uint64_t bytes) noexcept;
    // Told when a budget transition (DEC-200) points a bound descriptor at replacement storage.
    using RebindObserver = void (*)(void* context, std::uint64_t native_cpu_handle, ID3D12Resource* previous,
                                    ID3D12Resource* replacement);
    void SetRebindObserver(RebindObserver observer, void* context) noexcept;

    bool ResolveTSharpAndCreateSrv(ID3D12Device* native_dev,
                                   D3D12Gfx10Detiler* detiler,
                                   const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                   std::uint64_t native_cpu_handle,
                                   const void* heap_owner = nullptr,
                                   std::uint32_t heap_slot = 0u,
                                   Microsoft::WRL::ComPtr<ID3D12Resource>* resident = nullptr) noexcept;

    // Prueft gecachte UMA-Texturen bei erhoehter XMem-Epoche auf nachgestreamte SFS-Mips
    // und aktualisiert gebundene SRV-Deskriptoren inkrementell. Runs once per submission, before the
    // texture uploads are submitted, and enforces the VRAM budget (DEC-200).
    void RefreshDirtyBoundDescriptors(ID3D12Device* native_dev,
                                      D3D12Gfx10Detiler* detiler,
                                      TextureDescriptorUses& uses) noexcept;

    void BindLinearDescriptor(UINT64 handle, ID3D12Resource* resource);
    void CollectLinearDescriptors(TextureDescriptorUses& uses, LinearTextureUses& out);
    void OnPlacedHeapUnregistered(const void* heap_owner, std::uint64_t begin, std::uint64_t end) noexcept;
    bool ForgetDescriptor(std::uint64_t handle, ID3D12Device* write_null = nullptr) noexcept;
    void InvalidateUmaRange(std::uint64_t base_va, std::uint64_t byte_size) noexcept;
    void RebindPlacedGpuAuthoritative(ID3D12Device* native_dev,
                                      std::uint64_t image_base_va,
                                      ID3D12Resource* native_res) noexcept;
    void LogResidency() noexcept;

    UmaTextureCacheStats GetStats() const noexcept;

private:
    const bool typed_color_casts_;
    const std::uint32_t max_texture_dimension_;
    std::mutex linear_binding_mutex_;
    std::map<UINT64, LinearTextureRead> linear_bindings_;
    std::atomic<bool> has_linear_bindings_{};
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
        UINT first_stored_mip = 0; // guest mip represented by native mip 0
        ID3D12Resource* native_tex = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> sparse_full_texture;
        ID3D12Resource* SampledTexture() const noexcept {
            return sparse_full_texture ? sparse_full_texture.Get() : native_tex;
        }
        bool needs_activation = false;
        std::uint16_t valid_mip_mask = 0u;
        std::uint8_t first_valid_mip = 0u;
        std::uint64_t mip_synced_epoch[16]{};
        struct Sample {
            std::array<std::uint8_t, 160> bytes;
            bool readable = false;
        };
        // All packed tail mips of one slice share the same source block.
        std::vector<Sample> samples;
        std::array<std::uint64_t, 64> resident_pages{};
        std::uint64_t last_validated_epoch = 0;
        std::uint64_t last_range_epoch = 0;
        bool whole_range_readable = false;
        bool uploads_complete = false;
        std::uint64_t last_submission_check = 0;
        bool xmem_tracked = false;
        std::optional<std::list<UmaTextureEntry*>::iterator> unbound_position;
        std::uint64_t vram_bytes = 0ULL;
        std::uint64_t removable_top_mip_bytes = 0;
        std::vector<BoundSlot> bound_slots;
        // DEC-200 budget: the storage of a bound block-compressed 2D texture may lose its top mip (a trim)
        // and get it back (a promotion), never above the mip it was created with.
        UINT base_stored_mip = 0;
        bool trimmable = false;
        std::uint64_t upload_serial = 0; // detiler job of the latest upload into this storage
        // The storage that takes over once its uploads have completed on the GPU.
        std::unique_ptr<UmaTextureEntry> transition;
        std::uint64_t transition_old_bytes = 0, transition_new_bytes = 0;
        std::optional<std::list<UmaTextureEntry*>::iterator> transition_position;
        std::optional<std::list<UmaTextureEntry*>::iterator> tier_position;
        std::uint8_t tier = 0;
        std::optional<std::list<UmaTextureEntry*>::iterator> trimmed_position;
    };

    bool SyncEntryMipsLocked(ID3D12Device* native_dev,
                             D3D12Gfx10Detiler* detiler,
                             UmaTextureEntry& entry,
                             bool* out_residency_changed,
                             std::uint64_t submission_epoch = 0) noexcept;
    bool ExpandSparseTextureLocked(ID3D12Device* device, UmaTextureEntry& entry) noexcept;

    void WriteClampedSrvLocked(ID3D12Device* native_dev,
                               const UmaTextureEntry& entry,
                               const xsx::shader::DecodedGfx10ImageDesc& dimg,
                               std::uint64_t native_cpu_handle) noexcept;

    void EvictOverBudgetLocked() noexcept;
    void EvictEntryLocked(UmaTextureEntry& entry) noexcept;
    void RetireStorageLocked(UmaTextureEntry& storage) noexcept;
    std::uint64_t ProjectedBytesLocked() const noexcept;
    void EnforceBudgetLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, std::uint64_t epoch) noexcept;
    UmaTextureEntry* PickTrimVictimLocked() noexcept;
    bool StartTransitionLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, UmaTextureEntry& entry,
                               UINT first_mip) noexcept;
    void FinishTransitionsLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, std::uint64_t epoch) noexcept;
    void CompleteTransitionLocked(ID3D12Device* device, UmaTextureEntry& entry) noexcept;
    void CancelTransitionLocked(UmaTextureEntry& entry) noexcept;
    void UpdateBudgetListsLocked(UmaTextureEntry& entry) noexcept;
    bool CreateStorageLocked(ID3D12Device* device, const UmaTextureKey& key, const Gfx10SurfaceLayout& layout,
                             UINT first_mip, Microsoft::WRL::ComPtr<ID3D12Resource>& out, std::uint64_t& bytes,
                             bool& placed, std::uint64_t& removable_top_mip_bytes) noexcept;
    Microsoft::WRL::ComPtr<ID3D12Resource> PlaceSmallTextureLocked(ID3D12Device* device,
        D3D12_RESOURCE_DESC desc, const Gfx10SurfaceLayout& layout, UINT first_mip, UINT64& allocation_size) noexcept;
    void TouchUnboundLocked(UmaTextureEntry& entry);
    void RememberBindingLocked(UmaTextureEntry& entry, const BoundSlot& slot);

    mutable std::mutex mutex_;
    // Descriptor misses on other recording threads need no access to texture contents.
    mutable std::shared_mutex binding_mutex_;
    std::unordered_map<UmaTextureKey, UmaTextureEntry, UmaTextureKeyHash> entries_;
    // entries_ owns the nodes. Rehashing preserves their addresses.
    std::map<std::uint64_t, UmaTextureEntry*> bound_images_;
    std::list<UmaTextureEntry*> unbound_textures_;
    std::atomic<bool> has_bound_images_{false};
    std::uint64_t submission_check_ = 0;
    std::uint64_t next_snapshot_ = 0;
    GpuRetirement& retirement_;
    Microsoft::WRL::ComPtr<ID3D12Heap> small_heap_;
    std::uint64_t small_heap_offset_ = 0;
    std::uint64_t small_textures_ = 0, small_heaps_ = 0;
    std::uint64_t large_texture_bytes_ = 0, removable_top_mip_bytes_ = 0;
    std::atomic<std::uint64_t> total_vram_bytes_{0};
    std::atomic<std::uint64_t> budget_bytes_{6ULL * 1024ULL * 1024ULL * 1024ULL}; // 6 GiB Standardbudget
    // DEC-200: trim candidates by the longest edge of their stored top mip (bit width - 1), oldest first.
    std::array<std::list<UmaTextureEntry*>, 16> trim_tiers_;
    std::list<UmaTextureEntry*> trimmed_;     // bound entries below their base mip, latest trim at the back
    std::list<UmaTextureEntry*> transitions_; // entries whose replacement storage is uploading
    std::uint64_t pending_new_bytes_ = 0, pending_old_bytes_ = 0;
    std::atomic<bool> budget_work_{false};
    RebindObserver rebind_observer_ = nullptr;
    void* rebind_context_ = nullptr;

    std::atomic<std::uint64_t> stat_cached_{0};
    std::atomic<std::uint64_t> stat_mips_detiled_{0};
    std::atomic<std::uint64_t> stat_cache_hits_{0};
    std::atomic<std::uint64_t> stat_gpu_auth_binds_{0};
    std::atomic<std::uint64_t> stat_sfs_clamped_{0};
    std::atomic<std::uint64_t> stat_evictions_{0};
    std::atomic<std::uint64_t> stat_trims_{0};
    std::atomic<std::uint64_t> stat_promotions_{0};
    std::atomic<std::uint64_t> stat_cancelled_{0};
    std::atomic<std::uint64_t> stat_pending_{0};
};

} // namespace xsx::d3d
