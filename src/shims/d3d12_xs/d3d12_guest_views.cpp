#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace xsx::d3d {

void GuestViewStore::AddHeap(const void* owner, SIZE_T native, std::uint64_t guest, std::uint64_t guest_size,
                             UINT count, UINT stride, UINT guest_stride, bool shader_visible) {
    std::lock_guard lock(mutex_);
    heaps_.push_back({owner, native, guest, guest_size, count, stride, guest_stride, shader_visible});
}

void GuestViewStore::RemoveHeap(const void* owner) {
    std::lock_guard lock(mutex_);
    for (const auto& h : heaps_) {
        if (h.owner != owner) continue;
        const auto in_heap = [&](const auto& item) {
            return item.first >= h.native && item.first - h.native < std::uint64_t(h.count) * h.stride;
        };
        std::erase_if(registered_, in_heap);
        std::erase_if(resident_images_, in_heap);
    }
    std::erase_if(heaps_, [&](const Heap& h) { return h.owner == owner; });
}

GuestViewStore::Address GuestViewStore::Resolve(std::uint64_t handle) const {
    std::lock_guard lock(mutex_);
    for (const auto& h : heaps_) {
        if (h.guest && handle >= h.guest && handle - h.guest < h.guest_size) {
            const auto slot = ((handle - h.guest) / h.guest_stride) % h.count;
            return {h.native + slot * h.stride, true, h.owner, static_cast<UINT>(slot), h.shader_visible};
        }
        if (handle >= h.native && handle - h.native < std::uint64_t(h.count) * h.stride)
            return {static_cast<SIZE_T>(handle), false, h.owner, static_cast<UINT>((handle - h.native) / h.stride), h.shader_visible};
    }
    return {};
}

GuestView GuestViewStore::Intern(ID3D12Device* device, ID3D12Resource* resource, ID3D12Resource* counter,
                                 const void* desc, size_t size, bool uav, bool& created) {
    static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
    std::lock_guard lock(mutex_);
    created = false;
    const auto [begin, end] = by_resource_.equal_range(resource);
    for (auto it = begin; it != end; ++it) {
        const auto& s = slots_[it->second];
        if (s.resource == resource && s.uav == uav && s.counter == counter && s.size == size &&
            (!size || std::memcmp(s.desc.data(), desc, size) == 0))
            return {(std::uint64_t(s.generation) << 32) | it->second, 0, GuestView::view};
    }
    const UINT i = free_.empty() ? static_cast<UINT>(slots_.size()) : free_.back();
    if (i / per_page == pages_.size()) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, per_page,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> page;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&page)))) return {};
        pages_.push_back(std::move(page));
        stride_ = device->GetDescriptorHandleIncrementSize(hd.Type);
    }
    if (free_.empty()) slots_.emplace_back();
    else free_.pop_back();
    auto& s = slots_[i];
    s.resource = resource;
    s.counter = counter;
    s.uav = uav;
    s.live = true;
    s.size = size;
    if (size) std::memcpy(s.desc.data(), desc, size);
    by_resource_.emplace(resource, i);
    if (counter && resource != counter) by_resource_.emplace(counter, i);
    created = true;
    return {(std::uint64_t(s.generation) << 32) | i, 0, GuestView::view};
}

SIZE_T GuestViewStore::Source(GuestView token, Microsoft::WRL::ComPtr<ID3D12Resource>* resource, bool* uav) const {
    std::lock_guard lock(mutex_);
    const UINT i = static_cast<UINT>(token.value);
    if (token.kind != GuestView::view || i >= slots_.size() || !slots_[i].live ||
        token.value >> 32 != slots_[i].generation) return 0;
    if (resource) *resource = slots_[i].resource;
    if (uav) *uav = slots_[i].uav;
    return pages_[i / per_page]->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i % per_page) * stride_;
}

void GuestViewStore::Forget(ID3D12Resource* resource) {
    if (!resource) return;
    std::lock_guard lock(mutex_);
    for (auto it = by_resource_.find(resource); it != by_resource_.end(); it = by_resource_.find(resource)) {
        const auto index = it->second;
        auto& s = slots_[index];
        auto* other = s.resource == resource ? s.counter : s.resource;
        if (other != resource && (other || s.resource != resource)) {
            const auto [first, last] = by_resource_.equal_range(other);
            auto reverse = std::find_if(first, last, [&](const auto& entry) { return entry.second == index; });
            if (reverse != last) by_resource_.erase(reverse);
        }
        s.live = false;
        ++s.generation;
        free_.push_back(index);
        by_resource_.erase(it);
    }
}

GuestView GuestViewStore::InternImage(UINT64 address, const D3D12_RESOURCE_DESC& rd,
                                      const D3D12_SHADER_RESOURCE_VIEW_DESC& srv) {
    const UINT mode = static_cast<UINT>(rd.Layout);
    if (!address || !rd.Width || rd.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !rd.Height ||
        rd.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !rd.DepthOrArraySize ||
        rd.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || rd.SampleDesc.Count != 1 ||
        mode > 31 || !IsSupportedGfx10SwizzleMode(mode) || !ClassifyGfx10Format(srv.Format).valid) return {};

    xsx::shader::DecodedGfx10ImageDesc image{};
    image.resource_dimension = rd.Dimension;
    image.width = static_cast<UINT>(rd.Width);
    image.height = rd.Height;
    image.depth_or_array = rd.DepthOrArraySize;
    image.format = srv.Format;
    image.srv_desc = srv;
    image.shader_4_component_mapping = srv.Shader4ComponentMapping;
    image.swizzle_mode = mode;
    const auto mip_range = [&](const auto& v) {
        image.base_level = v.MostDetailedMip;
        image.mip_levels = v.MipLevels;
    };
    switch (srv.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return {};
            mip_range(srv.Texture1D); break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) return {};
            mip_range(srv.Texture1DArray);
            image.first_array_slice = srv.Texture1DArray.FirstArraySlice;
            image.array_size = srv.Texture1DArray.ArraySize;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || srv.Texture2D.PlaneSlice) return {};
            mip_range(srv.Texture2D); break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || srv.Texture2DArray.PlaneSlice) return {};
            mip_range(srv.Texture2DArray);
            image.first_array_slice = srv.Texture2DArray.FirstArraySlice;
            image.array_size = srv.Texture2DArray.ArraySize;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Width != rd.Height) return {};
            mip_range(srv.TextureCube);
            image.array_size = 6;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Width != rd.Height ||
                srv.TextureCubeArray.NumCubes > rd.DepthOrArraySize / 6u) return {};
            mip_range(srv.TextureCubeArray);
            image.first_array_slice = srv.TextureCubeArray.First2DArrayFace;
            image.array_size = srv.TextureCubeArray.NumCubes * 6u;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
                (rd.DepthOrArraySize > 1 && mode != kGfx10SwLinear) ||
                rd.Width > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION || rd.Height > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION) return {};
            mip_range(srv.Texture3D); break;
        default: return {};
    }
    if (!image.array_size || image.first_array_slice >= rd.DepthOrArraySize ||
        image.array_size > rd.DepthOrArraySize - image.first_array_slice) return {};
    const auto longest = (std::max)(image.width, image.height);
    const UINT full_mips = std::bit_width(rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ?
                                           (std::max)(longest, image.depth_or_array) : longest);
    const UINT mips = rd.MipLevels ? rd.MipLevels : full_mips;
    if (mips > full_mips || image.base_level >= mips) return {};
    image.total_resource_mips = static_cast<std::uint8_t>(mips);
    image.max_mip = static_cast<std::uint8_t>(mips - 1);
    const auto remaining = mips - image.base_level;
    image.mip_levels = image.mip_levels ? (std::min)(image.mip_levels, remaining) : remaining;

    // Shape metadata is shared across guest addresses. A by-value copy retains the
    // address independently and can be rebound after the guest streams new data.
    std::lock_guard lock(mutex_);
    const auto [begin, end] = shapes_by_width_.equal_range(image.width);
    for (auto it = begin; it != end; ++it) {
        const auto& prior = image_shapes_[it->second];
        if (prior.height == image.height && prior.depth_or_array == image.depth_or_array &&
            prior.total_resource_mips == image.total_resource_mips && prior.swizzle_mode == mode &&
            std::memcmp(&prior.srv_desc, &srv, sizeof(srv)) == 0)
            return {address, it->second, GuestView::image};
    }
    const UINT index = static_cast<UINT>(image_shapes_.size());
    image_shapes_.push_back(image);
    shapes_by_width_.emplace(image.width, index);
    return {address, index, GuestView::image};
}

bool GuestViewStore::DescribeImage(GuestView token, xsx::shader::DecodedGfx10ImageDesc& image) const {
    std::lock_guard lock(mutex_);
    if (token.kind != GuestView::image || token.size >= image_shapes_.size()) return false;
    image = image_shapes_[token.size];
    image.gpu_va = image.raw_va = image.image_base_va = token.value;
    return true;
}

void GuestViewStore::Remember(SIZE_T handle, GuestView token, ID3D12Resource* resident) {
    std::lock_guard lock(mutex_);
    if (token.Valid()) registered_[handle] = token;
    else registered_.erase(handle);
    if (resident) resident_images_[handle] = resident;
    else resident_images_.erase(handle);
}

GuestView GuestViewStore::Recall(SIZE_T handle) const {
    std::lock_guard lock(mutex_);
    auto it = registered_.find(handle);
    return it == registered_.end() ? GuestView{} : it->second;
}

} // namespace xsx::d3d
