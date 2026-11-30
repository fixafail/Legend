#pragma once

#include "common/logger.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace xsx {

inline constexpr std::uint32_t kTelemetryMagic = 0x58535854u; // "XSXT"
inline constexpr std::uint32_t kTelemetryVersion = 3u;
inline constexpr std::size_t kFrameTimeRingCapacity = 4096u;

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) TelemetrySharedBlock {
    std::uint32_t magic = kTelemetryMagic;
    std::uint32_t version = kTelemetryVersion;
    std::atomic<std::int64_t> start_qpc{0};
    std::atomic<std::int64_t> qpc_freq{0};
    std::atomic<std::int64_t> last_1hz_qpc{0};
    std::atomic<std::int64_t> last_present_qpc{0};

    // Frame-Timing um PresentX
    std::atomic<std::uint64_t> present_frames{0};
    std::atomic<std::uint64_t> frame_intervals{0};
    std::atomic<std::uint64_t> frame_time_ns_total{0};
    std::atomic<std::uint64_t> frame_ring_write{0};
    std::atomic<std::uint64_t> frame_ring_ns[kFrameTimeRingCapacity]{};

    // Draws / Dispatches / Indirect / Mesh
    std::atomic<std::uint64_t> draws_executed{0};
    std::atomic<std::uint64_t> draws_skipped{0};
    std::atomic<std::uint64_t> dispatches_executed{0};
    std::atomic<std::uint64_t> dispatches_skipped{0};
    std::atomic<std::uint64_t> indirect_executed{0};
    std::atomic<std::uint64_t> indirect_skipped{0};
    std::atomic<std::uint64_t> mesh_dispatches_executed{0};
    std::atomic<std::uint64_t> mesh_dispatches_skipped{0};

    // PSOs & Shader-Pipeline
    std::atomic<std::uint64_t> psos_native{0};
    std::atomic<std::uint64_t> psos_dummy{0};
    std::atomic<std::uint64_t> psos_failed{0};
    std::atomic<std::uint64_t> pso_create_calls{0};
    std::atomic<std::uint64_t> pso_create_ns_total{0};

    std::atomic<std::uint64_t> shaders_compiled{0};
    std::atomic<std::uint64_t> shaders_cache_hits{0};
    std::atomic<std::uint64_t> shaders_failed{0};
    std::atomic<std::uint64_t> shader_compile_ns_total{0};
    std::atomic<std::uint64_t> dropped_instructions_total{0};
    std::atomic<std::uint64_t> shaders_with_dropped_insts{0};

    // VEH-Treffer je Instruktionstyp
    std::atomic<std::uint64_t> veh_monitorx{0};
    std::atomic<std::uint64_t> veh_mwaitx{0};
    std::atomic<std::uint64_t> veh_clzero{0};
    std::atomic<std::uint64_t> veh_clwb{0};

    // Workaround-Zaehler (jeder mit festem Abbaupfad)
    std::atomic<std::uint64_t> workaround_draw_skip{0};
    std::atomic<std::uint64_t> workaround_dummy_pso{0};
    std::atomic<std::uint64_t> workaround_soft_assert_skip{0};
    std::atomic<std::uint64_t> workaround_format_sanitize{0};
    std::atomic<std::uint64_t> workaround_topology_approx{0};
    std::atomic<std::uint64_t> workaround_xma2_silence{0};

    // UMA-Textur-Cache & gfx10-Detiler (PKT-21)
    std::atomic<std::uint64_t> uma_textures_cached{0};
    std::atomic<std::uint64_t> uma_mips_detiled{0};
    std::atomic<std::uint64_t> uma_cache_hits{0};
    std::atomic<std::uint64_t> uma_gpu_auth_binds{0};
    std::atomic<std::uint64_t> uma_sfs_clamped_views{0};
    // PKT-28 (L-06): bound textures whose stored top mip the DEC-200 budget removed. A quality reduction that needs a
    // decision of the user; reported, never silent.
    std::atomic<std::uint64_t> uma_mip_trims{0};

    // Async-PSO-Pool, PipelineLibrary & In-RAM Zen-ISA-Patch (PKT-22)
    std::atomic<std::uint64_t> plib_hits{0};
    std::atomic<std::uint64_t> plib_stores{0};
    std::atomic<std::uint64_t> plib_flushes{0};
    std::atomic<std::uint64_t> async_pso_queued{0};
    std::atomic<std::uint64_t> async_pso_completed{0};
    std::atomic<std::uint64_t> async_pso_bind_holds{0};  // bind waits that held queued PSO work back
    std::atomic<std::uint64_t> shader_single_flight_hits{0};
    std::atomic<std::uint64_t> zen_patched_clzero{0};
    std::atomic<std::uint64_t> zen_patched_monitorx{0};
    std::atomic<std::uint64_t> zen_patched_mwaitx{0};

    // Device-Removed / TDR
    std::atomic<std::uint64_t> device_removed_count{0};
    std::atomic<std::uint32_t> last_device_removed_hr{0};
    // Diagnostics that count every event instead of stopping after a few log lines (DEC-197)
    std::atomic<std::uint64_t> ensure_open_reopens{0};      // closed command lists the shim reopened itself
    std::atomic<std::uint64_t> folded_heap_collisions{0};   // two logical descriptors on one folded native slot
    std::atomic<std::uint64_t> plib_load_rejects{0};        // indexed pipeline library entries the driver refused
    std::atomic<std::uint64_t> sampler_heap_clamps{0};      // shader-visible sampler heaps capped at 2048
    std::atomic<std::uint64_t> cpp_exceptions{0};           // first-chance C++ exceptions the launcher saw
    // Safety nets (PKT-27 and later). Each counts a fault that was caught before it reached the GPU instead of
    // changing the result silently. A run with any net above zero is invalid; every trigger is investigated.
    std::atomic<std::uint64_t> net_unresolved_bindings{0};  // title GPU addresses nothing could serve, bound as null
    std::atomic<std::uint64_t> net_dropped_gpu_work{0};     // GPU work without any valid target (reported, not run)
    std::atomic<std::uint64_t> net_incoherent_backings{0};  // guest memory backed by a private copy, not zero-copy
    std::atomic<std::uint64_t> net_incoherent_placed_copies{0}; // AUD-27 (M-04): of these, placed DEFAULT buffers over title pages
    std::atomic<std::uint64_t> net_shader_loop_trips{0};    // PKT-33: shader loops stopped at the TDR cap (records)
    std::atomic<std::uint64_t> net_shader_reports_lost{0};  // PKT-33: trips beyond the report buffer (no record)
    std::atomic<std::uint64_t> net_shader_address_faults{0}; // AUD-33: shader records of kinds 8..12 (heap, va_dir)
    std::atomic<std::uint64_t> pso_build_exceptions{0};     // AUD-31: pipeline builds that threw (pipeline fails)
    // Informational counters of PKT-27 (not faults).
    std::atomic<std::uint64_t> root_cbv_aligned_copies{0};  // unaligned root CBVs copied on the GPU before a draw
    std::atomic<std::uint64_t> root_view_staged_bytes{0};   // title bytes staged for root CBV/SRV bindings
    // Informational counters of PKT-28 (not faults).
    std::atomic<std::uint64_t> stale_views_nulled{0};       // native slots of released views written as null views
    std::atomic<std::uint64_t> retirement_signals_held{0};  // snapshot signals placed behind held queue work
    std::atomic<std::uint64_t> retirement_signal_failures{0}; // AUD-28: retirement signals the queue refused
    std::atomic<std::uint64_t> upload_mirror_bytes{0};      // AUD-27 (M-04): title bytes synced into placed upload buffers
    std::atomic<std::uint64_t> upload_mirror_ns{0};         // AUD-27 (M-04): time spent comparing and syncing them
    // Informational counters of PKT-29 (not faults).
    std::atomic<std::uint64_t> xmem_live_remaps{0};         // mapped 64-KiB slots that got another page or none
    std::atomic<std::uint64_t> xmem_remap_retries{0};       // CPU accesses retried after racing a remap of their slot
    std::atomic<std::uint64_t> xmem_freed_mapped_pages{0};  // slots unmapped because their page was freed (AWE rule)
    std::atomic<std::uint64_t> xmem_above_gpu_limit{0};     // guest regions the title placed above the 40-bit GPU limit
    std::atomic<std::uint64_t> veh_clzero_faults{0};        // CLZERO lines that were not writable (raised to the title)
    std::atomic<std::uint64_t> pending_mapping_stages{0};   // bindings staged at submission behind a queued page mapping
    std::atomic<std::uint64_t> remapped_resource_uses{0};   // address bindings of placed buffers whose pages were remapped
    std::atomic<std::uint64_t> remapped_backings_retired{0}; // guest-VA buffers re-imported after a remap of their pages
    // Informational counters of PKT-31 (not faults).
    std::atomic<std::uint64_t> first_bind_wait_max_ms{0};   // longest wait of a title thread for a pipeline's first bind
    std::atomic<std::uint64_t> first_binds_over_1s{0};      // first binds that waited a second or longer
    std::atomic<std::uint32_t> summary_logged{0};
    // 0 = idle, 1 = LogDredReportOnce collecting, 2 = DRED flushed to log
    std::atomic<std::uint32_t> dred_collection_state{0};
};
#pragma warning(pop)

static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "64-bit atomics must be lock-free for shared memory");

struct FrameTimeStatsMs {
    double avg_ms = 0.0;
    double p99_ms = 0.0;
    std::uint64_t sample_count = 0;
};

XSX_CORE_API TelemetrySharedBlock& GlobalTelemetry() noexcept;
XSX_CORE_API void ResetGlobalTelemetry() noexcept;

XSX_CORE_API void* CreateTelemetrySharedMemory(const std::wstring& mapping_name,
                                               TelemetrySharedBlock** out_view) noexcept;
XSX_CORE_API void CloseTelemetrySharedMemory(void* mapping_handle,
                                             TelemetrySharedBlock* view) noexcept;

XSX_CORE_API std::int64_t QueryQpcNow() noexcept;
XSX_CORE_API std::uint64_t QpcDeltaToNs(std::int64_t delta_ticks) noexcept;

XSX_CORE_API void RecordPresentFrameTick() noexcept;
XSX_CORE_API void MaybeTick1Hz() noexcept;

XSX_CORE_API FrameTimeStatsMs ComputeFrameTimeStats(const TelemetrySharedBlock& blk,
                                                    std::uint64_t since_ring_index = 0,
                                                    bool use_lifetime_avg = true) noexcept;

XSX_CORE_API std::string FormatTelemetrySummary(const TelemetrySharedBlock& blk,
                                                const char* reason_tag = "RUN_END",
                                                double override_elapsed_s = -1.0);

XSX_CORE_API void LogTelemetrySummaryOnce(const char* reason_tag = "RUN_END",
                                          const TelemetrySharedBlock* opt_blk = nullptr,
                                          double override_elapsed_s = -1.0) noexcept;

} // namespace xsx
