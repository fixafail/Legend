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
ZenIsaPatchStats PatchZen2IsaSequenceInRamRegion(std::uint8_t* code_base,
                                                 std::size_t code_size,
                                                 bool need_virtual_protect = true) noexcept;

// Scannt alle IMAGE_SCN_MEM_EXECUTE-Sektionen des angegebenen PE-Moduls im Prozessspeicher
// (z. B. GetModuleHandleW(nullptr) fuer game_scarlett_master.exe) und ersetzt CLZERO/MONITORX/MWAITX
// auf Host-CPUs ohne nativen CLZERO-Support.
ZenIsaPatchStats ApplyMainModuleZen2InRamPatches(HMODULE target_module = nullptr) noexcept;

} // namespace xsx::mem
