#include "shims/xmem/xmem_types.h"
#include "common/sse4a.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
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
BOOL WINAPI XMemVirtualQuery(HANDLE process, const void* address, xsx::mem::XMemMemoryBasicInformation* info_out);
BOOL WINAPI XMemGetWorkingSetStatistics(std::uint32_t pool_flags, xsx::mem::XMemWorkingSetStatistics* stats_out);
BOOL WINAPI XMemTransferMemory(std::uint32_t flags, std::size_t size_bytes);
}

namespace {

bool AssertTrue(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

} // namespace

int main() {
    bool ok = true;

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
        XMemFree(p64k, 0xF0814000ULL);
    }

    xsx::mem::XAllocAttributes attr4m{};
    attr4m.fields.page_size = 2; // 4 MiB
    void* p4m = XMemAlloc(4096, attr4m.raw);
    ok &= AssertTrue(p4m != nullptr, "XMemAlloc(4 MiB page_size) returned null");
    ok &= AssertTrue((reinterpret_cast<std::uintptr_t>(p4m) & 0x3FFFFFu) == 0,
                     "XMemAlloc(4 MiB page_size) must be 4-MiB aligned");
    if (p4m) {
        XMemFree(p4m, attr4m.raw);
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

    std::printf("[PASS] xsx_xmem_test_target completed all PKT-02 + PKT-10 + PKT-11 + PKT-12 assertions\n");
    return ok ? 0 : 1;
}
