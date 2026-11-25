#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace xsx::d3d {

UINT ReadableInputBytes(std::uint64_t address, UINT requested) noexcept;

// A healthy queue returns its pages after the submission fence signals.
class InputUploadPool {
    friend class InputUploadBatch;
    struct Page {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
        std::uint64_t used = 0;
    };
    bool Acquire(ID3D12Device* device, std::uint64_t bytes, Page& page) noexcept;
    void Recycle(std::vector<Page>& pages) noexcept;
    std::mutex mutex_;
    std::vector<Page> free_pages_;
};

class InputUploadBatch {
public:
    explicit InputUploadBatch(std::shared_ptr<InputUploadPool> pool) : pool_(std::move(pool)) {}
    ~InputUploadBatch() { pool_->Recycle(pages_); }
    D3D12_GPU_VIRTUAL_ADDRESS Copy(ID3D12Device* device, std::uint64_t guest_va,
                                   UINT size, ID3D12Resource** resource = nullptr) noexcept;
private:
    std::shared_ptr<InputUploadPool> pool_;
    std::vector<InputUploadPool::Page> pages_;
};

} // namespace xsx::d3d
