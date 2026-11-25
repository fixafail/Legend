#include "shims/d3d12_xs/d3d12_pso_library.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xsx::d3d {

namespace {

inline constexpr char kPlibMagic[8] = {'X', 'S', 'X', 'P', 'L', 'I', 'B', '1'};
inline constexpr std::uint32_t kPlibVersion = 1u;

#pragma pack(push, 1)
struct PlibDiskHeader {
    char magic[8];
    std::uint32_t version;
    std::int32_t luid_high;
    std::uint32_t luid_low;
    std::uint32_t reserved0;
    std::uint64_t compiler_fingerprint;
    std::uint64_t payload_size;
    std::uint64_t payload_fnv1a64;
};
#pragma pack(pop)
static_assert(sizeof(PlibDiskHeader) == 48, "PlibDiskHeader must be 48 bytes");

std::uint64_t ComputeFnv1a64Plib(const void* data, std::size_t size) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0u; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace

D3D12PsoLibrary::~D3D12PsoLibrary() noexcept {
    Shutdown();
}

bool D3D12PsoLibrary::CreateFreshEmptyLibraryLocked() noexcept {
    if (plib_) {
        plib_->Release();
        plib_ = nullptr;
    }
    backing_blob_.clear();
    stored_keys_.clear();
    if (!dev_) return false;

    ID3D12Device1* dev1 = nullptr;
    if (FAILED(dev_->QueryInterface(__uuidof(ID3D12Device1), reinterpret_cast<void**>(&dev1))) || !dev1) {
        return false;
    }
    const HRESULT hr = dev1->CreatePipelineLibrary(
        nullptr, 0u, __uuidof(ID3D12PipelineLibrary1), reinterpret_cast<void**>(&plib_));
    dev1->Release();
    return SUCCEEDED(hr) && plib_ != nullptr;
}

void D3D12PsoLibrary::Initialize(ID3D12Device* dev,
                                 const std::filesystem::path& cache_dir,
                                 std::uint64_t compiler_fingerprint) noexcept {
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (plib_) {
        plib_->Release();
        plib_ = nullptr;
    }
    backing_blob_.clear();
    stored_keys_.clear();
    dirty_.store(false, std::memory_order_relaxed);
    dev_ = dev;
    compiler_fingerprint_ = compiler_fingerprint;
    if (!dev_) return;

    adapter_luid_ = dev_->GetAdapterLuid();
    if (!cache_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        wchar_t fname[96]{};
        swprintf_s(fname, L"pso_library_%08X_%08X.plib",
                   static_cast<unsigned>(adapter_luid_.HighPart),
                   static_cast<unsigned>(adapter_luid_.LowPart));
        plib_path_ = cache_dir / fname;
    } else {
        plib_path_.clear();
    }

    ID3D12Device1* dev1 = nullptr;
    if (FAILED(dev_->QueryInterface(__uuidof(ID3D12Device1), reinterpret_cast<void**>(&dev1))) || !dev1) {
        return;
    }

    bool loaded_from_disk = false;
    if (!plib_path_.empty()) {
        HANDLE h = CreateFileW(plib_path_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fsz{};
            const BOOL ok_sz = GetFileSizeEx(h, &fsz);
            if (ok_sz && fsz.QuadPart >= static_cast<LONGLONG>(sizeof(PlibDiskHeader)) &&
                fsz.QuadPart <= 512LL * 1024LL * 1024LL) {
                PlibDiskHeader hdr{};
                DWORD got_hdr = 0u;
                const BOOL ok_hdr = ReadFile(h, &hdr, sizeof(hdr), &got_hdr, nullptr) && got_hdr == sizeof(hdr);
                const std::uint64_t expected_total = sizeof(PlibDiskHeader) + hdr.payload_size;
                if (ok_hdr &&
                    std::memcmp(hdr.magic, kPlibMagic, sizeof(kPlibMagic)) == 0 &&
                    hdr.version == kPlibVersion &&
                    hdr.luid_high == adapter_luid_.HighPart &&
                    hdr.luid_low == adapter_luid_.LowPart &&
                    hdr.compiler_fingerprint == compiler_fingerprint_ &&
                    expected_total == static_cast<std::uint64_t>(fsz.QuadPart) &&
                    hdr.payload_size > 0u) {
                    backing_blob_.resize(static_cast<std::size_t>(hdr.payload_size));
                    DWORD got_pay = 0u;
                    const BOOL ok_pay = ReadFile(h, backing_blob_.data(),
                                                 static_cast<DWORD>(backing_blob_.size()), &got_pay, nullptr) &&
                                        got_pay == backing_blob_.size();
                    CloseHandle(h);
                    h = INVALID_HANDLE_VALUE;
                    if (ok_pay && ComputeFnv1a64Plib(backing_blob_.data(), backing_blob_.size()) == hdr.payload_fnv1a64) {
                        const HRESULT hr = dev1->CreatePipelineLibrary(
                            backing_blob_.data(), backing_blob_.size(),
                            __uuidof(ID3D12PipelineLibrary1), reinterpret_cast<void**>(&plib_));
                        if (SUCCEEDED(hr) && plib_) {
                            loaded_from_disk = true;
                            char msg[192]{};
                            std::snprintf(msg, sizeof(msg),
                                          "Loaded persistent ID3D12PipelineLibrary1 (%zu KiB)",
                                          backing_blob_.size() / 1024u);
                            XSX_LOG_INFO("d3d12_xs.dll", msg);
                        }
                    }
                }
            }
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
            if (!loaded_from_disk) {
                backing_blob_.clear();
                std::error_code ec;
                std::filesystem::remove(plib_path_, ec);
                corrupt_resets_.fetch_add(1u, std::memory_order_relaxed);
                XSX_LOG_WARN("d3d12_xs.dll", "Evicted stale or corrupt .plib file; recreating clean PipelineLibrary");
            }
        } else {
            std::error_code ec;
            if (std::filesystem::exists(plib_path_, ec)) {
                std::filesystem::remove(plib_path_, ec);
                corrupt_resets_.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }

    dev1->Release();
    if (!loaded_from_disk) {
        (void)CreateFreshEmptyLibraryLocked();
    }
}

void D3D12PsoLibrary::Shutdown() noexcept {
    (void)FlushToDisk(false);
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (plib_) {
        plib_->Release();
        plib_ = nullptr;
    }
    backing_blob_.clear();
    stored_keys_.clear();
    dev_ = nullptr;
}

std::wstring D3D12PsoLibrary::BuildPsoKeyName(std::uint64_t hash_lo, std::uint64_t hash_hi) noexcept {
    wchar_t buf[48]{};
    swprintf_s(buf, L"PSO_%016llX_%016llX",
               static_cast<unsigned long long>(hash_hi),
               static_cast<unsigned long long>(hash_lo));
    return std::wstring(buf);
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadGraphics(const std::wstring& key_name,
                                                      const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept {
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (!plib_ || (backing_blob_.empty() && !stored_keys_.contains(key_name))) return nullptr;
    ID3D12PipelineState* pso = nullptr;
    const HRESULT hr = plib_->LoadGraphicsPipeline(
        key_name.c_str(), &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
    if (SUCCEEDED(hr) && pso) {
        hits_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().plib_hits.fetch_add(1u, std::memory_order_relaxed);
        return pso;
    }
    return nullptr;
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadCompute(const std::wstring& key_name,
                                                     const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept {
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (!plib_ || (backing_blob_.empty() && !stored_keys_.contains(key_name))) return nullptr;
    ID3D12PipelineState* pso = nullptr;
    const HRESULT hr = plib_->LoadComputePipeline(
        key_name.c_str(), &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
    if (SUCCEEDED(hr) && pso) {
        hits_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().plib_hits.fetch_add(1u, std::memory_order_relaxed);
        return pso;
    }
    return nullptr;
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadStream(const std::wstring& key_name,
                                                    const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept {
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (!plib_ || (backing_blob_.empty() && !stored_keys_.contains(key_name))) return nullptr;
    ID3D12PipelineState* pso = nullptr;
    const HRESULT hr = plib_->LoadPipeline(
        key_name.c_str(), &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
    if (SUCCEEDED(hr) && pso) {
        hits_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().plib_hits.fetch_add(1u, std::memory_order_relaxed);
        return pso;
    }
    return nullptr;
}

bool D3D12PsoLibrary::Store(const std::wstring& key_name, ID3D12PipelineState* pso) noexcept {
    if (!pso || key_name.empty()) return false;
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    if (!plib_) return false;
    if (stored_keys_.find(key_name) != stored_keys_.end()) {
        return true;
    }
    const HRESULT hr = plib_->StorePipeline(key_name.c_str(), pso);
    if (SUCCEEDED(hr)) {
        stored_keys_.insert(key_name);
        dirty_.store(true, std::memory_order_release);
        stores_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().plib_stores.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    if (hr == E_INVALIDARG) {
        // Bereits in der von Disk geladenen Bibliothek vorhanden
        stored_keys_.insert(key_name);
    }
    return false;
}

bool D3D12PsoLibrary::FlushToDisk(bool force) noexcept {
    if (!force && !dirty_.load(std::memory_order_acquire)) {
        return true;
    }
    std::vector<std::uint8_t> serialized;
    std::filesystem::path target_path;
    PlibDiskHeader hdr{};
    {
        std::unique_lock<std::shared_mutex> lk(rw_mutex_);
        if (!plib_ || plib_path_.empty()) return false;
        if (!force && !dirty_.load(std::memory_order_relaxed)) return true;

        const SIZE_T sz = plib_->GetSerializedSize();
        if (sz == 0u || sz > 512ULL * 1024ULL * 1024ULL) return false;
        serialized.resize(sz);
        if (FAILED(plib_->Serialize(serialized.data(), sz))) {
            return false;
        }
        dirty_.store(false, std::memory_order_release);
        target_path = plib_path_;

        std::memcpy(hdr.magic, kPlibMagic, sizeof(kPlibMagic));
        hdr.version = kPlibVersion;
        hdr.luid_high = adapter_luid_.HighPart;
        hdr.luid_low = adapter_luid_.LowPart;
        hdr.compiler_fingerprint = compiler_fingerprint_;
        hdr.payload_size = serialized.size();
        hdr.payload_fnv1a64 = ComputeFnv1a64Plib(serialized.data(), serialized.size());
    }

    std::filesystem::path tmp_path = target_path;
    tmp_path += L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";

    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        dirty_.store(true, std::memory_order_release);
        return false;
    }
    DWORD written = 0u;
    BOOL ok = WriteFile(h, &hdr, sizeof(hdr), &written, nullptr) && written == sizeof(hdr);
    if (ok) {
        ok = WriteFile(h, serialized.data(), static_cast<DWORD>(serialized.size()), &written, nullptr) &&
             written == static_cast<DWORD>(serialized.size());
    }
    CloseHandle(h);
    std::error_code ec;
    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        dirty_.store(true, std::memory_order_release);
        return false;
    }
    if (!MoveFileExW(tmp_path.c_str(), target_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp_path, ec);
        dirty_.store(true, std::memory_order_release);
        return false;
    }

    flushes_.fetch_add(1u, std::memory_order_relaxed);
    xsx::GlobalTelemetry().plib_flushes.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

D3D12PsoLibraryStats D3D12PsoLibrary::GetStats() const noexcept {
    D3D12PsoLibraryStats st{};
    st.hits = hits_.load(std::memory_order_relaxed);
    st.stores = stores_.load(std::memory_order_relaxed);
    st.flushes = flushes_.load(std::memory_order_relaxed);
    st.corrupt_resets = corrupt_resets_.load(std::memory_order_relaxed);
    return st;
}

std::filesystem::path D3D12PsoLibrary::GetLibraryFilePath() const {
    std::shared_lock<std::shared_mutex> lk(rw_mutex_);
    return plib_path_;
}

// ---------------------------------------------------------------------------
// AsyncPsoCompilerPool
// ---------------------------------------------------------------------------

AsyncPsoCompilerPool::~AsyncPsoCompilerPool() noexcept {
    Shutdown();
}

void AsyncPsoCompilerPool::Start(std::uint32_t worker_count) noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    if (running_) return;
    if (worker_count == 0u) {
        const unsigned hw = (std::max)(2u, std::thread::hardware_concurrency());
        worker_count = (std::clamp)(hw / 2u, 2u, 8u);
    }
    stop_requested_ = false;
    running_ = true;
    workers_.reserve(worker_count);
    for (std::uint32_t i = 0u; i < worker_count; ++i) {
        workers_.emplace_back([this]() { WorkerLoop(); });
    }
}

void AsyncPsoCompilerPool::Shutdown() noexcept {
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!running_) return;
        stop_requested_ = true;
        running_ = false;
        for (auto& q : queues_) q.clear();
        to_join.swap(workers_);
    }
    work_cv_.notify_all();
    for (auto& t : to_join) {
        if (t.joinable()) {
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();
            } else {
                t.join();
            }
        }
    }
}

void AsyncPsoCompilerPool::Enqueue(AsyncPsoPriority prio, std::function<void()> task) noexcept {
    if (!task) return;
    const auto idx = (std::min<std::size_t>)(2u, static_cast<std::size_t>(prio));
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!running_) {
            // Fallback falls Pool noch nicht gestartet oder bereits gestoppt
            task();
            return;
        }
        queues_[idx].push_back(std::move(task));
        queued_total_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().async_pso_queued.fetch_add(1u, std::memory_order_relaxed);
    }
    work_cv_.notify_one();
}

void AsyncPsoCompilerPool::WaitForIdle() noexcept {
    std::unique_lock<std::mutex> lk(mutex_);
    idle_cv_.wait(lk, [this]() {
        return !running_ || (queues_[0].empty() && queues_[1].empty() && queues_[2].empty() && active_workers_ == 0u);
    });
}

void AsyncPsoCompilerPool::WorkerLoop() noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"XsxAsyncPsoWorker");
    for (;;) {
        std::function<void()> job;
        AsyncPsoPriority job_prio = AsyncPsoPriority::P1_Graphics;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            work_cv_.wait(lk, [this]() {
                return stop_requested_ || !queues_[0].empty() || !queues_[1].empty() || !queues_[2].empty();
            });
            if (stop_requested_ && queues_[0].empty() && queues_[1].empty() && queues_[2].empty()) {
                return;
            }
            for (std::size_t p = 0u; p < 3u; ++p) {
                if (!queues_[p].empty()) {
                    job = std::move(queues_[p].front());
                    queues_[p].pop_front();
                    job_prio = static_cast<AsyncPsoPriority>(p);
                    break;
                }
            }
            if (!job) continue;
            ++active_workers_;
        }

        if (job_prio == AsyncPsoPriority::P2_Prewarm) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        }

        job();
        job = nullptr; // Freigabe etwaiger Pso/Device-Referenzen vor Idle-Signal!

        completed_total_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().async_pso_completed.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_workers_ > 0u) --active_workers_;
            if (queues_[0].empty() && queues_[1].empty() && queues_[2].empty() && active_workers_ == 0u) {
                idle_cv_.notify_all();
            }
        }
    }
}

} // namespace xsx::d3d
