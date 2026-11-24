#include "shims/xmem/xmem_manager.h"
#include "common/logger.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace xsx::mem {

namespace {

constexpr std::size_t kSectionPages = 4096; // 4096 * 64 KiB = 256 MiB per backing section
constexpr std::uint32_t kMax21BitPageId = (1u << 20) - 1u;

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
    std::unique_lock lock(mutex_);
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

    if (align >= kPageSize64K || alloc_size >= kPageSize64K) {
        const std::size_t commit_size = AlignUp(alloc_size, kPageSize64K);
        if (align > kPageSize64K) {
            MEM_ADDRESS_REQUIREMENTS req{};
            req.Alignment = align;
            MEM_EXTENDED_PARAMETER ext{};
            ext.Type = MemExtendedParameterAddressRequirements;
            ext.Pointer = &req;
            ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE, &ext, 1);
            if (!ptr) {
                ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1);
            }
        } else {
            ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE, nullptr, 0);
            if (!ptr) {
                ptr = VirtualAlloc2(GetCurrentProcess(), nullptr, commit_size,
                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, nullptr, 0);
            }
        }
        used_virtual = (ptr != nullptr);
    }

    if (!ptr) {
        ptr = _aligned_malloc(alloc_size, align);
        used_virtual = false;
    }

    if (ptr) {
        const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        std::unique_lock lock(mutex_);
        const std::size_t tracked = used_virtual ? AlignUp(alloc_size, kPageSize64K) : alloc_size;
        live_allocations_[reinterpret_cast<std::uintptr_t>(ptr)] = AllocationRecord{tracked, used_virtual, ep};
        total_heap_and_virtual_bytes_ += tracked;
    }
    return ptr;
}

void UnifiedMemoryManager::Free(void* address, std::uint64_t attributes) {
    (void)attributes;
    if (!address) {
        return;
    }
    const std::uintptr_t va = reinterpret_cast<std::uintptr_t>(address);
    AllocationRecord rec{};
    bool found = false;
    {
        std::unique_lock lock(mutex_);
        const auto it = live_allocations_.find(va);
        if (it != live_allocations_.end()) {
            rec = it->second;
            total_heap_and_virtual_bytes_ -= rec.size;
            live_allocations_.erase(it);
            found = true;
            global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    if (!found) {
        _aligned_free(address);
        return;
    }

    if (rec.is_virtual_alloc) {
        VirtualFree(address, 0, MEM_RELEASE);
    } else {
        _aligned_free(address);
    }
}

void* UnifiedMemoryManager::ReservePlaceholderApertureLocked(void* desired_addr,
                                                             std::size_t aligned_size,
                                                             std::size_t alignment) {
    void* base = nullptr;
    if (!desired_addr && alignment > kPageSize64K) {
        MEM_ADDRESS_REQUIREMENTS req{};
        req.Alignment = alignment;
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
        free_placeholders_[start] = aligned_size;
        apertures_.push_back(ApertureRecord{start, aligned_size});
    }
    return base;
}

void* UnifiedMemoryManager::VirtualAllocExXbox(void* address,
                                                 std::size_t size,
                                                 std::uint32_t alloc_type,
                                                 std::uint32_t mem_attributes,
                                                 std::uint32_t protect) {
    const std::size_t aligned_size = AlignUp(size == 0 ? kPageSize64K : size, kPageSize64K);
    const bool is_reserve = (alloc_type & MEM_RESERVE) != 0;
    const bool is_commit = (alloc_type & MEM_COMMIT) != 0;
    const bool is_large_4mb = (alloc_type & 0x20000000u) != 0 || (mem_attributes & 0x20u) != 0;
    const std::size_t align = is_large_4mb ? kPageSize4M : kPageSize64K;

    std::unique_lock lock(mutex_);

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
                    const std::uintptr_t iv_end = iv_start + it->second;
                    if (req_start >= iv_start && req_end <= iv_end) {
                        free_placeholders_.erase(it);
                        if (req_start > iv_start) {
                            free_placeholders_[iv_start] = req_start - iv_start;
                        }
                        free_placeholders_[req_start] = aligned_size;
                        if (req_end < iv_end) {
                            free_placeholders_[req_end] = iv_end - req_end;
                        }
                    }
                } else {
                    free_placeholders_[req_start] = aligned_size;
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
        }
        return base;
    }

    const DWORD win_protect = ConvertXboxProtect(protect);
    const DWORD win_type = (alloc_type & (MEM_RESERVE | MEM_COMMIT | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN));
    const DWORD final_type = win_type ? win_type : (MEM_RESERVE | MEM_COMMIT);

    void* ptr = nullptr;
    const DWORD watch_flag = is_reserve ? MEM_WRITE_WATCH : 0u;
    if (!address && is_reserve && align > kPageSize64K) {
        MEM_ADDRESS_REQUIREMENTS req{};
        req.Alignment = align;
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
        if (is_reserve) {
            live_allocations_[pva] = AllocationRecord{aligned_size, true, ep};
            total_heap_and_virtual_bytes_ += aligned_size;
        } else if (is_commit) {
            bool updated_existing = false;
            for (auto& [base, rec] : live_allocations_) {
                if (pva >= base && pva < base + rec.size) {
                    rec.write_epoch = ep;
                    updated_existing = true;
                }
            }
            if (!updated_existing) {
                live_allocations_[pva] = AllocationRecord{aligned_size, true, ep};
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
        sections_.push_back(SectionBlock{sec, kSectionPages});

        const std::size_t base_id = physical_pages_.size();
        if (base_id + kSectionPages > kMax21BitPageId) {
            XSX_LOG_ERROR("xmem.dll", "Exceeded 21-bit 64-KiB physical page ID space");
            return false;
        }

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

    std::unique_lock lock(mutex_);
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
    std::unique_lock lock(mutex_);
    global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
    for (std::uintptr_t i = 0; i < num_pages; ++i) {
        const std::uint64_t pfn = page_array[i];
        if (pfn == 0) {
            continue;
        }
        const std::uint64_t page_id = pfn >> 4;
        if (page_id == 0 || page_id >= physical_pages_.size() || !physical_pages_[page_id].allocated) {
            return false;
        }
        physical_pages_[page_id].allocated = false;
        free_page_ids_.push_back(page_id);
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
    const std::size_t iv_size = it->second;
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
        free_placeholders_[iv_start] = slot_va - iv_start;
    }
    free_placeholders_[slot_va] = kPageSize64K;
    if (slot_end < iv_end) {
        free_placeholders_[slot_end] = iv_end - slot_end;
    }
    return true;
}

void UnifiedMemoryManager::CoalescePlaceholdersLocked(std::uintptr_t slot_va) {
    auto cur = free_placeholders_.find(slot_va);
    if (cur == free_placeholders_.end()) {
        return;
    }

    std::uintptr_t merged_start = cur->first;
    std::size_t merged_size = cur->second;

    auto next = std::next(cur);
    if (next != free_placeholders_.end() && (merged_start + merged_size) == next->first) {
        merged_size += next->second;
        free_placeholders_.erase(next);
        cur->second = merged_size;
    }

    if (cur != free_placeholders_.begin()) {
        auto prev = std::prev(cur);
        if ((prev->first + prev->second) == merged_start) {
            merged_start = prev->first;
            merged_size += prev->second;
            free_placeholders_.erase(cur);
            prev->second = merged_size;
        }
    }

    if (merged_size > kPageSize64K) {
        VirtualFree(reinterpret_cast<PVOID>(merged_start), merged_size,
                    MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    }
}

bool UnifiedMemoryManager::MapSingle64KSlotLocked(std::uintptr_t slot_va, std::uintptr_t pfn_entry) {
    if ((slot_va & (kPageSize64K - 1)) != 0) {
        return false;
    }

    const auto mapped_it = mapped_slots_.find(slot_va);
    if (pfn_entry == 0) {
        if (mapped_it == mapped_slots_.end()) {
            return true; // Already unmapped
        }
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "UnmapViewOfFile2 failed at 0x%llX err=%lu",
                          static_cast<unsigned long long>(slot_va), GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return false;
        }
        mapped_slots_.erase(mapped_it);
        free_placeholders_[slot_va] = kPageSize64K;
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
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            return false;
        }
        mapped_slots_.erase(mapped_it);
        free_placeholders_[slot_va] = kPageSize64K;
    }

    if (!EnsureStandalone64KPlaceholderLocked(slot_va)) {
        return false;
    }

    const PhysicalPageInfo& pinfo = physical_pages_[page_id];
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
    free_placeholders_.erase(slot_va);
    mapped_slots_[slot_va] = SlotMapping{pfn_entry, ep};
    return true;
}

void* UnifiedMemoryManager::MapPhysicalPages(void* virtual_address,
                                             std::uintptr_t num_pages,
                                             const std::uintptr_t* page_array) {
    if (num_pages == 0) {
        return nullptr;
    }

    std::unique_lock lock(mutex_);
    void* base = virtual_address;
    if (!base) {
        base = ReservePlaceholderApertureLocked(nullptr, static_cast<std::size_t>(num_pages) * kPageSize64K, kPageSize64K);
        if (!base) {
            return nullptr;
        }
    }

    const std::uintptr_t base_va = reinterpret_cast<std::uintptr_t>(base);
    for (std::uintptr_t i = 0; i < num_pages; ++i) {
        const std::uintptr_t pfn = page_array ? page_array[i] : 0;
        if (!MapSingle64KSlotLocked(base_va + i * kPageSize64K, pfn)) {
            return nullptr;
        }
    }
    return base;
}

bool UnifiedMemoryManager::MapPhysicalPagesScatter(void* const* virtual_addresses,
                                                   std::uintptr_t num_pages,
                                                   const std::uintptr_t* page_array) {
    if (!virtual_addresses || num_pages == 0) {
        return false;
    }

    std::unique_lock lock(mutex_);
    for (std::uintptr_t i = 0; i < num_pages; ++i) {
        const std::uintptr_t slot_va = reinterpret_cast<std::uintptr_t>(virtual_addresses[i]);
        const std::uintptr_t pfn = page_array ? page_array[i] : 0;
        if (!MapSingle64KSlotLocked(slot_va, pfn)) {
            return false;
        }
    }
    return true;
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
    for (const auto& [base, rec] : live_allocations_) {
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
    std::shared_lock lock(mutex_);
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

    std::shared_lock lock(mutex_);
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

    std::unique_lock lock(mutex_);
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

void UnifiedMemoryManager::NotifyUmaWrite(const void* va, std::size_t byte_count) noexcept {
    if (!va || byte_count == 0u) {
        return;
    }
    const auto start_va = reinterpret_cast<std::uintptr_t>(va);
    const std::uintptr_t end_va = start_va + byte_count;
    if (end_va <= start_va) {
        return;
    }

    const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    std::unique_lock lock(mutex_);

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

    for (auto& [alloc_base, rec] : live_allocations_) {
        if (alloc_base + rec.size > start_va && alloc_base < end_va) {
            rec.write_epoch = ep;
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

    std::shared_lock lock(mutex_);

    for (const auto& [alloc_base, rec] : live_allocations_) {
        const std::uint64_t a_beg = static_cast<std::uint64_t>(alloc_base);
        const std::uint64_t a_end = a_beg + rec.size;
        if (a_end <= first_page || a_beg >= end_va) {
            continue;
        }
        any_resident = true;
        max_ep = (std::max)(max_ep, rec.write_epoch);
        if (page_resident_bits_out && max_bit_qwords > 0u) {
            const std::uint64_t ov_beg = (std::max)(first_page, a_beg & ~(static_cast<std::uint64_t>(kPageSize64K) - 1ULL));
            const std::uint64_t ov_end = (std::min)(end_va, AlignUp(static_cast<std::size_t>(rec.size), kPageSize64K) + a_beg);
            const std::size_t p_beg = static_cast<std::size_t>((ov_beg - first_page) / kPageSize64K);
            const std::size_t p_end = (std::min)(num_pages, static_cast<std::size_t>((ov_end - first_page + kPageSize64K - 1ULL) / kPageSize64K));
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
