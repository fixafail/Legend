#pragma once

#include "shims/d3d12_xs/d3d12_pipe_markers.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

// PKT-29 (M-03): guest slots that a queued CopyPageMappingsBatchX remaps once its queue reaches it. Title bytes a
// recording stages from such a slot are read at submission, after the mapping, instead of at record time.
class PendingPageDestinations {
public:
    void Add(const std::vector<void*>& slots);
    void Remove(const std::vector<void*>& slots) noexcept;
    bool Overlaps(std::uint64_t va, std::uint64_t bytes) const noexcept;

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::uintptr_t, std::uint32_t> slots_; // slot -> queued mappings that change it
    std::atomic<std::size_t> active_{0};
};
PendingPageDestinations& GlobalPendingPageDestinations() noexcept;

struct PageMappingRange {
    UINT type;
    UINT first_page;
    UINT count;
};
struct PageMappingBatch {
    D3D12_GPU_VIRTUAL_ADDRESS destination;
    UINT range_count;
    const PageMappingRange* ranges;
};
static_assert(sizeof(PageMappingRange) == 12 && sizeof(PageMappingBatch) == 24);

class RegisteredPagePools {
public:
    // The physical pages that CopyPageMappingsBatchX maps at guest addresses.
    struct Remap {
        std::vector<void*> destinations;
        std::vector<std::uintptr_t> pfns; // 0 unmaps
        // Keeps the destinations pending (PendingPageDestinations) until the mapping ran or was given up.
        std::shared_ptr<void> pending;
    };
    HRESULT Register(std::uintptr_t base, UINT count, HANDLE* handle);
    void Unregister(HANDLE handle);
    // Checks the batches and resolves their pages from the registered pool when the call is made.
    HRESULT Prepare(UINT count, const PageMappingBatch* batches, std::uintptr_t source, UINT pages, Remap& out);
    // Maps the pages once the queue's earlier work has retired; serial_out receives the publication serial.
    HRESULT Apply(Remap remap, PipeMarkerQueue& timeline, ID3D12Device* device, ID3D12CommandQueue* queue,
                  std::uint64_t* serial_out);
private:
    using Pool = std::vector<std::uintptr_t>;
    std::map<std::uintptr_t, std::shared_ptr<Pool>> pools_;
    std::mutex mutex_;
};

} // namespace xsx::d3d
