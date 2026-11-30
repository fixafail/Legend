#include "common/telemetry.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <vector>

namespace xsx {

namespace {

void InitBlockClocksIfNeeded(TelemetrySharedBlock& b) noexcept {
    b.magic = kTelemetryMagic;
    b.version = kTelemetryVersion;
    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    std::int64_t expected_freq = 0;
    (void)b.qpc_freq.compare_exchange_strong(expected_freq, freq.QuadPart, std::memory_order_acq_rel);
    std::int64_t expected_start = 0;
    if (b.start_qpc.compare_exchange_strong(expected_start, now.QuadPart, std::memory_order_acq_rel)) {
        b.last_1hz_qpc.store(now.QuadPart, std::memory_order_release);
    }
}

struct LocalTelemetryHolder {
    TelemetrySharedBlock fallback{};
    TelemetrySharedBlock* active = nullptr;
    HANDLE shm_handle = nullptr;

    LocalTelemetryHolder() noexcept {
        wchar_t shm_name[256]{};
        const DWORD n = GetEnvironmentVariableW(L"XSX_TELEMETRY_SHM", shm_name, static_cast<DWORD>(std::size(shm_name)));
        if (n > 0u && n < std::size(shm_name)) {
            shm_handle = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name);
            if (shm_handle) {
                void* view = MapViewOfFile(shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TelemetrySharedBlock));
                if (view) {
                    active = static_cast<TelemetrySharedBlock*>(view);
                } else {
                    CloseHandle(shm_handle);
                    shm_handle = nullptr;
                }
            }
        }
        if (!active) {
            active = &fallback;
        }
        InitBlockClocksIfNeeded(*active);
    }

    ~LocalTelemetryHolder() {
        // Bei regulaerem Prozessende (ohne vorheriges Launcher-Timeout) einmalig ausgeben.
        if (active && active->magic == kTelemetryMagic) {
            const bool has_activity =
                active->present_frames.load(std::memory_order_relaxed) > 0u ||
                active->pso_create_calls.load(std::memory_order_relaxed) > 0u ||
                active->draws_executed.load(std::memory_order_relaxed) > 0u ||
                active->draws_skipped.load(std::memory_order_relaxed) > 0u;
            if (has_activity && shm_handle == nullptr) {
                LogTelemetrySummaryOnce("PROCESS_EXIT", active, -1.0);
            }
        }
        if (shm_handle && active && active != &fallback) {
            UnmapViewOfFile(active);
            CloseHandle(shm_handle);
        }
    }
};

LocalTelemetryHolder& GetHolder() noexcept {
    static LocalTelemetryHolder holder;
    return holder;
}

struct Delta1HzSnapshot {
    std::uint64_t ring_idx = 0;
    std::uint64_t frames = 0;
    std::uint64_t draws_exec = 0;
    std::uint64_t draws_skip = 0;
    std::uint64_t disp_exec = 0;
    std::uint64_t disp_skip = 0;
    std::uint64_t veh_mon = 0;
    std::uint64_t veh_mwait = 0;
    std::uint64_t veh_clz = 0;
    std::uint64_t veh_clwb = 0;
};

std::mutex g_1hz_mutex;
Delta1HzSnapshot g_prev_1hz{};

} // namespace

XSX_CORE_API TelemetrySharedBlock& GlobalTelemetry() noexcept {
    return *GetHolder().active;
}

XSX_CORE_API void ResetGlobalTelemetry() noexcept {
    auto& b = GlobalTelemetry();
    std::memset(static_cast<void*>(&b), 0, sizeof(TelemetrySharedBlock));
    InitBlockClocksIfNeeded(b);
    std::lock_guard<std::mutex> lk(g_1hz_mutex);
    g_prev_1hz = Delta1HzSnapshot{};
}

XSX_CORE_API void* CreateTelemetrySharedMemory(const std::wstring& mapping_name,
                                               TelemetrySharedBlock** out_view) noexcept {
    if (out_view) *out_view = nullptr;
    if (mapping_name.empty()) return nullptr;
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(sizeof(TelemetrySharedBlock)), mapping_name.c_str());
    if (!h) return nullptr;
    void* view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TelemetrySharedBlock));
    if (!view) {
        CloseHandle(h);
        return nullptr;
    }
    std::memset(view, 0, sizeof(TelemetrySharedBlock));
    auto* blk = static_cast<TelemetrySharedBlock*>(view);
    InitBlockClocksIfNeeded(*blk);
    if (out_view) *out_view = blk;
    return h;
}

XSX_CORE_API void CloseTelemetrySharedMemory(void* mapping_handle,
                                             TelemetrySharedBlock* view) noexcept {
    if (view) {
        UnmapViewOfFile(view);
    }
    if (mapping_handle) {
        CloseHandle(static_cast<HANDLE>(mapping_handle));
    }
}

XSX_CORE_API std::int64_t QueryQpcNow() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

XSX_CORE_API std::uint64_t QpcDeltaToNs(std::int64_t delta_ticks) noexcept {
    if (delta_ticks <= 0) return 0ULL;
    std::int64_t freq = GlobalTelemetry().qpc_freq.load(std::memory_order_relaxed);
    if (freq <= 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart > 0 ? f.QuadPart : 10000000LL;
    }
    const auto udelta = static_cast<std::uint64_t>(delta_ticks);
    const auto ufreq = static_cast<std::uint64_t>(freq);
    const std::uint64_t sec = udelta / ufreq;
    const std::uint64_t rem = udelta % ufreq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / ufreq;
}

XSX_CORE_API FrameTimeStatsMs ComputeFrameTimeStats(const TelemetrySharedBlock& blk,
                                                    std::uint64_t since_ring_index,
                                                    bool use_lifetime_avg) noexcept {
    FrameTimeStatsMs out{};
    const std::uint64_t write_pos = blk.frame_ring_write.load(std::memory_order_acquire);
    if (write_pos == 0u || write_pos <= since_ring_index) {
        return out;
    }
    const std::uint64_t avail = write_pos - since_ring_index;
    const std::uint64_t count = (std::min<std::uint64_t>)(avail, kFrameTimeRingCapacity);
    const std::uint64_t start = write_pos - count;

    std::vector<std::uint64_t> samples;
    samples.reserve(static_cast<std::size_t>(count));
    std::uint64_t window_sum_ns = 0ULL;
    for (std::uint64_t i = start; i < write_pos; ++i) {
        const std::uint64_t ns = blk.frame_ring_ns[i & (kFrameTimeRingCapacity - 1u)].load(std::memory_order_relaxed);
        if (ns > 0ULL) {
            samples.push_back(ns);
            window_sum_ns += ns;
        }
    }
    if (samples.empty()) return out;

    std::sort(samples.begin(), samples.end());
    const std::size_t p99_idx = ((samples.size() * 99u + 99u) / 100u) - 1u;
    out.p99_ms = static_cast<double>(samples[(std::min)(p99_idx, samples.size() - 1u)]) / 1.0e6;
    out.sample_count = samples.size();

    if (use_lifetime_avg) {
        const std::uint64_t total_iv = blk.frame_intervals.load(std::memory_order_relaxed);
        const std::uint64_t total_ns = blk.frame_time_ns_total.load(std::memory_order_relaxed);
        out.avg_ms = (total_iv > 0u) ? (static_cast<double>(total_ns) / static_cast<double>(total_iv) / 1.0e6)
                                     : (static_cast<double>(window_sum_ns) / static_cast<double>(samples.size()) / 1.0e6);
    } else {
        out.avg_ms = static_cast<double>(window_sum_ns) / static_cast<double>(samples.size()) / 1.0e6;
    }
    return out;
}

XSX_CORE_API void RecordPresentFrameTick() noexcept {
    auto& b = GlobalTelemetry();
    const std::int64_t now = QueryQpcNow();
    b.present_frames.fetch_add(1u, std::memory_order_relaxed);
    const std::int64_t prev = b.last_present_qpc.exchange(now, std::memory_order_acq_rel);
    if (prev > 0 && now > prev) {
        const std::uint64_t dt_ns = QpcDeltaToNs(now - prev);
        b.frame_intervals.fetch_add(1u, std::memory_order_relaxed);
        b.frame_time_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
        const std::uint64_t slot = b.frame_ring_write.fetch_add(1u, std::memory_order_acq_rel);
        b.frame_ring_ns[slot & (kFrameTimeRingCapacity - 1u)].store(dt_ns, std::memory_order_release);
    }
    MaybeTick1Hz();
}

XSX_CORE_API void MaybeTick1Hz() noexcept {
    auto& b = GlobalTelemetry();
    const std::int64_t freq = b.qpc_freq.load(std::memory_order_relaxed);
    if (freq <= 0) return;
    const std::int64_t now = QueryQpcNow();
    std::int64_t last = b.last_1hz_qpc.load(std::memory_order_relaxed);
    if (now - last < freq) return;
    if (!b.last_1hz_qpc.compare_exchange_strong(last, now, std::memory_order_acq_rel)) {
        return;
    }

    const double dt_s = (std::max)(0.001, static_cast<double>(now - last) / static_cast<double>(freq));
    const double up_s = static_cast<double>(now - b.start_qpc.load(std::memory_order_relaxed)) / static_cast<double>(freq);

    Delta1HzSnapshot cur{};
    cur.ring_idx = b.frame_ring_write.load(std::memory_order_acquire);
    cur.frames = b.present_frames.load(std::memory_order_relaxed);
    cur.draws_exec = b.draws_executed.load(std::memory_order_relaxed) +
                     b.mesh_dispatches_executed.load(std::memory_order_relaxed);
    cur.draws_skip = b.draws_skipped.load(std::memory_order_relaxed) +
                     b.mesh_dispatches_skipped.load(std::memory_order_relaxed);
    cur.disp_exec = b.dispatches_executed.load(std::memory_order_relaxed);
    cur.disp_skip = b.dispatches_skipped.load(std::memory_order_relaxed);
    cur.veh_mon = b.veh_monitorx.load(std::memory_order_relaxed);
    cur.veh_mwait = b.veh_mwaitx.load(std::memory_order_relaxed);
    cur.veh_clz = b.veh_clzero.load(std::memory_order_relaxed);
    cur.veh_clwb = b.veh_clwb.load(std::memory_order_relaxed);

    Delta1HzSnapshot prev{};
    {
        std::lock_guard<std::mutex> lk(g_1hz_mutex);
        prev = g_prev_1hz;
        g_prev_1hz = cur;
    }

    const FrameTimeStatsMs ft = ComputeFrameTimeStats(b, prev.ring_idx, false);
    const std::uint64_t d_frames = (cur.frames >= prev.frames) ? (cur.frames - prev.frames) : 0u;
    const std::uint64_t d_dexec = (cur.draws_exec >= prev.draws_exec) ? (cur.draws_exec - prev.draws_exec) : 0u;
    const std::uint64_t d_dskip = (cur.draws_skip >= prev.draws_skip) ? (cur.draws_skip - prev.draws_skip) : 0u;
    const double draws_pf_exec = d_frames > 0u ? (static_cast<double>(d_dexec) / static_cast<double>(d_frames)) : 0.0;
    const double draws_pf_skip = d_frames > 0u ? (static_cast<double>(d_dskip) / static_cast<double>(d_frames)) : 0.0;

    const double mon_s = static_cast<double>(cur.veh_mon - prev.veh_mon) / dt_s;
    const double mw_s = static_cast<double>(cur.veh_mwait - prev.veh_mwait) / dt_s;
    const double clz_s = static_cast<double>(cur.veh_clz - prev.veh_clz) / dt_s;
    const double clwb_s = static_cast<double>(cur.veh_clwb - prev.veh_clwb) / dt_s;

    char line[512]{};
    std::snprintf(
        line, sizeof(line),
        "[1Hz t=%.1fs] frames=%llu (+%llu, avg=%.2fms p99=%.2fms) | draws/f=%.1f/%.1f (tot %llu/%llu) "
        "disp=%llu/%llu | pso=%llu/%llu/%llu (%.1fms) | shd=%llu+%lluc (%.1fms, drop=%llu/%llu) | "
        "veh/s[mon=%.0f mw=%.0f clz=%.0f clwb=%.0f] | dev_rem=%llu | mesh=%llu/%llu indirect=%llu/%llu async=%llu/%llu",
        up_s,
        static_cast<unsigned long long>(cur.frames),
        static_cast<unsigned long long>(d_frames),
        ft.avg_ms, ft.p99_ms,
        draws_pf_exec, draws_pf_skip,
        static_cast<unsigned long long>(cur.draws_exec),
        static_cast<unsigned long long>(cur.draws_skip),
        static_cast<unsigned long long>(cur.disp_exec),
        static_cast<unsigned long long>(cur.disp_skip),
        static_cast<unsigned long long>(b.psos_native.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.psos_dummy.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.psos_failed.load(std::memory_order_relaxed)),
        static_cast<double>(b.pso_create_ns_total.load(std::memory_order_relaxed)) / 1.0e6,
        static_cast<unsigned long long>(b.shaders_compiled.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.shaders_cache_hits.load(std::memory_order_relaxed)),
        static_cast<double>(b.shader_compile_ns_total.load(std::memory_order_relaxed)) / 1.0e6,
        static_cast<unsigned long long>(b.dropped_instructions_total.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.shaders_with_dropped_insts.load(std::memory_order_relaxed)),
        mon_s, mw_s, clz_s, clwb_s,
        static_cast<unsigned long long>(b.device_removed_count.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.mesh_dispatches_executed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.mesh_dispatches_skipped.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.indirect_executed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.indirect_skipped.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.async_pso_completed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(b.async_pso_queued.load(std::memory_order_relaxed)));
    XSX_LOG_INFO("TELEM", line);
}

XSX_CORE_API std::string FormatTelemetrySummary(const TelemetrySharedBlock& b,
                                                const char* reason_tag,
                                                double override_elapsed_s) {
    double elapsed_s = override_elapsed_s;
    if (elapsed_s <= 0.0) {
        const std::int64_t freq = b.qpc_freq.load(std::memory_order_relaxed);
        const std::int64_t st = b.start_qpc.load(std::memory_order_relaxed);
        const std::int64_t now = QueryQpcNow();
        elapsed_s = (freq > 0 && now > st) ? (static_cast<double>(now - st) / static_cast<double>(freq)) : 0.001;
    }
    elapsed_s = (std::max)(0.001, elapsed_s);

    const FrameTimeStatsMs ft = ComputeFrameTimeStats(b, 0u, true);
    const std::uint64_t frames = b.present_frames.load(std::memory_order_relaxed);
    const std::uint64_t dexec = b.draws_executed.load(std::memory_order_relaxed) +
                                b.mesh_dispatches_executed.load(std::memory_order_relaxed);
    const std::uint64_t dskip = b.draws_skipped.load(std::memory_order_relaxed) +
                                b.mesh_dispatches_skipped.load(std::memory_order_relaxed);
    const std::uint64_t cexec = b.dispatches_executed.load(std::memory_order_relaxed);
    const std::uint64_t cskip = b.dispatches_skipped.load(std::memory_order_relaxed);
    const std::uint64_t iexec = b.indirect_executed.load(std::memory_order_relaxed);
    const std::uint64_t iskip = b.indirect_skipped.load(std::memory_order_relaxed);

    const double draws_pf_exec = frames > 0u ? (static_cast<double>(dexec) / static_cast<double>(frames)) : 0.0;
    const double draws_pf_skip = frames > 0u ? (static_cast<double>(dskip) / static_cast<double>(frames)) : 0.0;
    const double shd_ms = static_cast<double>(b.shader_compile_ns_total.load(std::memory_order_relaxed)) / 1.0e6;
    const double pso_ms = static_cast<double>(b.pso_create_ns_total.load(std::memory_order_relaxed)) / 1.0e6;

    const std::uint64_t v_mon = b.veh_monitorx.load(std::memory_order_relaxed);
    const std::uint64_t v_mw = b.veh_mwaitx.load(std::memory_order_relaxed);
    const std::uint64_t v_clz = b.veh_clzero.load(std::memory_order_relaxed);
    const std::uint64_t v_clwb = b.veh_clwb.load(std::memory_order_relaxed);

    std::ostringstream os;
    char buf[640]{}; // AUD-27: the safety-net rows exceed 256 characters
    os << "=== XSX Runtime Telemetry Summary (" << (reason_tag ? reason_tag : "RUN_END") << ") ===\n";
    std::snprintf(buf, sizeof(buf), "  %-42s | %8.2f s (%llu PresentX frames)\n",
                  "Elapsed / Frames", elapsed_s, static_cast<unsigned long long>(frames));
    os << buf;
    std::snprintf(buf, sizeof(buf), "  %-42s | avg=%.2f ms | p99=%.2f ms (n=%llu)\n",
                  "Frame-Time (PresentX)", ft.avg_ms, ft.p99_ms,
                  static_cast<unsigned long long>(ft.sample_count));
    os << buf;
    std::snprintf(buf, sizeof(buf), "  %-42s | exec=%.2f/f (%llu) | skip=%.2f/f (%llu)\n",
                  "Draws per Frame (executed / skipped)", draws_pf_exec,
                  static_cast<unsigned long long>(dexec), draws_pf_skip,
                  static_cast<unsigned long long>(dskip));
    os << buf;
    std::snprintf(buf, sizeof(buf), "  %-42s | dispatch=%llu/%llu | indirect=%llu/%llu\n",
                  "Compute & ExecuteIndirect (exec / skip)",
                  static_cast<unsigned long long>(cexec), static_cast<unsigned long long>(cskip),
                  static_cast<unsigned long long>(iexec), static_cast<unsigned long long>(iskip));
    os << buf;
    std::snprintf(buf, sizeof(buf), "  %-42s | native=%llu | dummy=%llu | failed=%llu\n",
                  "PSOs (native / dummy / failed)",
                  static_cast<unsigned long long>(b.psos_native.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.psos_dummy.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.psos_failed.load(std::memory_order_relaxed)));
    os << buf;
    const std::uint64_t comp_cnt = b.shaders_compiled.load(std::memory_order_relaxed);
    const std::uint64_t pso_calls = b.pso_create_calls.load(std::memory_order_relaxed);
    const double shd_avg_ms = comp_cnt > 0u ? (shd_ms / static_cast<double>(comp_cnt)) : 0.0;
    const double pso_avg_ms = pso_calls > 0u ? (pso_ms / static_cast<double>(pso_calls)) : 0.0;

    std::snprintf(buf, sizeof(buf),
                  "  %-42s | shader=%.2f ms (avg %.2f ms, comp=%llu, cache=%llu, fail=%llu) | pso=%.2f ms (avg %.2f ms)\n",
                  "Compile & PSO Thread-Time",
                  shd_ms, shd_avg_ms,
                  static_cast<unsigned long long>(comp_cnt),
                  static_cast<unsigned long long>(b.shaders_cache_hits.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.shaders_failed.load(std::memory_order_relaxed)),
                  pso_ms, pso_avg_ms);
    os << buf;
    std::snprintf(buf, sizeof(buf), "  %-42s | dropped_insts=%llu | affected_shaders=%llu\n",
                  "Shader Dropped Instructions",
                  static_cast<unsigned long long>(b.dropped_instructions_total.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.shaders_with_dropped_insts.load(std::memory_order_relaxed)));
    os << buf;
    std::snprintf(buf, sizeof(buf),
                  "  %-42s | MONITORX=%.1f/s (%llu) MWAITX=%.1f/s (%llu) CLZERO=%.1f/s (%llu) CLWB=%.1f/s (%llu)\n",
                  "VEH Hits/s (total)",
                  static_cast<double>(v_mon) / elapsed_s, static_cast<unsigned long long>(v_mon),
                  static_cast<double>(v_mw) / elapsed_s, static_cast<unsigned long long>(v_mw),
                  static_cast<double>(v_clz) / elapsed_s, static_cast<unsigned long long>(v_clz),
                  static_cast<double>(v_clwb) / elapsed_s, static_cast<unsigned long long>(v_clwb));
    os << buf;
    std::snprintf(buf, sizeof(buf),
                  "  %-42s | draw_skip=%llu dummy_pso=%llu soft_assert=%llu fmt_san=%llu topo_approx=%llu xma2_sil=%llu\n",
                  "Workaround Counters",
                  static_cast<unsigned long long>(b.workaround_draw_skip.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.workaround_dummy_pso.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.workaround_soft_assert_skip.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.workaround_format_sanitize.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.workaround_topology_approx.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.workaround_xma2_silence.load(std::memory_order_relaxed)));
    os << buf;
    std::snprintf(buf, sizeof(buf),
                  "  %-42s | cached=%llu mips_detiled=%llu hits=%llu gpu_auth=%llu sfs_clamp=%llu\n",
                  "UMA Texture Cache (PKT-21)",
                  static_cast<unsigned long long>(b.uma_textures_cached.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.uma_mips_detiled.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.uma_cache_hits.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.uma_gpu_auth_binds.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.uma_sfs_clamped_views.load(std::memory_order_relaxed)));
    os << buf;
    std::snprintf(buf, sizeof(buf),
                  "  %-42s | plib_hit=%llu store=%llu flush=%llu | async=%llu/%llu sf=%llu | ram_patch[clz=%llu mon=%llu mw=%llu] | bind_holds=%llu\n",
                  "Async PSO, PLib & Zen Patch (PKT-22)",
                  static_cast<unsigned long long>(b.plib_hits.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.plib_stores.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.plib_flushes.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.async_pso_completed.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.async_pso_queued.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.shader_single_flight_hits.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.zen_patched_clzero.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.zen_patched_monitorx.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.zen_patched_mwaitx.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.async_pso_bind_holds.load(std::memory_order_relaxed)));
    os << buf;
    std::snprintf(buf, sizeof(buf),
                  "  %-42s | ensure_open=%llu folded_collisions=%llu plib_rejects=%llu sampler_clamps=%llu cpp_exceptions=%llu\n",
                  "Diagnostics (DEC-197)",
                  static_cast<unsigned long long>(b.ensure_open_reopens.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.folded_heap_collisions.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.plib_load_rejects.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.sampler_heap_clamps.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(b.cpp_exceptions.load(std::memory_order_relaxed)));
    os << buf;
    {
        const auto unresolved = b.net_unresolved_bindings.load(std::memory_order_relaxed);
        const auto dropped = b.net_dropped_gpu_work.load(std::memory_order_relaxed);
        const auto incoherent = b.net_incoherent_backings.load(std::memory_order_relaxed);
        const auto loop_trips = b.net_shader_loop_trips.load(std::memory_order_relaxed);
        const auto reports_lost = b.net_shader_reports_lost.load(std::memory_order_relaxed);
        const auto pso_throws = b.pso_build_exceptions.load(std::memory_order_relaxed);
        const auto address_faults = b.net_shader_address_faults.load(std::memory_order_relaxed);
        const auto placed_copies = b.net_incoherent_placed_copies.load(std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf),
                      "  %-42s | %s unresolved_bindings=%llu dropped_gpu_work=%llu incoherent_backings=%llu "
                      "shader_loop_trips=%llu shader_reports_lost=%llu pso_build_exceptions=%llu shader_address_faults=%llu\n"
                      "  %-42s | placed_private_copies=%llu other=%llu (M-04 remainder: no zero-copy for these buffers)\n",
                      "Safety nets (PKT-27+)",
                      (unresolved || dropped || incoherent || loop_trips || reports_lost || pso_throws || address_faults) ? "RUN INVALID" : "clean",
                      static_cast<unsigned long long>(unresolved), static_cast<unsigned long long>(dropped),
                      static_cast<unsigned long long>(incoherent), static_cast<unsigned long long>(loop_trips),
                      static_cast<unsigned long long>(reports_lost), static_cast<unsigned long long>(pso_throws),
                      static_cast<unsigned long long>(address_faults), "  of which incoherent_backings",
                      static_cast<unsigned long long>(placed_copies),
                      static_cast<unsigned long long>(incoherent > placed_copies ? incoherent - placed_copies : 0u));
        os << buf;
        std::snprintf(buf, sizeof(buf),
                      "  %-42s | root_cbv_copies=%llu root_staged_bytes=%llu stale_views_nulled=%llu held_retire_signals=%llu "
                      "retire_signal_failures=%llu upload_mirror_bytes=%llu upload_mirror_ms=%llu\n",
                      "Informational (PKT-27+)",
                      static_cast<unsigned long long>(b.root_cbv_aligned_copies.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.root_view_staged_bytes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.stale_views_nulled.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.retirement_signals_held.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.retirement_signal_failures.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.upload_mirror_bytes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.upload_mirror_ns.load(std::memory_order_relaxed) / 1000000u));
        os << buf;
        std::snprintf(buf, sizeof(buf),
                      "  %-42s | live_remaps=%llu remap_retries=%llu freed_mapped=%llu above_40bit=%llu clzero_faults=%llu "
                      "pending_map_stages=%llu remapped_uses=%llu reimported=%llu\n",
                      "Memory mapping (PKT-29)",
                      static_cast<unsigned long long>(b.xmem_live_remaps.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.xmem_remap_retries.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.xmem_freed_mapped_pages.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.xmem_above_gpu_limit.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.veh_clzero_faults.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.pending_mapping_stages.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.remapped_resource_uses.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.remapped_backings_retired.load(std::memory_order_relaxed)));
        os << buf;
        std::snprintf(buf, sizeof(buf), "  %-42s | first_bind_wait_max=%llu ms first_binds_over_1s=%llu\n",
                      "Pipeline first binds (PKT-31)",
                      static_cast<unsigned long long>(b.first_bind_wait_max_ms.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(b.first_binds_over_1s.load(std::memory_order_relaxed)));
        os << buf;
        const auto trims = b.uma_mip_trims.load(std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf), "  %-42s | %s mip_trims=%llu (DEC-200 texture budget)\n",
                      "Quality reductions (user decision)", trims ? "REDUCED" : "none",
                      static_cast<unsigned long long>(trims));
        os << buf;
    }
    std::snprintf(buf, sizeof(buf), "  %-42s | %llu (last_hr=0x%08X)\n",
                  "Device-Removed / TDR",
                  static_cast<unsigned long long>(b.device_removed_count.load(std::memory_order_relaxed)),
                  b.last_device_removed_hr.load(std::memory_order_relaxed));
    os << buf;
    os << "===============================================================";
    return os.str();
}

XSX_CORE_API void LogTelemetrySummaryOnce(const char* reason_tag,
                                          const TelemetrySharedBlock* opt_blk,
                                          double override_elapsed_s) noexcept {
    TelemetrySharedBlock& mutable_ref = opt_blk ? *const_cast<TelemetrySharedBlock*>(opt_blk) : GlobalTelemetry();
    std::uint32_t expected = 0u;
    if (!mutable_ref.summary_logged.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
        return;
    }
    const std::string table = FormatTelemetrySummary(mutable_ref, reason_tag, override_elapsed_s);
    std::istringstream iss(table);
    std::string row;
    while (std::getline(iss, row)) {
        if (!row.empty() && row.back() == '\r') row.pop_back();
        if (!row.empty()) {
            XSX_LOG_INFO("TELEM", row);
        }
    }
}

} // namespace xsx
