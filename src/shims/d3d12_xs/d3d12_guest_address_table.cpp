#include "shims/d3d12_xs/d3d12_guest_address_table.h"

#include <emmintrin.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <utility>

namespace xsx::d3d {
namespace {
constexpr std::uint32_t kMaxSizeClass = 12; // 4096 intervals: a page of 16-byte buffers
std::uint32_t ClassFor(std::size_t count) noexcept {
    std::uint32_t size_class = 0;
    while (size_class < kMaxSizeClass && (std::size_t{1} << size_class) < count) ++size_class;
    return size_class;
}
std::uint32_t ClassDwords(std::uint32_t size_class) noexcept { return 4u << size_class; }
} // namespace

GuestAddressTable::GuestAddressTable(std::span<std::uint32_t> memory) : memory_(memory), free_blocks_(kMaxSizeClass + 1) {
    if (memory_.size() < kL1Dwords) exhausted_ = true;
}

bool GuestAddressTable::AllocateDwords(std::uint32_t dwords, std::uint32_t& offset) {
    if (memory_.size() < next_free_ || memory_.size() - next_free_ < dwords) return false;
    offset = next_free_;
    next_free_ += dwords;
    return true;
}

void GuestAddressTable::Reclaim() {
    std::erase_if(readers_, [](const Reader& reader) { return reader.done(); });
    std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
    for (const auto& reader : readers_) oldest = (std::min)(oldest, reader.change);
    // A block replaced by change k may still be read by readers added before k.
    std::erase_if(retired_, [&](const Retired& retired) {
        if (retired.change <= oldest) {
            free_blocks_[retired.block.size_class].push_back(retired.block.offset);
            return true;
        }
        return false;
    });
}

bool GuestAddressTable::AllocateBlock(std::uint32_t size_class, Block& out) {
    auto& free = free_blocks_[size_class];
    if (free.empty() && !retired_.empty()) Reclaim();
    if (!free.empty()) {
        out = {free.back(), size_class};
        free.pop_back();
        return true;
    }
    std::uint32_t offset = 0;
    if (!AllocateDwords(ClassDwords(size_class), offset)) return false;
    out = {offset, size_class};
    return true;
}

void GuestAddressTable::AddReader(Completion done) {
    if (!done) return;
    readers_.push_back({change_, std::move(done)});
    // Bounded: completed readers leave with every reclaim, and at least here.
    if (readers_.size() > 256) Reclaim();
}

void GuestAddressTable::WriteEntry(std::uint64_t page, std::uint64_t native, std::uint32_t block, std::uint32_t count) {
    const auto l1 = static_cast<std::uint32_t>(page >> 14);
    auto chunk = chunks_.find(l1);
    if (chunk == chunks_.end()) {
        if (!native && !count) return; // nothing mapped, nothing to clear
        std::uint32_t offset = 0;
        if (!AllocateDwords(kChunkDwords, offset)) {
            exhausted_ = true;
            return;
        }
        chunk = chunks_.emplace(l1, offset).first;
        memory_[l1] = offset; // the chunk is still zero: every page in it reads as unmapped
    }
    const std::uint32_t at = chunk->second + static_cast<std::uint32_t>(page & (kPagesPerChunk - 1)) * kEntryDwords;
    // One 16-byte store: the GPU never sees half of an entry.
    const __m128i entry = _mm_set_epi32(static_cast<int>(count), static_cast<int>(block), static_cast<int>(native >> 32),
                                        static_cast<int>(native & 0xFFFFFFFFu));
    _mm_store_si128(reinterpret_cast<__m128i*>(memory_.data() + at), entry);
}

void GuestAddressTable::RebuildPage(std::uint64_t page) {
    const std::uint64_t base = page * kPageBytes;
    std::vector<const Range*> owners;
    if (const auto it = page_ranges_.find(page); it != page_ranges_.end()) owners = it->second;
    std::sort(owners.begin(), owners.end(), [](const Range* a, const Range* b) {
        if (a->guest != b->guest) return a->guest;
        return a->order < b->order;
    });
    // Visible pieces: each range covers what the ranges before it left free. covered: begin -> end.
    std::vector<Interval> pieces;
    std::map<std::uint32_t, std::uint32_t> covered;
    for (const Range* range : owners) {
        const std::uint32_t begin = static_cast<std::uint32_t>((std::max)(range->begin, base) - base);
        const std::uint32_t end = static_cast<std::uint32_t>((std::min)(range->end, base + kPageBytes) - base);
        const auto add = [&](std::uint32_t from, std::uint32_t to) {
            if (from >= to) return;
            pieces.push_back({from, to, range->native + (base + from - range->begin)});
            covered.emplace(from, to);
        };
        std::uint32_t at = begin;
        auto it = covered.upper_bound(begin);
        if (it != covered.begin() && std::prev(it)->second > begin) --it;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> gaps;
        for (; it != covered.end() && it->first < end && at < end; ++it) {
            if (it->first > at) gaps.emplace_back(at, it->first);
            at = (std::max)(at, it->second);
        }
        if (at < end) gaps.emplace_back(at, end);
        for (const auto& [from, to] : gaps) add(from, to);
    }
    std::sort(pieces.begin(), pieces.end(), [](const Interval& a, const Interval& b) { return a.begin < b.begin; });
    std::vector<Interval> merged;
    for (const auto& piece : pieces) {
        if (!merged.empty() && merged.back().end == piece.begin &&
            merged.back().native + (merged.back().end - merged.back().begin) == piece.native) {
            merged.back().end = piece.end;
        } else {
            merged.push_back(piece);
        }
    }
    Block old{};
    bool had_block = false;
    if (const auto it = page_blocks_.find(page); it != page_blocks_.end()) {
        old = it->second;
        had_block = true;
        page_blocks_.erase(it);
    }
    if (merged.empty()) {
        WriteEntry(page, 0, 0, 0);
    } else if (merged.size() == 1 && merged[0].begin == 0 && merged[0].end == kPageBytes) {
        WriteEntry(page, merged[0].native, 0, 0);
    } else {
        Block block{};
        if (merged.size() > (std::size_t{1} << kMaxSizeClass) || !AllocateBlock(ClassFor(merged.size()), block)) {
            exhausted_ = true;
            WriteEntry(page, 0, 0, 0);
        } else {
            std::uint32_t* out = memory_.data() + block.offset;
            for (std::size_t i = 0; i < merged.size(); ++i) {
                out[i * 4 + 0] = merged[i].begin;
                out[i * 4 + 1] = merged[i].end;
                out[i * 4 + 2] = static_cast<std::uint32_t>(merged[i].native & 0xFFFFFFFFu);
                out[i * 4 + 3] = static_cast<std::uint32_t>(merged[i].native >> 32);
            }
            // The intervals are in place before the entry points at them.
            _mm_sfence();
            WriteEntry(page, 0, block.offset, static_cast<std::uint32_t>(merged.size()));
            page_blocks_[page] = block;
        }
    }
    if (had_block) retired_.push_back({old, ++change_});
}

bool GuestAddressTable::Insert(const void* owner, std::uint64_t guest, std::uint64_t native, std::uint64_t bytes) {
    const std::uint64_t key = guest ? guest : native;
    if (!native || !bytes || key >= kAddressLimit || bytes > kAddressLimit - key) return false;
    auto node = ranges_.emplace(owner, Range{key, key + bytes, native, next_order_++, guest != 0});
    const Range* range = &node->second;
    const std::uint64_t first = range->begin / kPageBytes, last = (range->end - 1) / kPageBytes;
    for (std::uint64_t page = first; page <= last; ++page) {
        page_ranges_[page].push_back(range);
        RebuildPage(page);
    }
    return !exhausted_;
}

void GuestAddressTable::Remove(const void* owner) {
    const auto [first, last] = ranges_.equal_range(owner);
    std::vector<const Range*> gone;
    for (auto it = first; it != last; ++it) gone.push_back(&it->second);
    for (const Range* range : gone) {
        const std::uint64_t first_page = range->begin / kPageBytes, last_page = (range->end - 1) / kPageBytes;
        for (std::uint64_t page = first_page; page <= last_page; ++page) {
            auto it = page_ranges_.find(page);
            if (it == page_ranges_.end()) continue;
            std::erase(it->second, range);
            if (it->second.empty()) page_ranges_.erase(it);
        }
    }
    // The pages are rebuilt without the ranges before their nodes go.
    for (const Range* range : gone) {
        const std::uint64_t first_page = range->begin / kPageBytes, last_page = (range->end - 1) / kPageBytes;
        for (std::uint64_t page = first_page; page <= last_page; ++page) RebuildPage(page);
    }
    ranges_.erase(owner);
}

std::uint64_t GuestAddressTable::Translate(std::uint64_t address) const noexcept {
    if (!address || address >= kAddressLimit) return 0;
    const auto l1 = static_cast<std::uint32_t>(address >> 30);
    const std::uint32_t chunk = memory_[l1];
    if (!chunk) return 0;
    const std::uint32_t* entry = memory_.data() + chunk + ((address >> 16) & (kPagesPerChunk - 1)) * kEntryDwords;
    const std::uint32_t offset = static_cast<std::uint32_t>(address & (kPageBytes - 1));
    const std::uint64_t native = entry[0] | (static_cast<std::uint64_t>(entry[1]) << 32);
    const std::uint32_t count = entry[3];
    if (!count) return native ? native + offset : 0;
    std::uint32_t lo = 0, hi = count;
    while (lo < hi) {
        const std::uint32_t mid = (lo + hi) / 2;
        const std::uint32_t* interval = memory_.data() + entry[2] + mid * 4;
        if (offset < interval[0]) {
            hi = mid;
        } else if (offset >= interval[1]) {
            lo = mid + 1;
        } else {
            return (interval[2] | (static_cast<std::uint64_t>(interval[3]) << 32)) + (offset - interval[0]);
        }
    }
    return 0;
}

} // namespace xsx::d3d
