#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace xsx::mem {

struct ZenIsaPatchStats {
    std::uint32_t clzero_sites = 0;
    std::uint32_t monitorx_sites = 0;
    std::uint32_t mwaitx_sites = 0;
    void* trampoline_page = nullptr;
    // AUD-22 (A22-04): the function table registered for the trampoline's stubs (RtlAddFunctionTable), so a fault in a
    // stub unwinds to the title's handlers. ReleaseZenTrampoline removes it with the page.
    void* function_table = nullptr;
    // AUD-22 (A22-06): sequences found but left to the VEH: a prefix byte before them, or (for a known build) a site
    // list that differs from the reviewed one.
    std::uint32_t rejected_sites = 0;
    // The first kMaxSites patched sequences: offset from the scanned region (an RVA for the main
    // module) and kind ('c' CLZERO, 'm' MONITORX, 'w' MWAITX). site_count counts all of them.
    static constexpr std::uint32_t kMaxSites = 64;
    std::uint32_t site_count = 0;
    std::uint32_t site_offsets[kMaxSites]{};
    char site_kinds[kMaxSites]{};
    void Note(char kind, std::size_t offset) noexcept {
        if (site_count < kMaxSites) {
            site_offsets[site_count] = static_cast<std::uint32_t>(offset);
            site_kinds[site_count] = kind;
        }
        ++site_count;
    }
};

// Patcht bekannte AMD-Zen-2-Instruktionssequenzen (CLZERO, MONITORX, MWAITX) rein im RAM
// eines bereits beschreibbaren/ausfuehrbaren Code-Puffers (oder per VirtualProtect CoW).
// Veraendert NIEMALS Dateien auf der Festplatte.
// AUD-22: the stubs are executable and their unwind data registered before any site is patched; a site that cannot be
// patched rolls back every site patched before it, so either all sequences of the region run the stubs or none does
// (the VEH emulates the unpatched ones).
ZenIsaPatchStats PatchZen2IsaSequenceInRamRegion(std::uint8_t* code_base,
                                                 std::size_t code_size,
                                                 bool need_virtual_protect = true) noexcept;

// Scannt alle IMAGE_SCN_MEM_EXECUTE-Sektionen des angegebenen PE-Moduls im Prozessspeicher
// (z. B. GetModuleHandleW(nullptr) fuer game_scarlett_master.exe) und ersetzt CLZERO/MONITORX/MWAITX
// auf Host-CPUs ohne nativen CLZERO-Support.
// AUD-22 (A22-06): for a build whose sites were reviewed (1.0.2.1), the scan must find exactly the reviewed list;
// otherwise nothing is patched and the VEH emulates every sequence.
ZenIsaPatchStats ApplyMainModuleZen2InRamPatches(HMODULE target_module = nullptr) noexcept;

// Removes the trampoline's function table and frees its page (tests; the title's trampoline lives for the process).
void ReleaseZenTrampoline(ZenIsaPatchStats& stats) noexcept;

} // namespace xsx::mem
