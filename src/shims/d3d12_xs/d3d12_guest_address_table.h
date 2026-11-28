#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

// DEC-200: maps the GPU addresses that titles use to native GPU addresses, for addresses that only the
// GPU reads: the buffer views and root views inside indirect argument records. Guest addresses map to
// the native resource registered for them; native addresses of resources without a guest address
// (titles receive those from GetGPUVirtualAddress) map to themselves.
//
// The table lives in dwords of a buffer that the GPU reads as a raw buffer:
//   [0, 2^18)  L1: one dword per GiB of the 48-bit address space, the dword offset of its L2 chunk or 0.
//   L2 chunk:  16384 entries of 4 dwords, one per 64 KiB page: {native_lo, native_hi, block, count}.
//     count == 0: a nonzero native maps the whole page to native + (address & 0xFFFF); 0 is unmapped.
//     count  > 0: `count` intervals of 4 dwords at dword `block`, sorted and disjoint:
//                 {begin, end, native_lo, native_hi} as page offsets, end exclusive (up to 0x10000).
// Where ranges overlap, guest ranges come before native ones, then the older registration, as in
// GpuVaIndex::Find. A page is rebuilt from the registrations that touch it whenever one changes.
// A replaced interval block is reused only once every reader added before the change has completed.
class GuestAddressTable {
public:
    static constexpr std::uint32_t kL1Dwords = 1u << 18;
    static constexpr std::uint32_t kPagesPerChunk = 16384u;
    static constexpr std::uint32_t kEntryDwords = 4u;
    static constexpr std::uint32_t kChunkDwords = kPagesPerChunk * kEntryDwords;
    static constexpr std::uint64_t kAddressLimit = 1ULL << 48;
    static constexpr std::uint32_t kPageBytes = 0x10000u;
    // True once the GPU work that may read the table has completed.
    using Completion = std::function<bool()>;

    // memory starts zeroed, is 16-byte aligned, and is only written (it may be write-combined).
    explicit GuestAddressTable(std::span<std::uint32_t> memory);
    GuestAddressTable(const GuestAddressTable&) = delete;
    GuestAddressTable& operator=(const GuestAddressTable&) = delete;

    // guest == 0: the native range maps to itself. False when the range cannot be mapped.
    bool Insert(const void* owner, std::uint64_t guest, std::uint64_t native, std::uint64_t bytes);
    void Remove(const void* owner);
    // GPU work that reads the table from now on.
    void AddReader(Completion done);
    // The GPU lookup, for tests that keep the table in ordinary memory: the native address or 0.
    std::uint64_t Translate(std::uint64_t address) const noexcept;
    // A page could not be written for lack of table memory; its addresses read as unmapped.
    bool Exhausted() const noexcept { return exhausted_; }
    std::size_t PendingReaders() const noexcept { return readers_.size(); }
    // Dwords taken from the memory so far; reused blocks take none.
    std::uint32_t AllocatedDwords() const noexcept { return next_free_; }

private:
    struct Range {
        std::uint64_t begin = 0, end = 0, native = 0, order = 0;
        bool guest = false;
    };
    struct Interval {
        std::uint32_t begin = 0, end = 0;
        std::uint64_t native = 0;
    };
    struct Block {
        std::uint32_t offset = 0, size_class = 0;
    };
    struct Retired {
        Block block;
        std::uint64_t change = 0;
    };
    struct Reader {
        std::uint64_t change = 0;
        Completion done;
    };
    void RebuildPage(std::uint64_t page);
    void WriteEntry(std::uint64_t page, std::uint64_t native, std::uint32_t block, std::uint32_t count);
    bool AllocateBlock(std::uint32_t size_class, Block& out);
    bool AllocateDwords(std::uint32_t dwords, std::uint32_t& offset);
    void Reclaim();

    std::span<std::uint32_t> memory_;
    std::uint32_t next_free_ = kL1Dwords;
    bool exhausted_ = false;
    std::uint64_t next_order_ = 0, change_ = 0;
    std::unordered_multimap<const void*, Range> ranges_; // node addresses survive rehashing
    std::unordered_map<std::uint64_t, std::vector<const Range*>> page_ranges_;
    std::unordered_map<std::uint32_t, std::uint32_t> chunks_; // L1 index -> chunk offset (CPU copy)
    std::unordered_map<std::uint64_t, Block> page_blocks_;
    std::vector<std::vector<std::uint32_t>> free_blocks_; // by size class
    std::vector<Retired> retired_;
    std::vector<Reader> readers_;
};

} // namespace xsx::d3d
