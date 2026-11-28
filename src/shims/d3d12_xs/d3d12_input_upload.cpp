#include "shims/d3d12_xs/d3d12_input_upload.h"
#include "shims/d3d12_xs/d3d12_readable_region.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "common/logger.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>

namespace xsx::d3d {

namespace {
constexpr std::uint64_t kIdleUploadBudget = 8u << 20;
constexpr std::uint64_t kPlacement = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

bool ReadAddress(std::uint64_t address, void* destination, SIZE_T bytes) noexcept {
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                             destination, bytes, &copied) && copied == bytes;
}

// First and one past the last byte where a and b differ; the caller knows that they do.
std::size_t FirstDifference(const std::uint8_t* a, const std::uint8_t* b, std::size_t bytes) noexcept {
    constexpr std::size_t block = 256;
    std::size_t i = 0;
    while (i + block <= bytes && std::memcmp(a + i, b + i, block) == 0) i += block;
    while (i < bytes && a[i] == b[i]) ++i;
    return i;
}

std::size_t EndOfDifference(const std::uint8_t* a, const std::uint8_t* b, std::size_t bytes) noexcept {
    constexpr std::size_t block = 256;
    std::size_t end = bytes;
    while (end >= block && std::memcmp(a + end - block, b + end - block, block) == 0) end -= block;
    while (end && a[end - 1] == b[end - 1]) --end;
    return end;
}

bool CreateMappedUpload(ID3D12Device* device, std::uint64_t bytes, const char* tag,
                        Microsoft::WRL::ComPtr<ID3D12Resource>& resource, std::uint8_t*& mapped) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource)))) return false;
    TraceGpuResource(device, resource.Get(), tag);
    // The CPU only writes upload memory. Its write-combined pages are never read back.
    const D3D12_RANGE no_read{};
    void* address = nullptr;
    if (FAILED(resource->Map(0, &no_read, &address)) || !address) {
        resource.Reset();
        return false;
    }
    mapped = static_cast<std::uint8_t*>(address);
    return true;
}
}

std::uint64_t ReadableInputBytes(std::uint64_t address, std::uint64_t requested) noexcept {
    return ReadableInputRegion{}.ReadableBytes(address, requested);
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
        if (Take(free_pages_, free_bytes_, capacity, page)) return true;
    }
    page.capacity = capacity;
    if (!CreateMappedUpload(device, capacity, "input_upload.page", page.resource, page.mapped)) return false;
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
    // Declared before the lock: the pages it collects release their tracking after the lock is gone.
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

bool BulkGuestSnapshot::Transfer(std::uint64_t address, std::uint64_t bytes) {
    if (scratch_.size() < bytes) scratch_.resize(static_cast<std::size_t>(bytes));
    ++reads_;
    if (!ReadAddress(address, scratch_.data(), static_cast<SIZE_T>(bytes))) return false;
    bytes_read_ += bytes;
    return true;
}

void BulkGuestSnapshot::ReadLong(std::size_t index, const Range& range, const Visit& visit) {
    for (std::uint64_t offset = 0; offset < range.bytes; offset += kChunkBytes) {
        const auto length = (std::min)(kChunkBytes, range.bytes - offset);
        if (!Transfer(range.address + offset, length)) {
            visit(index, offset, nullptr, 0);
            return;
        }
        visit(index, offset, scratch_.data(), length);
    }
}

void BulkGuestSnapshot::Read(std::span<const Range> ranges, const Visit& visit) {
    reads_ = region_queries_ = bytes_read_ = 0;
    order_.resize(ranges.size());
    std::iota(order_.begin(), order_.end(), std::size_t{0});
    std::sort(order_.begin(), order_.end(), [&](std::size_t a, std::size_t b) {
        const auto& x = ranges[a];
        const auto& y = ranges[b];
        return x.address != y.address ? x.address < y.address : x.bytes > y.bytes;
    });
    // Ranges arrive in address order, so one positive VirtualQuery serves every range in its region.
    ReadableInputRegion readable;
    for (std::size_t i = 0; i < order_.size();) {
        const auto first = order_[i];
        const auto& head = ranges[first];
        if (!head.bytes || readable.ReadableBytes(head.address, head.bytes) != head.bytes) {
            visit(first, 0, nullptr, 0);
            ++i;
            continue;
        }
        if (head.bytes > kChunkBytes) {
            ReadLong(first, head, visit);
            ++i;
            continue;
        }
        const auto begin = head.address;
        auto end = head.address + head.bytes;
        auto j = i + 1;
        for (; j < order_.size(); ++j) {
            const auto& next = ranges[order_[j]];
            if (!next.bytes || next.bytes > kChunkBytes || next.bytes > UINT64_MAX - next.address) break;
            if (next.address > end && next.address - end > kGapBytes) break;
            const auto merged = (std::max)(end, next.address + next.bytes);
            if (merged - begin > kChunkBytes) break;
            // The extension, including a gap before the next range, must be readable as a whole.
            if (merged > end && readable.ReadableBytes(end, merged - end) != merged - end) break;
            end = merged;
        }
        if (Transfer(begin, end - begin)) {
            for (auto k = i; k < j; ++k) {
                const auto index = order_[k];
                visit(index, 0, scratch_.data() + (ranges[index].address - begin), ranges[index].bytes);
            }
        } else {
            // The guest changed the mapping during the read. Each range now stands alone.
            for (auto k = i; k < j; ++k) {
                const auto index = order_[k];
                const auto& range = ranges[index];
                if (Transfer(range.address, range.bytes)) visit(index, 0, scratch_.data(), range.bytes);
                else visit(index, 0, nullptr, 0);
            }
        }
        i = j;
    }
    region_queries_ = readable.Queries();
}

std::size_t AddressUploadCache::KeyHash::operator()(const Key& key) const noexcept {
    std::uint64_t h = key.address * 0x9E3779B97F4A7C15ULL;
    h ^= key.bytes + 0x7F4A7C159E3779B9ULL + (h << 6) + (h >> 2);
    return static_cast<std::size_t>(h);
}

std::uint64_t AddressUploadCache::Completed(ID3D12Fence* fence) {
    for (const auto& [known, value] : completed_)
        if (known == fence) return value;
    const auto value = fence->GetCompletedValue();
    completed_.emplace_back(fence, value);
    return value;
}

bool AddressUploadCache::Pending(std::vector<FenceReader>& readers) {
    // A reader without a fence cannot report completion; its upload stays untouched.
    std::erase_if(readers, [&](const FenceReader& reader) {
        return reader.fence && Completed(reader.fence.Get()) >= reader.value;
    });
    return !readers.empty();
}

bool AddressUploadCache::Allocate(ID3D12Device* device, std::uint64_t bytes, Block& out) {
    if (!device || !bytes || bytes > UINT64_MAX - (kAlignment - 1)) return false;
    const auto size = (bytes + kAlignment - 1) & ~(kAlignment - 1);
    if (size <= kSlabBytes) {
        for (const auto& owned : slabs_) {
            auto* slab = owned.get();
            if (slab->dedicated || slab->free_bytes < size) continue;
            for (auto it = slab->free.begin(); it != slab->free.end(); ++it) {
                if (it->second < size) continue;
                const auto offset = it->first;
                const auto remaining = it->second - size;
                slab->free.erase(it);
                if (remaining) slab->free.emplace(offset + size, remaining);
                slab->free_bytes -= size;
                out = {slab, offset, size, next_allocation_++};
                return true;
            }
        }
    }
    const bool dedicated = size > kSlabBytes;
    const auto capacity = dedicated ? size : kSlabBytes;
    auto slab = std::make_unique<Slab>();
    if (!CreateMappedUpload(device, capacity, dedicated ? "address_upload.large" : "address_upload.slab",
                            slab->resource, slab->mapped)) return false;
    slab->capacity = capacity;
    slab->dedicated = dedicated;
    if (capacity > size) {
        slab->free.emplace(size, capacity - size);
        slab->free_bytes = capacity - size;
    }
    out = {slab.get(), 0, size, next_allocation_++};
    slabs_.push_back(std::move(slab));
    slab_bytes_ += capacity;
    return true;
}

void AddressUploadCache::ReleaseSlab(Slab* slab) noexcept {
    const auto it = std::find_if(slabs_.begin(), slabs_.end(), [&](const auto& owned) { return owned.get() == slab; });
    if (it == slabs_.end()) return;
    slab_bytes_ -= slab->capacity;
    slabs_.erase(it);
}

void AddressUploadCache::Free(Block& block) {
    auto* slab = std::exchange(block.slab, nullptr);
    if (!slab) return;
    if (slab->dedicated) {
        ReleaseSlab(slab);
        return;
    }
    auto offset = block.offset;
    auto bytes = block.bytes;
    auto next = slab->free.lower_bound(offset);
    if (next != slab->free.begin()) {
        const auto previous = std::prev(next);
        if (previous->first + previous->second == offset) {
            offset = previous->first;
            bytes += previous->second;
            slab->free.erase(previous);
        }
    }
    if (next != slab->free.end() && offset + bytes == next->first) {
        bytes += next->second;
        slab->free.erase(next);
    }
    slab->free.emplace(offset, bytes);
    slab->free_bytes += block.bytes;
    // Empty slabs serve later uploads while the cache stays within its budget.
    if (slab->free_bytes == slab->capacity && slab_bytes_ > budget_) ReleaseSlab(slab);
}

void AddressUploadCache::Remove(std::unordered_map<Key, Entry, KeyHash>::iterator it) {
    auto& entry = it->second;
    if (entry.block.slab) {
        cached_bytes_ -= entry.block.bytes;
        if (Pending(entry.readers)) {
            retired_bytes_ += entry.block.bytes;
            retired_.push_back({entry.block, std::move(entry.readers)});
            entry.block = {};
        } else {
            Free(entry.block);
        }
    }
    lru_.erase(entry.lru);
    entries_.erase(it);
}

void AddressUploadCache::Evict(std::uint64_t stamp, Stats& stats) {
    for (auto it = lru_.begin(); it != lru_.end() && cached_bytes_ + retired_bytes_ > budget_;) {
        const auto found = entries_.find(*it);
        ++it;
        auto& entry = found->second;
        if (entry.stamp == stamp || Pending(entry.readers)) continue;
        ++stats.evicted;
        stats.evicted_bytes += entry.block.bytes;
        Remove(found);
    }
    for (auto i = slabs_.size(); i-- > 0 && slab_bytes_ > budget_;) {
        auto* slab = slabs_[i].get();
        if (!slab->dedicated && slab->free_bytes == slab->capacity) ReleaseSlab(slab);
    }
}

void AddressUploadCache::Stage(ID3D12Device* device, std::span<const Key> keys, const FenceReader& reader,
                               std::span<Location> locations, Stats& stats) {
    stats = {};
    std::lock_guard lock(mutex_);
    completed_.clear();
    const auto stamp = ++stamp_;
    std::erase_if(retired_, [&](Retired& old) {
        if (Pending(old.readers)) return false;
        retired_bytes_ -= old.block.bytes;
        Free(old.block);
        return true;
    });
    ranges_.resize(keys.size());
    work_.assign(keys.size(), Work{});
    for (std::size_t i = 0; i < keys.size(); ++i) {
        ranges_[i] = {keys[i].address, keys[i].bytes};
        stats.bytes += keys[i].bytes;
    }
    stats.ranges = keys.size();
    snapshot_.Read(ranges_, [&](std::size_t i, std::uint64_t offset, const std::uint8_t* data, std::uint64_t length) {
        auto& work = work_[i];
        if (!data) {
            work.failed = true;
            // Earlier pieces may have changed the shadow without reaching the upload.
            if (work.entry) work.entry->valid = false;
            return;
        }
        if (!work.entry) {
            const auto [it, added] = entries_.try_emplace(keys[i]);
            auto& entry = it->second;
            if (added) entry.lru = lru_.insert(lru_.end(), keys[i]);
            work.entry = &entry;
            if (!entry.shadow) {
                try {
                    entry.shadow = std::make_unique_for_overwrite<std::uint8_t[]>(static_cast<std::size_t>(keys[i].bytes));
                } catch (const std::bad_alloc&) {
                    work.failed = true;
                    return;
                }
                entry.valid = false;
            }
        }
        if (work.failed) return;
        auto& entry = *work.entry;
        auto* shadow = entry.shadow.get() + offset;
        const auto bytes = static_cast<std::size_t>(length);
        std::size_t first = 0, end = bytes;
        if (entry.valid) {
            if (std::memcmp(shadow, data, bytes) == 0) return;
            // Only the changed span reaches the write-combined upload.
            first = FirstDifference(shadow, data, bytes);
            end = EndOfDifference(shadow, data, bytes);
        }
        std::memcpy(shadow + first, data + first, end - first);
        work.dirty_begin = (std::min)(work.dirty_begin, offset + first);
        work.dirty_end = (std::max)(work.dirty_end, offset + end);
    });
    stats.snapshot_bytes = snapshot_.BytesRead();
    stats.reads = snapshot_.Reads();
    stats.region_queries = snapshot_.RegionQueries();

    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto& key = keys[i];
        auto& work = work_[i];
        locations[i] = {};
        auto* entry = work.entry;
        if (work.failed || !entry) {
            ++stats.unreadable;
            if (entry && !entry->block.slab) Remove(entries_.find(key));
            continue;
        }
        const bool changed = work.dirty_begin < work.dirty_end;
        bool uploaded = false;
        if (!changed && entry->block.slab) {
            ++stats.hits;
            stats.reused_bytes += key.bytes;
        } else if (entry->block.slab && !Pending(entry->readers)) {
            // Every earlier reader has finished: only the changed bytes need to reach the upload.
            std::memcpy(entry->block.slab->mapped + entry->block.offset + work.dirty_begin,
                        entry->shadow.get() + work.dirty_begin,
                        static_cast<std::size_t>(work.dirty_end - work.dirty_begin));
            ++stats.uploads;
            stats.uploaded_bytes += work.dirty_end - work.dirty_begin;
            uploaded = true;
        } else {
            Block fresh;
            if (!Allocate(device, key.bytes, fresh)) {
                ++stats.failed;
                entry->valid = false;
                if (!failure_logged_) {
                    failure_logged_ = true;
                    char msg[192]{};
                    std::snprintf(msg, sizeof(msg),
                                  "Address upload cache: no upload memory for %llu bytes (cached=%llu slabs=%llu)",
                                  static_cast<unsigned long long>(key.bytes), static_cast<unsigned long long>(cached_bytes_),
                                  static_cast<unsigned long long>(slab_bytes_));
                    XSX_LOG_WARN("D3D12", msg);
                }
                if (!entry->block.slab) Remove(entries_.find(key));
                continue;
            }
            auto* target = fresh.slab->mapped + fresh.offset;
            std::memcpy(target, entry->shadow.get(), static_cast<std::size_t>(key.bytes));
            // A raw view rounds a partial last DWORD up; that tail always reads zero.
            if (fresh.bytes > key.bytes) std::memset(target + key.bytes, 0, static_cast<std::size_t>(fresh.bytes - key.bytes));
            if (entry->block.slab) {
                // In flight on an earlier submission: that GPU work keeps reading the old location.
                cached_bytes_ -= entry->block.bytes;
                retired_bytes_ += entry->block.bytes;
                retired_.push_back({entry->block, std::move(entry->readers)});
                entry->readers.clear();
            }
            entry->block = fresh;
            cached_bytes_ += fresh.bytes;
            ++stats.uploads;
            stats.uploaded_bytes += key.bytes;
            uploaded = true;
        }
        entry->valid = true;
        const auto same = std::find_if(entry->readers.begin(), entry->readers.end(),
                                       [&](const FenceReader& r) { return r.fence.Get() == reader.fence.Get(); });
        if (same != entry->readers.end()) same->value = (std::max)(same->value, reader.value);
        else entry->readers.push_back(reader);
        entry->stamp = stamp;
        lru_.splice(lru_.end(), lru_, entry->lru);
        locations[i] = {entry->block.slab->resource.Get(), entry->block.offset, entry->block.allocation, uploaded};
    }
    Evict(stamp, stats);
    stats.slabs = slabs_.size();
    stats.entries = entries_.size();
    stats.slab_bytes = slab_bytes_;
    stats.cached_bytes = cached_bytes_;
    stats.retired_bytes = retired_bytes_;
}

void AddressUploadCache::Release(const Key& key) {
    std::lock_guard lock(mutex_);
    completed_.clear();
    const auto it = entries_.find(key);
    if (it != entries_.end()) Remove(it);
}

void AddressUploadCache::Shutdown() noexcept {
    std::lock_guard lock(mutex_);
    entries_.clear();
    lru_.clear();
    retired_.clear();
    slabs_.clear();
    completed_.clear();
    slab_bytes_ = cached_bytes_ = retired_bytes_ = 0;
}

std::uint64_t AddressUploadBudgetFromEnvironment() noexcept {
    constexpr std::uint64_t max_mib = 65536;
    wchar_t value[16]{};
    const auto length = GetEnvironmentVariableW(L"XSX_ADDRESS_UPLOAD_CACHE_MB", value, 16);
    if (!length) return AddressUploadCache::kDefaultBudgetBytes;
    std::uint64_t mib = 0;
    bool valid = length < 16;
    for (DWORD i = 0; valid && i < length; ++i) {
        valid = value[i] >= L'0' && value[i] <= L'9';
        mib = mib * 10 + static_cast<std::uint64_t>(value[i] - L'0');
        valid = valid && mib <= max_mib;
    }
    try {
        if (!valid) {
            XSX_LOG_WARN("D3D12", "XSX_ADDRESS_UPLOAD_CACHE_MB must be 0 to 65536; using " +
                std::to_string(AddressUploadCache::kDefaultBudgetBytes >> 20) + " MiB");
            return AddressUploadCache::kDefaultBudgetBytes;
        }
        XSX_LOG_INFO("D3D12", "Address upload cache budget " + std::to_string(mib) + " MiB (XSX_ADDRESS_UPLOAD_CACHE_MB)");
    } catch (const std::bad_alloc&) {
    }
    return valid ? mib << 20 : AddressUploadCache::kDefaultBudgetBytes;
}

} // namespace xsx::d3d
