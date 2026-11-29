#pragma once

#include "shims/xmem/xmem_types.h"

#include <windows.h>

#include <cstdint>

extern "C" BOOL WINAPI XMemQueryMappedRun(std::uintptr_t address, xsx::mem::XMemMappedRun* run);

namespace xsx::d3d {

// AUD-29 (A29-07): while XMem remaps a 64-KiB slot the slot is a placeholder for a moment, and a read of it through
// ReadProcessMemory or VirtualQuery fails although the console would read the previous or the new page. A failed read
// asks XMem for the slot, which waits for a remap in progress (its shared lock), and reads once more when the slot is
// mapped. Before, the binding or refresh that read it failed and counted a safety-net fault.
inline bool WaitForGuestRemap(std::uint64_t address) noexcept {
    xsx::mem::XMemMappedRun run{};
    return XMemQueryMappedRun(static_cast<std::uintptr_t>(address), &run) != FALSE;
}

inline BOOL ReadGuestMemory(const void* source, void* destination, SIZE_T bytes, SIZE_T* read) noexcept {
    if (ReadProcessMemory(GetCurrentProcess(), source, destination, bytes, read)) return TRUE;
    if (!WaitForGuestRemap(reinterpret_cast<std::uint64_t>(source))) return FALSE;
    return ReadProcessMemory(GetCurrentProcess(), source, destination, bytes, read);
}

} // namespace xsx::d3d
