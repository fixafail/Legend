#include "shims/d3d12_xs/d3d12_input_upload.h"
#include "shims/d3d12_xs/d3d12_readable_region.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace xsx::d3d {

namespace {
constexpr std::uint64_t kIdleUploadBudget = 8u << 20;
constexpr std::uint64_t kTransferBudget = 128u << 20;
constexpr std::uint64_t kPlacement = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
}

std::uint64_t ReadableInputBytes(std::uint64_t address, std::uint64_t requested) noexcept {
    return ReadableInputRegion{}.ReadableBytes(address, requested);
}

InputUploadPool::ReuseWindow::ReuseWindow(InputUploadPool& pool) noexcept : pool_(pool) {
    std::lock_guard lock(pool_.mutex_);
    ++pool_.active_transfers_;
}

InputUploadPool::ReuseWindow::~ReuseWindow() {
    std::vector<Page> unused;
    {
        std::lock_guard lock(pool_.mutex_);
        if (--pool_.active_transfers_ == 0) {
            unused.swap(pool_.transfer_pages_);
            pool_.transfer_bytes_ = 0;
        }
    }
    // The lock is released before the local vector destroys its native buffers.
}

void InputUploadPool::Page::ReleaseTracking() noexcept {
    if (!owner || !resource) return;
    auto* pool = std::exchange(owner, nullptr);
    auto* raw = resource.Get();
    std::lock_guard lock(pool->mutex_);
    pool->live_pages_.erase(raw);
}

Microsoft::WRL::ComPtr<ID3D12Resource> InputUploadPool::FindLiveResource(
    ID3D12Resource* candidate, D3D12_GPU_VIRTUAL_ADDRESS expected_va) noexcept {
    if (!candidate || !expected_va) return {};
    std::lock_guard lock(mutex_);
    const auto it = live_pages_.find(candidate);
    if (it == live_pages_.end() || it->second.gpu_va != expected_va) return {};
    return candidate;
}

bool InputUploadPool::RefreshLiveBytes(ID3D12Resource* resource, std::uint64_t first, std::uint64_t guest_va,
                                       std::uint64_t bytes, bool& changed) noexcept {
    changed = false;
    constexpr std::uint64_t max_bytes = 65536;
    if (!resource || !guest_va || !bytes || bytes > max_bytes) return false;
    // Guest submission threads can run on small stacks.
    thread_local std::vector<std::uint8_t> scratch;
    scratch.resize(static_cast<size_t>(bytes));
    auto* current = scratch.data();
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest_va), current,
                           static_cast<SIZE_T>(bytes), &read) || read != bytes) return false;
    std::lock_guard lock(mutex_);
    const auto it = live_pages_.find(resource);
    if (it == live_pages_.end() || !it->second.mapped) return false;
    const auto& page = it->second;
    if (first > page.capacity || bytes > page.capacity - first) return false;
    auto* target = page.mapped + first;
    if (std::memcmp(target, current, static_cast<size_t>(bytes)) == 0) return true;
    std::memcpy(target, current, static_cast<size_t>(bytes));
    changed = true;
    return true;
}

bool InputUploadPool::SameLiveBytes(ID3D12Resource* res_a, std::uint64_t first_a,
                                    ID3D12Resource* res_b, std::uint64_t first_b,
                                    std::uint64_t bytes) noexcept {
    if (!res_a || !res_b) return false;
    if (!bytes) return true;
    std::lock_guard lock(mutex_);
    const auto it_a = live_pages_.find(res_a);
    const auto it_b = live_pages_.find(res_b);
    if (it_a == live_pages_.end() || it_b == live_pages_.end()) return false;
    const auto& a = it_a->second;
    const auto& b = it_b->second;
    if (!a.mapped || !b.mapped) return false;
    if (first_a > a.capacity || bytes > a.capacity - first_a) return false;
    if (first_b > b.capacity || bytes > b.capacity - first_b) return false;
    if (res_a == res_b && first_a == first_b) return true;
    return std::memcmp(a.mapped + first_a, b.mapped + first_b, static_cast<std::size_t>(bytes)) == 0;
}

bool InputUploadPool::Take(std::vector<Page>& pages, std::uint64_t& bytes, std::uint64_t size, Page& out) noexcept {
    auto pos = std::lower_bound(pages.begin(), pages.end(), size,
        [](const Page& p, std::uint64_t wanted) { return p.capacity < wanted; });
    if (pos == pages.end() || pos->capacity != size) return false;
    out = std::move(*pos);
    pages.erase(pos);
    bytes -= size;
    return true;
}

bool InputUploadPool::Store(std::vector<Page>& pages, std::uint64_t& bytes, Page& page) noexcept {
    const auto size = page.capacity;
    const auto pos = std::lower_bound(pages.begin(), pages.end(), size,
        [](const Page& p, std::uint64_t wanted) { return p.capacity < wanted; });
    page.used = 0;
    try {
        pages.insert(pos, std::move(page));
    } catch (const std::bad_alloc&) {
        return false;
    }
    bytes += size;
    return true;
}

bool InputUploadPool::Acquire(ID3D12Device* device, std::uint64_t bytes, Page& page) noexcept {
    // Small committed buffers already occupy a whole placement unit. Expose
    // that capacity inside the pool so equal-sized allocations can be reused.
    const std::uint64_t capacity = bytes <= kIdleUploadBudget
        ? (bytes + kPlacement - 1) / kPlacement * kPlacement : bytes;
    if (capacity <= kIdleUploadBudget) {
        std::lock_guard lock(mutex_);
        if (Take(transfer_pages_, transfer_bytes_, capacity, page) ||
            Take(free_pages_, free_bytes_, capacity, page)) return true;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = capacity;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    page.capacity = desc.Width;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page.resource)))) return false;
    TraceGpuResource(device, page.resource.Get(), "input_upload.page");
    const D3D12_RANGE no_read{};
    void* mapped = nullptr;
    if (FAILED(page.resource->Map(0, &no_read, &mapped))) return false;
    page.mapped = static_cast<std::uint8_t*>(mapped);
    {
        std::lock_guard lock(mutex_);
        try {
            live_pages_[page.resource.Get()] = {page.resource->GetGPUVirtualAddress(), page.mapped, page.capacity};
            page.owner = this;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    return true;
}

void InputUploadPool::Recycle(std::vector<Page>& pages) noexcept {
    std::vector<Page> retired;
    retired.reserve(pages.size());
    std::lock_guard lock(mutex_);
    for (auto& page : pages) {
        if (page.capacity > kIdleUploadBudget) {
            retired.push_back(std::move(page));
            continue;
        }
        if (page.capacity <= kIdleUploadBudget - free_bytes_) {
            if (Store(free_pages_, free_bytes_, page)) continue;
        } else if (!free_pages_.empty() && free_pages_.back().capacity > page.capacity) {
            // Within the persistent budget prefer more independently reusable pages.
            Page evicted = std::move(free_pages_.back());
            free_bytes_ -= evicted.capacity;
            free_pages_.pop_back();
            if (Store(free_pages_, free_bytes_, page))
                page = std::move(evicted);
            else
                retired.push_back(std::move(evicted));
        }
        if (page.resource && active_transfers_ && page.capacity <= kTransferBudget - transfer_bytes_)
            Store(transfer_pages_, transfer_bytes_, page);
        if (page.resource)
            retired.push_back(std::move(page));
    }
}

bool InputUploadBatch::Reserve(ID3D12Device* device, std::uint64_t size, AddressUpload& out) {
    constexpr std::uint64_t alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    if (!device || !size || size > UINT64_MAX - (alignment - 1)) return false;
    const auto bytes = (size + alignment - 1) & ~(alignment - 1);
    if (pages_.empty() || bytes > pages_.back().capacity - pages_.back().used) {
        InputUploadPool::Page page;
        if (!pool_->Acquire(device, bytes, page)) return false;
        pages_.push_back(std::move(page));
    }
    auto& page = pages_.back();
    const auto offset = page.used;
    out.resource = page.resource.Get();
    out.mapped = page.mapped + offset;
    out.gpu = page.resource->GetGPUVirtualAddress() + offset;
    if (bytes > size) std::memset(out.mapped + size, 0, bytes - size);
    page.used += bytes;
    return true;
}

bool InputUploadBatch::ReserveStaging(ID3D12Device* device, std::uint64_t size, ID3D12Resource*& resource,
                                      std::uint64_t& offset, std::uint8_t*& mapped) {
    AddressUpload upload{};
    if (!Reserve(device, size, upload)) return false;
    resource = upload.resource;
    offset = upload.gpu - upload.resource->GetGPUVirtualAddress();
    mapped = upload.mapped;
    return true;
}

static bool ReadAddress(std::uint64_t address, void* destination, SIZE_T bytes) noexcept {
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                             destination, bytes, &copied) && copied == bytes;
}

D3D12_GPU_VIRTUAL_ADDRESS InputUploadBatch::Copy(ID3D12Device* device, std::uint64_t guest_va,
                                                 UINT size, ID3D12Resource** resource,
                                                 const std::uint8_t** mapped_out) noexcept {
    if (resource) *resource = nullptr;
    if (mapped_out) *mapped_out = nullptr;
    AddressUpload upload{};
    if (!guest_va || !Reserve(device, size, upload)) return 0;
    // Validate and copy exactly the referenced bytes. On large, uniformly mapped
    // UMA allocations VirtualQuery walks well beyond the data consumed by a draw.
    if (!ReadAddress(guest_va, upload.mapped, size)) {
        pages_.back().used = upload.mapped - pages_.back().mapped;
        return 0;
    }
    if (resource) *resource = upload.resource;
    if (mapped_out) *mapped_out = upload.mapped;
    return upload.gpu;
}

D3D12_GPU_VIRTUAL_ADDRESS InputUploadBatch::CopyBytes(ID3D12Device* device, const void* src,
                                                      std::size_t bytes, std::size_t alignment) noexcept {
    if (!device || !src || bytes == 0u) return 0ULL;
    if (alignment <= D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) {
        AddressUpload upload{};
        if (!Reserve(device, bytes, upload)) return 0ULL;
        std::memcpy(upload.mapped, src, bytes);
        return upload.gpu;
    }
    if ((alignment & (alignment - 1u)) != 0u || bytes > UINT64_MAX - alignment) return 0ULL;
    AddressUpload upload{};
    if (!Reserve(device, bytes + alignment, upload)) return 0ULL;
    const std::uintptr_t base_addr = static_cast<std::uintptr_t>(upload.gpu);
    const std::uintptr_t aligned_gpu =
        (base_addr + (alignment - 1u)) & ~(static_cast<std::uintptr_t>(alignment - 1u));
    const std::size_t delta = static_cast<std::size_t>(aligned_gpu - base_addr);
    std::memcpy(upload.mapped + delta, src, bytes);
    return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(aligned_gpu);
}

InputUploadBatch::ConstantBytes InputUploadBatch::ReadConstant(AddressRange range) {
    if (!range.bytes || range.bytes > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16ULL) return {};
    auto bytes = std::make_shared<std::vector<std::uint8_t>>(static_cast<size_t>(range.bytes));
    return ReadAddress(range.address, bytes->data(), bytes->size()) ? bytes : nullptr;
}

D3D12_GPU_VIRTUAL_ADDRESS InputUploadBatch::CopyMappedRoot(ID3D12Device* device, UINT64 guest, UINT64 begin,
                                                            UINT64 end, const std::uint8_t** mapped_out) noexcept {
    if (mapped_out) *mapped_out = nullptr;
    if (!begin || guest < begin || guest >= end) return 0;
    const auto bytes = end - begin;
    const auto offset = guest - begin;
    try {
        auto& snapshot = root_snapshots_[{begin, bytes}];
        root_scratch_.resize(bytes);
        if (!ReadAddress(begin, root_scratch_.data(), bytes)) return 0;
        if (snapshot.bytes != root_scratch_) {
            AddressUpload upload{};
            if (!Reserve(device, bytes, upload)) return 0;
            std::memcpy(upload.mapped, root_scratch_.data(), bytes);
            snapshot.upload = upload;
            snapshot.bytes.swap(root_scratch_);
        }
        if (mapped_out) *mapped_out = snapshot.bytes.data() + offset;
        return snapshot.upload.gpu + offset;
    } catch (const std::bad_alloc&) {
        return 0;
    } catch (const std::length_error&) {
        return 0;
    }
}

void InputUploadBatch::FinishRootRecording() noexcept {
    root_snapshots_.clear();
    std::vector<std::uint8_t>().swap(root_scratch_);
}

void InputUploadBatch::PrepareAddressViews(ID3D12Device* device, std::span<const AddressRange> ranges, const Constants& constants) {
    // Pack known, distinct CPU sources in queue-owned pages. Size each page for
    // its actual inputs so a short final group does not reserve an entire slab.
    constexpr std::uint64_t limit = 4u << 20;
    constexpr std::uint64_t alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    static const bool pack = [] {
        wchar_t value[4]{};
        return GetEnvironmentVariableW(L"XSX_PACK_ADDRESS_UPLOADS", value, 4) != 1 || value[0] != L'0';
    }();
    using Pending = decltype(address_views_)::iterator;
    std::vector<Pending> pending;
    std::uint64_t group_bytes = 0;
    ReadableInputRegion readable;
    auto upload_group = [&] {
        if (pack && pending.size() > 1 &&
            (pages_.empty() || group_bytes > pages_.back().capacity - pages_.back().used)) {
            InputUploadPool::Page page;
            // If the combined allocation fails, Reserve can still serve each
            // individual view from a smaller page.
            if (pool_->Acquire(device, group_bytes, page)) pages_.push_back(std::move(page));
        }
        for (auto it : pending) {
            const auto [address, bytes, constant] = it->first;
            AddressUpload upload{};
            if (!Reserve(device, bytes, upload)) continue;
            if (constant) {
                std::memcpy(upload.mapped, it->second.constant_bytes->data(), bytes);
            } else if (!ReadAddress(address, upload.mapped, bytes)) {
                pages_.back().used = upload.mapped - pages_.back().mapped;
                continue;
            }
            it->second.resource = upload.resource;
            it->second.gpu = upload.gpu;
            ++copied_count_;
            copied_bytes_ += bytes;
        }
        pending.clear();
        group_bytes = 0;
        region_queries_ += readable.Queries();
        readable = {};
    };
    for (auto range : ranges) {
        auto [it, fresh] = address_views_.try_emplace(range);
        if (!fresh || !range.bytes || range.bytes > UINT64_MAX - (alignment - 1)) continue;
        if (range.constant) {
            const auto found = constants.find(range);
            if (found == constants.end() || !found->second) continue;
            it->second.constant_bytes = found->second;
        } else if (readable.ReadableBytes(range.address, range.bytes) != range.bytes) continue;
        const auto padded = (range.bytes + alignment - 1) & ~(alignment - 1);
        if (group_bytes && padded > limit - group_bytes) upload_group();
        pending.push_back(it);
        group_bytes += padded;
        if (group_bytes >= limit) upload_group();
    }
    upload_group();
}

InputUploadBatch::AddressView InputUploadBatch::FindAddressView(AddressRange range) const {
    const auto it = address_views_.find(range);
    return it != address_views_.end() ? it->second : AddressView{};
}

std::uint64_t InputUploadBatch::DistinctSourceBytes() const noexcept {
    std::uint64_t end = 0, bytes = 0;
    for (const auto& [range, view] : address_views_) {
        if (!view.resource) continue;
        const auto next = range.address + range.bytes;
        if (next > end) {
            bytes += next - (std::max)(end, range.address);
            end = next;
        }
    }
    return bytes;
}

} // namespace xsx::d3d
