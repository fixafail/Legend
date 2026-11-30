#pragma once

#include "shims/d3d12_xs/d3d12_guest_read.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>

namespace xsx::d3d {

// Reuse a positive VirtualQuery result only while assembling one upload group.
// ReadProcessMemory still validates every actual transfer.
class ReadableInputRegion {
public:
    std::uint64_t ReadableBytes(std::uint64_t address, std::uint64_t requested) noexcept {
        if (address < 0x10000 || requested > UINT64_MAX - address) return 0;
        const auto end = address + requested;
        auto cursor = address;
        while (cursor < end) {
            if (cursor < begin_ || cursor >= end_) {
                MEMORY_BASIC_INFORMATION info{};
                ++queries_;
                // AUD-29 (A29-07): a slot in the middle of an XMem remap is a placeholder for a moment; the query is
                // repeated under XMem's lock (QueryGuestRegion).
                const bool readable = QueryGuestRegion(reinterpret_cast<const void*>(cursor), &info) &&
                                      info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD) &&
                                      (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                                       PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
                if (!readable) break;
                const auto base = reinterpret_cast<std::uint64_t>(info.BaseAddress);
                if (info.RegionSize > UINT64_MAX - base || base + info.RegionSize <= cursor) break;
                begin_ = base;
                end_ = base + info.RegionSize;
            }
            cursor = (std::min)(end_, end);
        }
        return cursor - address;
    }

    std::uint64_t Queries() const noexcept { return queries_; }

private:
    std::uint64_t begin_{}, end_{}, queries_{};
};

} // namespace xsx::d3d
