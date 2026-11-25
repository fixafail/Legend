#pragma once

#include "shims/d3d12_xs/d3d12_pipe_markers.h"

#include <map>
#include <memory>

namespace xsx::d3d {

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
    HRESULT Register(std::uintptr_t base, UINT count, HANDLE* handle);
    void Unregister(HANDLE handle);
    HRESULT Copy(UINT count, const PageMappingBatch* batches, std::uintptr_t source, UINT pages,
                 PipeMarkerQueue& timeline, ID3D12Device* device, ID3D12CommandQueue* queue);
private:
    using Pool = std::vector<std::uintptr_t>;
    std::map<std::uintptr_t, std::shared_ptr<Pool>> pools_;
    std::mutex mutex_;
};

} // namespace xsx::d3d
