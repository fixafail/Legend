#include "shims/xg_xs/xg_texture_computer.h"
#include "shims/xg_xs/xg_types.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

HRESULT WINAPI XGCreateTextureComputer(const void* desc, void** computer_out) {
    return xsx::xg::CreateTextureComputerObject(
        static_cast<const xsx::xg::XG_RESOURCE_DESC*>(desc),
        computer_out);
}

// Empirisch belegte 3-Parameter-Signatur @ 0x144ECCCA2 (rcx=desc, edx=flags, r8=mode_out)
HRESULT WINAPI XGSuggestSwizzleMode(const void* desc, std::uint32_t flags, std::uint32_t* mode_out) {
    (void)flags;
    if (!desc || !mode_out) {
        return E_INVALIDARG;
    }
    // Lineares Layout (0) fuer maximale D3D12-Kompatibilitaet + Compute-Untiling-Pfad (DEC-023)
    *mode_out = xsx::xg::kXgSwizzleModeLinear;
    return S_OK;
}

} // extern "C"
