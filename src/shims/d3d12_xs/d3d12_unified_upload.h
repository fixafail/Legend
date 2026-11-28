#pragma once

#include "shims/d3d12_xs/d3d12_input_upload.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace xsx::d3d {

// DEC-199b: CPU writes to a mapped DEFAULT resource reach its native copy without a CPU wait. The copy runs
// on a device-owned direct queue that never waits on title work, so its signal always completes. A title
// queue orders its next native submission after every upload submitted so far with a queue wait on that
// signal, which is already submitted (no wait before signal).
class UnifiedUploadQueue {
public:
    UnifiedUploadQueue() = default;
    UnifiedUploadQueue(const UnifiedUploadQueue&) = delete;
    UnifiedUploadQueue& operator=(const UnifiedUploadQueue&) = delete;
    ~UnifiedUploadQueue() { Shutdown(); }

    // Copies the bytes of one subresource (or, for a buffer, of the range at buffer_offset) into destination.
    // The destination is kept alive until the copy has completed.
    HRESULT Upload(ID3D12Device* device, const std::shared_ptr<InputUploadPool>& pool, ID3D12Resource* destination,
                   UINT subresource, const std::uint8_t* bytes, std::size_t size, UINT64 buffer_offset) noexcept;
    // Called with the queue's submission lock held, before native work that may read uploaded resources.
    void OrderAfterUploads(ID3D12CommandQueue* queue) noexcept;
    // The fence value the newest upload signals; 0 before the first one.
    std::uint64_t Submitted() const noexcept { return submitted_.load(std::memory_order_acquire); }
    ID3D12Fence* Fence() const noexcept { return fence_.Get(); }
    // Waits for the uploads in flight and releases the queue.
    void Shutdown() noexcept;
    // Test-only (IXsxD3D12Diagnostics::SetUnifiedUploadHold): each later copy waits for fence >= value first.
    void SetHold(ID3D12Fence* fence, std::uint64_t value) noexcept;

private:
    struct Recorder {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::uint64_t value = 0;
        std::shared_ptr<InputUploadBatch> staging;
        Microsoft::WRL::ComPtr<ID3D12Resource> destination;
    };
    bool InitializeLocked(ID3D12Device* device) noexcept;
    void RetireLocked() noexcept;
    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    std::atomic<std::uint64_t> submitted_{0};
    std::deque<Recorder> in_flight_;
    std::vector<Recorder> idle_;
    Microsoft::WRL::ComPtr<ID3D12Fence> hold_;
    std::uint64_t hold_value_ = 0;
};

} // namespace xsx::d3d
