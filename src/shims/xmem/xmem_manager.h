#pragma once

#include "shims/xmem/xmem_types.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xsx::mem {

// PKT-29 (C-03): how many locks of the memory manager this thread holds. A fault handler never waits for a lock its
// own thread holds.
inline thread_local int t_xmem_lock_depth = 0;

template <class Lock>
class MarkedLock {
public:
    explicit MarkedLock(std::shared_mutex& mutex) : lock_(mutex) { ++t_xmem_lock_depth; }
    ~MarkedLock() { --t_xmem_lock_depth; }
    MarkedLock(const MarkedLock&) = delete;
    MarkedLock& operator=(const MarkedLock&) = delete;

private:
    Lock lock_;
};
using ExclusiveXMemLock = MarkedLock<std::unique_lock<std::shared_mutex>>;
using SharedXMemLock = MarkedLock<std::shared_lock<std::shared_mutex>>;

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
        SharedXMemLock lock(mutex_);
        return global_uma_epoch_.load(std::memory_order_relaxed);
    }

    // PKT-29 (M-01): every change of a live mapping (a mapped 64-KiB slot that gets another page or none) has a
    // generation. Host copies of the old pages (native resources) are stale for the title address from then on; the
    // GPU side reads the changed slots and handles them.
    std::uint64_t RemapGeneration() const noexcept { return remap_generation_.load(std::memory_order_acquire); }
    // The slots of the live remaps after generation `after`, oldest first, at most `capacity`. *newest is the
    // generation of the last one copied (or `after` when none). *lost is true when remaps after `after` are no longer
    // kept (the caller then treats every slot as changed).
    std::size_t CopyRemaps(std::uint64_t after, std::uintptr_t* slots, std::size_t capacity, std::uint64_t* newest,
                           bool* lost) const noexcept;
    // PKT-29 (C-03): whether an access fault at `address` raced a remap of its slot, which is mapped again now; the
    // faulting access is then retried. Waits for a remap in progress.
    bool AccessRacedRemap(std::uintptr_t address) const noexcept;
    // AUD-29 (A29-07): a kernel read (ReadProcessMemory) or region query (VirtualQuery) of title memory under the shared
    // lock, which no remap holds while a slot is a placeholder: it sees the slot mapped, to the previous or the new page.
    // Callers try the unlocked access first and come here when it failed.
    bool ReadGuestMemory(const void* source, void* destination, std::size_t bytes, std::size_t* read) const noexcept;
    bool QueryGuestRegion(const void* address, MEMORY_BASIC_INFORMATION* info) const noexcept;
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
        std::uint32_t mappings = 0; // PKT-29 (C-02): guest slots that map this page now
    };

    struct AllocationRecord {
        std::size_t size = 0;
        bool is_virtual_alloc = false;
        std::uint64_t write_epoch = 1;
        std::uint8_t small_class = 0; // PKT-29 (C-01): 1 + size class of a small block, 0 otherwise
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
    // AUD-29 (A29-12): gives back an aperture this manager reserved and that maps no slot.
    void ReleaseApertureLocked(void* base) noexcept;
    void RegisterReservationLocked(std::uintptr_t start, std::size_t bytes);
    bool EnsureStandalone64KPlaceholderLocked(std::uintptr_t slot_va);
    void CoalescePlaceholdersLocked(std::uintptr_t slot_va);
    bool MapSingle64KSlotLocked(std::uintptr_t slot_va, std::uintptr_t pfn_entry);
    // AUD-29 (A29-08): maps every (slot, page) of a batch or none: a Windows mapping call that fails part way puts the
    // slots changed before it back on their previous pages (and tries the failed slot too). False when it failed.
    bool MapSlotsAtomicLocked(const std::uintptr_t* slots, std::uintptr_t base, std::uintptr_t count,
                              const std::uintptr_t* page_array);
    void PreferLinearBackingLocked(std::uintptr_t slot_va, std::size_t page_id);
    // PKT-29: a mapping batch is checked whole before any slot changes, so a refused batch changes nothing.
    bool MappingBatchValidLocked(const std::uintptr_t* slots, std::uintptr_t base, std::uintptr_t count,
                                 const std::uintptr_t* page_array) const;
    bool SlotMappableLocked(std::uintptr_t slot_va) const;
    void NoteLiveRemapLocked(std::uintptr_t slot_va) noexcept;
    void ReleaseSlotPageLocked(std::uintptr_t pfn_entry) noexcept;
    // PKT-29 (C-01): small XMemAlloc blocks from 64-KiB guest pages below kGuestGpuVaLimit, one size class per page.
    static constexpr std::size_t kSmallClassCount = 12; // 16 B .. 32 KiB
    void* AllocSmallLocked(std::size_t bytes, std::size_t align, std::uint8_t* small_class);
    void FreeSmallLocked(std::uintptr_t block, std::uint8_t small_class) noexcept;
    std::array<std::vector<std::uintptr_t>, kSmallClassCount> small_free_;
    std::array<std::size_t, kSmallClassCount> small_blocks_{}; // blocks of each class in all its pages
    std::unordered_set<std::uintptr_t> small_pages_;            // bases of the pages small blocks come from
    struct RemapRecord {
        std::uint64_t generation = 0;
        std::uintptr_t slot = 0;
    };
    // 4 MiB of records: more live remaps than this between two looks of the GPU side are reported as lost.
    static constexpr std::size_t kRemapLogCapacity = std::size_t{1} << 18;
    std::vector<RemapRecord> remap_log_;  // ring buffer, written under mutex_
    std::size_t remap_log_next_ = 0;
    std::uint64_t remap_log_lost_through_ = 0; // remaps up to this generation have no record
    std::atomic<std::uint64_t> remap_generation_{0};
    // AUD-29 (A29-10): live remaps that began (raised before the slot becomes a placeholder); the fault handler's
    // fast path for "no remap ever" uses it, as the generation moves only after the placeholder window opened.
    std::atomic<std::uint64_t> remaps_begun_{0};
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
