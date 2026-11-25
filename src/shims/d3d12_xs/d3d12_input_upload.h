#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <compare>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace xsx::d3d {

std::uint64_t ReadableInputBytes(std::uint64_t address, std::uint64_t requested) noexcept;

// A healthy queue returns its pages after the submission fence signals.
class InputUploadPool {
    friend class InputUploadBatch;
    struct Page {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
        std::uint64_t used = 0;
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
private:
    static bool Take(std::vector<Page>& pages, std::uint64_t& bytes, std::uint64_t size, Page& out) noexcept;
    static bool Store(std::vector<Page>& pages, std::uint64_t& bytes, Page& page) noexcept;
    bool Acquire(ID3D12Device* device, std::uint64_t bytes, Page& page) noexcept;
    void Recycle(std::vector<Page>& pages) noexcept;
    std::mutex mutex_;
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
                                   UINT size, ID3D12Resource** resource = nullptr) noexcept;
    struct AddressRange {
        std::uint64_t address, bytes;
        bool constant = false;
        auto operator<=>(const AddressRange&) const = default;
    };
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
    size_t CopiedAddressCount() const { return copied_count_; }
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
    std::uint64_t copied_bytes_{};
    size_t copied_count_{};
};

} // namespace xsx::d3d
