#pragma once

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

struct GpuVaMapping {
    D3D12_GPU_VIRTUAL_ADDRESS guest, native;
    UINT64 bytes;
    ID3D12Resource* resource;
    D3D12_RESOURCE_DIMENSION dimension;
};

struct GpuVaMatch {
    ID3D12Resource* resource = nullptr;
    UINT64 offset = 0;
    D3D12_GPU_VIRTUAL_ADDRESS translated = 0;
};

// Which base of a registration an address is compared with (PKT-27). Title and native GPU addresses
// are both below 2^40 and overlap as numbers; an address the title passes is a title address and must
// never match a native range only because the numbers coincide.
enum class GpuVaSpace : std::uint8_t {
    Any,    // either base (internal lookups that may hold either kind)
    Title,  // the title's GPU address of the registration
    Native, // the host GPU address of the registration
};

// The caller holds the resource registry lock. A range occupies at most two
// address buckets per address space, even for multi-gigabyte allocations.
class GpuVaIndex {
public:
    void Insert(const void* owner, GpuVaMapping mapping) {
        if (!mapping.bytes || (!mapping.guest && !mapping.native)) return;
        auto& entry = entries_.emplace(owner, Entry{mapping, next_order_++})->second;
        VisitBuckets(entry, [&](auto& level, UINT64 key) { level[key].push_back(&entry); });
    }

    void Remove(const void* owner) {
        const auto [first, last] = entries_.equal_range(owner);
        for (auto it = first; it != last; ++it) {
            const auto& entry = it->second;
            VisitBuckets(entry, [&](auto& level, UINT64 key) {
                const auto bucket = level.find(key);
                if (bucket == level.end()) return;
                std::erase(bucket->second, &entry);
                if (bucket->second.empty()) level.erase(bucket);
            });
        }
        entries_.erase(first, last);
    }

    // Older registrations win on overlaps. A placed view first prefers an
    // exact base of the requested dimension. Textures require an exact base.
    GpuVaMatch Find(UINT64 va, D3D12_RESOURCE_DIMENSION placed = D3D12_RESOURCE_DIMENSION_UNKNOWN,
                    bool require_native_address = false, UINT64* guest_base = nullptr,
                    bool* ambiguous = nullptr) const noexcept {
        return Find(GpuVaSpace::Any, va, placed, require_native_address, guest_base, ambiguous);
    }

    // A title address: only the title base of each registration is compared.
    GpuVaMatch FindTitle(UINT64 va, D3D12_RESOURCE_DIMENSION placed = D3D12_RESOURCE_DIMENSION_UNKNOWN,
                         bool require_native_address = false, UINT64* guest_base = nullptr,
                         bool* ambiguous = nullptr) const noexcept {
        return Find(GpuVaSpace::Title, va, placed, require_native_address, guest_base, ambiguous);
    }

    // A host GPU address: only the native base of each registration is compared.
    GpuVaMatch FindNative(UINT64 va, D3D12_RESOURCE_DIMENSION placed = D3D12_RESOURCE_DIMENSION_UNKNOWN,
                          bool require_native_address = false, UINT64* guest_base = nullptr,
                          bool* ambiguous = nullptr) const noexcept {
        return Find(GpuVaSpace::Native, va, placed, require_native_address, guest_base, ambiguous);
    }

    GpuVaMatch Find(GpuVaSpace space, UINT64 va, D3D12_RESOURCE_DIMENSION placed,
                    bool require_native_address, UINT64* guest_base, bool* ambiguous) const noexcept {
        GpuVaMatch hit{};
        if (guest_base) *guest_base = 0;
        if (ambiguous) *ambiguous = false;
        if (!va) return hit;
        UINT64 best_order = (std::numeric_limits<UINT64>::max)();
        for (std::size_t level = 0; level < buckets_.size(); ++level) {
            if (buckets_[level].empty()) continue;
            const auto bucket = buckets_[level].find(va >> shifts_[level]);
            if (bucket == buckets_[level].end()) continue;
            for (const Entry* entry : bucket->second) {
                const auto& m = entry->mapping;
                if (require_native_address && !m.native) continue;
                if (placed != D3D12_RESOURCE_DIMENSION_UNKNOWN && placed != m.dimension) continue;
                const auto base = space == GpuVaSpace::Title  ? m.guest
                                : space == GpuVaSpace::Native ? m.native
                                : (m.guest && va >= m.guest && va - m.guest < m.bytes ? m.guest : m.native);
                if (!base || va < base || va - base >= m.bytes) continue;
                const UINT64 offset = va - base;
                const bool placed_view = placed != D3D12_RESOURCE_DIMENSION_UNKNOWN;
                if (placed_view && placed != D3D12_RESOURCE_DIMENSION_BUFFER && offset) continue;
                const bool prefer_exact = placed_view && !offset;
                const bool have_exact = placed_view && hit.resource && !hit.offset;
                // Creation of a writable address-based view needs a unique backing.
                // Identical registrations of the same target are harmless. An exact
                // base supersedes every interior match, including earlier conflicts.
                if (ambiguous && hit.resource) {
                    if (prefer_exact && !have_exact) *ambiguous = false;
                    else if (prefer_exact == have_exact && (hit.resource != m.resource || hit.offset != offset))
                        *ambiguous = true;
                }
                if (hit.resource && (prefer_exact != have_exact ? have_exact : entry->order >= best_order)) continue;
                hit = {m.resource, offset, m.native ? m.native + offset : 0};
                best_order = entry->order;
                if (guest_base) *guest_base = m.guest;
            }
        }
        return hit;
    }

private:
    struct Entry { GpuVaMapping mapping; UINT64 order; };
    using BucketMap = std::unordered_map<UINT64, std::vector<const Entry*>>;
    static constexpr std::array<unsigned, 9> shifts_{16, 20, 24, 28, 32, 40, 48, 56, 63};

    template<class F> void VisitBuckets(const Entry& entry, F visit) {
        const auto& m = entry.mapping;
        std::size_t level = 0;
        while (level + 1 < shifts_.size() && (m.bytes - 1) >> shifts_[level]) ++level;
        const auto index = [&](UINT64 base) {
            if (!base) return;
            const auto end = base + (std::min)(m.bytes - 1, (std::numeric_limits<UINT64>::max)() - base);
            const auto first = base >> shifts_[level], last = end >> shifts_[level];
            visit(buckets_[level], first);
            if (last != first) visit(buckets_[level], last);
        };
        index(m.guest);
        if (m.native != m.guest) index(m.native);
    }

    std::unordered_multimap<const void*, Entry> entries_; // Node addresses survive rehashes.
    std::array<BucketMap, shifts_.size()> buckets_;
    UINT64 next_order_ = 0;
};

} // namespace xsx::d3d
