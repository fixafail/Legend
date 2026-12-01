#pragma once

#include "shims/d3d12_xs/d3d12_pso_allowlist.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xsx::d3d {

struct D3D12PsoLibraryStats {
    std::uint64_t hits = 0;
    std::uint64_t stores = 0;
    std::uint64_t flushes = 0;
    std::uint64_t corrupt_resets = 0;
};

// PKT-44 (DEC-225): CostlyPreviouslyBound = the exact variant was bound in an earlier run and its program had a slow
// first bind (known_programs_ SlowProgramKey).
enum class PsoWarmup { None, Observed, Sibling, CostlyObserved, CostlySibling, PreviouslyBound, Requested, CostlyPreviouslyBound };

// Persistente ID3D12PipelineLibrary1 mit Adapter-LUID-/Compiler-Hash-Pruefung und atomarem Disk-Flush.
class D3D12PsoLibrary {
public:
    D3D12PsoLibrary() = default;
    ~D3D12PsoLibrary() noexcept;

    D3D12PsoLibrary(const D3D12PsoLibrary&) = delete;
    D3D12PsoLibrary& operator=(const D3D12PsoLibrary&) = delete;

    void Initialize(ID3D12Device* dev,
                    const std::filesystem::path& cache_dir,
                    std::uint64_t compiler_fingerprint) noexcept;
    void Shutdown() noexcept;
    PsoWarmup TakeWarmup(const PsoClassification& pipeline, std::uint64_t variant) noexcept;
    bool RecordProgramUse(std::uint64_t program) noexcept;
    // PKT-53 (DEC-230): whether a key recorded at a first bind (pso_first_use.txt) is known, from earlier runs or this
    // one. PKT-53b asks it with the pipeline variant (warm_variant: guest shaders, root signature, state, node mask),
    // which, unlike the translated shader set (pso_hash), survives a translator change and tells apart two root
    // signatures over the same shaders (Codex and Hydrogen, review of PKT-53).
    bool WasRecordedBound(std::uint64_t key) noexcept;
    bool RecordSlowBind(const PsoClassification& pipeline) noexcept;

    static std::wstring BuildPsoKeyName(std::uint64_t hash_lo, std::uint64_t hash_hi) noexcept;
    // A stored pipeline name: BuildPsoKeyName, optionally followed by one variant suffix
    // (_RL rect-list expansion, _QSM<digits> quad sample mask transform, _SM<4 hex> sample mask).
    static bool IsPipelineKeyName(std::string_view name) noexcept;

    std::unique_lock<std::mutex> LockNativeBuild(const std::wstring& key);
    const std::string& NativeStageKey(const std::string& shader_cache_key) const noexcept;

    ID3D12PipelineState* TryLoadGraphics(const std::wstring& key_name,
                                         const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept;
    ID3D12PipelineState* TryLoadCompute(const std::wstring& key_name,
                                        const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept;
    ID3D12PipelineState* TryLoadStream(const std::wstring& key_name,
                                       const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept;

    bool Store(const std::wstring& key_name, ID3D12PipelineState* pso) noexcept;
    bool FlushToDisk(bool force = false) noexcept;

    D3D12PsoLibraryStats GetStats() const noexcept;
    std::filesystem::path GetLibraryFilePath() const;

private:
    bool RecordProgramUseLocked(std::uint64_t program) noexcept;
    void LearnCostlyStageFamiliesLocked(const PsoClassification& pipeline) noexcept;
    std::mutex flush_mutex_;
    HANDLE writer_wake_ = nullptr;
    std::atomic<bool> costly_checkpoint_{false};
    std::jthread writer_;
    std::mutex usage_mutex_;
    std::filesystem::path usage_path_;
    std::unordered_set<std::uint64_t> known_programs_;
    std::unordered_set<std::uint64_t> warmup_programs_;
    std::unordered_set<std::uint64_t> scheduled_siblings_;
    std::unordered_set<std::uint64_t> scheduled_shader_sets_;
    std::unordered_map<std::uint64_t, std::uint64_t> first_costly_program_;
    std::unordered_map<std::string, std::string> native_stage_names_;
    std::unordered_set<std::uint64_t> compatible_compilers_;
    using FileView = std::unique_ptr<void, decltype(&::UnmapViewOfFile)>;
    struct Segment {
        std::filesystem::path path;
        std::shared_mutex driver_mutex;
        // D3D12 retains the input bytes until the native library is released.
        FileView backing{nullptr, ::UnmapViewOfFile};
        Microsoft::WRL::ComPtr<ID3D12PipelineLibrary1> native;
        std::vector<std::wstring> keys;
        bool persisted = false;
    };
    void LoadSegmentLocked(const std::filesystem::path& path, bool legacy) noexcept;
    bool SaveSegment(Segment& segment) noexcept;
    template<class Load>
    ID3D12PipelineState* TryLoad(const std::wstring& key, const char* kind, Load&& load) noexcept;

    mutable std::shared_mutex rw_mutex_;
    std::mutex keys_mutex_;
    std::unordered_map<std::wstring, std::mutex> native_keys_;
    Microsoft::WRL::ComPtr<ID3D12Device1> device_;
    std::shared_ptr<Segment> legacy_, active_;
    std::vector<std::shared_ptr<Segment>> segments_;
    std::unordered_map<std::wstring, std::shared_ptr<Segment>> index_;
    std::filesystem::path plib_path_;
    LUID adapter_luid_{};
    std::uint64_t compiler_fingerprint_ = 0;
    std::atomic<bool> dirty_{false};
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> indexed_hits_{0}, indexed_rejects_{0};
    std::atomic<std::uint64_t> stores_{0};
    std::atomic<std::uint64_t> flushes_{0};
    std::atomic<std::uint64_t> corrupt_resets_{0};
};

enum class AsyncPsoPriority : std::uint8_t {
    // PKT-44 (DEC-225, Codex): an exact graphics variant bound in an earlier run whose program's first bind was slow.
    // Run #10as: two such binds on one title thread took 8.2 s and 20.8 s while these variants waited in the same
    // FIFO as 1,207 other previously bound jobs (313 done); the watchdog fired 147 ms after the second.
    FirstBindGraphics,
    PreviouslyBound, // Exact guest shaders, root layout and render state seen at a draw or dispatch.
    CriticalProgram,
    Graphics,
    Prewarm,
    Count
};

// Mehrstufiger Worker-Pool fuer asynchrone Shader-Rekompilation & native PSO-Materialisierung.
class AsyncPsoCompilerPool {
public:
    AsyncPsoCompilerPool() = default;
    ~AsyncPsoCompilerPool() noexcept;

    AsyncPsoCompilerPool(const AsyncPsoCompilerPool&) = delete;
    AsyncPsoCompilerPool& operator=(const AsyncPsoCompilerPool&) = delete;

    void Start(std::uint32_t worker_count = 0u) noexcept;
    void Shutdown() noexcept;

    void Enqueue(AsyncPsoPriority prio, std::function<void()> task) noexcept;
    void WaitForIdle() noexcept;

    // A thread about to bind a pipeline that is not ready builds it itself. While any such bind
    // waits, workers start no further queued job, so the needed build does not share the driver
    // compiler with ahead-of-time work. Running jobs continue and every queued job still runs.
    class BindWait {
    public:
        explicit BindWait(AsyncPsoCompilerPool& pool) noexcept : pool_(pool) { pool_.BeginBindWait(); }
        ~BindWait() { pool_.EndBindWait(); }
        BindWait(const BindWait&) = delete;
        BindWait& operator=(const BindWait&) = delete;

    private:
        AsyncPsoCompilerPool& pool_;
    };
    // Bind waits that found queued work and held it back.
    std::uint64_t GetHeldBindWaits() const noexcept { return held_bind_waits_.load(std::memory_order_relaxed); }

    std::uint64_t GetQueuedCount() const noexcept { return queued_total_.load(std::memory_order_relaxed); }
    std::uint64_t GetCompletedCount() const noexcept { return completed_total_.load(std::memory_order_relaxed); }
    std::uint64_t GetFailedCount() const noexcept { return failed_jobs_.load(std::memory_order_relaxed); }

private:
    void WorkerLoop() noexcept;
    bool QueuesEmpty() const noexcept;
    void BeginBindWait() noexcept;
    void EndBindWait() noexcept;

    std::uint32_t bind_waiters_ = 0u;  // guarded by mutex_
    std::atomic<std::uint64_t> held_bind_waits_{0};
    mutable std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable idle_cv_;
    std::array<std::deque<std::function<void()>>, static_cast<size_t>(AsyncPsoPriority::Count)> queues_;
    std::vector<std::thread> workers_;
    std::uint32_t active_workers_ = 0u;
    bool running_ = false;
    bool stop_requested_ = false;
    std::uint64_t previously_bound_queued_ = 0, previously_bound_finished_ = 0;
    ULONGLONG last_warmup_report_ = 0;
    std::atomic<std::uint64_t> queued_total_{0};
    std::atomic<std::uint64_t> completed_total_{0};
    std::atomic<std::uint64_t> failed_jobs_{0}; // PKT-31 (R-06): jobs that threw
};

} // namespace xsx::d3d
