#pragma once

#include "shims/xmem/xmem_types.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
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
    };

    struct PhysicalPageInfo {
        std::size_t section_index = 0;
        std::uint64_t section_offset = 0;
        std::uint64_t write_epoch = 1;
        bool allocated = false;
    };

    struct AllocationRecord {
        std::size_t size = 0;
        bool is_virtual_alloc = false;
        std::uint64_t write_epoch = 1;
    };

    struct SlotMapping {
        std::uintptr_t pfn = 0;
        std::uint64_t map_epoch = 1;
    };

    struct ApertureRecord {
        std::uintptr_t base = 0;
        std::size_t size = 0;
    };

    bool EnsureSectionCapacityLocked(std::size_t additional_pages);
    void* ReservePlaceholderApertureLocked(void* desired_addr, std::size_t aligned_size, std::size_t alignment);
    bool EnsureStandalone64KPlaceholderLocked(std::uintptr_t slot_va);
    void CoalescePlaceholdersLocked(std::uintptr_t slot_va);
    bool MapSingle64KSlotLocked(std::uintptr_t slot_va, std::uintptr_t pfn_entry);
    bool IsXMemAddressLocked(std::uintptr_t va) const;

    mutable std::shared_mutex mutex_;
    std::atomic<std::uint64_t> global_uma_epoch_{1};
    std::vector<SectionBlock> sections_;
    std::vector<PhysicalPageInfo> physical_pages_; // index 0 unused; 1-based page_64k_id
    std::vector<std::uint64_t> free_page_ids_;

    // Maps interval start -> byte size for unmapped placeholder sub-ranges.
    std::map<std::uintptr_t, std::size_t> free_placeholders_;
    // Maps 64-KiB slot VA -> encoded PFN + map epoch currently mapped via MapViewOfFile3.
    std::unordered_map<std::uintptr_t, SlotMapping> mapped_slots_;
    // Original reserved apertures.
    std::vector<ApertureRecord> apertures_;
    // Committed/heap allocations.
    std::unordered_map<std::uintptr_t, AllocationRecord> live_allocations_;

    std::uint64_t total_heap_and_virtual_bytes_ = 0;
    std::uint64_t total_physical_bytes_ = 0;
};

} // namespace xsx::mem
