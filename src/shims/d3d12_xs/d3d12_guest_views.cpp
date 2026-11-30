#include "common/telemetry.h"
#include "shims/d3d12_xs/d3d12_gpu_retirement.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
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
        std::erase_if(address_srvs_, in_heap);
        std::erase_if(slot_bindings_, in_heap);
        // AUD-28 (A28-07): a null-view writer still waiting in the retirement must not write into the slots of a heap
        // that is gone (the driver removed the device for that write: INVALID_CALL in the smoke run).
        for (auto it = shown_.begin(); it != shown_.end();) {
            const auto next = std::next(it);
            if (in_heap(*it)) EraseShownLocked(it->first);
            it = next;
        }
    }
    has_address_srvs_.store(!address_srvs_.empty(), std::memory_order_relaxed);
    std::erase_if(heaps_, [&](const Heap& h) { return h.owner == owner; });
}

void GuestViewStore::Shutdown() noexcept {
    std::lock_guard lock(mutex_);
    slot_bindings_.clear();
    shown_by_view_.clear(); // AUD-28: no null view is written after the store shut down
    shown_.clear();
    uploads_.Shutdown();
    resident_images_.clear();
    by_resource_.clear();
    slots_.clear();
    free_.clear();
    pages_.clear();
}

GuestViewStore::Address GuestViewStore::Resolve(std::uint64_t handle) const {
    std::lock_guard lock(mutex_);
    for (const auto& h : heaps_) {
        if (h.guest && handle >= h.guest && handle - h.guest < h.guest_size) {
            const auto raw_slot = (handle - h.guest) / h.guest_stride;
            const auto slot = FoldPlacedDescriptorSlot(raw_slot, h.count);
            return {h.native + SIZE_T(slot) * h.stride, true, h.owner, slot, h.shader_visible};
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
            return {(std::uint64_t(s.generation) << 32) | it->second, s.raw_offset, GuestView::view};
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
    s.raw_offset = 0;
    s.size = size;
    if (size) std::memcpy(s.desc.data(), desc, size);
    by_resource_.emplace(resource, i);
    if (counter && resource != counter) by_resource_.emplace(counter, i);
    created = true;
    return {(std::uint64_t(s.generation) << 32) | i, 0, GuestView::view};
}

void GuestViewStore::SetRawOffset(GuestView& token, UINT bytes) {
    std::lock_guard lock(mutex_);
    const UINT i = static_cast<UINT>(token.value);
    if (token.kind == GuestView::view && i < slots_.size() && slots_[i].live &&
        token.value >> 32 == slots_[i].generation) {
        slots_[i].raw_offset = bytes;
        token.size = bytes;
    }
}

SIZE_T GuestViewStore::Source(GuestView token, Microsoft::WRL::ComPtr<ID3D12Resource>* resource, bool* uav,
                              DescriptorSnapshot* snapshot) const {
    std::lock_guard lock(mutex_);
    const UINT i = static_cast<UINT>(token.value);
    if (token.kind != GuestView::view || i >= slots_.size() || !slots_[i].live ||
        token.value >> 32 != slots_[i].generation) return 0;
    if (resource) *resource = slots_[i].resource;
    if (uav) *uav = slots_[i].uav;
    if (snapshot) {
        const auto& slot = slots_[i];
        *snapshot = {};
        if (slot.uav && slot.size == sizeof(snapshot->uav))
            std::memcpy(&snapshot->uav, slot.desc.data(), slot.size);
        if (!slot.uav && slot.size == sizeof(snapshot->srv))
            std::memcpy(&snapshot->srv, slot.desc.data(), slot.size);
    }
    return pages_[i / per_page]->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i % per_page) * stride_;
}

// AUD-28 (A28-07): released through the GPU retirement once the work submitted before the resource went is done; it
// then writes null views into the native slots that still show the resource's views.
struct StaleViewNullWriter final : IUnknown {
    std::weak_ptr<GuestViewStore> store;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::vector<std::pair<SIZE_T, GuestView>> shown;
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs;
        if (n == 0) {
            if (auto s = store.lock()) s->WriteNullsIfStillShown(device.Get(), shown);
            delete this;
        }
        return n;
    }
};

void GuestViewStore::SetNullViewDevice(ID3D12Device* device) {
    std::lock_guard lock(mutex_);
    null_view_device_ = device;
}

void GuestViewStore::EraseShownLocked(SIZE_T dest) {
    const auto it = shown_.find(dest);
    if (it == shown_.end()) return;
    const auto [first, last] = shown_by_view_.equal_range(static_cast<UINT>(it->second.value));
    for (auto r = first; r != last; ++r) {
        if (r->second == dest) {
            shown_by_view_.erase(r);
            break;
        }
    }
    shown_.erase(it);
}

void GuestViewStore::NoteShown(SIZE_T dest, GuestView token) {
    std::lock_guard lock(mutex_);
    EraseShownLocked(dest);
    if (token.kind != GuestView::view) return;
    try {
        shown_.emplace(dest, token);
        shown_by_view_.emplace(static_cast<UINT>(token.value), dest);
    } catch (...) {
        shown_.erase(dest); // untracked: the slot keeps what the next bind writes
    }
}

void GuestViewStore::WriteNullsIfStillShown(ID3D12Device* device, const std::vector<std::pair<SIZE_T, GuestView>>& shown) {
    std::lock_guard lock(mutex_);
    for (const auto& [dest, token] : shown) {
        const auto it = shown_.find(dest);
        if (it == shown_.end() || it->second.kind != token.kind || it->second.value != token.value) continue;
        if (WriteNullForStaleViewLocked(device, token, dest)) {
            EraseShownLocked(dest);
            xsx::GlobalTelemetry().stale_views_nulled.fetch_add(1u, std::memory_order_relaxed);
        }
    }
}

void GuestViewStore::Forget(ID3D12Resource* resource) {
    if (!resource) return;
    std::vector<std::pair<SIZE_T, GuestView>> shown;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    {
    std::lock_guard lock(mutex_);
    device = null_view_device_;
    for (auto it = by_resource_.find(resource); it != by_resource_.end(); it = by_resource_.find(resource)) {
        const auto index = it->second;
        auto& s = slots_[index];
        // The native slots that show this view now, before its generation moves on.
        const auto [first_shown, last_shown] = shown_by_view_.equal_range(index);
        for (auto r = first_shown; r != last_shown; ++r) {
            const auto shown_it = shown_.find(r->second);
            if (shown_it != shown_.end() && static_cast<UINT>(shown_it->second.value >> 32) == s.generation)
                shown.emplace_back(r->second, shown_it->second);
        }
        auto* other = s.resource == resource ? s.counter : s.resource;
        if (other != resource && (other || s.resource != resource)) {
            const auto [first, last] = by_resource_.equal_range(other);
            auto reverse = std::find_if(first, last, [&](const auto& entry) { return entry.second == index; });
            if (reverse != last) by_resource_.erase(reverse);
        }
        if (tombstones_.size() <= index) tombstones_.resize(slots_.size());
        tombstones_[index] = {s.desc, s.size, s.generation, s.uav, true};
        s.live = false;
        ++s.generation;
        free_.push_back(index);
        by_resource_.erase(it);
    }
    }
    if (shown.empty() || !device) return;
    auto* writer = new (std::nothrow) StaleViewNullWriter();
    if (!writer) return;
    writer->store = weak_from_this();
    writer->device = device;
    writer->shown = std::move(shown);
    GlobalGpuRetirement().Retire(writer); // takes over the reference
}

bool GuestViewStore::WriteNullForStaleView(ID3D12Device* device, GuestView token, SIZE_T dest) const {
    std::lock_guard lock(mutex_);
    return WriteNullForStaleViewLocked(device, token, dest);
}

bool GuestViewStore::WriteNullForStaleViewLocked(ID3D12Device* device, GuestView token, SIZE_T dest) const {
    if (!device || !dest || token.kind != GuestView::view) return false;
    const UINT i = static_cast<UINT>(token.value);
    const UINT generation = static_cast<UINT>(token.value >> 32);
    if (i < slots_.size() && slots_[i].live && slots_[i].generation == generation) return false;
    if (i < tombstones_.size() && tombstones_[i].valid && tombstones_[i].generation == generation) {
        const auto& t = tombstones_[i];
        if (t.uav) {
            // AUD-28 (A28-06): a UAV slot keeps a UAV-typed null view (before, a view created without a description
            // got a 2D SRV in its UAV range), and a null view has no counter (the title's counter offset made the
            // description invalid and the write did nothing).
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            if (t.size == sizeof(uav)) {
                std::memcpy(&uav, t.desc.data(), sizeof(uav));
                if (uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) uav.Buffer.CounterOffsetInBytes = 0;
            } else {
                uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            }
            device->CreateUnorderedAccessView(nullptr, nullptr, &uav, {dest});
            return true;
        }
        if (!t.uav && t.size == sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            std::memcpy(&srv, t.desc.data(), sizeof(srv));
            device->CreateShaderResourceView(nullptr, &srv, {dest});
            return true;
        }
    }
    // The slot was reused since; its original dimension is unknown. A null 2D SRV names no memory.
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(nullptr, &srv, {dest});
    return true;
}

GuestView GuestViewStore::InternImage(UINT64 address, const D3D12_RESOURCE_DESC& rd,
                                      const D3D12_SHADER_RESOURCE_VIEW_DESC& srv) {
    const UINT layout = static_cast<UINT>(rd.Layout);
    const bool volume = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const bool small_console_texture = !volume && layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        rd.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT && (static_cast<UINT>(rd.Flags) & ~0x7fu);
    if (!small_console_texture && layout > 31 && (layout & ~31u) != 0x100u) return {};
    const UINT mode = small_console_texture ? UINT(kGfx10Sw4KB_D) : (layout & 31u);
    if (!address || !rd.Width || rd.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !rd.Height ||
        rd.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !rd.DepthOrArraySize ||
        rd.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION || rd.SampleDesc.Count != 1 ||
        !IsSupportedGfx10SwizzleMode(mode) || !ClassifyGfx10Format(srv.Format).valid) return {};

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
        if (prior.resource_dimension == image.resource_dimension &&
            prior.height == image.height && prior.depth_or_array == image.depth_or_array &&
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
    const std::uint64_t va = token.value;
    const std::uint32_t sw_mode = image.swizzle_mode & 0x1Fu;
    const bool is_64k_sw = (sw_mode >= 8u && sw_mode <= 11u) || (sw_mode >= 16u && sw_mode <= 19u) ||
                           (sw_mode >= 24u && sw_mode <= 27u);
    const bool is_4k_sw = (sw_mode >= 4u && sw_mode <= 7u) || (sw_mode >= 20u && sw_mode <= 23u);
    std::uint64_t clean_va = va;
    std::uint8_t pb_xor = 0u;
    if (is_64k_sw) {
        clean_va = va & ~0xFFFFULL;
        if (sw_mode >= 24u && sw_mode <= 27u) pb_xor = static_cast<std::uint8_t>((va >> 8) & 0xFFu);
    } else if (is_4k_sw) {
        clean_va = va & ~0xFFFULL;
        if (sw_mode >= 20u && sw_mode <= 23u) pb_xor = static_cast<std::uint8_t>((va >> 8) & 0x0Fu);
    }
    image.raw_va = va;
    image.gpu_va = clean_va;
    image.image_base_va = clean_va;
    image.pipe_bank_xor = pb_xor;
    return clean_va >= 0x10000ULL;
}

void GuestViewStore::Remember(SIZE_T handle, GuestView token, ID3D12Resource* resident, bool cpu_constant) {
    std::lock_guard lock(mutex_);
    // Each caller writes the native descriptor at handle or resets its raw offset,
    // so the next submission has to write an address view there again.
    slot_bindings_.erase(handle);
    EraseShownLocked(handle);
    if (token.IsAddressSrv() || cpu_constant) {
        address_srvs_[handle] = token;
        has_address_srvs_.store(true, std::memory_order_relaxed);
    } else if (!address_srvs_.empty() && address_srvs_.erase(handle)) {
        has_address_srvs_.store(!address_srvs_.empty(), std::memory_order_relaxed);
    }
    if (token.Valid()) registered_[handle] = token;
    else registered_.erase(handle);
    if (resident) resident_images_[handle] = resident;
    else resident_images_.erase(handle);
}

void GuestViewStore::ReplaceResident(SIZE_T handle, ID3D12Resource* previous, ID3D12Resource* replacement) {
    std::lock_guard lock(mutex_);
    const auto it = resident_images_.find(handle);
    if (it != resident_images_.end() && it->second.Get() == previous) it->second = replacement;
}

GuestView GuestViewStore::Recall(SIZE_T handle) const {
    std::lock_guard lock(mutex_);
    auto it = registered_.find(handle);
    return it == registered_.end() ? GuestView{} : it->second;
}

bool GuestViewStore::ForgetAddressSrv(SIZE_T handle) {
    if (!HasAddressSrvs()) return false;
    std::lock_guard lock(mutex_);
    if (!address_srvs_.erase(handle)) return false;
    slot_bindings_.erase(handle);
    registered_.erase(handle);
    EraseShownLocked(handle);
    has_address_srvs_.store(!address_srvs_.empty(), std::memory_order_relaxed);
    return true;
}

std::vector<std::pair<SIZE_T, GuestView>> GuestViewStore::AddressSrvs(SIZE_T begin, SIZE_T end) const {
    if (!HasAddressSrvs() || begin >= end) return {};
    std::lock_guard lock(mutex_);
    return {address_srvs_.lower_bound(begin), address_srvs_.lower_bound(end)};
}

void GuestViewStore::StageAddressViews(ID3D12Device* device, std::span<const UploadKey> keys, const Consumer& consumer,
                                       std::span<UploadLocation> locations, AddressUploadCache::Stats& stats) {
    uploads_.Stage(device, keys, consumer, locations, stats);
}

void GuestViewStore::ReleaseAddressUpload(const UploadKey& key) {
    uploads_.Release(key);
}

bool GuestViewStore::ClaimAddressBinding(SIZE_T dest, std::uint64_t allocation, std::uint64_t bytes) {
    std::lock_guard lock(mutex_);
    EraseShownLocked(dest);
    const auto [it, added] = slot_bindings_.try_emplace(dest, SlotBinding{allocation, bytes});
    if (added) return true;
    if (it->second.allocation == allocation && it->second.bytes == bytes) return false;
    it->second = {allocation, bytes};
    return true;
}

void GuestViewStore::ForgetAddressBinding(SIZE_T dest) {
    std::lock_guard lock(mutex_);
    slot_bindings_.erase(dest);
    EraseShownLocked(dest);
}

} // namespace xsx::d3d
