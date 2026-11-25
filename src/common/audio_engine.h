#pragma once

#include "common/logger.h"

#include <windows.h>

#include <cstdint>

namespace xsx::audio {

enum class AudioCodecFormat : std::uint32_t {
    PcmFloat32 = 0,
    PcmInt16 = 1,
    ImaAdpcm = 2,
    Xma2Packet = 3,
};

struct XApuPacket64 {
    std::uint32_t words[16];
};
// Prefix of the caller's XApu connection configuration. The shared allocation
// size is in bytes at offset 12, independently of the other queue settings.
struct XApuConnectConfig {
    std::uint32_t settings[3];
    std::uint32_t shared_bytes;
};
static_assert(sizeof(XApuPacket64) == 64u, "XApuPacket64 must be 64 bytes");

struct XsxAudioTelemetry {
    std::uint64_t apu_alloc_count;
    std::uint64_t apu_free_count;
    std::uint64_t apu_bytes_allocated;
    std::uint64_t acp_commands;
    std::uint64_t xapu_commands_enqueued;
    std::uint64_t xapu_results_dequeued;
    std::uint64_t xdsp_commands_submitted;
    std::uint64_t audio_frames_submitted;
    float last_peak_amplitude;
    std::uint32_t xaudio2_active;
    std::uint32_t null_sink_active;
    std::uint32_t shape_context_count;
};

XSX_CORE_API HRESULT ApuHeapCreate(std::uint32_t cached_size, std::uint32_t noncached_size) noexcept;
XSX_CORE_API HRESULT ApuHeapAlloc(void** virtual_addr_out,
                                  std::uint32_t size_bytes,
                                  std::uint32_t alignment) noexcept;
XSX_CORE_API HRESULT ApuHeapFree(void* virtual_addr) noexcept;
XSX_CORE_API bool ApuHeapIsValid(const void* virtual_addr, std::uint32_t alignment) noexcept;
XSX_CORE_API std::uint32_t ApuHeapMapTo32(const void* virtual_addr) noexcept;
XSX_CORE_API void* ApuHeapMapTo64(std::uint32_t apu_addr) noexcept;

XSX_CORE_API HRESULT AcpAllocateShapes(void* shape_struct) noexcept;
XSX_CORE_API HRESULT AcpReleaseShapes() noexcept;
XSX_CORE_API void AcpRecordCommand(std::uint32_t cmd_type) noexcept;

XSX_CORE_API void AudioEnsureStarted() noexcept;
XSX_CORE_API HRESULT AudioSubmitEncodedBuffer(const void* data,
                                              std::uint32_t byte_size,
                                              std::uint32_t channels,
                                              std::uint32_t sample_rate,
                                              AudioCodecFormat codec) noexcept;

XSX_CORE_API HRESULT XApuEngineConnect(void** handle_out) noexcept;
XSX_CORE_API HRESULT XApuEngineConnect(const XApuConnectConfig* config, void** shared_out,
                                       void** handle_out) noexcept;
XSX_CORE_API HRESULT XApuEngineDisconnect(void* handle) noexcept;
XSX_CORE_API HRESULT XApuEngineEnqueue(void* handle, const XApuPacket64* cmd, std::uint32_t flags) noexcept;
XSX_CORE_API std::uint32_t XApuEngineGetResultCount(void* handle) noexcept;
XSX_CORE_API HRESULT XApuEngineDequeue(void* handle, XApuPacket64* out_result) noexcept;

XSX_CORE_API HRESULT XDspEngineConnect(std::uint32_t max_streams, void** handle_out) noexcept;
XSX_CORE_API HRESULT XDspEngineDisconnect(void* handle) noexcept;
XSX_CORE_API HRESULT XDspEngineActivate(void* handle, bool active) noexcept;
XSX_CORE_API HRESULT XDspEngineSubmit(void* handle, const void* cmd) noexcept;

XSX_CORE_API void AudioGetTelemetry(XsxAudioTelemetry* out) noexcept;

} // namespace xsx::audio
