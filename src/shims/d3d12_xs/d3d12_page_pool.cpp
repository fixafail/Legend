#include "shims/d3d12_xs/d3d12_page_pool.h"
#include "common/logger.h"

#include <algorithm>
#include <new>

extern "C" BOOL WINAPI XMemGetMappedPhysicalPages(std::uintptr_t base, std::size_t count, std::uintptr_t* pfns);
extern "C" BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* destinations, std::uintptr_t count,
                                                  const std::uintptr_t* pfns);

namespace xsx::d3d {
namespace {
constexpr std::uintptr_t kPage = 65536;
}

HRESULT RegisteredPagePools::Register(std::uintptr_t base, UINT count, HANDLE* handle) {
    if (!handle) return E_POINTER;
    *handle = nullptr;
    if (!base || (base & (kPage - 1)) || !count || count > (UINTPTR_MAX - base) / kPage) return E_INVALIDARG;
    try {
        auto pool = std::make_shared<Pool>(count);
        if (!XMemGetMappedPhysicalPages(base, count, pool->data())) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (!pools_.emplace(base, pool).second) return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
        *handle = pool.get();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void RegisteredPagePools::Unregister(HANDLE handle) {
    std::lock_guard lock(mutex_);
    const auto it = std::find_if(pools_.begin(), pools_.end(), [handle](const auto& entry) {
        return entry.second.get() == handle;
    });
    if (it != pools_.end()) pools_.erase(it);
}

HRESULT RegisteredPagePools::Prepare(UINT count, const PageMappingBatch* batches, std::uintptr_t source, UINT pages,
                                     Remap& out) {
    out = {};
    if (!count) return S_OK;
    if (!batches || !pages || (source & (kPage - 1))) return E_INVALIDARG;
    std::shared_ptr<Pool> pool;
    std::size_t first;
    {
        std::lock_guard lock(mutex_);
        auto it = pools_.upper_bound(source);
        if (it == pools_.begin()) return E_INVALIDARG;
        --it;
        pool = it->second;
        first = (source - it->first) / kPage;
        if (first > pool->size() || pages > pool->size() - first) return E_INVALIDARG;
    }
    try {
        auto& destinations = out.destinations;
        auto& pfns = out.pfns;
        for (UINT i = 0; i < count; ++i) {
            auto address = batches[i].destination;
            if (!address || (address & (kPage - 1)) || (!batches[i].ranges && batches[i].range_count))
                return E_INVALIDARG;
            for (UINT j = 0; j < batches[i].range_count; ++j) {
                const auto& range = batches[i].ranges[j];
                if (range.count > (UINT64_MAX - address) / kPage) return E_INVALIDARG;
                if (range.type != 1 && range.type != 2) return E_NOTIMPL;
                if (range.type == 1 && (range.first_page > pages || range.count > pages - range.first_page))
                    return E_INVALIDARG;
                for (UINT page = 0; page < range.count; ++page, address += kPage) {
                    destinations.push_back(reinterpret_cast<void*>(address));
                    pfns.push_back(range.type == 2 ? 0 : (*pool)[first + range.first_page + page]);
                }
            }
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        out = {};
        return E_OUTOFMEMORY;
    }
}

HRESULT RegisteredPagePools::Apply(Remap remap, PipeMarkerQueue& timeline, ID3D12Device* device, ID3D12CommandQueue* queue,
                                   std::uint64_t* serial_out) {
    if (serial_out) *serial_out = 0;
    if (remap.pfns.empty()) return S_OK;
    try {
        return timeline.AfterRetirement(device, queue,
            [va = std::move(remap.destinations), backing = std::move(remap.pfns)] {
                if (!XMemMapPhysicalPagesScatter(va.data(), va.size(), backing.data()))
                    XSX_LOG_ERROR("D3D12", "Could not apply a queued GPU page mapping to its UMA view");
            }, serial_out);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
} // namespace xsx::d3d
