#pragma once

#include "shims/xmem/xmem_types.h"

#include <windows.h>

#include <cstdint>

extern "C" BOOL WINAPI XMemQueryMappedRun(std::uintptr_t address, xsx::mem::XMemMappedRun* run);
extern "C" BOOL WINAPI XMemReadGuestMemory(const void* source, void* destination, SIZE_T bytes, SIZE_T* read);
extern "C" BOOL WINAPI XMemQueryGuestRegion(const void* address, MEMORY_BASIC_INFORMATION* info);

namespace xsx::d3d {

// AUD-29 (A29-07): while XMem remaps a 64-KiB slot the slot is a placeholder for a moment, and a read of it through
// ReadProcessMemory or VirtualQuery fails although the console would read the previous or the new page. A failed read
// or query is repeated by XMem under its shared lock, which no remap holds while a slot is a placeholder. Before, the
// binding or refresh that read it failed and counted a safety-net fault; a first fix that waited for the remap and then
// read without the lock still failed when the next remap of the slot began in between (the A29-07 test).
inline BOOL ReadGuestMemory(const void* source, void* destination, SIZE_T bytes, SIZE_T* read) noexcept {
    if (ReadProcessMemory(GetCurrentProcess(), source, destination, bytes, read)) return TRUE;
    return XMemReadGuestMemory(source, destination, bytes, read);
}

inline bool QueryGuestRegion(const void* address, MEMORY_BASIC_INFORMATION* info) noexcept {
    if (VirtualQuery(address, info, sizeof(*info)) == sizeof(*info) && info->State == MEM_COMMIT) return true;
    return XMemQueryGuestRegion(address, info) != FALSE;
}

} // namespace xsx::d3d
