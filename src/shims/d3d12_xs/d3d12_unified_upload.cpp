#include "shims/d3d12_xs/d3d12_unified_upload.h"
#include "common/logger.h"

#include <algorithm>
#include <cstring>

namespace xsx::d3d {

bool UnifiedUploadQueue::InitializeLocked(ID3D12Device* device) noexcept {
    if (queue_) return true;
    D3D12_COMMAND_QUEUE_DESC desc{};
    // Direct: depth-stencil and other textures that a copy queue cannot write are uploaded here too.
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue_)))) return false;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        queue_.Reset();
        return false;
    }
    queue_->SetName(L"xsx unified upload queue");
    return true;
}

void UnifiedUploadQueue::RetireLocked() noexcept {
    const auto done = fence_ ? fence_->GetCompletedValue() : 0u;
    while (!in_flight_.empty() && in_flight_.front().value <= done) {
        auto recorder = std::move(in_flight_.front());
        in_flight_.pop_front();
        recorder.staging.reset();
        recorder.destination.Reset();
        idle_.push_back(std::move(recorder));
    }
}

HRESULT UnifiedUploadQueue::Upload(ID3D12Device* device, const std::shared_ptr<InputUploadPool>& pool, ID3D12Resource* destination,
                                   UINT subresource, const std::uint8_t* bytes, std::size_t size, UINT64 buffer_offset) noexcept {
    if (!device || !pool || !destination || !bytes || !size) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC rd = destination->GetDesc();
    const bool buffer = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    if (buffer) {
        if (subresource || buffer_offset >= rd.Width) return E_INVALIDARG;
        total = (std::min<UINT64>)(rd.Width - buffer_offset, size);
    } else {
        device->GetCopyableFootprints(&rd, subresource, 1, 0, &footprint, &rows, &row_bytes, &total);
        if (!total || total == UINT64_MAX || !rows || !row_bytes) return E_INVALIDARG;
    }
    std::lock_guard lock(mutex_);
    if (!InitializeLocked(device)) return E_FAIL;
    RetireLocked();
    Recorder recorder;
    if (!idle_.empty()) {
        recorder = std::move(idle_.back());
        idle_.pop_back();
        if (FAILED(recorder.allocator->Reset()) || FAILED(recorder.list->Reset(recorder.allocator.Get(), nullptr))) return E_FAIL;
    } else if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&recorder.allocator))) ||
               FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, recorder.allocator.Get(), nullptr,
                                                IID_PPV_ARGS(&recorder.list)))) {
        return E_FAIL;
    }
    recorder.staging = std::make_shared<InputUploadBatch>(pool);
    ID3D12Resource* staging = nullptr;
    std::uint64_t staging_offset = 0;
    std::uint8_t* mapped = nullptr;
    // A texture footprint starts on a D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT boundary.
    constexpr UINT64 kPlacement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    if (!recorder.staging->ReserveStaging(device, total + (buffer ? 0u : kPlacement), staging, staging_offset, mapped)) {
        (void)recorder.list->Close();
        return E_OUTOFMEMORY;
    }
    if (buffer) {
        std::memcpy(mapped, bytes, static_cast<std::size_t>(total));
    } else {
        const UINT64 aligned = (staging_offset + kPlacement - 1) & ~(kPlacement - 1);
        mapped += aligned - staging_offset;
        footprint.Offset = aligned;
        std::memset(mapped, 0, static_cast<std::size_t>(total));
        const UINT slices = (std::max)(1u, footprint.Footprint.Depth);
        const std::size_t src_pitch = static_cast<std::size_t>(row_bytes);
        const std::size_t dst_pitch = footprint.Footprint.RowPitch;
        std::size_t src = 0;
        for (UINT z = 0; z < slices; ++z) {
            for (UINT y = 0; y < rows && src < size; ++y, src += src_pitch) {
                std::memcpy(mapped + (std::size_t(z) * rows + y) * dst_pitch, bytes + src, (std::min)(src_pitch, size - src));
            }
        }
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = destination;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    recorder.list->ResourceBarrier(1, &barrier);
    if (buffer) {
        recorder.list->CopyBufferRegion(destination, buffer_offset, staging, staging_offset, total);
    } else {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = destination;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = staging;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        recorder.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    recorder.list->ResourceBarrier(1, &barrier);
    if (FAILED(recorder.list->Close())) return E_FAIL;
    ID3D12CommandList* lists[] = {recorder.list.Get()};
    if (hold_) (void)queue_->Wait(hold_.Get(), hold_value_);
    queue_->ExecuteCommandLists(1, lists);
    const auto value = submitted_.load(std::memory_order_relaxed) + 1;
    if (FAILED(queue_->Signal(fence_.Get(), value))) return E_FAIL;
    submitted_.store(value, std::memory_order_release);
    recorder.value = value;
    recorder.destination = destination;
    try {
        in_flight_.push_back(std::move(recorder));
    } catch (const std::bad_alloc&) {
        // The copy is submitted; without tracking, wait for it so the staging stays valid until it ran.
        (void)fence_->SetEventOnCompletion(value, nullptr);
    }
    return S_OK;
}

void UnifiedUploadQueue::OrderAfterUploads(ID3D12CommandQueue* queue) noexcept {
    const auto value = submitted_.load(std::memory_order_acquire);
    if (!queue || !value || !fence_ || fence_->GetCompletedValue() >= value) return;
    // The signal is already on the upload queue, which never waits on title work.
    (void)queue->Wait(fence_.Get(), value);
}

void UnifiedUploadQueue::SetHold(ID3D12Fence* fence, std::uint64_t value) noexcept {
    std::lock_guard lock(mutex_);
    hold_ = fence;
    hold_value_ = value;
}

void UnifiedUploadQueue::Shutdown() noexcept {
    std::lock_guard lock(mutex_);
    const auto value = submitted_.load(std::memory_order_acquire);
    if (fence_ && value && fence_->GetCompletedValue() < value) (void)fence_->SetEventOnCompletion(value, nullptr);
    in_flight_.clear();
    idle_.clear();
    hold_.Reset();
    fence_.Reset();
    queue_.Reset();
}

} // namespace xsx::d3d
