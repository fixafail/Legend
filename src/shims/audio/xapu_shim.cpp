#include "common/audio_engine.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

// Exakte 3-Argument-Signatur aus game_scarlett_master.exe @ 0x1443AEE69:
// rcx=ctx0, rdx=ctx1, r8=&handle_out
HRESULT WINAPI XApuConnect(void* ctx0, void* ctx1, void** handle_out) {
    (void)ctx0;
    (void)ctx1;
    void** target = handle_out ? handle_out : static_cast<void**>(nullptr);
    if (!target) {
        return E_INVALIDARG;
    }
    return xsx::audio::XApuEngineConnect(target);
}

HRESULT WINAPI XApuDisconnect(void* handle) {
    return xsx::audio::XApuEngineDisconnect(handle);
}

HRESULT WINAPI XApuEnqueueCommand(void* handle, const void* cmd, unsigned int flags) {
    return xsx::audio::XApuEngineEnqueue(
        handle, static_cast<const xsx::audio::XApuPacket64*>(cmd), flags);
}

// Exakte 2-Arg Signatur @ 0x144EAA86B: liefert Anzahl Results direkt in EAX
std::uint32_t WINAPI XApuGetResultCount(void* handle, unsigned int queue_index) {
    (void)queue_index;
    return xsx::audio::XApuEngineGetResultCount(handle);
}

// Exakte 2-Arg Signatur @ 0x144EAA89A: kopiert 64-B Result nach result_out
HRESULT WINAPI XApuDequeueResult(void* handle, void* result_out) {
    return xsx::audio::XApuEngineDequeue(
        handle, static_cast<xsx::audio::XApuPacket64*>(result_out));
}

} // extern "C"
