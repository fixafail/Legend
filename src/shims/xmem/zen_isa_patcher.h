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
