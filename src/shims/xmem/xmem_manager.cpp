#include "shims/xmem/xmem_manager.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>

namespace xsx::mem {

namespace {

constexpr std::size_t kSectionPages = 4096; // 4096 * 64 KiB = 256 MiB per backing section
constexpr std::uint32_t kMax21BitPageId = (1u << 20) - 1u;
constexpr std::size_t kSmallMinBytes = 16;

// PKT-29 (C-01): the size class of a small block: the power of two that holds the bytes and the alignment.
// Blocks of class c sit at multiples of c inside a 64-KiB aligned page, so every alignment up to c holds.
std::size_t SmallClassIndex(std::size_t bytes, std::size_t align) noexcept {
    const auto need = std::bit_ceil((std::max)({bytes, align, kSmallMinBytes}));
    return static_cast<std::size_t>(std::countr_zero(need) - std::countr_zero(kSmallMinBytes));
}

// A guest region at an address the title chose that lies above the 40-bit GPU address limit (C-01): the CPU can use
// it, a GPU pointer to it cannot be translated (PKT-27 reports such a binding).
void ReportAboveGpuLimit(const char* call, std::uintptr_t address, std::size_t bytes) noexcept {
    if (address + bytes <= kGuestGpuVaLimit) return;
    const auto n = xsx::GlobalTelemetry().xmem_above_gpu_limit.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n > 16u && (n % 1024u) != 0u) return;
    char msg[200]{};
    std::snprintf(msg, sizeof(msg), "%s placed guest memory 0x%llX +0x%zX above the 40-bit GPU address limit (#%llu)",
                  call, static_cast<unsigned long long>(address), bytes, static_cast<unsigned long long>(n));
    XSX_LOG_ERROR("xmem.dll", msg);
}

// Windows allocations are normally disjoint. Foreign reservations committed in
// overlapping pieces retain their full lookup semantics through the slow path.
auto FirstAllocationInRange(auto& allocations, std::uintptr_t address, bool overlaps) {
    if (overlaps) return allocations.begin();
    auto it = allocations.lower_bound(address);
    if (it != allocations.begin()) {
        const auto prev = std::prev(it);
        if (address - prev->first < prev->second.size) return prev;
    }
    return it;
}

std::size_t AlignUp(std::size_t val, std::size_t align) noexcept {
    return (val + align - 1) & ~(align - 1);
}

DWORD ConvertXboxProtect(std::uint32_t protect) noexcept {
    // Xbox adds high bits (e.g. 0x2000 for GPU R/W or cache flags); keep valid Win32 PAGE_* bits.
    const DWORD low = protect & 0xFFu;
    if (low == 0) {
        return PAGE_READWRITE;
    }
    return low;
}

} // namespace

UnifiedMemoryManager& UnifiedMemoryManager::Instance() {
    static UnifiedMemoryManager mgr;
    return mgr;
}

UnifiedMemoryManager::~UnifiedMemoryManager() {
    ExclusiveXMemLock lock(mutex_);
    for (const auto& [slot_va, slot] : mapped_slots_) {
        (void)slot;
        UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER);
    }
    mapped_slots_.clear();
    for (const auto& sec : sections_) {
        if (sec.handle) {
            CloseHandle(sec.handle);
        }
    }
    sections_.clear();
}

void* UnifiedMemoryManager::Alloc(std::size_t size, std::uint64_t attributes) {
    XAllocAttributes attrs;
    attrs.raw = attributes;
    const std::size_t align = attrs.GetEffectiveAlignment();
    const std::size_t alloc_size = size == 0 ? align : size;

    void* ptr = nullptr;
    bool used_virtual = false;

    // Blocks above the largest small class (32 KiB) take whole 64-KiB pages.
    const bool page_granular = SmallClassIndex(alloc_size, align) >= kSmallClassCount;
    if (page_granular) {
        const std::size_t commit_size = AlignUp(alloc_size, kPageSize64K);
        MEM_ADDRESS_REQUIREMENTS req = GuestAddressRequirements(align);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE, &ext, 1);
        if (!ptr) {
            ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1);
        }
        if (!ptr) {
            // The CRT heap can lie above the 40-bit limit; a page-granular block stays guest memory.
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "XMemAlloc below the 40-bit limit failed size=0x%zX align=0x%zX err=%lu",
                          commit_size, align, GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return nullptr;
        }
        used_virtual = true;
    } else {
        // PKT-29 (C-01): small blocks are guest memory too. The CRT heap has no address limit; these come from
        // 64-KiB guest pages below kGuestGpuVaLimit.
        ExclusiveXMemLock lock(mutex_);
        std::uint8_t small_class = 0;
        ptr = AllocSmallLocked(alloc_size, align, &small_class);
        if (!ptr) return nullptr;
        const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        AllocationRecord record{alloc_size, false, ep};
        record.small_class = small_class;
        TrackAllocationLocked(reinterpret_cast<std::uintptr_t>(ptr), std::move(record));
        total_heap_and_virtual_bytes_ += alloc_size;
        return ptr;
    }

    if (ptr) {
        ExclusiveXMemLock lock(mutex_);
        const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const std::size_t tracked = AlignUp(alloc_size, kPageSize64K);
        TrackAllocationLocked(reinterpret_cast<std::uintptr_t>(ptr), {tracked, used_virtual, ep});
        total_heap_and_virtual_bytes_ += tracked;
    }
    return ptr;
}

void* UnifiedMemoryManager::AllocSmallLocked(std::size_t bytes, std::size_t align, std::uint8_t* small_class) {
    const auto index = SmallClassIndex(bytes, align);
    if (index >= kSmallClassCount) return nullptr; // callers send 64 KiB and more to the page path
    auto& free_list = small_free_[index];
    if (free_list.empty()) {
        // One fresh 64-KiB guest page carved into blocks of this class.
        MEM_ADDRESS_REQUIREMENTS req = GuestAddressRequirements(kPageSize64K);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        void* page = VirtualAlloc2(GetCurrentProcess(), nullptr, kPageSize64K,
                                   MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE, &ext, 1);
        if (!page) page = VirtualAlloc2(GetCurrentProcess(), nullptr, kPageSize64K, MEM_RESERVE | MEM_COMMIT,
                                        PAGE_READWRITE, &ext, 1);
        if (!page) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "XMemAlloc small block below the 40-bit limit failed size=0x%zX align=0x%zX err=%lu",
                          bytes, align, GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return nullptr;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(page);
        const std::size_t block = kSmallMinBytes << index;
        try {
            // Room for every block of the class, so a later free never allocates.
            free_list.reserve(small_blocks_[index] + kPageSize64K / block);
            small_pages_.insert(base);
        } catch (const std::bad_alloc&) {
            VirtualFree(page, 0, MEM_RELEASE);
            return nullptr;
        }
        small_blocks_[index] += kPageSize64K / block;
        // Lower addresses are handed out first.
        for (std::size_t offset = kPageSize64K; offset > 0; offset -= block) free_list.push_back(base + offset - block);
    }
    const auto block = free_list.back();
    free_list.pop_back();
    *small_class = static_cast<std::uint8_t>(index + 1u);
    return reinterpret_cast<void*>(block);
}

void UnifiedMemoryManager::FreeSmallLocked(std::uintptr_t block, std::uint8_t small_class) noexcept {
    const std::size_t index = small_class - 1u;
    // reserve() at page creation leaves room for every block of the class.
    small_free_[index].push_back(block);
}

void UnifiedMemoryManager::Free(void* address, std::uint64_t attributes) {
    (void)attributes;
    if (!address) {
        return;
    }
    const std::uintptr_t va = reinterpret_cast<std::uintptr_t>(address);
    AllocationRecord rec{};
    bool found = false;
    bool aperture_found = false;
    {
        ExclusiveXMemLock lock(mutex_);
        const auto it = live_allocations_.find(va);
        if (it != live_allocations_.end()) {
            rec = std::move(it->second);
            total_heap_and_virtual_bytes_ -= rec.size;
            live_allocations_.erase(it);
            found = true;
            global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
            if (rec.small_class) {
                FreeSmallLocked(va, rec.small_class);
                return;
            }
        } else if (small_pages_.contains(va & ~(static_cast<std::uintptr_t>(kPageSize64K) - 1u))) {
            // PKT-29: a block of a small-block page that is not live (a second free). Releasing the address would
            // release the whole page with the other live blocks in it.
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "XMemFree of a small block that is not allocated: %p (ignored)", address);
            XSX_LOG_ERROR("xmem.dll", msg);
            return;
        } else {
            const auto ap_it = std::find_if(apertures_.begin(), apertures_.end(),
                                            [va](const ApertureRecord& ap) noexcept { return ap.base == va; });
            if (ap_it != apertures_.end()) {
                const std::uintptr_t ap_base = ap_it->base;
                const std::uintptr_t ap_end = ap_base + ap_it->size;
                for (std::uintptr_t slot_va = ap_base; slot_va < ap_end; slot_va += kPageSize64K) {
                    if (mapped_slots_.contains(slot_va)) {
                        (void)MapSingle64KSlotLocked(slot_va, 0);
                    }
                }
                free_placeholders_.erase(free_placeholders_.lower_bound(ap_base),
                                         free_placeholders_.lower_bound(ap_end));
                apertures_.erase(ap_it);
                aperture_found = true;
                global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }

    if (aperture_found) {
        VirtualFree(address, 0, MEM_RELEASE);
        return;
    }

    if (!found) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(address, &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.State != MEM_FREE && mbi.AllocationBase == address) {
            if (mbi.Type == MEM_PRIVATE) {
                VirtualFree(address, 0, MEM_RELEASE);
            }
            return;
        }
        // PKT-29 (C-01): XMem hands out no CRT blocks any more; freeing an address XMem did not allocate on the CRT
        // heap would corrupt it.
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "XMemFree of an address XMem did not allocate: %p (ignored)", address);
        XSX_LOG_ERROR("xmem.dll", msg);
        return;
    }

    if (rec.is_virtual_alloc) VirtualFree(address, 0, MEM_RELEASE);
}

void* UnifiedMemoryManager::ReservePlaceholderApertureLocked(void* desired_addr,
                                                             std::size_t aligned_size,
                                                             std::size_t alignment) {
    void* base = nullptr;
    if (!desired_addr) {
        MEM_ADDRESS_REQUIREMENTS req = GuestAddressRequirements(alignment);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        base = VirtualAlloc2(GetCurrentProcess(), nullptr, aligned_size,
                             MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &ext, 1);
    } else {
        base = VirtualAlloc2(GetCurrentProcess(), desired_addr, aligned_size,
                             MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    }

    if (base) {
        const auto start = reinterpret_cast<std::uintptr_t>(base);
        RegisterReservationLocked(start, aligned_size);
        apertures_.push_back(ApertureRecord{start, aligned_size});
    }
    return base;
}

void UnifiedMemoryManager::ReleaseApertureLocked(void* base) noexcept {
    const auto start = reinterpret_cast<std::uintptr_t>(base);
    const auto ap = std::find_if(apertures_.begin(), apertures_.end(), [start](const ApertureRecord& a) { return a.base == start; });
    if (ap == apertures_.end()) return;
    const auto end = start + ap->size;
    for (std::uintptr_t slot = start; slot < end; slot += kPageSize64K)
        if (mapped_slots_.contains(slot)) return; // still maps a page: kept
    // The slots may be split into 64-KiB placeholders; they are joined before the reservation goes.
    (void)VirtualFree(base, ap->size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    if (!VirtualFree(base, 0, MEM_RELEASE)) return;
    free_placeholders_.erase(free_placeholders_.lower_bound(start), free_placeholders_.lower_bound(end));
    apertures_.erase(ap);
}

void UnifiedMemoryManager::RegisterReservationLocked(std::uintptr_t start, std::size_t bytes) {
    const auto end = start + bytes;
    // Callers can release their placeholders directly through Win32. A new
    // successful reservation at that VA supersedes any historical free ranges.
    auto it = free_placeholders_.lower_bound(start);
    if (it != free_placeholders_.begin()) {
        auto prev = std::prev(it);
        const auto old_end = prev->first + prev->second.bytes;
        if (old_end > start) {
            if (old_end > end) free_placeholders_[end] = {old_end - end, prev->second.aperture};
            prev->second.bytes = start - prev->first;
        }
    }
    while (it != free_placeholders_.end() && it->first < end) {
        const auto old_end = it->first + it->second.bytes;
        if (old_end > end) free_placeholders_[end] = {old_end - end, it->second.aperture};
        it = free_placeholders_.erase(it);
    }
    free_placeholders_[start] = {bytes, next_aperture_++};
}

void* UnifiedMemoryManager::VirtualAllocExXbox(void* address,
                                                 std::size_t size,
                                                 std::uint32_t alloc_type,
                                                 std::uint32_t mem_attributes,
                                                 std::uint32_t protect) {
    const std::size_t aligned_size = AlignUp(size == 0 ? kPageSize64K : size, kPageSize64K);
    const bool is_reserve = (alloc_type & MEM_RESERVE) != 0;
    const bool is_commit = (alloc_type & MEM_COMMIT) != 0;
    // MEM_2MB_PAGES (0x20000000) requests 2 MiB pages; Scarlett has no 4 MiB pages.
    const bool large_pages = (alloc_type & 0x20000000u) != 0 || (mem_attributes & 0x20u) != 0;
    const std::size_t align = large_pages ? kPageSize2M : kPageSize64K;

    ExclusiveXMemLock lock(mutex_);

    // Reserve-only aperture or Xbox sub-placeholder re-typing (0x20406000 without MEM_COMMIT)
    if (is_reserve && !is_commit) {
        constexpr std::uint32_t kMemReplacePlaceholder = 0x4000u;
        if (address != nullptr) {
            const auto req_start = reinterpret_cast<std::uintptr_t>(address);
            const auto req_end = req_start + aligned_size;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(address, &mbi, sizeof(mbi)) != 0 &&
                (mbi.State == MEM_RESERVE || (alloc_type & kMemReplacePlaceholder) != 0u)) {
                const auto mbi_start = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                const auto mbi_end = mbi_start + mbi.RegionSize;
                if (mbi.State == MEM_RESERVE && mbi_start == req_start && mbi.RegionSize > aligned_size) {
                    (void)VirtualFree(address, aligned_size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
                } else if (mbi.State == MEM_RESERVE && mbi_start < req_start && req_end <= mbi_end) {
                    (void)VirtualFree(address, aligned_size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
                }
                auto it = free_placeholders_.upper_bound(req_start);
                if (it != free_placeholders_.begin()) {
                    --it;
                    const std::uintptr_t iv_start = it->first;
                    const std::uintptr_t iv_end = iv_start + it->second.bytes;
                    if (req_start >= iv_start && req_end <= iv_end) {
                        const auto aperture = it->second.aperture;
                        free_placeholders_.erase(it);
                        if (req_start > iv_start) {
                            free_placeholders_[iv_start] = {req_start - iv_start, aperture};
                        }
                        free_placeholders_[req_start] = {aligned_size, aperture};
                        if (req_end < iv_end) {
                            free_placeholders_[req_end] = {iv_end - req_end, aperture};
                        }
                    }
                } else {
                    RegisterReservationLocked(req_start, aligned_size);
                }
                return address;
            }
        }
        void* base = ReservePlaceholderApertureLocked(address, aligned_size, align);
        if (!base) {
            char msg[220]{};
            std::snprintf(msg, sizeof(msg),
                          "ReservePlaceholderAperture failed addr=%p size=0x%zX type=0x%X attr=0x%X prot=0x%X err=%lu",
                          address, aligned_size, alloc_type, mem_attributes, protect, GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
        } else if (address) {
            ReportAboveGpuLimit("XMemVirtualAlloc", reinterpret_cast<std::uintptr_t>(base), aligned_size);
        }
        return base;
    }

    const DWORD win_protect = ConvertXboxProtect(protect);
    const DWORD win_type = (alloc_type & (MEM_RESERVE | MEM_COMMIT | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN));
    const DWORD final_type = win_type ? win_type : (MEM_RESERVE | MEM_COMMIT);

    void* ptr = nullptr;
    const DWORD watch_flag = is_reserve ? MEM_WRITE_WATCH : 0u;
    if (!address) {
        // A new region is guest memory and stays below the 40-bit GPU address limit.
        MEM_ADDRESS_REQUIREMENTS req = GuestAddressRequirements(is_reserve ? align : kPageSize64K);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, aligned_size, final_type | watch_flag, win_protect, &ext, 1);
        if (!ptr && watch_flag != 0u) {
            ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, aligned_size, final_type, win_protect, &ext, 1);
        }
    } else {
        ptr = VirtualAlloc2(GetCurrentProcess(), address, aligned_size, final_type | watch_flag, win_protect, nullptr, 0);
        if (!ptr && watch_flag != 0u) {
            ptr = VirtualAlloc2(GetCurrentProcess(), address, aligned_size, final_type, win_protect, nullptr, 0);
        }
    }

    if (ptr) {
        const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const auto pva = reinterpret_cast<std::uintptr_t>(ptr);
        if (address) ReportAboveGpuLimit("XMemVirtualAlloc", pva, aligned_size);
        if (is_reserve) {
            TrackAllocationLocked(pva, {aligned_size, true, ep});
            total_heap_and_virtual_bytes_ += aligned_size;
        } else if (is_commit) {
            bool updated_existing = false;
            for (auto it = FirstAllocationInRange(live_allocations_, pva, overlapping_allocations_);
                 it != live_allocations_.end() && it->first <= pva; ++it) {
                auto& [base, rec] = *it;
                if (pva >= base && pva < base + rec.size) {
                    const auto offset = pva - base;
                    rec.MarkWritten(offset, (std::min)(aligned_size, rec.size - offset), ep);
                    updated_existing = true;
                }
            }
            if (!updated_existing) {
                TrackAllocationLocked(pva, {aligned_size, true, ep});
            }
        }
    }
    return ptr;
}

bool UnifiedMemoryManager::EnsureSectionCapacityLocked(std::size_t additional_pages) {
    if (free_page_ids_.size() >= additional_pages) {
        return true;
    }
    if (physical_pages_.empty()) {
        physical_pages_.push_back(PhysicalPageInfo{}); // reserve ID 0 as null sentinel
    }

    while (free_page_ids_.size() < additional_pages) {
        const std::size_t base_id = physical_pages_.size();
        if (base_id + kSectionPages > kMax21BitPageId) {
            XSX_LOG_ERROR("xmem.dll", "Exceeded 21-bit 64-KiB physical page ID space");
            return false;
        }
        if (!gpu_backings_.empty()) {
            // The last native reader may return freed PFNs during COM destruction.
            // Keep that path allocation-free even if another section is added.
            try {
                free_page_ids_.reserve(base_id + kSectionPages - 1);
            } catch (const std::bad_alloc&) {
                return false;
            }
        }
        const std::uint64_t bytes = static_cast<std::uint64_t>(kSectionPages) * kPageSize64K;
        HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        static_cast<DWORD>(bytes >> 32),
                                        static_cast<DWORD>(bytes & 0xFFFFFFFFu),
                                        nullptr);
        if (!sec) {
            XSX_LOG_ERROR("xmem.dll", "CreateFileMappingW failed for physical page backing store");
            return false;
        }
        const std::size_t sec_idx = sections_.size();
        sections_.push_back(SectionBlock{sec, kSectionPages, base_id, {}});

        // Push in reverse order so low IDs pop first.
        physical_pages_.resize(base_id + kSectionPages);
        for (std::size_t i = kSectionPages; i > 0; --i) {
            const std::size_t idx = i - 1;
            const std::uint64_t page_id = base_id + idx;
            physical_pages_[page_id] = PhysicalPageInfo{
                sec_idx,
                static_cast<std::uint64_t>(idx) * kPageSize64K,
                1u,
                false
            };
            free_page_ids_.push_back(page_id);
        }
    }
    return true;
}

bool UnifiedMemoryManager::AllocatePhysicalPages(std::uint32_t flags,
                                                 std::uintptr_t* num_pages_inout,
                                                 std::uintptr_t* page_array_out) {
    (void)flags;
    if (!num_pages_inout || !page_array_out || *num_pages_inout == 0) {
        return false;
    }

    ExclusiveXMemLock lock(mutex_);
    const std::size_t count = static_cast<std::size_t>(*num_pages_inout);
    if (!EnsureSectionCapacityLocked(count)) {
        return false;
    }

    const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t page_id = free_page_ids_.back();
        free_page_ids_.pop_back();
        physical_pages_[page_id].allocated = true;
        physical_pages_[page_id].write_epoch = ep;
        // Encode as 4-KiB PFN (16 * 4 KiB = 64 KiB) matching Xbox GameOS & RAGE9 expectations.
        page_array_out[i] = static_cast<std::uintptr_t>(page_id << 4);
    }
    total_physical_bytes_ += static_cast<std::uint64_t>(count) * kPageSize64K;
    return true;
}

bool UnifiedMemoryManager::FreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array) {
    if (!page_array && num_pages > 0) {
        return false;
    }
    ExclusiveXMemLock lock(mutex_);
    // PKT-29 (C-02): the whole list is checked before any page changes. A list that names a page that is not
    // allocated, or one page twice, frees nothing (before, the pages ahead of the bad entry were already free).
    std::vector<std::uint64_t> ids;
    try {
        ids.reserve(static_cast<std::size_t>(num_pages));
        for (std::uintptr_t i = 0; i < num_pages; ++i) {
            const std::uint64_t pfn = page_array[i];
            if (pfn == 0) continue;
            const std::uint64_t page_id = pfn >> 4;
            if (page_id == 0 || page_id >= physical_pages_.size() || !physical_pages_[page_id].allocated) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "XMemFreePhysicalPages entry %llu names page 0x%llX that is not allocated; "
                              "nothing freed", static_cast<unsigned long long>(i), static_cast<unsigned long long>(pfn));
                XSX_LOG_ERROR("xmem.dll", msg);
                return false;
            }
            ids.push_back(page_id);
        }
        std::vector<std::uint64_t> sorted = ids;
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
            XSX_LOG_ERROR("xmem.dll", "XMemFreePhysicalPages names a page twice; nothing freed");
            return false;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    // A page that a guest slot still maps is unmapped first, as AWE's FreeUserPhysicalPages does. Before, the slot
    // kept the page's bytes while the page went back to the free list: its next owner and the stale slot aliased.
    bool any_mapped = false;
    for (const auto id : ids) any_mapped |= physical_pages_[id].mappings != 0;
    if (any_mapped) {
        std::vector<std::uintptr_t> slots;
        try {
            const std::unordered_set<std::uint64_t> freed(ids.begin(), ids.end());
            for (const auto& [slot_va, slot] : mapped_slots_)
                if (freed.contains(slot.pfn >> 4)) slots.push_back(slot_va);
        } catch (const std::bad_alloc&) {
            return false;
        }
        // AUD-29 (A29-08): every slot is unmapped or none (a failure puts the earlier slots back on their pages).
        std::vector<std::uintptr_t> none;
        try {
            none.assign(slots.size(), 0u);
        } catch (const std::bad_alloc&) {
            return false;
        }
        if (!MapSlotsAtomicLocked(slots.data(), 0, slots.size(), none.data())) return false; // no page freed

        xsx::GlobalTelemetry().xmem_freed_mapped_pages.fetch_add(slots.size(), std::memory_order_relaxed);
        static std::atomic<std::uint32_t> logged{0};
        if (logged.fetch_add(1u, std::memory_order_relaxed) < 16u) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "XMemFreePhysicalPages unmapped %zu guest slots that still mapped freed pages",
                          slots.size());
            XSX_LOG_WARN("xmem.dll", msg);
        }
    }
    global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
    for (const auto page_id : ids) {
        auto& page = physical_pages_[page_id];
        page.allocated = false;
        if (page.gpu_pins) InvalidateGpuPageLocked(page);
        else free_page_ids_.push_back(page_id);
        if (total_physical_bytes_ >= kPageSize64K) {
            total_physical_bytes_ -= kPageSize64K;
        }
    }
    return true;
}

bool UnifiedMemoryManager::EnsureStandalone64KPlaceholderLocked(std::uintptr_t slot_va) {
    auto it = free_placeholders_.upper_bound(slot_va);
    if (it == free_placeholders_.begin()) {
        return false;
    }
    --it;
    const std::uintptr_t iv_start = it->first;
    const std::size_t iv_size = it->second.bytes;
    const auto aperture = it->second.aperture;
    const std::uintptr_t iv_end = iv_start + iv_size;
    const std::uintptr_t slot_end = slot_va + kPageSize64K;

    if (slot_va < iv_start || slot_end > iv_end) {
        return false;
    }
    if (iv_start == slot_va && iv_end == slot_end) {
        return true; // Already an exact 64-KiB standalone placeholder
    }

    MEMORY_BASIC_INFORMATION mbi{};
    const bool already_standalone =
        (VirtualQuery(reinterpret_cast<LPCVOID>(slot_va), &mbi, sizeof(mbi)) != 0) &&
        (mbi.State == MEM_RESERVE) &&
        (reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) == slot_va) &&
        (mbi.RegionSize == kPageSize64K);

    if (!already_standalone &&
        !VirtualFree(reinterpret_cast<PVOID>(slot_va), kPageSize64K,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "VirtualFree(MEM_PRESERVE_PLACEHOLDER) failed at 0x%llX err=%lu",
                      static_cast<unsigned long long>(slot_va), GetLastError());
        XSX_LOG_ERROR("xmem.dll", msg);
        return false;
    }

    free_placeholders_.erase(it);
    if (slot_va > iv_start) {
        free_placeholders_[iv_start] = {slot_va - iv_start, aperture};
    }
    free_placeholders_[slot_va] = {kPageSize64K, aperture};
    if (slot_end < iv_end) {
        free_placeholders_[slot_end] = {iv_end - slot_end, aperture};
    }
    return true;
}

void UnifiedMemoryManager::CoalescePlaceholdersLocked(std::uintptr_t slot_va) {
    auto cur = free_placeholders_.find(slot_va);
    if (cur == free_placeholders_.end()) {
        return;
    }

    const auto merge_next = [&](auto left) {
        const auto right = std::next(left);
        if (right == free_placeholders_.end() || left->second.aperture != right->second.aperture ||
            left->first + left->second.bytes != right->first) return false;
        const auto bytes = left->second.bytes + right->second.bytes;
        if (!VirtualFree(reinterpret_cast<void*>(left->first), bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
            return false;
        left->second.bytes = bytes;
        free_placeholders_.erase(right);
        return true;
    };
    if (cur != free_placeholders_.begin()) {
        auto prev = std::prev(cur);
        if (merge_next(prev)) cur = prev;
    }
    merge_next(cur);
}

void UnifiedMemoryManager::PreferLinearBackingLocked(std::uintptr_t slot_va, std::size_t page_id) {
    auto& page = physical_pages_[page_id];
    auto& section = sections_[page.section_index];
    const auto aperture = std::find_if(apertures_.begin(), apertures_.end(), [&](const ApertureRecord& entry) {
        return entry.size <= section.total_pages * kPageSize64K &&
               slot_va >= entry.base && slot_va - entry.base < entry.size;
    });
    if (aperture == apertures_.end()) return;
    if (!aperture->placement_checked) {
        aperture->placement_checked = true;
        if (section.backing_owners.empty()) {
            try {
                section.backing_owners.resize(section.total_pages);
            } catch (const std::bad_alloc&) {
                return;
            }
            std::iota(section.backing_owners.begin(), section.backing_owners.end(),
                      static_cast<std::uint32_t>(section.first_page_id));
        }
        const auto needed = aperture->size / kPageSize64K;
        std::size_t free_run = 0;
        for (std::size_t i = 0; i < section.total_pages; ++i) {
            free_run = physical_pages_[section.backing_owners[i]].backing_exposed ? 0 : free_run + 1;
            if (free_run == needed) {
                aperture->preferred_section = page.section_index;
                aperture->first_section_page = i + 1 - needed;
                break;
            }
        }
    }
    if (aperture->preferred_section != page.section_index) return;
    const auto target = aperture->first_section_page + (slot_va - aperture->base) / kPageSize64K;
    const auto previous = static_cast<std::size_t>(page.section_offset / kPageSize64K);
    auto& other = physical_pages_[section.backing_owners[target]];
    // Both host locations must still be anonymous zero-filled storage. Once a
    // PFN has been mapped or written even a single time its backing is fixed,
    // including after a free/reallocation or a later mapping through an alias.
    if (target != previous && !other.backing_exposed) {
        std::swap(other.section_offset, page.section_offset);
        std::swap(section.backing_owners[target], section.backing_owners[previous]);
    }
}

bool UnifiedMemoryManager::MapSingle64KSlotLocked(std::uintptr_t slot_va, std::uintptr_t pfn_entry) {
    if ((slot_va & (kPageSize64K - 1)) != 0) {
        return false;
    }

    const auto mapped_it = mapped_slots_.find(slot_va);
    static const std::uintptr_t trace_offset = [] {
        char text[32]{};
        const DWORD n = GetEnvironmentVariableA("XSX_TRACE_MAPPING_OFFSET", text, sizeof(text));
        if (n == 0 || n >= sizeof(text)) return UINTPTR_MAX;
        char* end = nullptr;
        const auto value = std::strtoull(text, &end, 0);
        return end != text && !*end ? static_cast<std::uintptr_t>(value) : UINTPTR_MAX;
    }();
    if (trace_offset != UINTPTR_MAX) {
        for (const auto& ap : apertures_) {
            if (trace_offset >= ap.size || slot_va != ap.base + (trace_offset & ~(kPageSize64K - 1u))) continue;
            const auto old = mapped_it == mapped_slots_.end() ? 0 : mapped_it->second.pfn;
            char message[176]{};
            std::snprintf(message, sizeof(message), "aperture=%p address=%p old=%llX requested=%llX",
                reinterpret_cast<void*>(ap.base), reinterpret_cast<void*>(slot_va),
                static_cast<unsigned long long>(old), static_cast<unsigned long long>(pfn_entry));
            XSX_LOG_INFO("XMEM_MAP", message);
            for (const auto& [other_va, other] : mapped_slots_) {
                if (other_va == slot_va || (other.pfn != old && other.pfn != pfn_entry)) continue;
                std::snprintf(message, sizeof(message), "alias=%p pfn=%llX",
                    reinterpret_cast<void*>(other_va), static_cast<unsigned long long>(other.pfn));
                XSX_LOG_INFO("XMEM_MAP", message);
            }
            void* frames[20]{};
            const auto count = CaptureStackBackTrace(1, 20, frames, nullptr);
            const auto title = GetModuleHandleW(nullptr);
            for (unsigned i = 0; i < count; ++i) {
                MEMORY_BASIC_INFORMATION info{};
                if (VirtualQuery(frames[i], &info, sizeof(info)) && info.AllocationBase == title) {
                    std::snprintf(message, sizeof(message), "map caller[%u] title+0x%llX", i,
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(frames[i]) -
                                                        reinterpret_cast<std::uintptr_t>(title)));
                    XSX_LOG_INFO("XMEM_MAP", message);
                }
            }
        }
    }
    if (pfn_entry == 0) {
        if (mapped_it == mapped_slots_.end()) {
            return true; // Already unmapped
        }
        remaps_begun_.fetch_add(1u, std::memory_order_acq_rel); // before the placeholder window (A29-10)
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "UnmapViewOfFile2 failed at 0x%llX err=%lu",
                          static_cast<unsigned long long>(slot_va), GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return false;
        }
        if (!gpu_backings_.empty()) InvalidateGpuMappingLocked(slot_va);
        const auto aperture = mapped_it->second.aperture;
        ReleaseSlotPageLocked(mapped_it->second.pfn);
        mapped_slots_.erase(mapped_it);
        NoteLiveRemapLocked(slot_va);
        free_placeholders_[slot_va] = {kPageSize64K, aperture};
        CoalescePlaceholdersLocked(slot_va);
        global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    const std::uint64_t page_id = pfn_entry >> 4;
    if (page_id == 0 || page_id >= physical_pages_.size() || !physical_pages_[page_id].allocated) {
        return false;
    }

    if (mapped_it != mapped_slots_.end()) {
        if (mapped_it->second.pfn == pfn_entry) {
            return true;
        }
        // PKT-29 (C-03): from here until MapViewOfFile3 the slot is a placeholder. A concurrent access faults there;
        // the fault handler waits for this remap and retries it (AccessRacedRemap).
        remaps_begun_.fetch_add(1u, std::memory_order_acq_rel); // before the placeholder window (A29-10)
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "UnmapViewOfFile2 for a remap failed at 0x%llX err=%lu",
                          static_cast<unsigned long long>(slot_va), GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return false;
        }
        if (!gpu_backings_.empty()) InvalidateGpuMappingLocked(slot_va);
        const auto aperture = mapped_it->second.aperture;
        ReleaseSlotPageLocked(mapped_it->second.pfn);
        mapped_slots_.erase(mapped_it);
        NoteLiveRemapLocked(slot_va);
        free_placeholders_[slot_va] = {kPageSize64K, aperture};
    }

    if (!EnsureStandalone64KPlaceholderLocked(slot_va)) {
        return false;
    }

    auto& pinfo = physical_pages_[page_id];
    static const bool prefer_linear = GetEnvironmentVariableW(L"XSX_LINEAR_PLACED_BUFFERS", nullptr, 0) != 0;
    if (prefer_linear && !pinfo.backing_exposed) PreferLinearBackingLocked(slot_va, page_id);
    pinfo.backing_exposed = true;
    HANDLE section = sections_[pinfo.section_index].handle;
    void* view = MapViewOfFile3(section, GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va),
                                pinfo.section_offset, kPageSize64K,
                                MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    if (!view) {
        const DWORD err = GetLastError();
        MEMORY_BASIC_INFORMATION mbi{};
        (void)VirtualQuery(reinterpret_cast<LPCVOID>(slot_va), &mbi, sizeof(mbi));
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "MapViewOfFile3 failed at 0x%llX err=%lu (state=0x%lX type=0x%lX base=%p size=0x%zX alloc_base=%p)",
                      static_cast<unsigned long long>(slot_va), err, mbi.State, mbi.Type, mbi.BaseAddress,
                      mbi.RegionSize, mbi.AllocationBase);
        XSX_LOG_ERROR("xmem.dll", msg);
        return false;
    }

    const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const auto slot = free_placeholders_.find(slot_va);
    const auto aperture = slot->second.aperture;
    free_placeholders_.erase(slot);
    mapped_slots_[slot_va] = SlotMapping{pfn_entry, ep, aperture};
    ++pinfo.mappings;
    return true;
}

void UnifiedMemoryManager::ReleaseSlotPageLocked(std::uintptr_t pfn_entry) noexcept {
    const auto id = pfn_entry >> 4;
    if (id && id < physical_pages_.size() && physical_pages_[id].mappings) --physical_pages_[id].mappings;
}

void UnifiedMemoryManager::NoteLiveRemapLocked(std::uintptr_t slot_va) noexcept {
    const auto generation = remap_generation_.load(std::memory_order_relaxed) + 1u;
    if (remap_log_.capacity() < kRemapLogCapacity) {
        try {
            remap_log_.reserve(kRemapLogCapacity);
        } catch (const std::bad_alloc&) {
        }
    }
    if (remap_log_.capacity() >= kRemapLogCapacity) {
        if (remap_log_.size() < kRemapLogCapacity) remap_log_.push_back({generation, slot_va});
        else remap_log_[remap_log_next_] = {generation, slot_va};
        remap_log_next_ = (remap_log_next_ + 1u) % kRemapLogCapacity;
    } else {
        // Without the log the GPU side sees a lost record and treats every slot as changed.
        remap_log_lost_through_ = generation;
    }
    remap_generation_.store(generation, std::memory_order_release);
    xsx::GlobalTelemetry().xmem_live_remaps.fetch_add(1u, std::memory_order_relaxed);
}

std::size_t UnifiedMemoryManager::CopyRemaps(std::uint64_t after, std::uintptr_t* slots, std::size_t capacity,
                                             std::uint64_t* newest, bool* lost) const noexcept {
    if (newest) *newest = after;
    if (lost) *lost = false;
    SharedXMemLock lock(mutex_);
    const auto current = remap_generation_.load(std::memory_order_acquire);
    if (current <= after) return 0;
    // The ring holds the newest kept records; the oldest kept generation is current - kept + 1.
    const std::size_t kept = remap_log_.size();
    const std::uint64_t oldest = current - kept + 1u;
    if (!kept || after + 1u < oldest || after < remap_log_lost_through_) {
        if (lost) *lost = true;
        if (newest) *newest = current;
        return 0;
    }
    std::size_t copied = 0;
    // Records are generation-ordered starting at the ring's oldest entry.
    const std::size_t start = kept < kRemapLogCapacity ? 0u : remap_log_next_;
    const std::size_t skip = static_cast<std::size_t>(after + 1u - oldest);
    for (std::size_t i = skip; i < kept && copied < capacity; ++i) {
        const auto& record = remap_log_[(start + i) % kept];
        if (slots) slots[copied] = record.slot;
        if (newest) *newest = record.generation;
        ++copied;
    }
    return copied;
}

bool UnifiedMemoryManager::AccessRacedRemap(std::uintptr_t address) const noexcept {
    // A thread that holds a lock of the manager is never made to wait for it (it faulted for another reason).
    if (t_xmem_lock_depth != 0 || remaps_begun_.load(std::memory_order_acquire) == 0) return false;
    SharedXMemLock lock(mutex_); // waits for a remap in progress
    return mapped_slots_.contains(address & ~(static_cast<std::uintptr_t>(kPageSize64K) - 1u));
}

namespace {
// PKT-41 (DEC-221): a direct copy guarded by SEH. ReadProcessMemory on the own process went through the kernel for
// every read; the per-submit address-view snapshot reads up to ~1 GB (run #10x: 974 MB, 17.9 s for one submit with
// 81,153 of 81,179 ranges unchanged). The caller holds the manager's lock, so no remap changes the pages meanwhile; a
// fault (unmapped or protected page) falls back to ReadProcessMemory, which reports the readable prefix as before.
// No C++ objects here: __try cannot unwind them.
__declspec(noinline) bool CopyGuestBytesGuarded(void* destination, const void* source, std::size_t bytes) noexcept {
    __try {
        std::memcpy(destination, source, bytes);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

BOOL ReadGuestBytes(const void* source, void* destination, std::size_t bytes, SIZE_T* got) noexcept {
    if (CopyGuestBytesGuarded(destination, source, bytes)) {
        *got = bytes;
        return TRUE;
    }
    return ReadProcessMemory(GetCurrentProcess(), source, destination, bytes, got);
}
} // namespace

bool UnifiedMemoryManager::ReadGuestMemory(const void* source, void* destination, std::size_t bytes,
                                           std::size_t* read) const noexcept {
    SIZE_T got = 0;
    BOOL ok = FALSE;
    if (t_xmem_lock_depth != 0) {
        ok = ReadGuestBytes(source, destination, bytes, &got);
    } else {
        SharedXMemLock lock(mutex_); // no remap holds a placeholder while this lock is held
        ok = ReadGuestBytes(source, destination, bytes, &got);
    }
    if (read) *read = got;
    return ok != FALSE;
}

bool UnifiedMemoryManager::QueryGuestRegion(const void* address, MEMORY_BASIC_INFORMATION* info) const noexcept {
    if (!info) return false;
    if (t_xmem_lock_depth != 0) return VirtualQuery(address, info, sizeof(*info)) == sizeof(*info);
    SharedXMemLock lock(mutex_);
    return VirtualQuery(address, info, sizeof(*info)) == sizeof(*info);
}

void* UnifiedMemoryManager::MapPhysicalPages(void* virtual_address,
                                             std::uintptr_t num_pages,
                                             const std::uintptr_t* page_array) {
    if (num_pages == 0) {
        return nullptr;
    }

    ExclusiveXMemLock lock(mutex_);
    void* base = virtual_address;
    if (!base) {
        base = ReservePlaceholderApertureLocked(nullptr, static_cast<std::size_t>(num_pages) * kPageSize64K, kPageSize64K);
        if (!base) {
            return nullptr;
        }
    }

    const std::uintptr_t base_va = reinterpret_cast<std::uintptr_t>(base);
    // PKT-29: a batch with an invalid entry changes no slot (before, the slots ahead of it were already remapped).
    if (!MappingBatchValidLocked(nullptr, base_va, num_pages, page_array)) {
        // AUD-29 (A29-12): the aperture reserved for this call goes back when the batch is refused.
        if (!virtual_address) ReleaseApertureLocked(base);
        return nullptr;
    }
    if (!MapSlotsAtomicLocked(nullptr, base_va, num_pages, page_array)) {
        if (!virtual_address) ReleaseApertureLocked(base);
        return nullptr; // a Windows mapping call failed; it was reported and the batch rolled back
    }
    static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_BUFFER_BACKING", nullptr, 0) != 0;
    if (trace && page_array && num_pages > 1) {
        // Report actual file offsets. Successive guest page numbers alone do
        // not prove the pages belong to one contiguous host file mapping.
        static std::atomic<unsigned> reports{};
        if (reports.fetch_add(1, std::memory_order_relaxed) < 64) {
            std::uintptr_t first = 0;
            for (unsigned run = 0; first < num_pages && run < 32; ++run) {
                const auto id = page_array[first] >> 4;
                if (!id || id >= physical_pages_.size()) break;
                const auto& backing = physical_pages_[id];
                auto last = first + 1;
                for (; last < num_pages; ++last) {
                    const auto next_id = page_array[last] >> 4;
                    if (!next_id || next_id >= physical_pages_.size()) break;
                    const auto& next = physical_pages_[next_id];
                    if (next.section_index != backing.section_index ||
                        next.section_offset != backing.section_offset + (last - first) * kPageSize64K) break;
                }
                char msg[192]{};
                std::snprintf(msg, sizeof(msg), "Physical mapping run guest=0x%llx pages=%zu section=%zu offset=%llu",
                    static_cast<unsigned long long>(base_va + first * kPageSize64K),
                    static_cast<std::size_t>(last - first), backing.section_index,
                    static_cast<unsigned long long>(backing.section_offset));
                XSX_LOG_INFO("xmem.dll", msg);
                first = last;
            }
            if (first != num_pages) XSX_LOG_INFO("xmem.dll", "Physical mapping run report incomplete");
        }
    }
    return base;
}

bool UnifiedMemoryManager::GetMappedPhysicalPages(std::uintptr_t base, std::size_t count, std::uintptr_t* pfns) const {
    if (!pfns || !count || (base & (kPageSize64K - 1)) || count > (UINTPTR_MAX - base) / kPageSize64K) return false;
    SharedXMemLock lock(mutex_);
    for (std::size_t i = 0; i < count; ++i) {
        const auto it = mapped_slots_.find(base + i * kPageSize64K);
        if (it == mapped_slots_.end()) return false;
        pfns[i] = it->second.pfn;
    }
    return true;
}

bool UnifiedMemoryManager::MapPhysicalPagesScatter(void* const* virtual_addresses,
                                                   std::uintptr_t num_pages,
                                                   const std::uintptr_t* page_array) {
    if (!virtual_addresses || num_pages == 0) {
        return false;
    }

    ExclusiveXMemLock lock(mutex_);
    std::vector<std::uintptr_t> slots;
    try {
        slots.reserve(static_cast<std::size_t>(num_pages));
        for (std::uintptr_t i = 0; i < num_pages; ++i) slots.push_back(reinterpret_cast<std::uintptr_t>(virtual_addresses[i]));
    } catch (const std::bad_alloc&) {
        return false;
    }
    if (!MappingBatchValidLocked(slots.data(), 0, num_pages, page_array)) return false;
    return MapSlotsAtomicLocked(slots.data(), 0, num_pages, page_array); // rolled back when a mapping call failed
}

bool UnifiedMemoryManager::MapSlotsAtomicLocked(const std::uintptr_t* slots, std::uintptr_t base, std::uintptr_t count,
                                                const std::uintptr_t* page_array) {
    const auto slot_at = [&](std::uintptr_t i) { return slots ? slots[i] : base + i * kPageSize64K; };
    std::vector<std::uintptr_t> previous;
    try {
        previous.reserve(static_cast<std::size_t>(count));
        for (std::uintptr_t i = 0; i < count; ++i) {
            const auto it = mapped_slots_.find(slot_at(i));
            previous.push_back(it == mapped_slots_.end() ? 0u : it->second.pfn);
        }
    } catch (const std::bad_alloc&) {
        return false; // nothing changed yet
    }
    for (std::uintptr_t i = 0; i < count; ++i) {
        if (MapSingle64KSlotLocked(slot_at(i), page_array ? page_array[i] : 0)) continue;
        bool restored = true;
        for (std::uintptr_t j = i + 1; j-- > 0;) {
            const auto now = mapped_slots_.find(slot_at(j));
            const std::uintptr_t current = now == mapped_slots_.end() ? 0u : now->second.pfn;
            if (current != previous[j]) restored &= MapSingle64KSlotLocked(slot_at(j), previous[j]);
        }
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "XMem mapping batch of %llu slots failed at slot %llu; %s",
                      static_cast<unsigned long long>(count), static_cast<unsigned long long>(i),
                      restored ? "the batch was rolled back" : "the rollback failed too, the slots are inconsistent");
        XSX_LOG_ERROR("xmem.dll", msg);
        return false;
    }
    return true;
}

bool UnifiedMemoryManager::SlotMappableLocked(std::uintptr_t slot_va) const {
    if (mapped_slots_.contains(slot_va)) return true;
    auto it = free_placeholders_.upper_bound(slot_va);
    if (it == free_placeholders_.begin()) return false;
    --it;
    return slot_va >= it->first && slot_va + kPageSize64K <= it->first + it->second.bytes;
}

bool UnifiedMemoryManager::MappingBatchValidLocked(const std::uintptr_t* slots, std::uintptr_t base, std::uintptr_t count,
                                                   const std::uintptr_t* page_array) const {
    if (!slots && count > (UINTPTR_MAX - base) / kPageSize64K) return false;
    for (std::uintptr_t i = 0; i < count; ++i) {
        const auto slot_va = slots ? slots[i] : base + i * kPageSize64K;
        const auto pfn = page_array ? page_array[i] : 0;
        const char* problem = nullptr;
        if (slot_va & (kPageSize64K - 1u)) {
            problem = "an unaligned guest address";
        } else if (pfn) {
            const auto id = pfn >> 4;
            if (!id || id >= physical_pages_.size() || !physical_pages_[id].allocated) problem = "a page that is not allocated";
            else if (!SlotMappableLocked(slot_va)) problem = "a guest address outside every XMem reservation";
        }
        if (!problem) continue;
        char msg[200]{};
        std::snprintf(msg, sizeof(msg), "XMem mapping entry %llu (guest 0x%llX page 0x%llX) names %s; no slot of the batch changed",
                      static_cast<unsigned long long>(i), static_cast<unsigned long long>(slot_va),
                      static_cast<unsigned long long>(pfn), problem);
        XSX_LOG_ERROR("xmem.dll", msg);
        return false;
    }
    return true;
}

void UnifiedMemoryManager::TrackAllocationLocked(std::uintptr_t address, AllocationRecord record) {
    const auto [it, inserted] = live_allocations_.insert_or_assign(address, std::move(record));
    (void)inserted;
    const auto next = std::next(it);
    if (next != live_allocations_.end() && next->first - address < it->second.size) overlapping_allocations_ = true;
    if (it != live_allocations_.begin()) {
        const auto prev = std::prev(it);
        if (address - prev->first < prev->second.size) overlapping_allocations_ = true;
    }
}

bool UnifiedMemoryManager::IsXMemAddressLocked(std::uintptr_t va) const {
    const std::uintptr_t slot = va & ~(static_cast<std::uintptr_t>(kPageSize64K) - 1);
    if (mapped_slots_.contains(slot)) {
        return true;
    }
    for (const auto& ap : apertures_) {
        if (va >= ap.base && va < ap.base + ap.size) {
            return true;
        }
    }
    for (auto it = FirstAllocationInRange(live_allocations_, va, overlapping_allocations_);
         it != live_allocations_.end() && it->first <= va; ++it) {
        const auto& [base, rec] = *it;
        if (va >= base && va < base + rec.size) {
            return true;
        }
    }
    return false;
}

bool UnifiedMemoryManager::QueryVirtualMemory(HANDLE process,
                                              const void* address,
                                              XMemMemoryBasicInformation* info_out) {
    if (!info_out) {
        return false;
    }
    std::memset(info_out, 0, sizeof(*info_out));
    HANDLE target = process ? process : GetCurrentProcess();
    if (VirtualQueryEx(target, address, &info_out->mbi, sizeof(info_out->mbi)) == 0) {
        return false;
    }

    const std::uintptr_t va = reinterpret_cast<std::uintptr_t>(address);
    SharedXMemLock lock(mutex_);
    if (info_out->mbi.State != MEM_FREE && IsXMemAddressLocked(va)) {
        info_out->xbox_flags = 0x3u;
        info_out->memory_type = 1u;
    } else if (info_out->mbi.State == MEM_COMMIT) {
        info_out->xbox_flags = 0x1u;
    }
    return true;
}

bool UnifiedMemoryManager::GetWorkingSetStatistics(std::uint32_t pool_flags,
                                                   XMemWorkingSetStatistics* stats_out) {
    if (!stats_out) {
        return false;
    }
    std::memset(stats_out, 0, sizeof(*stats_out));

    SharedXMemLock lock(mutex_);
    const std::uint64_t used = (std::max<std::uint64_t>)(
        total_heap_and_virtual_bytes_ + total_physical_bytes_, kPageSize64K);

    const bool is_tools_pool = (pool_flags == 0x2000000Au);
    const std::uint64_t budget = is_tools_pool ? kToolsMemoryBudgetBytes : kTitleMemoryBudgetBytes;

    stats_out->total_budget_bytes = budget;
    stats_out->current_used_bytes = (std::min)(used, budget);
    stats_out->available_limit_bytes = (budget > used) ? (budget - used) : 0;
    stats_out->reserved_offset_bytes = 0;
    return true;
}

bool UnifiedMemoryManager::TransferMemory(std::uint32_t flags, std::size_t size_bytes) {
    (void)flags;
    (void)size_bytes;
    return true;
}

bool UnifiedMemoryManager::WritePhysicalPages(const std::uintptr_t* page_array,
                                              std::uint16_t page_offset,
                                              const void* src_data,
                                              std::size_t byte_count) {
    if (byte_count == 0) {
        return true;
    }
    if (!page_array || !src_data) {
        return false;
    }

    const auto* src_bytes = static_cast<const std::uint8_t*>(src_data);
    std::size_t remaining = byte_count;
    std::size_t written = 0;
    std::size_t page_idx = 0;
    std::size_t in_page_off = static_cast<std::size_t>(page_offset) & (kPageSize64K - 1);

    ExclusiveXMemLock lock(mutex_);
    const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    while (remaining > 0) {
        const std::uintptr_t pfn = page_array[page_idx];
        const std::uint64_t page_id = pfn >> 4;
        if (pfn == 0 || page_id == 0 || page_id >= physical_pages_.size() || !physical_pages_[page_id].allocated) {
            return false;
        }
        const std::size_t sub_4k = static_cast<std::size_t>(pfn & 0xFu) * 4096u;
        const std::size_t effective_off = in_page_off + (page_idx == 0 ? sub_4k : 0u);
        if (effective_off >= kPageSize64K) {
            return false;
        }
        const std::size_t chunk = (std::min)(remaining, kPageSize64K - effective_off);
        PhysicalPageInfo& pinfo = physical_pages_[page_id];
        pinfo.backing_exposed = true;
        HANDLE section = sections_[pinfo.section_index].handle;
        const DWORD off_hi = static_cast<DWORD>(pinfo.section_offset >> 32);
        const DWORD off_lo = static_cast<DWORD>(pinfo.section_offset & 0xFFFFFFFFu);

        void* view = MapViewOfFile(section, FILE_MAP_WRITE, off_hi, off_lo, kPageSize64K);
        if (!view) {
            return false;
        }
        std::memcpy(static_cast<std::uint8_t*>(view) + effective_off, src_bytes + written, chunk);
        UnmapViewOfFile(view);
        pinfo.write_epoch = ep;

        written += chunk;
        remaining -= chunk;
        in_page_off = 0;
        ++page_idx;
    }
    return true;
}

void UnifiedMemoryManager::AllocationRecord::MarkWritten(std::size_t offset, std::size_t length,
                                                        std::uint64_t epoch) noexcept {
    if (!length) return;
    const auto first = offset / 4096;
    const auto past = (offset + length - 1) / 4096 + 1;
    const auto pages = (size - 1) / 4096 + 1;
    if (first != 0 || past < pages) {
        try {
            auto after = page_epochs.lower_bound(past);
            if (past < pages && (after == page_epochs.end() || after->first != past)) {
                const auto old = after == page_epochs.begin() ? write_epoch : std::prev(after)->second;
                after = page_epochs.emplace_hint(after, past, old);
            }
            after = page_epochs.erase(page_epochs.lower_bound(first), after);
            page_epochs.emplace_hint(after, first, epoch);
            return;
        } catch (const std::bad_alloc&) {
            // The whole allocation remains dirty if detailed bookkeeping cannot grow.
        }
    }
    page_epochs.clear();
    write_epoch = epoch;
}

std::uint64_t UnifiedMemoryManager::AllocationRecord::LastWrite(std::size_t offset, std::size_t length) const noexcept {
    if (page_epochs.empty() || !length) return write_epoch;
    const auto last = (offset + length - 1) / 4096;
    auto it = page_epochs.upper_bound(offset / 4096);
    auto newest = it == page_epochs.begin() ? write_epoch : std::prev(it)->second;
    for (; it != page_epochs.end() && it->first <= last; ++it) newest = (std::max)(newest, it->second);
    return newest;
}

void UnifiedMemoryManager::NotifyUmaWrite(const void* va, std::size_t byte_count) noexcept {
    if (!va || byte_count == 0u) {
        return;
    }
    const auto start_va = reinterpret_cast<std::uintptr_t>(va);
    const std::uintptr_t end_va = start_va + byte_count;
    if (end_va <= start_va) {
        return;
    }

    ExclusiveXMemLock lock(mutex_);
    const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;

    const std::uintptr_t first_slot = start_va & ~(static_cast<std::uintptr_t>(kPageSize64K) - 1u);
    for (std::uintptr_t slot = first_slot; slot < end_va; slot += kPageSize64K) {
        auto it = mapped_slots_.find(slot);
        if (it != mapped_slots_.end()) {
            it->second.map_epoch = ep;
            const std::uint64_t pid = it->second.pfn >> 4;
            if (pid > 0u && pid < physical_pages_.size()) {
                physical_pages_[pid].write_epoch = ep;
            }
        }
        if (end_va - slot <= kPageSize64K) {
            break;
        }
    }

    for (auto it = FirstAllocationInRange(live_allocations_, start_va, overlapping_allocations_);
         it != live_allocations_.end() && it->first < end_va; ++it) {
        auto& [alloc_base, rec] = *it;
        if (alloc_base + rec.size > start_va && alloc_base < end_va) {
            const auto begin = (std::max)(alloc_base, start_va);
            rec.MarkWritten(begin - alloc_base, (std::min)(alloc_base + rec.size, end_va) - begin, ep);
        }
    }
}

bool UnifiedMemoryManager::QueryUmaRangeState(std::uint64_t base_va,
                                              std::uint64_t size_bytes,
                                              std::uint64_t* page_resident_bits_out,
                                              std::size_t max_bit_qwords,
                                              std::uint64_t* max_epoch_out) const noexcept {
    if (page_resident_bits_out && max_bit_qwords > 0u) {
        std::memset(page_resident_bits_out, 0, max_bit_qwords * sizeof(std::uint64_t));
    }
    if (max_epoch_out) {
        *max_epoch_out = 0ULL;
    }
    if (base_va < 0x10000ULL || size_bytes == 0ULL) {
        return false;
    }

    const std::uint64_t first_page = base_va & ~(static_cast<std::uint64_t>(kPageSize64K) - 1ULL);
    const std::uint64_t end_va = base_va + size_bytes;
    if (end_va <= base_va) {
        return false;
    }
    const std::size_t num_pages =
        static_cast<std::size_t>(((end_va - first_page) + kPageSize64K - 1ULL) / kPageSize64K);

    bool any_resident = false;
    std::uint64_t max_ep = 0ULL;

    SharedXMemLock lock(mutex_);

    for (auto it = FirstAllocationInRange(live_allocations_, base_va, overlapping_allocations_);
         it != live_allocations_.end() && it->first < end_va; ++it) {
        const auto& [alloc_base, rec] = *it;
        const std::uint64_t a_beg = static_cast<std::uint64_t>(alloc_base);
        const std::uint64_t a_end = a_beg + rec.size;
        if (a_end <= base_va || a_beg >= end_va) {
            continue;
        }
        any_resident = true;
        const auto begin = (std::max)(base_va, a_beg);
        const auto end = (std::min)(end_va, a_end);
        max_ep = (std::max)(max_ep, rec.LastWrite(begin - a_beg, end - begin));
        if (page_resident_bits_out && max_bit_qwords > 0u) {
            const auto p_beg = static_cast<std::size_t>((begin - first_page) / kPageSize64K);
            const auto p_end = static_cast<std::size_t>((end - 1 - first_page) / kPageSize64K) + 1;
            for (std::size_t p = p_beg; p < p_end; ++p) {
                const std::size_t qw = p >> 6;
                if (qw < max_bit_qwords) {
                    page_resident_bits_out[qw] |= (1ULL << (p & 63u));
                }
            }
        }
    }

    // Fast path if mapped_slots_ is empty
    if (!mapped_slots_.empty()) {
        for (std::size_t p = 0u; p < num_pages; ++p) {
            const auto slot_va = static_cast<std::uintptr_t>(first_page + static_cast<std::uint64_t>(p) * kPageSize64K);
            const auto it = mapped_slots_.find(slot_va);
            if (it == mapped_slots_.end()) {
                continue;
            }
            any_resident = true;
            std::uint64_t ep = it->second.map_epoch;
            const std::uint64_t pid = it->second.pfn >> 4;
            if (pid > 0u && pid < physical_pages_.size()) {
                ep = (std::max)(ep, physical_pages_[pid].write_epoch);
            }
            max_ep = (std::max)(max_ep, ep);
            if (page_resident_bits_out) {
                const std::size_t qw = p >> 6;
                if (qw < max_bit_qwords) {
                    page_resident_bits_out[qw] |= (1ULL << (p & 63u));
                }
            }
        }
    }

    if (max_epoch_out) {
        *max_epoch_out = max_ep;
    }
    return any_resident;
}

} // namespace xsx::mem
