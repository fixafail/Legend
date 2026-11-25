#include "shims/d3d12_xs/d3d12_input_upload.h"

#include <algorithm>
#include <cstring>

namespace xsx::d3d {

UINT ReadableInputBytes(std::uint64_t address, UINT requested) noexcept {
    if (address < 0x10000 || address > UINT64_MAX - requested) return 0;
    const auto end = address + requested;
    auto cursor = address;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD) ||
            !(region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) break;
        const auto next = reinterpret_cast<std::uint64_t>(region.BaseAddress) + region.RegionSize;
        if (next <= cursor) break;
        cursor = (std::min)(next, end);
    }
    return static_cast<UINT>(cursor - address);
}

bool InputUploadPool::Acquire(ID3D12Device* device, std::uint64_t bytes, Page& page) noexcept {
    if (bytes <= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
        std::lock_guard lock(mutex_);
        if (!free_pages_.empty()) {
            page = std::move(free_pages_.back());
            free_pages_.pop_back();
            return true;
        }
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (std::max<std::uint64_t>)(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, bytes);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    page.capacity = desc.Width;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page.resource)))) return false;
    const D3D12_RANGE no_read{};
    void* mapped = nullptr;
    if (FAILED(page.resource->Map(0, &no_read, &mapped))) return false;
    page.mapped = static_cast<std::uint8_t*>(mapped);
    return true;
}

void InputUploadPool::Recycle(std::vector<Page>& pages) noexcept {
    std::lock_guard lock(mutex_);
    constexpr size_t max_pages = (8u << 20) / D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    for (auto& page : pages) {
        if (page.capacity == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT && free_pages_.size() < max_pages) {
            page.used = 0;
            free_pages_.push_back(std::move(page));
        }
    }
}

D3D12_GPU_VIRTUAL_ADDRESS InputUploadBatch::Copy(ID3D12Device* device, std::uint64_t guest_va,
                                                 UINT size, ID3D12Resource** resource) noexcept {
    if (resource) *resource = nullptr;
    if (!device || !guest_va || !size) return 0;
    constexpr std::uint64_t alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    const auto bytes = (static_cast<std::uint64_t>(size) + alignment - 1) & ~(alignment - 1);
    if (pages_.empty() || bytes > pages_.back().capacity - pages_.back().used) {
        InputUploadPool::Page page;
        if (!pool_->Acquire(device, bytes, page)) return 0;
        pages_.push_back(std::move(page));
    }
    auto& page = pages_.back();
    const auto offset = page.used;
    // Validate and copy exactly the referenced bytes. On large, uniformly mapped
    // UMA allocations VirtualQuery walks well beyond the data consumed by a draw.
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest_va),
                           page.mapped + offset, size, &copied) || copied != size) return 0;
    if (bytes > size) std::memset(page.mapped + offset + size, 0, bytes - size);
    page.used += bytes;
    if (resource) *resource = page.resource.Get();
    return page.resource->GetGPUVirtualAddress() + offset;
}

} // namespace xsx::d3d
