#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <compare>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xsx::d3d {

std::uint64_t ReadableInputBytes(std::uint64_t address, std::uint64_t requested) noexcept;

// A healthy queue returns its pages after the submission fence signals.
class InputUploadPool {
    friend class InputUploadBatch;
    struct Page {
        InputUploadPool* owner = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
        std::uint64_t used = 0;
        Page() = default;
        Page(Page&& other) noexcept
            : owner(std::exchange(other.owner, nullptr)),
              resource(std::move(other.resource)),
              mapped(std::exchange(other.mapped, nullptr)),
              capacity(std::exchange(other.capacity, 0)),
              used(std::exchange(other.used, 0)) {}
        Page& operator=(Page&& other) noexcept {
            if (this != &other) {
                ReleaseTracking();
                owner = std::exchange(other.owner, nullptr);
                resource = std::move(other.resource);
                mapped = std::exchange(other.mapped, nullptr);
                capacity = std::exchange(other.capacity, 0);
                used = std::exchange(other.used, 0);
            }
            return *this;
        }
        ~Page() { ReleaseTracking(); }
        Page(const Page&) = delete;
        Page& operator=(const Page&) = delete;
    private:
        void ReleaseTracking() noexcept;
    };
public:
    Microsoft::WRL::ComPtr<ID3D12Resource> FindLiveResource(
        ID3D12Resource* candidate, D3D12_GPU_VIRTUAL_ADDRESS expected_va) noexcept;
    bool SameLiveBytes(ID3D12Resource* res_a, std::uint64_t first_a,
                       ID3D12Resource* res_b, std::uint64_t first_b,
                       std::uint64_t bytes) noexcept;
    // Copy the current guest bytes into a live staged range at submission. The GPU reads guest constant
    // memory when a command executes, so a copy taken while recording can precede the guest's writes.
    // The range keeps its resource and offset; `changed` reports whether its bytes differed.
    bool RefreshLiveBytes(ID3D12Resource* resource, std::uint64_t first, std::uint64_t guest_va,
                          std::uint64_t bytes, bool& changed) noexcept;
private:
    struct LivePageInfo {
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va = 0;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
    };
    static bool Take(std::vector<Page>& pages, std::uint64_t& bytes, std::uint64_t size, Page& out) noexcept;
    static bool Store(std::vector<Page>& pages, std::uint64_t& bytes, Page& page) noexcept;
    bool Acquire(ID3D12Device* device, std::uint64_t bytes, Page& page) noexcept;
    void Recycle(std::vector<Page>& pages) noexcept;
    std::mutex mutex_;
    std::unordered_map<ID3D12Resource*, LivePageInfo> live_pages_;
    // Ordered by physical allocation size. Only pages whose submission has
    // retired can enter this vector.
    std::vector<Page> free_pages_;
    std::uint64_t free_bytes_{};
};

class InputUploadBatch {
public:
    explicit InputUploadBatch(std::shared_ptr<InputUploadPool> pool) : pool_(std::move(pool)) {}
    ~InputUploadBatch() { pool_->Recycle(pages_); }
    D3D12_GPU_VIRTUAL_ADDRESS Copy(ID3D12Device* device, std::uint64_t guest_va,
                                   UINT size, ID3D12Resource** resource = nullptr,
                                   const std::uint8_t** mapped_out = nullptr) noexcept;
    D3D12_GPU_VIRTUAL_ADDRESS CopyBytes(ID3D12Device* device, const void* src,
                                        std::size_t bytes, std::size_t alignment = 16u) noexcept;
    // Snapshot a mapped root SRV at bind time, like Copy. Repeated and interior
    // bindings share the native upload only if the CPU bytes still match.
    D3D12_GPU_VIRTUAL_ADDRESS CopyMappedRoot(ID3D12Device* device, UINT64 guest, UINT64 begin, UINT64 end,
                                            const std::uint8_t** mapped_out) noexcept;
    void FinishRootRecording() noexcept;
    // Upload memory the caller fills later; lives as long as this batch.
    bool ReserveStaging(ID3D12Device* device, std::uint64_t size, ID3D12Resource*& resource, std::uint64_t& offset,
                        std::uint8_t*& mapped);
private:
    struct AddressUpload {
        ID3D12Resource* resource;
        std::uint8_t* mapped;
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
    };
    struct RootRange {
        std::uint64_t address, bytes;
        auto operator<=>(const RootRange&) const = default;
    };
    bool Reserve(ID3D12Device* device, std::uint64_t size, AddressUpload& out);
    std::shared_ptr<InputUploadPool> pool_;
    std::vector<InputUploadPool::Page> pages_;
    struct RootSnapshot {
        std::vector<std::uint8_t> bytes;
        AddressUpload upload{};
    };
    std::map<RootRange, RootSnapshot> root_snapshots_;
    std::vector<std::uint8_t> root_scratch_;
};

// DEC-198a: one submission reads the guest ranges it stages in a single sorted pass. Overlapping,
// adjacent and nearby readable ranges share one ReadProcessMemory of at most kChunkBytes, and
// VirtualQuery runs once per region instead of once per range. A longer range arrives in
// consecutive pieces of at most kChunkBytes.
class BulkGuestSnapshot {
public:
    static constexpr std::uint64_t kChunkBytes = 8ull << 20;
    // Readable bytes between two ranges are read along with them when the gap is this small.
    static constexpr std::uint64_t kGapBytes = 64ull << 10;
    struct Range {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
    };
    // visit(index, offset, data, length) receives the pieces of ranges[index] in order. A range that
    // is not readable, or stops being readable while it is read, ends with a piece whose data is null.
    using Visit = std::function<void(std::size_t, std::uint64_t, const std::uint8_t*, std::uint64_t)>;
    void Read(std::span<const Range> ranges, const Visit& visit);
    // Counters of the last Read.
    std::uint64_t Reads() const noexcept { return reads_; }
    std::uint64_t RegionQueries() const noexcept { return region_queries_; }
    std::uint64_t BytesRead() const noexcept { return bytes_read_; }
private:
    bool Transfer(std::uint64_t address, std::uint64_t bytes);
    void ReadLong(std::size_t index, const Range& range, const Visit& visit);
    std::vector<std::uint8_t> scratch_;
    std::vector<std::size_t> order_;
    std::uint64_t reads_{}, region_queries_{}, bytes_read_{};
};

// The fence value that a submission signals after its GPU work.
struct FenceReader {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t value = 0;
};

// DEC-198a: persistent uploads of guest memory that submissions bind as raw views.
// Each upload keeps a host copy (shadow) of its bytes, so the dirty check compares guest memory
// with host memory and never reads the write-combined upload heap. Unchanged bytes keep their
// upload and descriptor across submissions. Changed bytes overwrite the upload in place once
// every earlier reader's fence has passed; otherwise they move to a new location and the old
// one returns to its slab when its readers finish. Uploads not used by the current submission
// leave in LRU order while the cache holds more than its budget.
class AddressUploadCache {
public:
    static constexpr std::uint64_t kSlabBytes = 4ull << 20;
    static constexpr std::uint64_t kAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    static constexpr std::uint64_t kDefaultBudgetBytes = 1024ull << 20;
    struct Key {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& key) const noexcept;
    };
    struct Location {
        ID3D12Resource* resource = nullptr;
        std::uint64_t offset = 0;
        // Identifies this resource range for as long as it holds the upload; never reused.
        std::uint64_t allocation = 0;
        bool uploaded = false;  // this submission wrote bytes to it
    };
    struct Stats {
        std::size_t ranges = 0, hits = 0, uploads = 0, unreadable = 0, failed = 0;
        std::uint64_t bytes = 0, uploaded_bytes = 0, reused_bytes = 0;
        std::uint64_t snapshot_bytes = 0, reads = 0, region_queries = 0;
        std::uint64_t evicted = 0, evicted_bytes = 0;
        // State after the submission.
        std::size_t slabs = 0, entries = 0;
        std::uint64_t slab_bytes = 0, cached_bytes = 0, retired_bytes = 0;
    };
    explicit AddressUploadCache(std::uint64_t budget_bytes = kDefaultBudgetBytes) noexcept : budget_(budget_bytes) {}
    AddressUploadCache(const AddressUploadCache&) = delete;
    AddressUploadCache& operator=(const AddressUploadCache&) = delete;
    // Stage distinct keys for one submission whose GPU work signals reader.fence to reader.value.
    // locations[i] receives the upload of keys[i]; its resource is null if the guest range cannot
    // be read or no upload memory is available.
    void Stage(ID3D12Device* device, std::span<const Key> keys, const FenceReader& reader,
               std::span<Location> locations, Stats& stats);
    // The range is bound from a native resource now and no longer needs its upload.
    void Release(const Key& key);
    void Shutdown() noexcept;
    std::uint64_t Budget() const noexcept { return budget_; }
private:
    struct Slab {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
        std::uint64_t free_bytes = 0;
        std::map<std::uint64_t, std::uint64_t> free;  // offset -> bytes, coalesced
        bool dedicated = false;  // one upload larger than a slab
    };
    struct Block {
        Slab* slab = nullptr;
        std::uint64_t offset = 0;
        std::uint64_t bytes = 0;
        std::uint64_t allocation = 0;
    };
    struct Entry {
        std::unique_ptr<std::uint8_t[]> shadow;
        Block block;
        std::vector<FenceReader> readers;
        std::list<Key>::iterator lru;
        std::uint64_t stamp = 0;
        bool valid = false;  // shadow and block hold the bytes last read from the guest
    };
    struct Retired {
        Block block;
        std::vector<FenceReader> readers;
    };
    struct Work {
        Entry* entry = nullptr;
        std::uint64_t dirty_begin = UINT64_MAX;
        std::uint64_t dirty_end = 0;
        bool failed = false;
    };
    bool Allocate(ID3D12Device* device, std::uint64_t bytes, Block& out);
    void Free(Block& block);
    void ReleaseSlab(Slab* slab) noexcept;
    std::uint64_t Completed(ID3D12Fence* fence);
    bool Pending(std::vector<FenceReader>& readers);
    void Evict(std::uint64_t stamp, Stats& stats);
    void Remove(std::unordered_map<Key, Entry, KeyHash>::iterator it);
    std::mutex mutex_;
    const std::uint64_t budget_;
    std::unordered_map<Key, Entry, KeyHash> entries_;
    std::list<Key> lru_;  // least recently staged first
    std::vector<Retired> retired_;
    std::vector<std::unique_ptr<Slab>> slabs_;
    // Fence progress observed during one call; a fence cannot move backwards within it.
    std::vector<std::pair<ID3D12Fence*, std::uint64_t>> completed_;
    BulkGuestSnapshot snapshot_;
    std::vector<BulkGuestSnapshot::Range> ranges_;
    std::vector<Work> work_;
    std::uint64_t stamp_ = 0, next_allocation_ = 1;
    std::uint64_t slab_bytes_ = 0, cached_bytes_ = 0, retired_bytes_ = 0;
    bool failure_logged_ = false;
};

// XSX_ADDRESS_UPLOAD_CACHE_MB, in MiB; AddressUploadCache::kDefaultBudgetBytes when unset.
std::uint64_t AddressUploadBudgetFromEnvironment() noexcept;

} // namespace xsx::d3d
