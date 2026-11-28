#include "shims/xmem/xmem_manager.h"
#include "common/logger.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>

namespace xsx::mem {

namespace {

constexpr std::size_t kSectionPages = 4096; // 4096 * 64 KiB = 256 MiB per backing section
constexpr std::uint32_t kMax21BitPageId = (1u << 20) - 1u;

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

    const bool page_granular = align >= kPageSize64K || alloc_size >= kPageSize64K;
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
        ptr = _aligned_malloc(alloc_size, align);
        used_virtual = false;
    }

    if (ptr) {
        std::unique_lock lock(mutex_);
        const std::uint64_t ep = global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const std::size_t tracked = used_virtual ? AlignUp(alloc_size, kPageSize64K) : alloc_size;
        TrackAllocationLocked(reinterpret_cast<std::uintptr_t>(ptr), {tracked, used_virtual, ep});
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
    bool aperture_found = false;
    {
        std::unique_lock lock(mutex_);
        const auto it = live_allocations_.find(va);
        if (it != live_allocations_.end()) {
            rec = std::move(it->second);
            total_heap_and_virtual_bytes_ -= rec.size;
            live_allocations_.erase(it);
            found = true;
            global_uma_epoch_.fetch_add(1u, std::memory_order_relaxed);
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
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "UnmapViewOfFile2 failed at 0x%llX err=%lu",
                          static_cast<unsigned long long>(slot_va), GetLastError());
            XSX_LOG_ERROR("xmem.dll", msg);
            return false;
        }
        if (!gpu_backings_.empty()) InvalidateGpuMappingLocked(slot_va);
        const auto aperture = mapped_it->second.aperture;
        mapped_slots_.erase(mapped_it);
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
        if (!UnmapViewOfFile2(GetCurrentProcess(), reinterpret_cast<PVOID>(slot_va), MEM_PRESERVE_PLACEHOLDER)) {
            return false;
        }
        if (!gpu_backings_.empty()) InvalidateGpuMappingLocked(slot_va);
        const auto aperture = mapped_it->second.aperture;
        mapped_slots_.erase(mapped_it);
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
    std::shared_lock lock(mutex_);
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

    std::unique_lock lock(mutex_);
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

    std::shared_lock lock(mutex_);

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
