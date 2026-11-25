#pragma once

#include "shader/scarlett_root_abi.h"
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <mutex>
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
    bool Valid() const { return kind == constant || kind == view || kind == image; }
};
static_assert(sizeof(GuestView) == 16);

class GuestViewStore {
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
    Address Resolve(std::uint64_t handle) const;
    // Every returned source belongs to a CPU-only D3D12 heap. An identical view reuses its slot.
    GuestView Intern(ID3D12Device* device, ID3D12Resource* resource, ID3D12Resource* counter,
                     const void* desc, size_t size, bool uav, bool& created);
    GuestView InternImage(UINT64 address, const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& srv);
    bool DescribeImage(GuestView token, xsx::shader::DecodedGfx10ImageDesc& image) const;
    SIZE_T Source(GuestView token, Microsoft::WRL::ComPtr<ID3D12Resource>* resource = nullptr,
                  bool* uav = nullptr) const;
    void Forget(ID3D12Resource* resource);
    void Remember(SIZE_T handle, GuestView token, ID3D12Resource* resident = nullptr);
    GuestView Recall(SIZE_T handle) const;

private:
    struct Heap { const void* owner; SIZE_T native; std::uint64_t guest, guest_size; UINT count, stride, guest_stride; bool shader_visible; };
    struct Slot {
        std::array<std::uint8_t, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)> desc{};
        ID3D12Resource* resource{};
        ID3D12Resource* counter{};
        size_t size{};
        UINT generation = 1;
        bool uav{}, live{};
    };
    mutable std::mutex mutex_;
    std::vector<Heap> heaps_;
    std::unordered_map<SIZE_T, GuestView> registered_;
    std::unordered_map<SIZE_T, Microsoft::WRL::ComPtr<ID3D12Resource>> resident_images_;
    std::vector<xsx::shader::DecodedGfx10ImageDesc> image_shapes_;
    std::unordered_multimap<UINT, UINT> shapes_by_width_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> pages_;
    std::unordered_multimap<ID3D12Resource*, UINT> by_resource_;
    std::vector<Slot> slots_;
    std::vector<UINT> free_;
    UINT stride_{};
    static constexpr UINT per_page = 256;
};

} // namespace xsx::d3d
