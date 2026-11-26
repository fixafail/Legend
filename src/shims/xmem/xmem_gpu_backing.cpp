#include "shims/xmem/xmem_manager.h"

#include <algorithm>
#include <mutex>
#include <new>

namespace xsx::mem {

bool UnifiedMemoryManager::QueryMappedRun(std::uintptr_t address, XMemMappedRun* run) const noexcept {
    if (!run) return false;
    *run = {};
    const auto slot = address & ~(kPageSize64K - 1);
    std::shared_lock lock(mutex_);
    const auto first = mapped_slots_.find(slot);
    if (first == mapped_slots_.end()) return false;
    const auto aperture = first->second.aperture;
    const auto& page = physical_pages_[first->second.pfn >> 4];
    *run = {slot, slot + kPageSize64K, slot, slot + kPageSize64K, page.section_index, page.section_offset};
    while (run->guest_begin >= kPageSize64K) {
        const auto prev = mapped_slots_.find(run->guest_begin - kPageSize64K);
        if (prev == mapped_slots_.end() || prev->second.aperture != aperture) break;
        const auto& backing = physical_pages_[prev->second.pfn >> 4];
        if (run->guest_begin == run->linear_begin && backing.section_index == run->section &&
            backing.section_offset + kPageSize64K == run->section_offset) {
            run->linear_begin -= kPageSize64K;
            run->section_offset = backing.section_offset;
        }
        run->guest_begin -= kPageSize64K;
    }
    while (run->guest_end <= UINTPTR_MAX - kPageSize64K) {
        const auto next = mapped_slots_.find(run->guest_end);
        if (next == mapped_slots_.end() || next->second.aperture != aperture) break;
        const auto& backing = physical_pages_[next->second.pfn >> 4];
        if (run->guest_end == run->linear_end && backing.section_index == run->section &&
            backing.section_offset == run->section_offset + (run->linear_end - run->linear_begin))
            run->linear_end += kPageSize64K;
        run->guest_end += kPageSize64K;
    }
    return true;
}

UnifiedMemoryManager::GpuBacking::~GpuBacking() {
    if (stable) UnmapViewOfFile(stable);
    if (section) CloseHandle(section);
}

HRESULT UnifiedMemoryManager::AcquireGpuBacking(std::uintptr_t guest, std::size_t bytes, void** lease,
                                                void** stable_address, std::size_t* mapped_bytes) noexcept {
    if (lease) *lease = nullptr;
    if (stable_address) *stable_address = nullptr;
    if (mapped_bytes) *mapped_bytes = 0;
    if (!lease || !stable_address || !mapped_bytes) return E_POINTER;

    constexpr std::size_t mask = kPageSize64K - 1;
    if (lease == stable_address || !guest || (guest & mask) || !bytes || bytes > SIZE_MAX - mask)
        return E_INVALIDARG;
    const auto span_bytes = (bytes + mask) & ~mask;
    if (span_bytes - 1 > UINTPTR_MAX - guest) return E_INVALIDARG;
    const auto count = span_bytes / kPageSize64K;

    try {
        auto backing = std::make_unique<GpuBacking>();
        backing->guest = guest;
        backing->size = span_bytes;
        std::unique_lock lock(mutex_);
        if (count > mapped_slots_.size()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        backing->page_ids.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto slot = mapped_slots_.find(guest + i * kPageSize64K);
            if (slot == mapped_slots_.end()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            const auto id = slot->second.pfn >> 4;
            if (!id || id >= physical_pages_.size()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            const auto& page = physical_pages_[id];
            if (!page.allocated) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            if (page.gpu_pins == UINT32_MAX) return E_OUTOFMEMORY;
            if (i == 0) {
                backing->section_index = page.section_index;
                backing->section_offset = page.section_offset;
            }
            // Page IDs can remain stable even if the allocator selected another
            // virgin file offset at first exposure. Compare the actual backing.
            if (page.section_index != backing->section_index ||
                page.section_offset != backing->section_offset + i * kPageSize64K)
                return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
            backing->page_ids.push_back(id);
        }

        if (backing->section_index >= sections_.size()) return E_UNEXPECTED;
        const auto& section = sections_[backing->section_index];
        const auto section_bytes = section.total_pages * kPageSize64K;
        if (backing->section_offset > section_bytes || span_bytes > section_bytes - backing->section_offset)
            return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);

        // One native placed buffer per physical range. A second D3D12 alias
        // would require ordered aliasing barriers at every ownership change.
        for (const auto& active : gpu_backings_) {
            if (active->section_index == backing->section_index &&
                backing->section_offset < active->section_offset + active->size &&
                active->section_offset < backing->section_offset + span_bytes)
                return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
        }

        // Publication and eventual PFN recycling must succeed without further
        // allocations. A GPU reader can outlive the original guest mappings.
        gpu_backings_.reserve(gpu_backings_.size() + 1);
        free_page_ids_.reserve(physical_pages_.size() - 1);
        if (!DuplicateHandle(GetCurrentProcess(), section.handle, GetCurrentProcess(), &backing->section,
                             0, FALSE, DUPLICATE_SAME_ACCESS))
            return HRESULT_FROM_WIN32(GetLastError());
        backing->stable = MapViewOfFile3(backing->section, GetCurrentProcess(), nullptr, backing->section_offset,
                                         span_bytes, 0, PAGE_READWRITE, nullptr, 0);
        if (!backing->stable) return HRESULT_FROM_WIN32(GetLastError());

        for (const auto id : backing->page_ids) ++physical_pages_[id].gpu_pins;
        *stable_address = backing->stable;
        *mapped_bytes = span_bytes;
        *lease = backing.get();
        gpu_backings_.push_back(std::move(backing));
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void UnifiedMemoryManager::InvalidateGpuBackingLocked(GpuBacking& backing) noexcept {
    if (backing.current) {
        backing.current = false;
        invalid_gpu_backings_.fetch_add(1, std::memory_order_release);
    }
}

void UnifiedMemoryManager::InvalidateGpuMappingLocked(std::uintptr_t slot_va) noexcept {
    for (const auto& backing : gpu_backings_) {
        if (slot_va >= backing->guest && slot_va - backing->guest < backing->size)
            InvalidateGpuBackingLocked(*backing);
    }
}

void UnifiedMemoryManager::InvalidateGpuPageLocked(const PhysicalPageInfo& page) noexcept {
    for (const auto& backing : gpu_backings_) {
        if (page.section_index == backing->section_index && page.section_offset >= backing->section_offset &&
            page.section_offset - backing->section_offset < backing->size)
            InvalidateGpuBackingLocked(*backing);
    }
}

void UnifiedMemoryManager::ReleaseGpuBacking(void* lease) noexcept {
    if (!lease) return;
    std::unique_ptr<GpuBacking> released;
    {
        std::unique_lock lock(mutex_);
        const auto it = std::find_if(gpu_backings_.begin(), gpu_backings_.end(),
                                     [lease](const auto& owner) { return owner.get() == lease; });
        if (it == gpu_backings_.end()) return;
        released = std::move(*it);
        gpu_backings_.erase(it);
        for (const auto id : released->page_ids) {
            auto& page = physical_pages_[id];
            if (--page.gpu_pins == 0 && !page.allocated) free_page_ids_.push_back(id);
        }
        if (!released->current) invalid_gpu_backings_.fetch_sub(1, std::memory_order_release);
    }
}

} // namespace xsx::mem
