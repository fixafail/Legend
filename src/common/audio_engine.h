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

// Scarlett chad.dll per-stream status block allocated by XDspActivate (*status_out in R8 @
// 0x14003B969..7E & 0x1443B393A..66), valid until XDspDeactivate / XDspDisconnect, and polled
// by the title's DSP worker (@ 0x144E5AD49..5D & 0x1443B3D39..67):
//   +0x00: last submitted command ID
//   +0x04: last completed command ID
//   +0x08: active/in-flight flags (0 when idle)
//   +0x0C: error code (0 == S_OK; non-zero triggers stream reset)
struct alignas(16) XDspStreamStatus {
    std::uint32_t submitted_cmd_id = 0u;
    std::uint32_t completed_cmd_id = 0u;
    std::uint32_t active_flags = 0u;
    std::int32_t error_code = 0;
    std::uint32_t reserved[12]{};
};
static_assert(sizeof(XDspStreamStatus) == 64u, "XDspStreamStatus must be 64 bytes");

// 32-byte command packet passed to XDspSubmitCommand (@ 0x144E5AF50..74 & 0x1443B3C25..49).
struct XDspCommand {
    float params[2];
    const void* input_buffer;
    void* output_buffer;
    std::uint64_t reserved;
};
static_assert(sizeof(XDspCommand) == 32u, "XDspCommand must be 32 bytes");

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
XSX_CORE_API HRESULT XDspEngineActivateStream(void* engine_handle,
                                              const void* config,
                                              XDspStreamStatus** status_out,
                                              void** stream_handle_out) noexcept;
XSX_CORE_API HRESULT XDspEngineDeactivateStream(void* stream_or_engine_handle) noexcept;
XSX_CORE_API HRESULT XDspEngineSubmit(void* stream_or_engine_handle,
                                      const void* cmd,
                                      std::uint32_t* out_cmd_id = nullptr) noexcept;

XSX_CORE_API void AudioGetTelemetry(XsxAudioTelemetry* out) noexcept;

} // namespace xsx::audio
