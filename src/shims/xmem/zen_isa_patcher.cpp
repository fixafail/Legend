#include "shims/xmem/zen_isa_patcher.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <intrin.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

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

} // namespace

ZenIsaPatchStats PatchZen2IsaSequenceInRamRegion(std::uint8_t* code_base,
                                                 std::size_t code_size,
                                                 bool need_virtual_protect) noexcept {
    ZenIsaPatchStats stats{};
    if (!code_base || code_size < 7u) return stats;

    constexpr std::size_t kMaxStubsPerPage = 64u; // 64 * 64 B = 4096 B
    std::uint8_t* tramp_base = nullptr;
    std::size_t stub_count = 0u;

    const auto ensure_tramp = [&]() noexcept -> bool {
        if (tramp_base) return stub_count < kMaxStubsPerPage;
        tramp_base = static_cast<std::uint8_t*>(AllocateNearTrampolinePage(code_base, code_size));
        stats.trampoline_page = tramp_base;
        return tramp_base != nullptr;
    };

    std::size_t i = 0u;
    while (i + 3u <= code_size) {
        // Pattern A (7 B): 0F 01 FC 48 83 C0 40  ->  clzero; add rax, 0x40
        if (i + 7u <= code_size &&
            code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFCu &&
            IsAddRax64Imm40(code_base + i + 3u)) {
            if (ensure_tramp()) {
                std::uint8_t* stub = tramp_base + stub_count * 64u;
                EmitClzeroAndAlu4Stub(stub, code_base + i + 3u);
                const std::intptr_t rel = reinterpret_cast<std::intptr_t>(stub) -
                                          reinterpret_cast<std::intptr_t>(code_base + i + 5u);
                if (rel >= INT32_MIN && rel <= INT32_MAX) {
                    std::uint8_t repl[7]{0xE8u, 0u, 0u, 0u, 0u, 0x66u, 0x90u};
                    const auto rel32 = static_cast<std::int32_t>(rel);
                    std::memcpy(repl + 1u, &rel32, 4u);
                    if (PatchBytesInPlace(code_base + i, repl, 7u, need_virtual_protect)) {
                        ++stub_count;
                        stats.Note('c', i);
                        ++stats.clzero_sites;
                        i += 7u;
                        continue;
                    }
                }
            }
        }

        // Pattern B (7 B): [add rX, 0x40 (X != rax)] 0F 01 FC  ->  add rX, 0x40; clzero
        if (i + 7u <= code_size &&
            IsAddNonRax64Imm40(code_base + i) &&
            code_base[i + 4u] == 0x0Fu && code_base[i + 5u] == 0x01u && code_base[i + 6u] == 0xFCu) {
            if (ensure_tramp()) {
                std::uint8_t* stub = tramp_base + stub_count * 64u;
                EmitClzeroAndAlu4Stub(stub, code_base + i);
                const std::intptr_t rel = reinterpret_cast<std::intptr_t>(stub) -
                                          reinterpret_cast<std::intptr_t>(code_base + i + 5u);
                if (rel >= INT32_MIN && rel <= INT32_MAX) {
                    std::uint8_t repl[7]{0xE8u, 0u, 0u, 0u, 0u, 0x66u, 0x90u};
                    const auto rel32 = static_cast<std::int32_t>(rel);
                    std::memcpy(repl + 1u, &rel32, 4u);
                    if (PatchBytesInPlace(code_base + i, repl, 7u, need_virtual_protect)) {
                        ++stub_count;
                        stats.Note('c', i);
                        ++stats.clzero_sites;
                        i += 7u;
                        continue;
                    }
                }
            }
        }

        // Pattern C (MONITORX): 31 C9 31 D2 [0F 01 FA]  ->  nop dword ptr [rax] (0F 1F 00)
        if (i >= 4u &&
            code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFAu &&
            code_base[i - 4u] == 0x31u && code_base[i - 3u] == 0xC9u &&
            code_base[i - 2u] == 0x31u && code_base[i - 1u] == 0xD2u) {
            static constexpr std::uint8_t kNop3[3] = {0x0Fu, 0x1Fu, 0x00u};
            if (PatchBytesInPlace(code_base + i, kNop3, 3u, need_virtual_protect)) {
                stats.Note('m', i);
                ++stats.monitorx_sites;
                i += 3u;
                continue;
            }
        }

        // Pattern D (MWAITX): B9 02 00 00 00 31 C0 [0F 01 FB]  ->  pause; nop (F3 90 90)
        if (i >= 7u &&
            code_base[i] == 0x0Fu && code_base[i + 1u] == 0x01u && code_base[i + 2u] == 0xFBu &&
            code_base[i - 7u] == 0xB9u && code_base[i - 6u] == 0x02u &&
            code_base[i - 5u] == 0x00u && code_base[i - 4u] == 0x00u && code_base[i - 3u] == 0x00u &&
            code_base[i - 2u] == 0x31u && code_base[i - 1u] == 0xC0u) {
            static constexpr std::uint8_t kPauseNop[3] = {0xF3u, 0x90u, 0x90u};
            if (PatchBytesInPlace(code_base + i, kPauseNop, 3u, need_virtual_protect)) {
                stats.Note('w', i);
                ++stats.mwaitx_sites;
                i += 3u;
                continue;
            }
        }

        ++i;
    }

    if (tramp_base) {
        if (stub_count > 0u) {
            DWORD old_prot = 0u;
            (void)VirtualProtect(tramp_base, 4096u, PAGE_EXECUTE_READ, &old_prot);
            FlushInstructionCache(GetCurrentProcess(), tramp_base, 4096u);
        } else {
            VirtualFree(tramp_base, 0u, MEM_RELEASE);
            stats.trampoline_page = nullptr;
        }
    }
    if (stats.clzero_sites + stats.monitorx_sites + stats.mwaitx_sites > 0u) {
        FlushInstructionCache(GetCurrentProcess(), code_base, code_size);
    }
    return stats;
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

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0u; s < nt->FileHeader.NumberOfSections; ++s) {
        if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0u) continue;
        const std::size_t vsz = sec[s].Misc.VirtualSize ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
        if (vsz < 7u || sec[s].VirtualAddress == 0u) continue;
        const ZenIsaPatchStats st = PatchZen2IsaSequenceInRamRegion(base + sec[s].VirtualAddress, vsz, true);
        total.clzero_sites += st.clzero_sites;
        total.monitorx_sites += st.monitorx_sites;
        total.mwaitx_sites += st.mwaitx_sites;
        for (std::uint32_t k = 0; k < st.site_count; ++k)
            total.Note(k < ZenIsaPatchStats::kMaxSites ? st.site_kinds[k] : '?',
                       sec[s].VirtualAddress + (k < ZenIsaPatchStats::kMaxSites ? st.site_offsets[k] : 0u));
        if (!total.trampoline_page) total.trampoline_page = st.trampoline_page;
    }

    if (total.clzero_sites + total.monitorx_sites + total.mwaitx_sites > 0u) {
        auto& gt = xsx::GlobalTelemetry();
        gt.zen_patched_clzero.fetch_add(total.clzero_sites, std::memory_order_relaxed);
        gt.zen_patched_monitorx.fetch_add(total.monitorx_sites, std::memory_order_relaxed);
        gt.zen_patched_mwaitx.fetch_add(total.mwaitx_sites, std::memory_order_relaxed);

        char msg[192]{};
        std::snprintf(msg, sizeof(msg),
                      "Applied Zen2 ISA in-RAM CoW patch (disk untouched): clzero=%u monitorx=%u mwaitx=%u tramp=%p",
                      total.clzero_sites, total.monitorx_sites, total.mwaitx_sites, total.trampoline_page);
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
