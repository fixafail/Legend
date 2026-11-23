#include "common/logger.h"

#include <windows.h>

extern "C" {

HRESULT WINAPI GameInputCreate(void** game_input_out) {
    XSX_LOG_STUB("GameInput.dll", "GameInputCreate");
    if (game_input_out) {
        *game_input_out = nullptr;
    }
    return E_NOTIMPL;
}

} // extern "C"
