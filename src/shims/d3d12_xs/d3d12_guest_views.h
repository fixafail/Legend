#pragma once

#include "shader/scarlett_root_abi.h"
#include "shims/d3d12_xs/d3d12_input_upload.h"
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

// Guest code can copy a descriptor to command memory with ordinary CPU stores.
// Keep the portable representation small enough for a four-DWORD buffer descriptor.
struct GuestView {
    std::uint64_t value = 0;
    UINT size = 0;
    UINT kind = 0;
    static constexpr UINT constant = 0x58534342;
    static constexpr UINT view = 0x58535657;
    static constexpr UINT image = 0x5853494D;
    // The low two tag bits preserve the last partial DWORD without reading beyond the guest view.
    static constexpr UINT address_srv = 0x58535240;
    static GuestView AddressSrv(UINT64 address, UINT64 bytes) {
        if (!address || !bytes || bytes > UINT64(UINT_MAX) * sizeof(UINT) || address > UINT64_MAX - bytes) return {};
        return {address, static_cast<UINT>(bytes / 4), address_srv | static_cast<UINT>(bytes % 4)};
    }
    bool IsAddressSrv() const { return (kind & ~3u) == address_srv; }
    UINT64 AddressBytes() const { return UINT64(size) * 4 + (kind & 3u); }
    UINT64 SubmittedBytes() const {
        constexpr UINT max_constant_bytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        return kind == constant ? (std::min)(size, max_constant_bytes) : AddressBytes();
    }
    bool Valid() const { return kind == constant || kind == view || kind == image || IsAddressSrv(); }
};
static_assert(sizeof(GuestView) == 16);

class GuestViewStore : public std::enable_shared_from_this<GuestViewStore> {
public:
    struct Address {
        SIZE_T native = 0;
        bool guest = true;
        const void* owner = nullptr;
        UINT slot = 0;
        bool shader_visible = false;
    };
    void AddHeap(const void* owner, SIZE_T native, std::uint64_t guest, std::uint64_t guest_size,
                 UINT count, UINT stride, UINT guest_stride, bool shader_visible);
    void RemoveHeap(const void* owner);
    void Shutdown() noexcept;
    Address Resolve(std::uint64_t handle) const;
    // Every returned source belongs to a CPU-only D3D12 heap. An identical view reuses its slot.
    GuestView Intern(ID3D12Device* device, ID3D12Resource* resource, ID3D12Resource* counter,
                     const void* desc, size_t size, bool uav, bool& created);
    GuestView InternImage(UINT64 address, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& srv);
    bool DescribeImage(GuestView token, xsx::shader::DecodedGfx10ImageDesc& image) const;
    struct DescriptorSnapshot {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    };
    SIZE_T Source(GuestView token, Microsoft::WRL::ComPtr<ID3D12Resource>* resource = nullptr,
                  bool* uav = nullptr, DescriptorSnapshot* snapshot = nullptr) const;
    void SetRawOffset(GuestView& token, UINT bytes);
    void Forget(ID3D12Resource* resource);
    // PKT-28 (L-02): a view token whose resource is gone. A native slot that showed it would keep naming the
    // released resource; this writes a null view of the token's original description there instead (a generic
    // null 2D SRV when the description is no longer known). False when the token is live or not a view.
    bool WriteNullForStaleView(ID3D12Device* device, GuestView token, SIZE_T dest) const;
    // AUD-28 (A28-07): the native shader-visible slot dest shows the view token now (an invalid token: something
    // else). Forget hands the slots still showing a view of the released resource to the GPU retirement, which writes
    // their null views once the work submitted so far is done; a slot the title rewrote meanwhile keeps its view.
    void NoteShown(SIZE_T dest, GuestView token);
    void SetNullViewDevice(ID3D12Device* device);
    void Remember(SIZE_T handle, GuestView token, ID3D12Resource* resident = nullptr, bool cpu_constant = false);
    // DEC-200: the texture cache moved the image at handle from previous to replacement storage.
    void ReplaceResident(SIZE_T handle, ID3D12Resource* previous, ID3D12Resource* replacement);
    GuestView Recall(SIZE_T handle) const;
    bool HasAddressSrvs() const noexcept { return has_address_srvs_.load(std::memory_order_relaxed); }
    bool ForgetAddressSrv(SIZE_T handle);
    std::vector<std::pair<SIZE_T, GuestView>> AddressSrvs(SIZE_T begin, SIZE_T end) const;
    using Consumer = FenceReader;
    // DEC-198a: guest memory that submissions bind as raw views (address SRVs and table constants)
    // stays in persistent uploads; see AddressUploadCache.
    using UploadKey = AddressUploadCache::Key;
    using UploadLocation = AddressUploadCache::Location;
    void StageAddressViews(ID3D12Device* device, std::span<const UploadKey> keys, const Consumer& consumer,
                           std::span<UploadLocation> locations, AddressUploadCache::Stats& stats);
    void ReleaseAddressUpload(const UploadKey& key);
    // True when the native descriptor at dest has to be written to show this upload, because dest
    // has not shown it since the last Remember, ForgetAddressSrv or RemoveHeap of dest. Records it.
    bool ClaimAddressBinding(SIZE_T dest, std::uint64_t allocation, std::uint64_t bytes);
    // dest now shows a view that does not come from the upload cache.
    void ForgetAddressBinding(SIZE_T dest);

private:
    struct Heap { const void* owner; SIZE_T native; std::uint64_t guest, guest_size; UINT count, stride, guest_stride; bool shader_visible; };
    struct Slot {
        std::array<std::uint8_t, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)> desc{};
        ID3D12Resource* resource{};
        ID3D12Resource* counter{};
        size_t size{};
        UINT generation = 1;
        UINT raw_offset = 0;
        bool uav{}, live{};
    };
    void WriteNullsIfStillShown(ID3D12Device* device, const std::vector<std::pair<SIZE_T, GuestView>>& shown);
    bool WriteNullForStaleViewLocked(ID3D12Device* device, GuestView token, SIZE_T dest) const;
    friend struct StaleViewNullWriter;
    mutable std::mutex mutex_;
    std::unordered_map<SIZE_T, GuestView> shown_; // native slot -> view token it shows (AUD-28, A28-07)
    std::unordered_multimap<UINT, SIZE_T> shown_by_view_; // view index -> native slots showing it
    void EraseShownLocked(SIZE_T dest);
    Microsoft::WRL::ComPtr<ID3D12Device> null_view_device_;
    std::vector<Heap> heaps_;
    std::unordered_map<SIZE_T, GuestView> registered_;
    std::map<SIZE_T, GuestView> address_srvs_;
    struct SlotBinding {
        std::uint64_t allocation = 0;
        std::uint64_t bytes = 0;
    };
    // The cached upload each native slot shows; only exact matches skip the descriptor write.
    std::unordered_map<SIZE_T, SlotBinding> slot_bindings_;
    AddressUploadCache uploads_{AddressUploadBudgetFromEnvironment()};
    std::atomic<bool> has_address_srvs_{false};
    std::unordered_map<SIZE_T, Microsoft::WRL::ComPtr<ID3D12Resource>> resident_images_;
    std::vector<xsx::shader::DecodedGfx10ImageDesc> image_shapes_;
    std::unordered_multimap<UINT, UINT> shapes_by_width_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> pages_;
    std::unordered_multimap<ID3D12Resource*, UINT> by_resource_;
    std::vector<Slot> slots_;
    // The description of the last view that died in each slot, for WriteNullForStaleView.
    struct Tombstone {
        std::array<std::uint8_t, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)> desc{};
        size_t size = 0;
        UINT generation = 0;
        bool uav = false, valid = false;
    };
    std::vector<Tombstone> tombstones_;
    std::vector<UINT> free_;
    UINT stride_{};
    static constexpr UINT per_page = 256;
};

} // namespace xsx::d3d
