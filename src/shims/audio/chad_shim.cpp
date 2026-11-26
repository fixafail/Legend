#include "common/audio_engine.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

// Exakte 4-Arg Signatur @ 0x1411D4720..0x1411D475D (Aufrufer @ 0x14003B97E & 0x1443B3966):
//   rcx = engine_handle, rdx = config (28 B), r8 = status_out, r9 = stream_handle_out
HRESULT WINAPI XDspActivate(void* handle,
                            const void* ctx,
                            xsx::audio::XDspStreamStatus** status_out,
                            void** stream_handle_out) {
    return xsx::audio::XDspEngineActivateStream(handle, ctx, status_out, stream_handle_out);
}

// Exakte 1-Arg Signatur @ 0x141165FD7: rcx = stream_handle
HRESULT WINAPI XDspDeactivate(void* handle) {
    return xsx::audio::XDspEngineDeactivateStream(handle);
}

// Exakte 6-Arg Signatur @ 0x145B5262E:
// rcx=a0, edx=a1, r8d=max_streams, r9d=0x80, [rsp+20]=1, [rsp+28]=&handle_out
HRESULT WINAPI XDspConnectWithMaximumStreamLimit(void* a0,
                                                 std::uint32_t a1,
                                                 std::uint32_t max_streams,
                                                 std::uint32_t flags0,
                                                 std::uint32_t flags1,
                                                 void** handle_out) {
    (void)a0;
    (void)a1;
    (void)flags0;
    (void)flags1;
    if (!handle_out) return E_INVALIDARG;
    return xsx::audio::XDspEngineConnect(max_streams, handle_out);
}

HRESULT WINAPI XDspDisconnect(void* handle) {
    return xsx::audio::XDspEngineDisconnect(handle);
}

// Exakte 3-Arg Signatur @ 0x144E5B200..0x144E5B20D (Aufrufer @ 0x144E5AF74 & 0x1443B3C49):
//   rcx = stream_handle, rdx = const XDspCommand* (32 B), r8 = uint32_t* out_cmd_id
HRESULT WINAPI XDspSubmitCommand(void* handle, const void* cmd, std::uint32_t* out_cmd_id) {
    return xsx::audio::XDspEngineSubmit(handle, cmd, out_cmd_id);
}

} // extern "C"
