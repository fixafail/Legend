#pragma once

// PKT-33 (RA N-01, plan item D): the reporting loop safety net.
//
// A translated loop runs as often as the guest program says. Only to protect the host GPU from a timeout (TDR) when
// a translation error or a missing host feature keeps a loop from ending, each loop counts its iterations; one that
// passes kNetLoopCap stops, and the shader writes a record into the report buffer. The host reads the buffer, logs
// every record and counts it in the telemetry as a safety-net event: a run with an event is not valid. No result is
// ever changed without such a record.
//
// Report buffer (raw UAV in descriptor slot kNetReportHeapSlot of every shader-visible CBV/SRV/UAV heap):
//   bytes 0..15   uint4 header: x = number of records written (may exceed kNetReportCapacity),
//                 y = logical size of the largest shader-visible CBV/SRV/UAV heap (written by the host), z, w = 0
//   bytes 16..    kNetReportCapacity records of uint4 { shader id, site (guest program dword offset), kind, count }
//
// The slot lies directly behind the _xsx_va_dir range 960000..999997 (kVaDirSlotEnd 999998 is exclusive); D3D12
// shader-visible heaps of this runtime always have 1,000,000 descriptors (CreateDescriptorHeap reports a smaller one).

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace xsx::shader {

inline constexpr std::uint32_t kNetReportHeapSlot = 999999u;
// PKT-33 (RA N-02): a null raw UAV the shader uses in place of a descriptor index nothing can serve (reported).
inline constexpr std::uint32_t kNetNullHeapSlot = 999998u;
// The host folds logical descriptor slots past kHeapNativeCap into [kHeapFoldKeep, kHeapNativeCap)
// (d3d12_placed_heap_watch.h FoldPlacedDescriptorSlot); the translated shaders fold the same way.
inline constexpr std::uint32_t kHeapNativeCap = 960000u;
inline constexpr std::uint32_t kHeapFoldKeep = 393216u;
// Sampler heaps: slots 2040..2047 hold the presets of inline S# static samplers.
inline constexpr std::uint32_t kSamplerPresetFirst = 2040u;
inline constexpr std::uint32_t kNetReportCapacity = 4095u;
inline constexpr std::uint32_t kNetReportBytes = 16u * (kNetReportCapacity + 1u); // 64 KiB
// Far above any loop a guest frame can run legitimately: a thread at 2 GHz that spends a whole 33 ms frame in one
// loop executes about 66 M cycles, so 4 M iterations take every iteration at least 16 cycles.
inline constexpr std::uint32_t kNetLoopCap = 1u << 22;
// PKT-45 (DEC-226): a loop whose body synchronizes the thread group. Run #10at: a 1024-thread compute shader with four
// group synchronizations per iteration hung the GPU (DEVICE_HUNG) long before 4 M iterations, so the net never
// reported which loop it was. 65,536 iterations of a group-wide rendezvous already take a large part of the 2 s TDR
// window; a loop that legitimately needs more would be removed by the driver anyway.
inline constexpr std::uint32_t kNetBarrierLoopCap = 1u << 16;

enum class NetSiteKind : std::uint32_t {
    LoopWithExit = 1u,         // structured loop whose exit was not taken within kNetLoopCap iterations
    LoopWithoutExit = 2u,      // structured loop without any exit (runs until the cap, the lane ends there)
    UavSubDwordCas = 3u,       // compare-exchange loop of a byte/short store through _xsx_va_dir
    UavFloatMinMaxCas = 4u,    // compare-exchange loop of a float min/max atomic through _xsx_va_dir
    TypedMinMaxCas = 5u,       // compare-exchange loop of a typed min/max of opposite signedness
    LdsMinMaxCas = 6u,         // compare-exchange loop of ds_min/ds_max_i32
    RawUavFloatMinMaxCas = 7u, // compare-exchange loop of a float min/max atomic on the raw UAV g_uav0
    HeapIndexOutOfRange = 8u,  // resource descriptor index past every heap (count = the index); null UAV used
    SamplerIndexReserved = 9u, // sampler index on the preset slots or past the heap (count = the index)
    CodePoolOutOfRange = 10u,  // PC-relative global load outside the program's constant pool (count = dword index)
    VaDirMiss = 11u,           // title address no registered buffer holds (count = low 32 address bits); reads 0
    VaDirReadOnlyWrite = 12u,  // write to a title buffer the host keeps without UAV access (count = low 32 bits)
};

const char* NetSiteKindName(std::uint32_t kind) noexcept;

// FNV-1a over the guest program words; the same value is emitted into the shader and computed by the host.
std::uint32_t NetShaderId(std::span<const std::uint32_t> program_words) noexcept;

// The host notes each translated or cached shader once so a record can name it.
void NoteNetShader(std::uint32_t id, std::string_view entry_name, std::string_view cache_key_hex) noexcept;
std::string NetShaderLabel(std::uint32_t id);

} // namespace xsx::shader
