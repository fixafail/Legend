#pragma once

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
                if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) ||
                    info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) ||
                    !(info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                      PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) break;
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
