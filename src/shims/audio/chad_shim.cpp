#include "common/audio_engine.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

// Exakte 4-Arg Signatur @ 0x1411D475D (test eax, eax; jne fail -> 0 == OK)
HRESULT WINAPI XDspActivate(void* handle, void* ctx, std::uint32_t flags, void* out_ptr) {
    (void)ctx;
    (void)flags;
    (void)out_ptr;
    return xsx::audio::XDspEngineActivate(handle, true);
}

HRESULT WINAPI XDspDeactivate(void* handle) {
    return xsx::audio::XDspEngineActivate(handle, false);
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

// Exakte 2-Arg Signatur @ 0x144E5B20D: rcx=handle, rdx=cmd
HRESULT WINAPI XDspSubmitCommand(void* handle, const void* cmd) {
    return xsx::audio::XDspEngineSubmit(handle, cmd);
}

} // extern "C"
