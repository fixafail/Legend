#pragma once

#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace xsx::d3d {

struct D3D12PsoLibraryStats {
    std::uint64_t hits = 0;
    std::uint64_t stores = 0;
    std::uint64_t flushes = 0;
    std::uint64_t corrupt_resets = 0;
};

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

    static std::wstring BuildPsoKeyName(std::uint64_t hash_lo, std::uint64_t hash_hi) noexcept;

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
    bool CreateFreshEmptyLibraryLocked() noexcept;

    mutable std::shared_mutex rw_mutex_;
    ID3D12Device* dev_ = nullptr;
    ID3D12PipelineLibrary1* plib_ = nullptr;
    // WICHTIG (D3D12-Spezifikation): Der initiale Blob-Speicher muss fuer die gesamte Lebensdauer
    // von ID3D12PipelineLibrary1 gueltig bleiben!
    std::vector<std::uint8_t> backing_blob_;
    std::unordered_set<std::wstring> stored_keys_;
    std::filesystem::path plib_path_;
    LUID adapter_luid_{};
    std::uint64_t compiler_fingerprint_ = 0;
    std::atomic<bool> dirty_{false};
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> stores_{0};
    std::atomic<std::uint64_t> flushes_{0};
    std::atomic<std::uint64_t> corrupt_resets_{0};
};

enum class AsyncPsoPriority : std::uint8_t {
    P0_Critical = 0, // Compute & UI/Blit
    P1_Graphics = 1, // Sichtbare 3D-Szene
    P2_Prewarm  = 2  // Hintergrund-Prewarm ungebundener Shader/PSOs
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

    std::uint64_t GetQueuedCount() const noexcept { return queued_total_.load(std::memory_order_relaxed); }
    std::uint64_t GetCompletedCount() const noexcept { return completed_total_.load(std::memory_order_relaxed); }

private:
    void WorkerLoop() noexcept;

    mutable std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable idle_cv_;
    std::deque<std::function<void()>> queues_[3];
    std::vector<std::thread> workers_;
    std::uint32_t active_workers_ = 0u;
    bool running_ = false;
    bool stop_requested_ = false;
    std::atomic<std::uint64_t> queued_total_{0};
    std::atomic<std::uint64_t> completed_total_{0};
};

} // namespace xsx::d3d
