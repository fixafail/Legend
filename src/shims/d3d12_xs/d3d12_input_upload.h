#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <compare>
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
    // Completed uploads can feed the next staging pass. Excess free pages
    // leave the device cache when the last concurrent staging pass ends.
    class ReuseWindow {
    public:
        explicit ReuseWindow(InputUploadPool& pool) noexcept;
        ~ReuseWindow();
        ReuseWindow(const ReuseWindow&) = delete;
        ReuseWindow& operator=(const ReuseWindow&) = delete;
    private:
        InputUploadPool& pool_;
    };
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
    std::vector<Page> transfer_pages_;
    std::uint64_t transfer_bytes_{};
    std::uint32_t active_transfers_{};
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
    struct AddressRange {
        std::uint64_t address, bytes;
        bool constant = false;
        auto operator<=>(const AddressRange&) const = default;
    };
    // Snapshot a mapped root SRV at bind time, like Copy. Repeated and interior
    // bindings share the native upload only if the CPU bytes still match.
    D3D12_GPU_VIRTUAL_ADDRESS CopyMappedRoot(ID3D12Device* device, UINT64 guest, UINT64 begin, UINT64 end,
                                            const std::uint8_t** mapped_out) noexcept;
    void FinishRootRecording() noexcept;
    using ConstantBytes = std::shared_ptr<const std::vector<std::uint8_t>>;
    using Constants = std::map<AddressRange, ConstantBytes>;
    static ConstantBytes ReadConstant(AddressRange range);
    struct AddressView {
        ID3D12Resource* resource = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
        ConstantBytes constant_bytes;
    };
    void PrepareAddressViews(ID3D12Device* device, std::span<const AddressRange> ranges, const Constants& constants);
    AddressView FindAddressView(AddressRange range) const;
    std::uint64_t CopiedAddressBytes() const { return copied_bytes_; }
    std::uint64_t AddressRegionQueries() const noexcept { return region_queries_; }
    std::uint64_t DistinctSourceBytes() const noexcept;
    size_t CopiedAddressCount() const { return copied_count_; }
    // Upload memory the caller fills later; lives as long as this batch.
    bool ReserveStaging(ID3D12Device* device, std::uint64_t size, ID3D12Resource*& resource, std::uint64_t& offset,
                        std::uint8_t*& mapped);
private:
    struct AddressUpload {
        ID3D12Resource* resource;
        std::uint8_t* mapped;
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
    };
    bool Reserve(ID3D12Device* device, std::uint64_t size, AddressUpload& out);
    std::shared_ptr<InputUploadPool> pool_;
    std::vector<InputUploadPool::Page> pages_;
    std::map<AddressRange, AddressView> address_views_;
    struct RootSnapshot {
        std::vector<std::uint8_t> bytes;
        AddressUpload upload{};
    };
    std::map<AddressRange, RootSnapshot> root_snapshots_;
    std::vector<std::uint8_t> root_scratch_;
    std::uint64_t copied_bytes_{};
    std::uint64_t region_queries_{};
    size_t copied_count_{};
};

} // namespace xsx::d3d
