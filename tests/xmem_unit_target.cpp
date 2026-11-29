#include "shims/xmem/xmem_types.h"
#include "common/sse4a.h"
#include "common/telemetry.h"

#include <windows.h>

#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

class __declspec(dllimport) XboxBvhBuilder {
public:
    void Set64BitMortonCodes(bool enable);
};

extern "C" {
void* WINAPI XMemAlloc(std::size_t size, std::uint64_t attributes);
void WINAPI XMemFree(void* address, std::uint64_t attributes);
void* WINAPI XMemVirtualAlloc(void* address, std::size_t size, std::uint32_t alloc_type, std::uint32_t mem_attrs, std::uint32_t protect);
BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t flags, std::uintptr_t* num_pages_inout, std::uintptr_t* page_array_out);
BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array);
void* WINAPI XMemMapPhysicalPages(void* virtual_address, std::uintptr_t num_pages, const std::uintptr_t* page_array);
BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* virtual_addresses, std::uintptr_t num_pages, const std::uintptr_t* page_array);
BOOL WINAPI XMemWritePhysicalPages(const std::uintptr_t* page_array, std::uint16_t page_offset,
                                  const void* src_data, std::size_t byte_count);
HRESULT WINAPI XMemAcquireGpuBacking(std::uintptr_t guest, std::size_t bytes, void** lease,
                                     void** stable_address, std::size_t* mapped_bytes);
void WINAPI XMemReleaseGpuBacking(void* lease);
BOOL WINAPI XMemGpuBackingsCurrent();
BOOL WINAPI XMemQueryMappedRun(std::uintptr_t address, xsx::mem::XMemMappedRun* run);
BOOL WINAPI XMemVirtualQuery(HANDLE process, const void* address, xsx::mem::XMemMemoryBasicInformation* info_out);
BOOL WINAPI XMemGetWorkingSetStatistics(std::uint32_t pool_flags, xsx::mem::XMemWorkingSetStatistics* stats_out);
BOOL WINAPI XMemTransferMemory(std::uint32_t flags, std::size_t size_bytes);
void WINAPI XMemNotifyUmaWrite(const void* va, std::size_t byte_count);
BOOL WINAPI XMemQueryUmaRangeState(std::uint64_t base, std::uint64_t size, std::uint64_t* bits,
                                  std::size_t count, std::uint64_t* latest);
std::uint64_t WINAPI XMemGetRemapGeneration();
std::size_t WINAPI XMemCopyRemaps(std::uint64_t after, std::uintptr_t* slots, std::size_t capacity, std::uint64_t* newest,
                                  BOOL* lost);
}

namespace {

bool AssertTrue(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

bool TestGpuBackingLeases() {
    constexpr auto page = xsx::mem::kPageSize64K;
    std::uintptr_t count = 5, pfns[5]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &count, pfns) && count == 5, "GPU backing fixture PFNs")) return false;
    // Writes before the very first mapping preserve the actual file positions with both allocator modes.
    for (unsigned i = 0; i < count; ++i) {
        const std::uint32_t word = 0xcaf10000u + i;
        if (!AssertTrue(XMemWritePhysicalPages(pfns + i, 0, &word, sizeof(word)) != FALSE,
                        "Prewrite original physical page")) return false;
    }
    auto* guest = static_cast<std::uint8_t*>(XMemVirtualAlloc(nullptr, 6 * page, 0x20402000u, 0x21u, 0x2004u));
    if (!AssertTrue(guest != nullptr, "GPU backing fixture aperture")) return false;
    void* alias = guest + 4 * page;
    if (!AssertTrue(XMemMapPhysicalPages(guest, 3, pfns) == guest && XMemMapPhysicalPages(alias, 2, pfns + 1) == alias,
                    "Three adjacent guest mappings and separate aliases on their last two pages")) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(guest);
    const auto alias_base = reinterpret_cast<std::uintptr_t>(alias);
    void *first{}, *second{}, *third{}, *first_va{}, *second_va{}, *third_va{};
    std::size_t size{};
    bool ok = AssertTrue(SUCCEEDED(XMemAcquireGpuBacking(base, page + 1, &first, &first_va, &size)) &&
                         first && first_va && size == 2 * page, "Round the imported tail up to the final mapped page");
    const auto overlap = HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
    ok &= AssertTrue(XMemAcquireGpuBacking(base + page, sizeof(UINT), &second, &second_va, &size) == overlap &&
                     XMemAcquireGpuBacking(alias_base, sizeof(UINT), &second, &second_va, &size) == overlap &&
                     !second && !second_va && !size, "Reject physical overlap through either guest VA");
    if (ok) {
        UINT second_page_word{};
        std::memcpy(&second_page_word, static_cast<const std::uint8_t*>(first_va) + page, sizeof(second_page_word));
        ok &= AssertTrue(second_page_word == 0xcaf10001u, "Prewritten second page reached through the larger imported window");
    }
    XMemReleaseGpuBacking(first);
    ok &= AssertTrue(SUCCEEDED(XMemAcquireGpuBacking(base, page, &first, &first_va, &size)) &&
                     SUCCEEDED(XMemAcquireGpuBacking(base + page, sizeof(UINT), &second, &second_va, &size)) &&
                     second && second_va && size == page, "Disjoint adjacent imports can coexist");
    ok &= AssertTrue(SUCCEEDED(XMemAcquireGpuBacking(base + 2 * page, page, &third, &third_va, &size)) &&
                     third && third_va && size == page, "Independent neighboring lease");
    if (!ok) return false;
    const auto old_word = *static_cast<const UINT*>(second_va);
    ok &= AssertTrue(old_word == 0xcaf10001u && *static_cast<const UINT*>(first_va) == 0xcaf10000u,
                     "The original PFN bytes are visible in their stable views");
    void *bad = first, *bad_va = first_va;
    std::size_t bad_size = size;
    ok &= AssertTrue(FAILED(XMemAcquireGpuBacking(base + 1, page, &bad, &bad_va, &bad_size)) &&
                     !bad && !bad_va && !bad_size, "Unaligned placement clears all outputs");
    ok &= AssertTrue(FAILED(XMemAcquireGpuBacking(base, SIZE_MAX, &bad, &bad_va, &bad_size)) &&
                     FAILED(XMemAcquireGpuBacking(base, 4 * page, &bad, &bad_va, &bad_size)), "Reject overflow and missing tail");
    const bool current_before = XMemGpuBackingsCurrent() != FALSE;
    void* middle = guest + page;
    ok &= AssertTrue(current_before && XMemMapPhysicalPagesScatter(&middle, 1, pfns + 1) && XMemGpuBackingsCurrent(),
                     "A redundant mapping keeps all leases current");

    std::barrier start(3);
    BOOL freed = FALSE;
    std::thread release([&] { start.arrive_and_wait(); XMemReleaseGpuBacking(first); });
    std::thread free_page([&] { start.arrive_and_wait(); freed = XMemFreePhysicalPages(1, pfns + 1); });
    start.arrive_and_wait();
    release.join();
    free_page.join();
    ok &= AssertTrue(freed && !XMemGpuBackingsCurrent() && *static_cast<const UINT*>(second_va) == old_word,
                     "Simultaneous guest free and first release leave the surviving lease pinned and invalid");
    ok &= AssertTrue(FAILED(XMemAcquireGpuBacking(base + page, 1, &bad, &bad_va, &bad_size)),
                     "A still-mapped freed PFN cannot be newly leased");
    std::uintptr_t one = 1, other{}, recycled{};
    ok &= AssertTrue(XMemAllocatePhysicalPages(0, &one, &other) && other != pfns[1],
                     "A retained guest-free PFN cannot be recycled");
    XMemReleaseGpuBacking(second);
    ok &= AssertTrue(XMemGpuBackingsCurrent() && XMemAllocatePhysicalPages(0, &one, &recycled) && recycled == pfns[1],
                     "After the final reader, only the independent lease remains and the freed PFN can be reused");

    ok &= AssertTrue(XMemMapPhysicalPagesScatter(&middle, 1, pfns + 3) && XMemGpuBackingsCurrent() &&
                     FAILED(XMemAcquireGpuBacking(base, 3 * page, &bad, &bad_va, &bad_size)),
                     "A fragmented section range is rejected without invalidating an unrelated lease");
    void* last = guest + 2 * page;
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(&last, 1, pfns + 4) && !XMemGpuBackingsCurrent() &&
                     *static_cast<const UINT*>(third_va) == 0xcaf10002u, "A changed PFN invalidates its guest interval");
    ok &= AssertTrue(XMemAcquireGpuBacking(alias_base + page, 1, &bad, &bad_va, &bad_size) == overlap &&
                     !bad && !bad_va && !bad_size, "A held stale native view still excludes a second physical alias");
    XMemReleaseGpuBacking(third);
    ok &= AssertTrue(XMemGpuBackingsCurrent() && SUCCEEDED(XMemAcquireGpuBacking(base, 1, &first, &first_va, &size)),
                     "Acquire fresh lease after releasing a stale generation");
    ok &= AssertTrue(XMemMapPhysicalPages(guest, 1, nullptr) == guest && !XMemGpuBackingsCurrent(),
                     "A guest unmap invalidates the retained view");
    XMemReleaseGpuBacking(first);
    XMemReleaseGpuBacking(nullptr);
    ok &= AssertTrue(XMemGpuBackingsCurrent() && XMemMapPhysicalPages(guest, 3, nullptr) == guest &&
                     XMemMapPhysicalPages(alias, 2, nullptr) == alias && VirtualFree(guest, 0, MEM_RELEASE) &&
                     XMemFreePhysicalPages(5, pfns) &&
                     XMemFreePhysicalPages(1, &other), "Release stable mappings and physical pages");
    return ok;
}

bool TestPlaceholderOwnership() {
    constexpr auto page = xsx::mem::kPageSize64K;
    const auto exact_reservation = [](const void* address, std::size_t bytes) {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(address, &info, sizeof(info)) == sizeof(info) && info.State == MEM_RESERVE &&
               info.AllocationBase == address && info.RegionSize == bytes;
    };
    const auto reserve = [](void* at, std::size_t bytes) {
        return static_cast<std::uint8_t*>(XMemVirtualAlloc(at, bytes, MEM_RESERVE, 0, PAGE_READWRITE));
    };
    std::uintptr_t count = 4, pfns[4]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &count, pfns) != FALSE, "Placeholder fixture physical pages")) return false;

    auto* candidate = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4 * page, MEM_RESERVE, PAGE_NOACCESS));
    if (!AssertTrue(candidate && VirtualFree(candidate, 0, MEM_RELEASE), "Find two neighboring address ranges")) return false;
    auto* left = reserve(candidate, 2 * page);
    auto* right = reserve(candidate + 2 * page, 2 * page);
    if (!AssertTrue(left == candidate && right == left + 2 * page && exact_reservation(left, 2 * page) &&
                    exact_reservation(right, 2 * page), "Two adjacent but independently owned Windows reservations")) return false;
    bool ok = AssertTrue(XMemMapPhysicalPages(left, 2, pfns) == left &&
                         XMemMapPhysicalPages(right, 2, pfns + 2) == right &&
                         XMemMapPhysicalPages(left, 2, nullptr) == left && XMemMapPhysicalPages(right, 2, nullptr) == right &&
                         exact_reservation(left, 2 * page) && exact_reservation(right, 2 * page),
                         "Coalescing preserves both independent aperture bases");
    ok &= AssertTrue(VirtualFree(right, 0, MEM_RELEASE) && VirtualFree(left, 0, MEM_RELEASE),
                     "Each original allocation remains releasable");

    auto* whole = reserve(nullptr, 4 * page);
    if (!AssertTrue(whole != nullptr, "Single split/coalesce control reservation")) return false;
    ok &= AssertTrue(XMemMapPhysicalPages(whole, 4, pfns) == whole && XMemMapPhysicalPages(whole, 4, nullptr) == whole &&
                     exact_reservation(whole, 4 * page) && XMemMapPhysicalPages(whole + page, 1, pfns) == whole + page &&
                     XMemMapPhysicalPages(whole + page, 1, nullptr) == whole + page && exact_reservation(whole, 4 * page) &&
                     VirtualFree(whole, 0, MEM_RELEASE), "Same-aperture siblings coalesce and can be split again");

    auto* mixed = reserve(nullptr, 3 * page);
    if (!AssertTrue(mixed && XMemMapPhysicalPages(mixed, 3, pfns) == mixed &&
                    XMemMapPhysicalPages(mixed + 2 * page, 1, nullptr) == mixed + 2 * page &&
                    XMemMapPhysicalPages(mixed, 1, nullptr) == mixed, "Prepare two free neighbors around a used page")) return false;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(page), nullptr);
    if (!AssertTrue(section != nullptr, "External file mapping for rejected coalesce")) return false;
    auto* external = static_cast<std::uint8_t*>(MapViewOfFile3(section, GetCurrentProcess(), mixed + 2 * page, 0, page,
                                                              MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0));
    CloseHandle(section);
    if (!AssertTrue(external == mixed + 2 * page, "Occupied neighbor backed by a valid Win32 file view")) return false;
    external[0] = 0x65;
    ok &= AssertTrue(!VirtualFree(mixed, 3 * page, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) &&
                     XMemMapPhysicalPages(mixed + page, 1, nullptr) == mixed + page && exact_reservation(mixed, 2 * page) &&
                     external[0] == 0x65, "A rejected merge preserves the occupied neighbor and still merges the free pair");
    ok &= AssertTrue(UnmapViewOfFile2(GetCurrentProcess(), external, MEM_PRESERVE_PLACEHOLDER) &&
                     XMemMapPhysicalPages(external, 1, pfns + 2) == external && XMemMapPhysicalPages(external, 1, nullptr) == external &&
                     exact_reservation(mixed, 3 * page) && VirtualFree(mixed, 0, MEM_RELEASE) &&
                     XMemFreePhysicalPages(4, pfns), "Recovered neighbor rejoins the correct original aperture");
    return ok;
}

// Every new guest region lies below the 40-bit title GPU address limit, including a top-down
// request that Windows would otherwise place near the end of the user address space.
bool TestGuestAddressLimit() {
    constexpr auto page = xsx::mem::kPageSize64K;
    const auto below = [](const void* p, std::size_t bytes) {
        const auto va = reinterpret_cast<std::uintptr_t>(p);
        return p != nullptr && va + bytes <= xsx::mem::kGuestGpuVaLimit;
    };
    xsx::mem::XAllocAttributes attr2m{};
    attr2m.fields.page_size = 2;  // XALLOC_PAGESIZE_2MB
    void* heap64k = XMemAlloc(0x60000, 0xF0814000ULL);
    void* heap2m = XMemAlloc(4096, attr2m.raw);
    void* placeholder = XMemVirtualAlloc(nullptr, 4 * page, MEM_RESERVE, 0, PAGE_READWRITE);
    void* committed = XMemVirtualAlloc(nullptr, 2 * page, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE);
    void* top_down = XMemVirtualAlloc(nullptr, 2 * page, MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, 0, PAGE_READWRITE);
    void* large = XMemVirtualAlloc(nullptr, 0x400000, MEM_RESERVE | MEM_COMMIT | 0x20000000u, 0, PAGE_READWRITE);
    bool ok = AssertTrue(below(heap64k, 0x60000) && below(heap2m, 0x200000) &&
                         (reinterpret_cast<std::uintptr_t>(heap2m) & 0x1FFFFFu) == 0u, "XMemAlloc stays below 2^40");
    ok &= AssertTrue(below(placeholder, 4 * page) && below(committed, 2 * page), "XMemVirtualAlloc stays below 2^40");
    ok &= AssertTrue(below(top_down, 2 * page), "MEM_TOP_DOWN guest memory stays below 2^40");
    ok &= AssertTrue(below(large, 0x400000) && (reinterpret_cast<std::uintptr_t>(large) & 0x1FFFFFu) == 0u,
                     "MEM_2MB_PAGES allocations stay 2-MiB aligned and below 2^40");
    if (committed) static_cast<volatile std::uint8_t*>(committed)[page] = 0x5A;
    if (heap64k) XMemFree(heap64k, 0xF0814000ULL);
    if (heap2m) XMemFree(heap2m, attr2m.raw);
    for (void* p : {placeholder, committed, top_down, large})
        if (p) VirtualFree(p, 0, MEM_RELEASE);
    return ok;
}

// PKT-29 (C-01): small XMemAlloc blocks are guest memory below 2^40 with their alignment, distinct and writable; a freed
// block is reused; a second free of a block is refused without releasing the page of its neighbours.
bool TestSmallAllocBelowLimit() {
    const auto attributes = [](unsigned alignment_log2) {
        xsx::mem::XAllocAttributes attr{};
        attr.fields.alignment_log2 = alignment_log2;
        return attr.raw;
    };
    struct Case {
        std::size_t bytes;
        unsigned alignment_log2; // 0 selects the 64-byte default
    };
    const Case cases[] = {{1, 0}, {24, 0}, {100, 8}, {3000, 0}, {3000, 12}, {40000, 0}, {65535, 0}};
    std::vector<std::pair<void*, std::uint64_t>> blocks;
    bool ok = true;
    for (const auto& c : cases) {
        for (int copy = 0; copy < 3; ++copy) {
            const auto attr = attributes(c.alignment_log2);
            void* p = XMemAlloc(c.bytes, attr);
            const auto va = reinterpret_cast<std::uintptr_t>(p);
            const std::size_t align = c.alignment_log2 > 6 ? (std::size_t{1} << c.alignment_log2) : 64u;
            ok &= AssertTrue(p && va + c.bytes <= xsx::mem::kGuestGpuVaLimit && (va & (align - 1u)) == 0,
                             "PKT-29 C-01: small XMemAlloc below 2^40 with its alignment");
            if (!p) continue;
            std::memset(p, 0x40 + copy, c.bytes);
            blocks.emplace_back(p, attr);
        }
    }
    // Blocks do not overlap: every block still holds its own fill.
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const auto* bytes = static_cast<const std::uint8_t*>(blocks[i].first);
        ok &= AssertTrue(bytes[0] == static_cast<std::uint8_t>(0x40 + i % 3), "PKT-29 C-01: small blocks overlap");
    }
    // A freed block is handed out again for the same class.
    void* reuse = XMemAlloc(24, attributes(0));
    XMemFree(reuse, 0);
    void* again = XMemAlloc(24, attributes(0));
    ok &= AssertTrue(reuse && again == reuse, "PKT-29 C-01: a freed small block was not reused");
    // A second free is refused; the neighbour in the same page stays usable.
    void* neighbour = XMemAlloc(24, attributes(0));
    XMemFree(again, 0);
    XMemFree(again, 0);
    ok &= AssertTrue(neighbour != nullptr, "PKT-29 C-01: neighbour block");
    if (neighbour) {
        static_cast<volatile std::uint8_t*>(neighbour)[0] = 0x77;
        ok &= AssertTrue(static_cast<volatile std::uint8_t*>(neighbour)[0] == 0x77,
                         "PKT-29 C-01: a second free released the page of a live block");
        XMemFree(neighbour, 0);
    }
    for (const auto& [p, attr] : blocks) XMemFree(p, attr);
    return ok;
}

// PKT-29 (C-02): XMemFreePhysicalPages checks the whole list first and frees nothing for a bad entry or a page named
// twice; a page that is still mapped is unmapped (AWE rule) instead of leaving a slot that aliases its next owner.
bool TestFreePhysicalPagesAtomic() {
    constexpr auto page = xsx::mem::kPageSize64K;
    std::uintptr_t n = 3, pfns[3]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &n, pfns) && n == 3, "PKT-29 C-02: pages")) return false;
    auto* slot = static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 1, pfns));
    if (!AssertTrue(slot != nullptr, "PKT-29 C-02: map page 0")) return false;
    slot[0] = 0x31;
    const std::uintptr_t bad_list[3] = {pfns[0], pfns[1], 0x7FFFF0u};
    const std::uintptr_t twice[2] = {pfns[1], pfns[1]};
    bool ok = AssertTrue(!XMemFreePhysicalPages(3, bad_list) && !XMemFreePhysicalPages(2, twice),
                         "PKT-29 C-02: a bad entry or a page named twice must fail");
    // Nothing was freed: page 0 is still mapped with its bytes, page 1 can still be mapped.
    void* probe = XMemMapPhysicalPages(nullptr, 1, pfns + 1);
    ok &= AssertTrue(slot[0] == 0x31 && probe != nullptr, "PKT-29 C-02: a refused free changed a page");
    if (probe) XMemMapPhysicalPages(probe, 1, nullptr);
    // Freeing the mapped page 0 unmaps its slot.
    ok &= AssertTrue(XMemFreePhysicalPages(1, pfns) != FALSE, "PKT-29 C-02: free a mapped page");
    xsx::mem::XMemMappedRun run{};
    MEMORY_BASIC_INFORMATION info{};
    ok &= AssertTrue(!XMemQueryMappedRun(reinterpret_cast<std::uintptr_t>(slot), &run) &&
                         VirtualQuery(slot, &info, sizeof(info)) && info.State != MEM_COMMIT,
                     "PKT-29 C-02: a freed page stayed mapped at its slot");
    // Negative control: the remaining pages free normally.
    ok &= AssertTrue(XMemFreePhysicalPages(2, pfns + 1) != FALSE, "PKT-29 C-02: free the remaining pages");
    (void)page;
    return ok;
}

// PKT-29 (M-01, batch checks): XMem logs live remaps (a mapped slot gets another page or none), not first mappings or
// redundant ones; a mapping batch with an invalid entry changes no slot.
bool TestRemapLogAndBatches() {
    constexpr auto page = xsx::mem::kPageSize64K;
    std::uintptr_t n = 3, pfns[3]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &n, pfns) && n == 3, "PKT-29 remap log: pages")) return false;
    auto* base = static_cast<std::uint8_t*>(XMemVirtualAlloc(nullptr, 2 * page, 0x20402000u, 0x21u, 0x2004u));
    if (!AssertTrue(base != nullptr, "PKT-29 remap log: aperture")) return false;
    void* slot0 = base;
    void* slot1 = base + page;
    const auto g0 = XMemGetRemapGeneration();
    bool ok = AssertTrue(XMemMapPhysicalPagesScatter(&slot0, 1, pfns) && XMemGetRemapGeneration() == g0,
                         "PKT-29 remap log: a first mapping is no remap");
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(&slot0, 1, pfns) && XMemGetRemapGeneration() == g0,
                     "PKT-29 remap log: a redundant mapping is no remap");
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(&slot0, 1, pfns + 1) && XMemGetRemapGeneration() == g0 + 1,
                     "PKT-29 remap log: another page is a remap");
    std::uintptr_t slots[4]{};
    std::uint64_t newest = 0;
    BOOL lost = TRUE;
    ok &= AssertTrue(XMemCopyRemaps(g0, slots, 4, &newest, &lost) == 1 && !lost && newest == g0 + 1 &&
                         slots[0] == reinterpret_cast<std::uintptr_t>(slot0),
                     "PKT-29 remap log: the remapped slot is reported");
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(&slot0, 1, nullptr) && XMemGetRemapGeneration() == g0 + 2,
                     "PKT-29 remap log: an unmap is a remap");
    ok &= AssertTrue(XMemCopyRemaps(g0 + 2, slots, 4, &newest, &lost) == 0 && !lost, "PKT-29 remap log: nothing after the newest");
    // A batch whose second entry names a page that is not allocated changes neither slot.
    void* both[2] = {slot0, slot1};
    const std::uintptr_t mixed[2] = {pfns[2], 0x7FFFF0u};
    xsx::mem::XMemMappedRun run{};
    ok &= AssertTrue(!XMemMapPhysicalPagesScatter(both, 2, mixed) &&
                         !XMemQueryMappedRun(reinterpret_cast<std::uintptr_t>(slot0), &run),
                     "PKT-29 batch: a refused batch mapped its first slot");
    ok &= AssertTrue(XMemMapPhysicalPages(base + 1, 1, pfns) == nullptr, "PKT-29 batch: an unaligned slot must fail");
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(both, 2, nullptr) && VirtualFree(base, 0, MEM_RELEASE) &&
                         XMemFreePhysicalPages(n, pfns), "PKT-29 remap log: cleanup");
    return ok;
}

// AUD-29 (A29-07): readers that do not fault but ask the kernel (ReadProcessMemory, as the D3D12 shim reads title
// bytes) fail in the moment a remap holds the slot as a placeholder. A failed read that asks XMem for the slot waits for
// the remap and reads one of the two pages; no read fails. Without the wait (negative control) some reads fail.
bool TestRemapRaceKernelReads() {
    std::uintptr_t n = 2, pfns[2]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &n, pfns) && n == 2, "AUD-29 A29-07: pages")) return false;
    const std::uint32_t words[2] = {0xC0DE0001u, 0xC0DE0002u};
    bool ok = AssertTrue(XMemWritePhysicalPages(pfns, 0, words, 4) && XMemWritePhysicalPages(pfns + 1, 0, words + 1, 4),
                         "AUD-29 A29-07: page markers");
    void* slot = XMemMapPhysicalPages(nullptr, 1, pfns);
    if (!AssertTrue(slot != nullptr, "AUD-29 A29-07: map")) return false;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0}, failed{0}, wrong{0}, unguarded_failed{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            std::uint32_t value = 0;
            SIZE_T got = 0;
            bool done = ReadProcessMemory(GetCurrentProcess(), slot, &value, 4, &got) && got == 4;
            if (!done) {
                unguarded_failed.fetch_add(1u, std::memory_order_relaxed);
                xsx::mem::XMemMappedRun run{};
                done = XMemQueryMappedRun(reinterpret_cast<std::uintptr_t>(slot), &run) &&
                       ReadProcessMemory(GetCurrentProcess(), slot, &value, 4, &got) && got == 4;
            }
            if (!done) failed.fetch_add(1u, std::memory_order_relaxed);
            else if (value != words[0] && value != words[1]) wrong.fetch_add(1u, std::memory_order_relaxed);
            reads.fetch_add(1u, std::memory_order_relaxed);
        }
    });
    const auto started = GetTickCount64();
    while (reads.load() == 0u && GetTickCount64() - started < 30000u) SwitchToThread();
    for (int i = 0; ok && i < 4000; ++i) ok &= XMemMapPhysicalPagesScatter(&slot, 1, pfns + ((i + 1) & 1)) != FALSE;
    stop.store(true);
    reader.join();
    ok &= AssertTrue(reads.load() > 0u && failed.load() == 0u && wrong.load() == 0u,
                     "AUD-29 A29-07: a kernel read during a remap failed or saw neither page after waiting");
    std::printf("[INFO] AUD-29 A29-07: %llu kernel reads, %llu hit the remap window and waited\n",
                static_cast<unsigned long long>(reads.load()), static_cast<unsigned long long>(unguarded_failed.load()));
    XMemMapPhysicalPages(slot, 1, nullptr);
    XMemFree(slot, 0);
    ok &= AssertTrue(XMemFreePhysicalPages(n, pfns) != FALSE, "AUD-29 A29-07: cleanup");
    return ok;
}

// PKT-29 (C-03): a CPU read of a slot while another thread remaps it between two pages faulted in the moment the slot
// was a placeholder. The fault handler now waits for the remap and retries the read; every read sees one of the pages.
bool TestRemapRaceRetry() {
    std::uintptr_t n = 2, pfns[2]{};
    if (!AssertTrue(XMemAllocatePhysicalPages(0, &n, pfns) && n == 2, "PKT-29 C-03: pages")) return false;
    const std::uint32_t words[2] = {0xA11CE001u, 0xB0B0B002u};
    bool ok = AssertTrue(XMemWritePhysicalPages(pfns, 0, words, 4) && XMemWritePhysicalPages(pfns + 1, 0, words + 1, 4),
                         "PKT-29 C-03: page markers");
    void* slot = XMemMapPhysicalPages(nullptr, 1, pfns);
    if (!AssertTrue(slot != nullptr, "PKT-29 C-03: map")) return false;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0}, wrong{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const auto value = *static_cast<volatile const std::uint32_t*>(slot);
            if (value != words[0] && value != words[1]) wrong.fetch_add(1u, std::memory_order_relaxed);
            reads.fetch_add(1u, std::memory_order_relaxed);
        }
    });
    // The remaps start once the reader runs; under a debugger (--run-controlled) a new thread starts late, and the
    // remaps alone could finish before its first read. They go on until the reader has read during them.
    const auto started = GetTickCount64();
    while (reads.load() == 0u && GetTickCount64() - started < 30000u) SwitchToThread();
    const auto reads_before = reads.load();
    ok &= AssertTrue(reads_before > 0u, "PKT-29 C-03: the reader thread did not start within 30 s");
    std::uint64_t remaps = 0;
    for (int i = 0; ok && (i < 4000 || (reads.load() - reads_before < 1000u && GetTickCount64() - started < 60000u));
         ++i, ++remaps)
        ok &= XMemMapPhysicalPagesScatter(&slot, 1, pfns + ((i + 1) & 1)) != FALSE;
    stop.store(true);
    reader.join();
    ok &= AssertTrue(reads.load() - reads_before >= 1000u, "PKT-29 C-03: fewer than 1000 reads ran during the remaps");
    ok &= AssertTrue(wrong.load() == 0, "PKT-29 C-03: a read during a remap saw neither page");
    std::printf("[INFO] PKT-29 C-03: %llu remaps\n", static_cast<unsigned long long>(remaps));
    std::printf("[INFO] PKT-29 C-03: %llu reads, %llu retried after a remap race\n",
                static_cast<unsigned long long>(reads.load()),
                static_cast<unsigned long long>(xsx::GlobalTelemetry().xmem_remap_retries.load()));
    XMemMapPhysicalPages(slot, 1, nullptr);
    XMemFree(slot, 0);
    ok &= AssertTrue(XMemFreePhysicalPages(n, pfns) != FALSE, "PKT-29 C-03: cleanup");
    return ok;
}

struct CapturedFault {
    DWORD code = 0;
    ULONG_PTR kind = 0, address = 0;
    void* at = nullptr;
};

int CaptureFault(const EXCEPTION_POINTERS* ep, CapturedFault* out) {
    out->code = ep->ExceptionRecord->ExceptionCode;
    out->at = ep->ExceptionRecord->ExceptionAddress;
    if (ep->ExceptionRecord->NumberParameters >= 2) {
        out->kind = ep->ExceptionRecord->ExceptionInformation[0];
        out->address = ep->ExceptionRecord->ExceptionInformation[1];
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

bool CallLineZero(void (*fn)(void*), void* target, CapturedFault* fault) {
    __try {
        fn(target);
        return true;
    } __except (CaptureFault(GetExceptionInformation(), fault)) {
        return false;
    }
}

// PKT-29 (C-09): CLZERO on a line that is not writable raises a write access violation at the CLZERO instruction, as
// the hardware does (before, the emulation faulted inside its own handler). The success path is test 11 of main.
bool TestClzeroFault() {
    void* code = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    void* guard = VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_NOACCESS);
    if (!AssertTrue(code && guard, "PKT-29 C-09: code and target pages")) return false;
    // mov rax, rcx; clzero; ret
    static constexpr unsigned char kStub[] = {0x48u, 0x89u, 0xC8u, 0x0Fu, 0x01u, 0xFCu, 0xC3u};
    std::memcpy(code, kStub, sizeof(kStub));
    FlushInstructionCache(GetCurrentProcess(), code, sizeof(kStub));
    void (*fn)(void*) = nullptr;
    std::memcpy(&fn, &code, sizeof(fn));
    CapturedFault fault{};
    auto* target = static_cast<std::uint8_t*>(guard) + 0x1234;
    const bool returned = CallLineZero(fn, target, &fault);
    const auto line = reinterpret_cast<ULONG_PTR>(target) & ~ULONG_PTR{63};
    const bool ok = AssertTrue(!returned && fault.code == EXCEPTION_ACCESS_VIOLATION && fault.kind == 1u &&
                                   fault.address >= line && fault.address < line + 64u &&
                                   fault.at == static_cast<std::uint8_t*>(code) + 3,
                               "PKT-29 C-09: CLZERO on a reserved line must raise a write fault at the instruction");
    VirtualFree(code, 0, MEM_RELEASE);
    VirtualFree(guard, 0, MEM_RELEASE);
    return ok;
}

// PKT-29 (C-01): guest memory the title places at an address above the 40-bit GPU limit is counted and reported.
// Negative control: an address below the limit is not.
bool TestAboveGpuLimitReport() {
    constexpr auto page = xsx::mem::kPageSize64K;
    auto& counter = xsx::GlobalTelemetry().xmem_above_gpu_limit;
    const auto before = counter.load();
    void* low = XMemVirtualAlloc(nullptr, page, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE);
    bool ok = AssertTrue(low && counter.load() == before, "PKT-29 C-01: memory below the limit was reported");
    // A free address above 2^40: probe a few candidates.
    void* high = nullptr;
    for (std::uintptr_t at = xsx::mem::kGuestGpuVaLimit + 0x100000000ULL; !high && at < xsx::mem::kGuestGpuVaLimit * 4;
         at += 0x1000000000ULL) {
        high = XMemVirtualAlloc(reinterpret_cast<void*>(at), page, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE);
    }
    ok &= AssertTrue(high && counter.load() == before + 1, "PKT-29 C-01: memory above the 40-bit limit was not reported");
    if (low) VirtualFree(low, 0, MEM_RELEASE);
    if (high) VirtualFree(high, 0, MEM_RELEASE);
    return ok;
}

} // namespace

int main() {
    bool ok = TestGpuBackingLeases();
    ok &= TestPlaceholderOwnership();
    ok &= TestGuestAddressLimit();
    ok &= TestSmallAllocBelowLimit();
    ok &= TestFreePhysicalPagesAtomic();
    ok &= TestRemapLogAndBatches();
    ok &= TestRemapRaceRetry();
    ok &= TestRemapRaceKernelReads();
    ok &= TestClzeroFault();
    ok &= TestAboveGpuLimitReport();

    // Independent sources, extended registers, short input and both descriptor encodings.
    M128A xmm[16]{};
    xsx::cpu::Sse4aBitField field{};
    constexpr unsigned char insert[] = {0xF2,0x45,0x0F,0x78,0xC1,0x10,0x10};
    xmm[8].Low = UINT64_MAX;
    xmm[9].Low = 0x12345678;
    ok &= AssertTrue(xsx::cpu::DecodeSse4a(insert, sizeof(insert), field) && field.bytes == 7, "REX INSERTQ decode");
    xsx::cpu::ExecuteSse4a(field, xmm);
    ok &= AssertTrue(xmm[8].Low == 0xFFFFFFFF5678FFFFULL, "INSERTQ bit placement");
    constexpr unsigned char extract[] = {0x66,0x41,0x0F,0x78,0xC0,0x10,0x10};
    ok &= AssertTrue(xsx::cpu::DecodeSse4a(extract, sizeof(extract), field), "Immediate EXTRQ decode");
    xsx::cpu::ExecuteSse4a(field, xmm);
    ok &= AssertTrue(xmm[8].Low == 0x5678, "EXTRQ immediate register selection");
    constexpr unsigned char insert_reg[] = {0xF2,0x0F,0x79,0xC1};
    constexpr unsigned char extract_reg[] = {0x66,0x0F,0x79,0xC1};
    xmm[1].High = 0x0C10; xmm[1].Low = 0xABCD;
    ok &= AssertTrue(xsx::cpu::DecodeSse4a(insert_reg, sizeof(insert_reg), field), "Register INSERTQ decode");
    xsx::cpu::ExecuteSse4a(field, xmm);
    xmm[1].Low = 0x0C10;
    ok &= AssertTrue(xmm[0].Low == 0xABCD000 && xsx::cpu::DecodeSse4a(extract_reg, sizeof(extract_reg), field), "INSERTQ register descriptor");
    xsx::cpu::ExecuteSse4a(field, xmm);
    ok &= AssertTrue(xmm[0].Low == 0xABCD && !xsx::cpu::DecodeSse4a(insert, sizeof(insert)-1, field), "EXTRQ register descriptor and truncation");

    // 1. XMemAlloc alignment tests (64 KiB attribute 0xF0814000 observed in GTA6 + 4 MiB page attribute)
    void* p64k = XMemAlloc(0x60000, 0xF0814000ULL);
    ok &= AssertTrue(p64k != nullptr, "XMemAlloc(0x60000, 0xF0814000) returned null");
    ok &= AssertTrue((reinterpret_cast<std::uintptr_t>(p64k) & 0xFFFFu) == 0,
                     "XMemAlloc(0xF0814000) must be 64-KiB aligned");
    if (p64k) {
        std::memset(p64k, 0x5A, 0x60000);
        auto* bytes = static_cast<std::uint8_t*>(p64k);
        const auto epoch = [&](unsigned page, unsigned count = 1u) {
            std::uint64_t latest = 0;
            XMemQueryUmaRangeState(reinterpret_cast<std::uint64_t>(bytes) + page * 4096, count * 4096,
                                   nullptr, 0, &latest);
            return latest;
        };
        const auto initial = epoch(0);
        XMemNotifyUmaWrite(bytes + 4095, 3);
        const auto boundary = epoch(0);
        XMemNotifyUmaWrite(bytes + 2 * 4096, 3 * 4096);
        const auto middle = epoch(3);
        XMemNotifyUmaWrite(bytes + 3 * 4096, 1);
        ok &= AssertTrue(initial && initial < boundary && boundary < middle && epoch(3) > middle &&
            epoch(1) == boundary && epoch(2) == middle && epoch(4) == middle && epoch(5) == initial &&
            epoch(1, 5) == epoch(3), "Streaming writes must invalidate only the overlapping page ranges");
        XMemNotifyUmaWrite(bytes, 0x60000);
        ok &= AssertTrue(epoch(0) > middle && epoch(95) == epoch(3), "Whole-allocation write supersedes partial writes");
        XMemFree(p64k, 0xF0814000ULL);
    }

    xsx::mem::XAllocAttributes attr2m{};
    attr2m.fields.page_size = 2; // XALLOC_PAGESIZE_2MB
    ok &= AssertTrue(attr2m.GetEffectiveAlignment() == 2u * 1024u * 1024u,
                     "XALLOC_PAGESIZE_2MB must select 2 MiB pages, not 4 MiB");
    void* p2m = XMemAlloc(4096, attr2m.raw);
    ok &= AssertTrue(p2m != nullptr, "XMemAlloc(2 MiB page_size) returned null");
    ok &= AssertTrue((reinterpret_cast<std::uintptr_t>(p2m) & 0x1FFFFFu) == 0,
                     "XMemAlloc(2 MiB page_size) must be 2-MiB aligned");
    if (p2m) {
        XMemFree(p2m, attr2m.raw);
    }

    // 2. Reserve 4 MiB (64 * 64 KiB) placeholder aperture matching GTA6 flags (0x20402000, 0x21, 0x2004)
    constexpr std::size_t kAperturePages = 64;
    constexpr std::size_t kApertureBytes = kAperturePages * xsx::mem::kPageSize64K;
    void* aperture = XMemVirtualAlloc(nullptr, kApertureBytes, 0x20402000u, 0x21u, 0x2004u);
    ok &= AssertTrue(aperture != nullptr, "XMemVirtualAlloc placeholder aperture failed");
    ok &= AssertTrue((reinterpret_cast<std::uintptr_t>(aperture) & 0xFFFFu) == 0,
                     "Aperture must be 64-KiB aligned");
    if (!aperture) return 1;

    auto* base_bytes = static_cast<std::uint8_t*>(aperture);

    // 3. Allocate 8 physical 64-KiB pages and verify 21-bit RAGE9 pack/unpack encoding
    std::uintptr_t pfn_count = 8;
    std::vector<std::uintptr_t> pfns(pfn_count, 0);
    ok &= AssertTrue(XMemAllocatePhysicalPages(0x380u, &pfn_count, pfns.data()) == TRUE,
                     "XMemAllocatePhysicalPages failed");
    ok &= AssertTrue(pfn_count == 8, "Expected 8 allocated pages");

    std::vector<std::uint64_t> packed_words(3, 0); // 3 x 21-bit IDs per 64-bit word
    for (std::size_t i = 0; i < 8; ++i) {
        ok &= AssertTrue((pfns[i] & 0xFu) == 0, "PFN low 4 bits must be 0 (64-KiB page encoded as 4-KiB PFN)");
        const std::uint64_t page_id = pfns[i] >> 4;
        ok &= AssertTrue(page_id >= 1 && page_id <= ((1ULL << 20) - 1), "Page ID must fit in 20/21 bits");
        const std::size_t widx = i / 3;
        const std::size_t shift = (i % 3) * 21;
        packed_words[widx] |= (page_id << shift);
    }
    for (std::size_t i = 0; i < 8; ++i) {
        const std::size_t widx = i / 3;
        const std::size_t shift = (i % 3) * 21;
        const std::uint64_t unpacked_pfn = ((packed_words[widx] >> shift) << 4) & 0x1FFFFF0ULL;
        ok &= AssertTrue(unpacked_pfn == pfns[i], "RAGE9 21-bit PFN pack/unpack mismatch");
    }

    // 4. Contiguous mapping of first 4 slots [0..3]
    void* mapped_ptr = XMemMapPhysicalPages(base_bytes, 4, pfns.data());
    ok &= AssertTrue(mapped_ptr == base_bytes, "XMemMapPhysicalPages(0..3) failed");
    for (std::size_t i = 0; i < 4; ++i) {
        auto* slot = reinterpret_cast<std::uint64_t*>(base_bytes + i * xsx::mem::kPageSize64K);
        *slot = 0xCAFEBABE00000000ULL + i;
    }

    // 5. Interior split + Zero-Copy Aliasing via XMemMapPhysicalPagesScatter
    xsx::mem::XMemMappedRun run{};
    const auto mapped_base = reinterpret_cast<std::uintptr_t>(base_bytes);
    constexpr auto slot_size = xsx::mem::kPageSize64K;
    const auto inside = mapped_base + slot_size + 17;
    ok &= AssertTrue(XMemQueryMappedRun(inside, &run) && run.guest_begin == mapped_base &&
                     run.guest_end == mapped_base + 4 * slot_size &&
                     run.linear_begin <= inside && run.linear_end > inside &&
                     run.linear_begin >= run.guest_begin && run.linear_end <= run.guest_end,
                     "Mapped-run query must stay inside the four mapped slots");
    ok &= AssertTrue(!XMemQueryMappedRun(mapped_base + 4 * slot_size, &run) && !run.guest_end,
                     "An unmapped neighbor must not inherit the previous run");
    void* scatter_addrs[2] = {
        base_bytes + 10 * xsx::mem::kPageSize64K,
        base_bytes + 20 * xsx::mem::kPageSize64K
    };
    std::uintptr_t scatter_pfns[2] = {
        pfns[4],
        pfns[0] // Alias physical page 0 at slot #20!
    };
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(scatter_addrs, 2, scatter_pfns) == TRUE,
                     "XMemMapPhysicalPagesScatter interior split + alias failed");

    auto* slot20 = reinterpret_cast<volatile std::uint64_t*>(scatter_addrs[1]);
    ok &= AssertTrue(*slot20 == 0xCAFEBABE00000000ULL,
                     "Alias slot #20 did not reflect page #0 contents");
    *slot20 = 0xDEADBEEF12345678ULL;
    ok &= AssertTrue(*reinterpret_cast<volatile std::uint64_t*>(base_bytes) == 0xDEADBEEF12345678ULL,
                     "Write via alias slot #20 not visible at slot #0 (not zero-copy)");

    // 6. XMemVirtualQuery check matching XboxBvhBuilder.dll validation (+0x20 MEM_COMMIT, +0x30 & 0x3)
    xsx::mem::XMemMemoryBasicInformation qinfo{};
    ok &= AssertTrue(XMemVirtualQuery(GetCurrentProcess(), scatter_addrs[0], &qinfo) == TRUE,
                     "XMemVirtualQuery failed");
    ok &= AssertTrue(qinfo.mbi.State == MEM_COMMIT, "XMemVirtualQuery mbi.State != MEM_COMMIT");
    ok &= AssertTrue((qinfo.mbi.Protect & 0x6u) != 0, "XMemVirtualQuery mbi.Protect not R/W");
    ok &= AssertTrue((qinfo.xbox_flags & 0x3u) == 0x3u, "XMemVirtualQuery +0x30 xbox_flags missing 0x3");

    // 7. Scatter unmap slot #10 and re-map with pfns[5]
    void* unmap_slot[1] = {scatter_addrs[0]};
    std::uintptr_t zero_pfn[1] = {0};
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(unmap_slot, 1, zero_pfn) == TRUE,
                     "XMemMapPhysicalPagesScatter unmap failed");
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(unmap_slot, 1, &pfns[5]) == TRUE,
                     "XMemMapPhysicalPagesScatter remap after unmap failed");

    // Unmap all mapped slots so VirtualFree can cleanly release the whole aperture
    void* all_mapped[6] = {
        base_bytes + 0 * xsx::mem::kPageSize64K,
        base_bytes + 1 * xsx::mem::kPageSize64K,
        base_bytes + 2 * xsx::mem::kPageSize64K,
        base_bytes + 3 * xsx::mem::kPageSize64K,
        scatter_addrs[0],
        scatter_addrs[1]
    };
    ok &= AssertTrue(XMemMapPhysicalPagesScatter(all_mapped, 6, nullptr) == TRUE,
                     "Scatter nullptr unmap failed");
    ok &= AssertTrue(VirtualFree(aperture, 0, MEM_RELEASE) == TRUE,
                     "VirtualFree(aperture, 0, MEM_RELEASE) failed after coalescing placeholders");
    xsx::mem::XMemMemoryBasicInformation qfree{};
    ok &= AssertTrue(XMemVirtualQuery(GetCurrentProcess(), aperture, &qfree) == TRUE &&
                     qfree.mbi.State == MEM_FREE && qfree.xbox_flags == 0,
                     "XMemVirtualQuery after VirtualFree must report MEM_FREE and xbox_flags=0");
    ok &= AssertTrue(XMemFreePhysicalPages(pfn_count, pfns.data()) == TRUE,
                     "XMemFreePhysicalPages failed");

    // 9. Call XboxBvhBuilder::Set64BitMortonCodes to force real IAT import of XboxBvhBuilder.dll
    alignas(8) unsigned char bvh_dummy[16]{};
    reinterpret_cast<XboxBvhBuilder*>(bvh_dummy)->Set64BitMortonCodes(true);

    // 8. WorkingSetStatistics & XMemTransferMemory checks
    xsx::mem::XMemWorkingSetStatistics stats{};
    ok &= AssertTrue(XMemGetWorkingSetStatistics(0x20000001u, &stats) == TRUE,
                     "XMemGetWorkingSetStatistics failed");
    ok &= AssertTrue((stats.total_budget_bytes - stats.current_used_bytes) > 0x6400001ULL,
                     "WorkingSet available headroom check failed");
    ok &= AssertTrue(XMemTransferMemory(1u, 0x1000000u) == TRUE,
                     "XMemTransferMemory failed");

    // 10. PKT-10 regression: RAGE 5-step placeholder split + sub-aperture 0x20406000 re-typing
    {
        void* big_ap = XMemVirtualAlloc(nullptr, 4 * xsx::mem::kPageSize64K, 0x42000u, 7u, PAGE_NOACCESS);
        ok &= AssertTrue(big_ap != nullptr, "RAGE 0x42000 master placeholder reserve failed");
        auto* ap_b = static_cast<unsigned char*>(big_ap);
        ok &= AssertTrue(VirtualFree(ap_b, 2 * xsx::mem::kPageSize64K, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == TRUE,
                         "Win32 VirtualFree sub-placeholder split (0x8002) failed");
        void* slice0 = XMemVirtualAlloc(ap_b, 2 * xsx::mem::kPageSize64K, 0x20406000u, 0x27u, 0x1004u);
        void* slice1 = XMemVirtualAlloc(ap_b + 2 * xsx::mem::kPageSize64K, 2 * xsx::mem::kPageSize64K, 0x20406000u, 0x27u, 0x2004u);
        ok &= AssertTrue(slice0 == ap_b && slice1 == ap_b + 2 * xsx::mem::kPageSize64K,
                         "XMemVirtualAlloc 0x20406000 sub-placeholder re-typing failed");
        std::uintptr_t sub_pfns[4]{};
        std::uintptr_t req_cnt = 4;
        ok &= AssertTrue(XMemAllocatePhysicalPages(0x280u, &req_cnt, sub_pfns) == TRUE && req_cnt == 4,
                         "XMemAllocatePhysicalPages for sub-placeholders failed");
        ok &= AssertTrue(XMemMapPhysicalPages(slice0, 2, &sub_pfns[0]) == slice0 &&
                         XMemMapPhysicalPages(slice1, 2, &sub_pfns[2]) == slice1,
                         "XMemMapPhysicalPages on split sub-placeholders failed");
        ap_b[100] = 0x5Au;
        ap_b[2 * xsx::mem::kPageSize64K + 100] = 0xA5u;
        ok &= AssertTrue(ap_b[100] == 0x5Au && ap_b[2 * xsx::mem::kPageSize64K + 100] == 0xA5u,
                         "Read/write check on mapped sub-placeholders failed");
        void* unmap_ptrs[4] = {
            ap_b + 0 * xsx::mem::kPageSize64K,
            ap_b + 1 * xsx::mem::kPageSize64K,
            ap_b + 2 * xsx::mem::kPageSize64K,
            ap_b + 3 * xsx::mem::kPageSize64K,
        };
        ok &= AssertTrue(XMemMapPhysicalPagesScatter(unmap_ptrs, 4, nullptr) == TRUE, "Sub-placeholder unmap failed");
        ok &= AssertTrue(VirtualFree(big_ap, 0, MEM_RELEASE) == TRUE, "VirtualFree big_ap failed after sub-placeholder unmap");
        ok &= AssertTrue(XMemFreePhysicalPages(4, sub_pfns) == TRUE, "Sub-placeholder FreePhysicalPages failed");
    }

    // 11. PKT-11 CPU-Compat VEH Test: echte Maschinencode-Sequenz mit CLZERO (0F 01 FC) und CLWB (66 0F AE 71 10)
    {
        alignas(64) unsigned char cache_buf[192]{};
        std::memset(cache_buf, 0xAB, sizeof(cache_buf));
        void* exec_page = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        ok &= AssertTrue(exec_page != nullptr, "VirtualAlloc(PAGE_EXECUTE_READWRITE) for CPU-Compat test failed");
        if (exec_page) {
            // mov rax, rcx (48 89 C8); clzero (0F 01 FC); clwb [rcx+10h] (66 0F AE 71 10);
            // xor ecx, ecx (31 C9); xor edx, edx (31 D2); monitorx (0F 01 FA); mwaitx (0F 01 FB); ret (C3)
            static constexpr unsigned char kStub[] = {
                0x48u, 0x89u, 0xC8u,
                0x0Fu, 0x01u, 0xFCu,
                0x66u, 0x0Fu, 0xAEu, 0x71u, 0x10u,
                0x31u, 0xC9u,
                0x31u, 0xD2u,
                0x0Fu, 0x01u, 0xFAu,
                0x0Fu, 0x01u, 0xFBu,
                0xC3u
            };
            std::memcpy(exec_page, kStub, sizeof(kStub));
            FlushInstructionCache(GetCurrentProcess(), exec_page, sizeof(kStub));
            using ClzeroFn = void (*)(void*);
            ClzeroFn fn = nullptr;
            std::memcpy(&fn, &exec_page, sizeof(fn));
            // Uebergebe unaligned Adresse innerhalb der mittleren 64-B-Cacheline [64..127]
            fn(cache_buf + 77u);
            bool pre_untouched = true;
            bool line_zeroed = true;
            bool post_untouched = true;
            for (std::size_t i = 0; i < 64u; ++i) {
                if (cache_buf[i] != 0xABu) pre_untouched = false;
                if (cache_buf[64u + i] != 0x00u) line_zeroed = false;
                if (cache_buf[128u + i] != 0xABu) post_untouched = false;
            }
            ok &= AssertTrue(pre_untouched && line_zeroed && post_untouched,
                             "CLZERO/CLWB/MONITORX/MWAITX VEH emulation failed 64-byte cacheline semantics");
            VirtualFree(exec_page, 0, MEM_RELEASE);
        }
    }

    // 12. Regression: Scatter-Mapping des LETZTEN 64-KiB-Slots eines groesseren Placeholders.
    // VirtualQuery meldet dort BaseAddress==slot und RegionSize==64 KiB, obwohl der Slot noch nicht
    // abgespalten ist; MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) scheiterte dann mit ERROR_INVALID_ADDRESS.
    {
        void* tail_ap = XMemVirtualAlloc(nullptr, 4 * xsx::mem::kPageSize64K, 0x20402000u, 0x21u, 0x2004u);
        ok &= AssertTrue(tail_ap != nullptr, "Tail-slot placeholder reserve failed");
        auto* tail_b = static_cast<unsigned char*>(tail_ap);
        std::uintptr_t tail_pfn[1]{};
        std::uintptr_t tail_cnt = 1;
        ok &= AssertTrue(XMemAllocatePhysicalPages(0x280u, &tail_cnt, tail_pfn) == TRUE && tail_cnt == 1,
                         "Tail-slot XMemAllocatePhysicalPages failed");
        void* tail_slot[1] = {tail_b + 3 * xsx::mem::kPageSize64K};
        ok &= AssertTrue(XMemMapPhysicalPagesScatter(tail_slot, 1, tail_pfn) == TRUE,
                         "Scatter mapping of trailing placeholder slot failed");
        if (ok) {
            static_cast<volatile unsigned char*>(tail_slot[0])[7] = 0x3Cu;
        }
        ok &= AssertTrue(XMemMapPhysicalPagesScatter(tail_slot, 1, nullptr) == TRUE, "Tail-slot unmap failed");
        ok &= AssertTrue(VirtualFree(tail_ap, 0, MEM_RELEASE) == TRUE, "VirtualFree tail_ap failed");
        ok &= AssertTrue(XMemFreePhysicalPages(1, tail_pfn) == TRUE, "Tail-slot FreePhysicalPages failed");
    }

    // 13. Regression: XMemFree auf Placeholder-Apertur (XMemVirtualAlloc MEM_RESERVE & XMemMapPhysicalPages(nullptr))
    // darf niemals _aligned_free([va - 8]) aufrufen (verhinderte 0xC0000005 bei ungemappter Vorgaengerseite
    // bzw. 0xC0000374 STATUS_HEAP_CORRUPTION bei committeter Vorgaengerseite).
    {
        constexpr auto page = xsx::mem::kPageSize64K;
        auto* probe_span = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 6 * page, MEM_RESERVE, PAGE_NOACCESS));
        ok &= AssertTrue(probe_span && VirtualFree(probe_span, 0, MEM_RELEASE), "Probe span for XMemFree placeholder test");
        // Fall A: committete Nachbarseite mit giftigem Fake-Heap-Zeiger unmittelbar vor der Placeholder-Apertur
        auto* poison_prev = static_cast<std::uint8_t*>(
            VirtualAlloc(probe_span, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        std::memset(poison_prev, 0xCC, page);
        void* ap_with_poison = XMemVirtualAlloc(probe_span + page, 2 * page, MEM_RESERVE, 0, PAGE_NOACCESS);
        std::uintptr_t p_cnt = 2, p_pfns[2]{};
        ok &= AssertTrue(poison_prev && ap_with_poison == probe_span + page &&
                         XMemAllocatePhysicalPages(0, &p_cnt, p_pfns) && p_cnt == 2,
                         "XMemFree placeholder setup with poisoned preceding page");
        ok &= AssertTrue(XMemMapPhysicalPages(ap_with_poison, 1, p_pfns) == ap_with_poison,
                         "Map 1 page into placeholder before XMemFree");
        XMemFree(ap_with_poison, 0);
        xsx::mem::XMemMemoryBasicInformation q_ap{};
        ok &= AssertTrue(XMemVirtualQuery(GetCurrentProcess(), ap_with_poison, &q_ap) && q_ap.mbi.State == MEM_FREE,
                         "XMemFree unmapped and released XMemVirtualAlloc placeholder aperture cleanly");
        VirtualFree(poison_prev, 0, MEM_RELEASE);

        // Fall B: XMemMapPhysicalPages(nullptr, ...) mit ungemappter Vorgaengerseite -> XMemFree
        void* auto_mapped = XMemMapPhysicalPages(nullptr, 2, p_pfns);
        ok &= AssertTrue(auto_mapped != nullptr, "XMemMapPhysicalPages(nullptr) succeeded");
        XMemFree(auto_mapped, 0);
        xsx::mem::XMemMemoryBasicInformation q_auto{};
        ok &= AssertTrue(XMemVirtualQuery(GetCurrentProcess(), auto_mapped, &q_auto) && q_auto.mbi.State == MEM_FREE,
                         "XMemFree unmapped and released XMemMapPhysicalPages(nullptr) aperture cleanly");
        ok &= AssertTrue(XMemFreePhysicalPages(2, p_pfns) == TRUE, "FreePhysicalPages after XMemFree aperture test");
    }

    // PKT-34 (RA D-09): the summary reports the result instead of PASS in every case.
    std::printf(ok ? "[PASS] xsx_xmem_test_target completed all PKT-02 + PKT-10 + PKT-11 + PKT-12 + XMemFree-Aperture assertions\n"
                   : "[FAIL] xsx_xmem_test_target: at least one PKT-02/10/11/12/XMemFree-Aperture assertion failed\n");
    return ok ? 0 : 1;
}
