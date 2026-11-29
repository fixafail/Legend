#include "shims/d3d12_xs/d3d12_page_pool.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <algorithm>
#include <cstdio>
#include <new>

extern "C" BOOL WINAPI XMemGetMappedPhysicalPages(std::uintptr_t base, std::size_t count, std::uintptr_t* pfns);
extern "C" BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* destinations, std::uintptr_t count,
                                                  const std::uintptr_t* pfns);

namespace xsx::d3d {
namespace {
constexpr std::uintptr_t kPage = 65536;

// Removes the destinations of a queued mapping from the pending set when the last owner of the remap lets go: after
// the mapping ran, or when it was never applied (a released queue, a failed queue operation, a lost device).
struct PendingGuard {
    std::vector<void*> slots;
    ~PendingGuard() { GlobalPendingPageDestinations().Remove(slots); }
};
} // namespace

PendingPageDestinations& GlobalPendingPageDestinations() noexcept {
    static PendingPageDestinations pending;
    return pending;
}

void PendingPageDestinations::Add(const std::vector<void*>& slots) {
    std::lock_guard lock(mutex_);
    std::size_t added = 0;
    try {
        for (; added < slots.size(); ++added) {
            if (++slots_[reinterpret_cast<std::uintptr_t>(slots[added])] == 1u) active_.fetch_add(1u, std::memory_order_release);
        }
    } catch (...) {
        // All or nothing: the guard that removes these slots later must find exactly what was added.
        for (std::size_t i = 0; i < added; ++i) {
            const auto it = slots_.find(reinterpret_cast<std::uintptr_t>(slots[i]));
            if (it != slots_.end() && --it->second == 0u) {
                slots_.erase(it);
                active_.fetch_sub(1u, std::memory_order_release);
            }
        }
        throw;
    }
}

void PendingPageDestinations::Remove(const std::vector<void*>& slots) noexcept {
    std::lock_guard lock(mutex_);
    for (auto* slot : slots) {
        const auto it = slots_.find(reinterpret_cast<std::uintptr_t>(slot));
        if (it == slots_.end()) continue;
        if (--it->second == 0u) {
            slots_.erase(it);
            active_.fetch_sub(1u, std::memory_order_release);
        }
    }
}

bool PendingPageDestinations::Overlaps(std::uint64_t va, std::uint64_t bytes) const noexcept {
    if (!active_.load(std::memory_order_acquire) || !va || !bytes) return false;
    const auto last = va + bytes - 1u < va ? UINT64_MAX : va + bytes - 1u;
    std::lock_guard lock(mutex_);
    for (auto slot = va & ~std::uint64_t(kPage - 1u);; slot += kPage) {
        if (slots_.contains(static_cast<std::uintptr_t>(slot))) return true;
        if (last - slot < kPage) return false;
    }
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
        // PKT-29 (M-03): recordings made before the queue reaches this mapping stage these slots at submission.
        if (!destinations.empty()) {
            auto guard = std::make_shared<PendingGuard>();
            guard->slots = destinations;
            try {
                GlobalPendingPageDestinations().Add(guard->slots);
            } catch (...) {
                guard->slots.clear(); // nothing was added, nothing to remove
                throw;
            }
            out.pending = std::move(guard);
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
            [va = std::move(remap.destinations), backing = std::move(remap.pfns), pending = std::move(remap.pending)]() mutable {
                if (!XMemMapPhysicalPagesScatter(va.data(), va.size(), backing.data())) {
                    // PKT-29 (M-02): the later work of the queue follows this mapping. Without it that work reads the
                    // previous pages: a safety-net fault, the run is invalid. XMem changed no slot of a refused batch.
                    xsx::GlobalTelemetry().net_dropped_gpu_work.fetch_add(1u, std::memory_order_relaxed);
                    char line[200]{};
                    std::snprintf(line, sizeof(line),
                                  "SAFETY NET: a queued CopyPageMappingsBatchX of %zu pages (first 0x%llX) could not be applied; "
                                  "the queue's later work reads the previous pages, the run is invalid",
                                  va.size(), static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(va.empty() ? nullptr : va[0])));
                    XSX_LOG_ERROR("D3D12", line);
                }
                pending.reset(); // the slots hold their new pages now (or keep the old ones, reported)
            }, serial_out);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
} // namespace xsx::d3d
