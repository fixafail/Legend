#include "shims/xmem/zen_isa_patcher.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <intrin.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace xsx::mem {

namespace {

bool HostSupportsNativeClzero() noexcept {
    int info[4]{};
    __cpuid(info, static_cast<int>(0x80000000u));
    const auto max_ext = static_cast<std::uint32_t>(info[0]);
    if (max_ext < 0x80000008u) return false;
    int ext8[4]{};
    __cpuid(ext8, static_cast<int>(0x80000008u));
    // AMD64 APM Vol. 3: CPUID Fn8000_0008_EBX[0] = CLZERO
    return (static_cast<std::uint32_t>(ext8[1]) & 1u) != 0u;
}

// Prueft, ob [b0..b3] eine 4-Byte `add reg64, 0x40`-Instruktion auf RAX (48 83 C0 40) ist.
bool IsAddRax64Imm40(const std::uint8_t* p) noexcept {
    return p[0] == 0x48u && p[1] == 0x83u && p[2] == 0xC0u && p[3] == 0x40u;
}

// Prueft, ob [b0..b3] eine 4-Byte `add reg64, 0x40`-Instruktion auf einem Register != RAX ist
// (z. B. rdx = 48 83 C2 40, r8 = 49 83 C0 40, r9 = 49 83 C1 40, r10 = 49 83 C2 40).
bool IsAddNonRax64Imm40(const std::uint8_t* p) noexcept {
    if (p[1] != 0x83u || p[3] != 0x40u) return false;
    if (p[0] == 0x48u) {
        // REX.W ohne REX.B: C1..C7 = rcx, rdx, rbx, rsp(skip), rbp, rsi, rdi (NICHT C0=rax, NICHT C4=rsp)
        return (p[2] >= 0xC1u && p[2] <= 0xC7u && p[2] != 0xC4u);
    }
    if (p[0] == 0x49u) {
        // REX.WB: C0..C7 = r8..r15 (keines davon ist rax oder rsp!)
        return (p[2] >= 0xC0u && p[2] <= 0xC7u);
    }
    return false;
}

void* AllocateNearTrampolinePage(const std::uint8_t* ref_base, std::size_t ref_size) noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const auto min_app = reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress);
    const auto max_app = reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress);

    const auto lo_ref = reinterpret_cast<std::uintptr_t>(ref_base);
    const auto hi_ref = lo_ref + ref_size;
    constexpr std::uintptr_t kMaxRelDist = 0x70000000ULL; // +-1.75 GiB -> garantiert int32 rel32!

    const std::uintptr_t want_lo = (lo_ref > kMaxRelDist + min_app)
                                       ? ((lo_ref - kMaxRelDist) & ~static_cast<std::uintptr_t>(0xFFFFu))
                                       : ((min_app + 0xFFFFu) & ~static_cast<std::uintptr_t>(0xFFFFu));
    const std::uintptr_t want_hi = (hi_ref < max_app - kMaxRelDist)
                                       ? ((hi_ref + kMaxRelDist) | static_cast<std::uintptr_t>(0xFFFFu))
                                       : max_app;

    MEM_ADDRESS_REQUIREMENTS req{};
    req.LowestStartingAddress = reinterpret_cast<PVOID>(want_lo);
    req.HighestEndingAddress = reinterpret_cast<PVOID>(want_hi);
    req.Alignment = 0x10000u;

    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;

    return VirtualAlloc2(GetCurrentProcess(), nullptr, 4096u,
                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1u);
}

// Schreibt einen 49-Byte-CLZERO-Stub in dst[0..48] (ausgerichtet auf 64-Byte-Slot):
// Nullt [rax & ~63 .. +63], stellt rcx/rdx wieder her, fuehrt danach inst4[0..3] aus (erhaelt RFLAGS!) und kehrt per ret zurueck.
void EmitClzeroAndAlu4Stub(std::uint8_t* dst, const std::uint8_t inst4[4]) noexcept {
    static constexpr std::uint8_t kPrefix[44] = {
        0x51,                         // push rcx
        0x52,                         // push rdx
        0x48, 0x89, 0xC1,             // mov rcx, rax
        0x48, 0x83, 0xE1, 0xC0,       // and rcx, -64
        0x31, 0xD2,                   // xor edx, edx
        0x48, 0x89, 0x11,             // mov [rcx+0x00], rdx
        0x48, 0x89, 0x51, 0x08,       // mov [rcx+0x08], rdx
        0x48, 0x89, 0x51, 0x10,       // mov [rcx+0x10], rdx
        0x48, 0x89, 0x51, 0x18,       // mov [rcx+0x18], rdx
        0x48, 0x89, 0x51, 0x20,       // mov [rcx+0x20], rdx
        0x48, 0x89, 0x51, 0x28,       // mov [rcx+0x28], rdx
        0x48, 0x89, 0x51, 0x30,       // mov [rcx+0x30], rdx
        0x48, 0x89, 0x51, 0x38,       // mov [rcx+0x38], rdx
        0x5A,                         // pop rdx
        0x59                          // pop rcx
    };
    std::memset(dst, 0xCC, 64u);
    std::memcpy(dst, kPrefix, sizeof(kPrefix));
    std::memcpy(dst + 44u, inst4, 4u);
    dst[48u] = 0xC3u; // ret
}

bool PatchBytesInPlace(std::uint8_t* site, const std::uint8_t* patch, std::size_t len, bool need_vp) noexcept {
    DWORD old_prot = 0u;
    if (need_vp && !VirtualProtect(site, len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(site, patch, len);
    if (need_vp) {
        DWORD dummy = 0u;
        (void)VirtualProtect(site, len, old_prot, &dummy);
    }
    return true;
}

// One sequence found by the scan: kind ('c' CLZERO, 'm' MONITORX, 'w' MWAITX), offset of the patched bytes from the
// region, and for CLZERO the 4-byte add that the stub runs after zeroing (it keeps RFLAGS of the original add).
struct ZenSite {
    char kind = 0;
    std::size_t offset = 0;
    std::uint8_t alu4[4]{};
};

// AUD-22 (A22-06): a legacy, segment, size or REX prefix in front of a matched sequence makes it another instruction
// (0x67 CLZERO zeroes [EAX], 0x64/0x65 an FS/GS line); such a site is left to the VEH, which decodes prefixes.
bool IsPrefixByte(std::uint8_t b) noexcept {
    switch (b) {
    case 0x26u: case 0x2Eu: case 0x36u: case 0x3Eu: case 0x64u: case 0x65u: case 0x66u: case 0x67u:
    case 0xF0u: case 0xF2u: case 0xF3u:
        return true;
    default:
        return b >= 0x40u && b <= 0x4Fu;
    }
}

void ScanZenSites(const std::uint8_t* code_base, std::size_t code_size, std::vector<ZenSite>& sites,
                  std::uint32_t& rejected) {
    std::size_t i = 0u;
    const auto prefixed = [&](std::size_t at) { return at > 0u && IsPrefixByte(code_base[at - 1u]); };
    while (i + 3u <= code_size) {
        // Pattern A (7 B): 0F 01 FC 48 83 C0 40  ->  clzero; add rax, 0x40
        if (i + 7u <= code_size && code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFCu &&
            IsAddRax64Imm40(code_base + i + 3u)) {
            if (prefixed(i)) {
                ++rejected;
            } else {
                ZenSite s{'c', i, {}};
                std::memcpy(s.alu4, code_base + i + 3u, 4u);
                sites.push_back(s);
            }
            i += 7u;
            continue;
        }
        // Pattern B (7 B): [add rX, 0x40 (X != rax)] 0F 01 FC  ->  add rX, 0x40; clzero
        if (i + 7u <= code_size && IsAddNonRax64Imm40(code_base + i) && code_base[i + 4u] == 0x0Fu &&
            code_base[i + 5u] == 0x01u && code_base[i + 6u] == 0xFCu) {
            if (prefixed(i)) {
                ++rejected;
            } else {
                ZenSite s{'c', i, {}};
                std::memcpy(s.alu4, code_base + i, 4u);
                sites.push_back(s);
            }
            i += 7u;
            continue;
        }
        // Pattern C (MONITORX): 31 C9 31 D2 [0F 01 FA]  ->  nop dword ptr [rax] (0F 1F 00)
        if (i >= 4u && code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFAu &&
            code_base[i - 4u] == 0x31u && code_base[i - 3u] == 0xC9u && code_base[i - 2u] == 0x31u &&
            code_base[i - 1u] == 0xD2u) {
            sites.push_back(ZenSite{'m', i, {}});
            i += 3u;
            continue;
        }
        // Pattern D (MWAITX): B9 02 00 00 00 31 C0 [0F 01 FB]  ->  pause; nop (F3 90 90)
        if (i >= 7u && code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFBu &&
            code_base[i - 7u] == 0xB9u && code_base[i - 6u] == 0x02u && code_base[i - 5u] == 0x00u &&
            code_base[i - 4u] == 0x00u && code_base[i - 3u] == 0x00u && code_base[i - 2u] == 0x31u &&
            code_base[i - 1u] == 0xC0u) {
            sites.push_back(ZenSite{'w', i, {}});
            i += 3u;
            continue;
        }
        ++i;
    }
}

// Trampoline page: kMaxStubsPerPage 64-byte stubs, then one UNWIND_INFO shared by all stubs, then their
// RUNTIME_FUNCTION entries (RVAs from the page). Each stub pushes RCX and RDX first; the unwind codes describe those
// two pushes, so a fault in a stub's stores unwinds through the stub to the title's frame (AUD-22, A22-04).
constexpr std::size_t kTrampPage = 4096u;
constexpr std::size_t kMaxStubsPerPage = 52u;
constexpr std::size_t kUnwindOffset = kMaxStubsPerPage * 64u;
constexpr std::size_t kTableOffset = kUnwindOffset + 8u;
static_assert(kTableOffset + kMaxStubsPerPage * sizeof(RUNTIME_FUNCTION) <= kTrampPage, "trampoline page layout");

void ApplyZenSites(std::uint8_t* code_base, const std::vector<ZenSite>& sites, bool need_vp, ZenIsaPatchStats& stats) {
    std::size_t clzero = 0u;
    for (const auto& s : sites) clzero += s.kind == 'c' ? 1u : 0u;
    std::uint8_t* tramp = nullptr;
    PRUNTIME_FUNCTION table = nullptr;
    std::size_t stubs = 0u;
    if (clzero > 0u) {
        tramp = static_cast<std::uint8_t*>(AllocateNearTrampolinePage(code_base, sites.back().offset + 7u));
        if (!tramp) {
            XSX_LOG_ERROR("xmem.dll", "Zen2 patch: no trampoline page within rel32 reach; the VEH emulates every CLZERO");
        } else {
            stubs = (std::min)(clzero, kMaxStubsPerPage);
            std::size_t k = 0u;
            for (const auto& s : sites) {
                if (s.kind != 'c' || k == stubs) continue;
                EmitClzeroAndAlu4Stub(tramp + k * 64u, s.alu4);
                ++k;
            }
            static constexpr std::uint8_t kUnwind[8] = {0x01u, 0x02u, 0x02u, 0x00u,  // version 1, prolog 2 B, 2 codes
                                                        0x02u, 0x20u,                // @2 UWOP_PUSH_NONVOL rdx
                                                        0x01u, 0x10u};               // @1 UWOP_PUSH_NONVOL rcx
            std::memcpy(tramp + kUnwindOffset, kUnwind, sizeof(kUnwind));
            table = reinterpret_cast<PRUNTIME_FUNCTION>(tramp + kTableOffset);
            for (std::size_t j = 0u; j < stubs; ++j) {
                table[j].BeginAddress = static_cast<DWORD>(j * 64u);
                table[j].EndAddress = static_cast<DWORD>(j * 64u + 49u);
                table[j].UnwindData = static_cast<DWORD>(kUnwindOffset);
            }
            // AUD-22 (A22-05): the page is executable and its unwind data registered before any site calls into it.
            DWORD old_prot = 0u;
            const bool executable = VirtualProtect(tramp, kTrampPage, PAGE_EXECUTE_READ, &old_prot) != FALSE;
            const bool unwinds = executable && RtlAddFunctionTable(table, static_cast<DWORD>(stubs),
                                                                   reinterpret_cast<DWORD64>(tramp)) != FALSE;
            if (!executable || !unwinds) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "Zen2 patch: trampoline %s failed (err=%lu); the VEH emulates every CLZERO",
                              executable ? "RtlAddFunctionTable" : "VirtualProtect(PAGE_EXECUTE_READ)", GetLastError());
                XSX_LOG_ERROR("xmem.dll", msg);
                VirtualFree(tramp, 0u, MEM_RELEASE);
                tramp = nullptr;
                table = nullptr;
                stubs = 0u;
            } else {
                FlushInstructionCache(GetCurrentProcess(), tramp, kTrampPage);
            }
        }
        if (clzero > stubs) stats.rejected_sites += static_cast<std::uint32_t>(clzero - stubs);
    }

    struct Patched {
        char kind;
        std::size_t offset;
        std::size_t len;
        std::uint8_t original[7];
    };
    std::vector<Patched> done;
    done.reserve(sites.size());
    bool failed = false;
    std::size_t k = 0u;
    for (const auto& s : sites) {
        std::uint8_t repl[7]{};
        std::size_t len = 3u;
        if (s.kind == 'c') {
            if (k == stubs) continue; // no stub: the VEH emulates it
            const std::uint8_t* stub = tramp + (k++) * 64u;
            const std::intptr_t rel = reinterpret_cast<std::intptr_t>(stub) -
                                      reinterpret_cast<std::intptr_t>(code_base + s.offset + 5u);
            if (rel < INT32_MIN || rel > INT32_MAX) {
                failed = true;
                break;
            }
            const auto rel32 = static_cast<std::int32_t>(rel);
            repl[0] = 0xE8u;
            std::memcpy(repl + 1u, &rel32, 4u);
            repl[5] = 0x66u;
            repl[6] = 0x90u;
            len = 7u;
        } else if (s.kind == 'm') {
            static constexpr std::uint8_t kNop3[3] = {0x0Fu, 0x1Fu, 0x00u};
            std::memcpy(repl, kNop3, 3u);
        } else {
            static constexpr std::uint8_t kPauseNop[3] = {0xF3u, 0x90u, 0x90u};
            std::memcpy(repl, kPauseNop, 3u);
        }
        Patched p{s.kind, s.offset, len, {}};
        std::memcpy(p.original, code_base + s.offset, len);
        if (!PatchBytesInPlace(code_base + s.offset, repl, len, need_vp)) {
            failed = true;
            break;
        }
        done.push_back(p);
    }
    if (failed) {
        // AUD-22 (A22-05): a site that could not be patched rolls back the region; the VEH emulates all of them.
        for (auto it = done.rbegin(); it != done.rend(); ++it)
            (void)PatchBytesInPlace(code_base + it->offset, it->original, it->len, need_vp);
        stats.rejected_sites += static_cast<std::uint32_t>(sites.size() - (clzero - stubs));
        XSX_LOG_ERROR("xmem.dll", "Zen2 patch: a site could not be patched; the region was rolled back to the VEH");
        done.clear();
    }
    for (const auto& p : done) {
        stats.Note(p.kind, p.offset);
        if (p.kind == 'c') ++stats.clzero_sites;
        else if (p.kind == 'm') ++stats.monitorx_sites;
        else ++stats.mwaitx_sites;
    }
    if (!done.empty()) FlushInstructionCache(GetCurrentProcess(), code_base + done.front().offset,
                                             done.back().offset + done.back().len - done.front().offset);
    const bool tramp_used = tramp && !failed && stats.clzero_sites > 0u;
    if (tramp && !tramp_used) {
        RtlDeleteFunctionTable(table);
        VirtualFree(tramp, 0u, MEM_RELEASE);
        tramp = nullptr;
        table = nullptr;
    }
    stats.trampoline_page = tramp;
    stats.function_table = table;
}

// The CLZERO, MONITORX and MWAITX sequences of game_scarlett_master.exe 1.0.2.1 (TimeDateStamp 0x6AF783D4, image size
// 0xB06D000), reviewed in the audit of PKT-22 against the binary: six of pattern A, four of pattern B (the add), two
// of each wait instruction. No branch targets the inside of a patched sequence.
struct ReviewedSite {
    char kind;
    std::uint32_t rva;
};
constexpr ReviewedSite kReviewed1021[] = {
    {'c', 0x4E8AA70u}, {'c', 0x4E8AA90u}, {'c', 0x4E8AAB0u}, {'c', 0x4E8AAD0u}, {'c', 0x4E8AAF0u}, {'c', 0x4E8AB2Du},
    {'c', 0x4E8AB4Fu}, {'c', 0x4E8AB6Eu}, {'c', 0x4E8AB8Du}, {'c', 0x4E8ABB0u}, {'m', 0x4FB0BD7u}, {'w', 0x4FB0C00u},
    {'m', 0x4FB0D21u}, {'w', 0x4FB0D52u},
};

} // namespace

ZenIsaPatchStats PatchZen2IsaSequenceInRamRegion(std::uint8_t* code_base,
                                                 std::size_t code_size,
                                                 bool need_virtual_protect) noexcept {
    ZenIsaPatchStats stats{};
    if (!code_base || code_size < 7u) return stats;
    try {
        std::vector<ZenSite> sites;
        ScanZenSites(code_base, code_size, sites, stats.rejected_sites);
        ApplyZenSites(code_base, sites, need_virtual_protect, stats);
    } catch (...) {
        // Out of memory before any site was patched: the VEH emulates every sequence.
    }
    return stats;
}

void ReleaseZenTrampoline(ZenIsaPatchStats& stats) noexcept {
    if (stats.function_table) RtlDeleteFunctionTable(static_cast<PRUNTIME_FUNCTION>(stats.function_table));
    if (stats.trampoline_page) VirtualFree(stats.trampoline_page, 0u, MEM_RELEASE);
    stats.function_table = nullptr;
    stats.trampoline_page = nullptr;
}

ZenIsaPatchStats ApplyMainModuleZen2InRamPatches(HMODULE target_module) noexcept {
    ZenIsaPatchStats total{};
    wchar_t disable_buf[8]{};
    if (GetEnvironmentVariableW(L"XSX_DISABLE_ZEN_RAM_PATCH", disable_buf, 8u) > 0u && disable_buf[0] == L'1') {
        return total;
    }
    if (HostSupportsNativeClzero()) {
        return total;
    }

    HMODULE mod = target_module ? target_module : GetModuleHandleW(nullptr);
    if (!mod) return total;

    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return total;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return total;
    }

    try {
        struct SectionSites {
            std::uint8_t* code;
            std::uint32_t rva;
            std::vector<ZenSite> sites;
        };
        std::vector<SectionSites> sections;
        std::vector<ReviewedSite> found;
        const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD s = 0u; s < nt->FileHeader.NumberOfSections; ++s) {
            if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0u) continue;
            const std::size_t vsz = sec[s].Misc.VirtualSize ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
            if (vsz < 7u || sec[s].VirtualAddress == 0u) continue;
            SectionSites ss{base + sec[s].VirtualAddress, sec[s].VirtualAddress, {}};
            ScanZenSites(ss.code, vsz, ss.sites, total.rejected_sites);
            for (const auto& site : ss.sites)
                found.push_back({site.kind, ss.rva + static_cast<std::uint32_t>(site.offset)});
            sections.push_back(std::move(ss));
        }
        // AUD-22 (A22-06): a reviewed build patches exactly its reviewed sites; a scan that differs patches nothing.
        const bool reviewed_build = nt->FileHeader.TimeDateStamp == 0x6AF783D4u && nt->OptionalHeader.SizeOfImage == 0xB06D000u;
        if (reviewed_build) {
            bool same = found.size() == std::size(kReviewed1021) && total.rejected_sites == 0u;
            for (std::size_t k = 0; same && k < found.size(); ++k)
                same = found[k].kind == kReviewed1021[k].kind && found[k].rva == kReviewed1021[k].rva;
            if (!same) {
                std::string list = "Zen2 patch: the sites of game 1.0.2.1 differ from the reviewed list; nothing patched, "
                                   "the VEH emulates every sequence. Found:";
                for (const auto& f : found) {
                    char item[24]{};
                    std::snprintf(item, sizeof(item), " %c:0x%X", f.kind, f.rva);
                    list += item;
                }
                XSX_LOG_ERROR("xmem.dll", list);
                total.rejected_sites += static_cast<std::uint32_t>(found.size());
                return total;
            }
        } else if (!found.empty()) {
            XSX_LOG_WARN("xmem.dll", "Zen2 patch: build without a reviewed site list (not 1.0.2.1); " +
                                         std::to_string(found.size()) + " sites patched by pattern alone");
        }
        for (auto& ss : sections) {
            if (ss.sites.empty()) continue;
            ZenIsaPatchStats st{};
            ApplyZenSites(ss.code, ss.sites, true, st);
            total.clzero_sites += st.clzero_sites;
            total.monitorx_sites += st.monitorx_sites;
            total.mwaitx_sites += st.mwaitx_sites;
            total.rejected_sites += st.rejected_sites;
            for (std::uint32_t k = 0; k < st.site_count; ++k)
                total.Note(k < ZenIsaPatchStats::kMaxSites ? st.site_kinds[k] : '?',
                           ss.rva + (k < ZenIsaPatchStats::kMaxSites ? st.site_offsets[k] : 0u));
            if (!total.trampoline_page) {
                total.trampoline_page = st.trampoline_page;
                total.function_table = st.function_table;
            }
        }
    } catch (...) {
        XSX_LOG_ERROR("xmem.dll", "Zen2 patch: out of memory while scanning; the VEH emulates every sequence");
        return total;
    }

    if (total.clzero_sites + total.monitorx_sites + total.mwaitx_sites + total.rejected_sites > 0u) {
        auto& gt = xsx::GlobalTelemetry();
        gt.zen_patched_clzero.fetch_add(total.clzero_sites, std::memory_order_relaxed);
        gt.zen_patched_monitorx.fetch_add(total.monitorx_sites, std::memory_order_relaxed);
        gt.zen_patched_mwaitx.fetch_add(total.mwaitx_sites, std::memory_order_relaxed);

        char msg[224]{};
        std::snprintf(msg, sizeof(msg),
                      "Applied Zen2 ISA in-RAM CoW patch (disk untouched): clzero=%u monitorx=%u mwaitx=%u rejected=%u tramp=%p",
                      total.clzero_sites, total.monitorx_sites, total.mwaitx_sites, total.rejected_sites,
                      total.trampoline_page);
        XSX_LOG_INFO("xmem.dll", msg);
        // The patched sequences as RVAs of the main module, once (c CLZERO, m MONITORX, w MWAITX).
        std::string sites = "Zen2 in-RAM patch sites (RVA):";
        const std::uint32_t listed = (std::min)(total.site_count, ZenIsaPatchStats::kMaxSites);
        for (std::uint32_t k = 0; k < listed; ++k) {
            char site[24]{};
            std::snprintf(site, sizeof(site), " %c:0x%X", total.site_kinds[k], total.site_offsets[k]);
            sites += site;
        }
        if (total.site_count > listed) sites += " (+" + std::to_string(total.site_count - listed) + " more)";
        XSX_LOG_INFO("xmem.dll", sites);
    }
    return total;
}

} // namespace xsx::mem
