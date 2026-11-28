#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace xsx::mem {

constexpr std::size_t kPageSize2M = 2u * 1024u * 1024u; // MEM_2MB_PAGES

enum class PageSizeKind : std::uint8_t {
    Page4KB = 0,
    Page64KB = 1,
    Page2MB = 2, // XALLOC_PAGESIZE_2MB
    Reserved = 3,
};

union XAllocAttributes {
    std::uint64_t raw = 0;
    struct {
        std::uint64_t object_type : 14;
        std::uint64_t page_size : 2;
        std::uint64_t allocator_id : 8;
        std::uint64_t alignment_log2 : 5;
        std::uint64_t memory_type : 4;
        std::uint64_t reserved : 31;
    } fields;

    [[nodiscard]] PageSizeKind GetPageSizeKind() const noexcept {
        return static_cast<PageSizeKind>(fields.page_size & 0x3u);
    }

    [[nodiscard]] std::size_t GetEffectiveAlignment() const noexcept {
        std::size_t align = 64;
        if (fields.alignment_log2 > 6 && fields.alignment_log2 < 28) {
            align = std::size_t{1} << fields.alignment_log2;
        }
        switch (GetPageSizeKind()) {
            case PageSizeKind::Page64KB:
                if (align < 65536) align = 65536;
                break;
            case PageSizeKind::Page2MB:
                if (align < kPageSize2M) align = kPageSize2M;
                break;
            case PageSizeKind::Page4KB:
            case PageSizeKind::Reserved:
                break;
        }
        return align;
    }
};

struct XMemMemoryBasicInformation {
    MEMORY_BASIC_INFORMATION mbi{};
    std::uint32_t xbox_flags = 0;   // offset +0x30: bits 0x3 checked by XboxBvhBuilder
    std::uint32_t memory_type = 0;  // offset +0x34
    std::uint64_t reserved = 0;     // offset +0x38
};
static_assert(sizeof(XMemMemoryBasicInformation) == 64, "XMemMemoryBasicInformation must be 64 bytes");
static_assert(offsetof(XMemMemoryBasicInformation, xbox_flags) == 0x30, "xbox_flags must sit at +0x30");

struct XMemWorkingSetStatistics {
    std::uint64_t total_budget_bytes = 0;      // +0x00
    std::uint64_t current_used_bytes = 0;      // +0x08
    std::uint64_t available_limit_bytes = 0;   // +0x10
    std::uint64_t reserved_offset_bytes = 0;   // +0x18
    std::uint64_t extra[11]{};                 // +0x20 .. +0x77 (total 120 bytes)
};
static_assert(sizeof(XMemWorkingSetStatistics) == 120, "XMemWorkingSetStatistics must be 120 bytes");

// Snapshot of the mapped guest run and the subrange backed by consecutive
// bytes of one host section. Neither range is an asset length or a lease.
struct XMemMappedRun {
    std::uintptr_t guest_begin, guest_end;
    std::uintptr_t linear_begin, linear_end;
    std::size_t section;
    std::uint64_t section_offset; // file offset corresponding to linear_begin
};

constexpr std::size_t kPageSize64K = 65536;
constexpr std::uint64_t kTitleMemoryBudgetBytes = 14495514624ULL; // 13.5 GiB (Series X retail)
constexpr std::uint64_t kToolsMemoryBudgetBytes = 1073741824ULL;  // 1.0 GiB

// Title GPU addresses fit in 40 bits: the title's own XboxBvhBuilder.dll rejects a destination
// above ("DestAccelerationStructureData can not have more than 40b of address set"). Guest memory
// and every GPU VA handed to the title therefore lie below this limit.
constexpr std::uint64_t kGuestGpuVaLimit = 1ULL << 40;

// VirtualAlloc2 address requirements for a new guest region below kGuestGpuVaLimit.
inline MEM_ADDRESS_REQUIREMENTS GuestAddressRequirements(std::size_t alignment) noexcept {
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(kGuestGpuVaLimit - 1ULL));
    req.Alignment = alignment > kPageSize64K ? alignment : 0u;
    return req;
}

} // namespace xsx::mem
