#pragma once

#include "shims/xmem/xmem_types.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace xsx::mem {

class UnifiedMemoryManager {
public:
    static UnifiedMemoryManager& Instance();

    UnifiedMemoryManager(const UnifiedMemoryManager&) = delete;
    UnifiedMemoryManager& operator=(const UnifiedMemoryManager&) = delete;

    void* Alloc(std::size_t size, std::uint64_t attributes);
    void Free(void* address, std::uint64_t attributes);

    void* VirtualAllocExXbox(void* address,
                             std::size_t size,
                             std::uint32_t alloc_type,
                             std::uint32_t mem_attributes,
                             std::uint32_t protect);

    bool AllocatePhysicalPages(std::uint32_t flags,
                               std::uintptr_t* num_pages_inout,
                               std::uintptr_t* page_array_out);
    bool FreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array);

    void* MapPhysicalPages(void* virtual_address,
                           std::uintptr_t num_pages,
                           const std::uintptr_t* page_array);
    bool MapPhysicalPagesScatter(void* const* virtual_addresses,
                                 std::uintptr_t num_pages,
                                 const std::uintptr_t* page_array);
    bool GetMappedPhysicalPages(std::uintptr_t base, std::size_t count, std::uintptr_t* pfns) const;
    bool QueryMappedRun(std::uintptr_t address, XMemMappedRun* run) const noexcept;
    HRESULT AcquireGpuBacking(std::uintptr_t guest, std::size_t bytes, void** lease,
                              void** stable_address, std::size_t* mapped_bytes) noexcept;
    void ReleaseGpuBacking(void* lease) noexcept;
    bool GpuBackingsCurrent() const noexcept {
        return invalid_gpu_backings_.load(std::memory_order_acquire) == 0;
    }
    bool WritePhysicalPages(const std::uintptr_t* page_array,
                            std::uint16_t page_offset,
                            const void* src_data,
                            std::size_t byte_count);

    bool QueryVirtualMemory(HANDLE process, const void* address, XMemMemoryBasicInformation* info_out);
    bool GetWorkingSetStatistics(std::uint32_t pool_flags, XMemWorkingSetStatistics* stats_out);
    bool TransferMemory(std::uint32_t flags, std::size_t size_bytes);

    void NotifyUmaWrite(const void* va, std::size_t byte_count) noexcept;
    std::uint64_t UmaEpoch() const noexcept {
        std::shared_lock lock(mutex_);
        return global_uma_epoch_.load(std::memory_order_relaxed);
    }
    bool QueryUmaRangeState(std::uint64_t base_va,
                            std::uint64_t size_bytes,
                            std::uint64_t* page_resident_bits_out,
                            std::size_t max_bit_qwords,
                            std::uint64_t* max_epoch_out) const noexcept;

private:
    UnifiedMemoryManager() = default;
    ~UnifiedMemoryManager();

    struct SectionBlock {
        HANDLE handle = nullptr;
        std::size_t total_pages = 0;
        std::size_t first_page_id = 0;
        std::vector<std::uint32_t> backing_owners;
    };

    struct PhysicalPageInfo {
        std::size_t section_index = 0;
        std::uint64_t section_offset = 0;
        std::uint64_t write_epoch = 1;
        bool allocated = false;
        bool backing_exposed = false;
        std::uint32_t gpu_pins = 0;
    };

    struct AllocationRecord {
        std::size_t size = 0;
        bool is_virtual_alloc = false;
        std::uint64_t write_epoch = 1;
        // Boundaries of runs of 4-KiB pages with an explicitly notified write.
        std::map<std::size_t, std::uint64_t> page_epochs;
        void MarkWritten(std::size_t offset, std::size_t length, std::uint64_t epoch) noexcept;
        std::uint64_t LastWrite(std::size_t offset, std::size_t length) const noexcept;
    };

    struct SlotMapping {
        std::uintptr_t pfn = 0;
        std::uint64_t map_epoch = 1;
        std::uint64_t aperture = 0;
    };

    struct PlaceholderRange {
        std::size_t bytes;
        std::uint64_t aperture;
    };

    struct ApertureRecord {
        std::uintptr_t base = 0;
        std::size_t size = 0;
        bool placement_checked = false;
        std::size_t preferred_section = SIZE_MAX;
        std::size_t first_section_page = 0;
    };

    bool EnsureSectionCapacityLocked(std::size_t additional_pages);
    void* ReservePlaceholderApertureLocked(void* desired_addr, std::size_t aligned_size, std::size_t alignment);
    void RegisterReservationLocked(std::uintptr_t start, std::size_t bytes);
    bool EnsureStandalone64KPlaceholderLocked(std::uintptr_t slot_va);
    void CoalescePlaceholdersLocked(std::uintptr_t slot_va);
    bool MapSingle64KSlotLocked(std::uintptr_t slot_va, std::uintptr_t pfn_entry);
    void PreferLinearBackingLocked(std::uintptr_t slot_va, std::size_t page_id);
    struct GpuBacking {
        ~GpuBacking();
        HANDLE section = nullptr;
        void* stable = nullptr;
        std::uintptr_t guest = 0;
        std::size_t section_index = 0;
        std::uint64_t section_offset = 0;
        std::size_t size = 0;
        std::vector<std::size_t> page_ids;
        bool current = true;
    };
    void InvalidateGpuBackingLocked(GpuBacking& backing) noexcept;
    void InvalidateGpuMappingLocked(std::uintptr_t slot_va) noexcept;
    void InvalidateGpuPageLocked(const PhysicalPageInfo& page) noexcept;
    bool IsXMemAddressLocked(std::uintptr_t va) const;

    mutable std::shared_mutex mutex_;
    std::atomic<std::uint64_t> global_uma_epoch_{1};
    std::vector<SectionBlock> sections_;
    std::vector<PhysicalPageInfo> physical_pages_; // index 0 unused; 1-based page_64k_id
    std::vector<std::uint64_t> free_page_ids_;
    std::vector<std::unique_ptr<GpuBacking>> gpu_backings_;
    std::atomic<std::size_t> invalid_gpu_backings_{0};

    // Splits and replacements retain the identity of the original reservation.
    std::map<std::uintptr_t, PlaceholderRange> free_placeholders_;
    std::uint64_t next_aperture_ = 1;
    // Maps 64-KiB slot VA -> encoded PFN + map epoch currently mapped via MapViewOfFile3.
    std::unordered_map<std::uintptr_t, SlotMapping> mapped_slots_;
    // Original reserved apertures.
    std::vector<ApertureRecord> apertures_;
    // Committed/heap allocations.
    std::map<std::uintptr_t, AllocationRecord> live_allocations_;
    bool overlapping_allocations_ = false;
    void TrackAllocationLocked(std::uintptr_t address, AllocationRecord record);

    std::uint64_t total_heap_and_virtual_bytes_ = 0;
    std::uint64_t total_physical_bytes_ = 0;
};

} // namespace xsx::mem
