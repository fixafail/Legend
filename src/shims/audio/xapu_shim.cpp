#include "common/audio_engine.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

HRESULT WINAPI XApuConnect(const xsx::audio::XApuConnectConfig* config, void** shared_out, void** handle_out) {
    return xsx::audio::XApuEngineConnect(config, shared_out, handle_out);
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
