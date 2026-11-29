#include "shims/d3d12_xs/d3d12_gpu_retirement.h"

#include "common/logger.h"

#include <algorithm>
#include <windows.h>
#include <cstdio>

namespace xsx::d3d {

GpuRetirement::~GpuRetirement() {
    for (const auto& item : retired_)
        if (item.object) item.object->Release();
    retired_.clear();
}

bool GpuRetirement::AddQueue(ID3D12CommandQueue* queue, Signaller signaller, void* context) {
    if (!queue) return false;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    fence->SetName(L"xsx GPU retirement progress");
    std::lock_guard lock(mutex_);
    queues_.push_back({queue, std::move(fence), 0, signaller, context, false});
    return true;
}

void GpuRetirement::RemoveQueue(ID3D12CommandQueue* queue) {
    if (!queue) return;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t value = 0;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::find_if(queues_.begin(), queues_.end(), [&](const Queue& q) { return q.queue.Get() == queue; });
        if (it == queues_.end()) return;
        fence = it->fence;
        value = it->value;
        queues_.erase(it);
    }
    // The pending snapshot keeps the fence; it completes once the queue has run up to its signal.
    if (value && fence->GetCompletedValue() < value) (void)fence->SetEventOnCompletion(value, nullptr);
}

GpuRetirement::Stamp GpuRetirement::Now() noexcept {
    // The caller's earlier writes (a rewritten descriptor) become visible before the epoch is read, so
    // a snapshot that closes this epoch signals behind every submission that could still see them.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const Stamp stamp = epoch_.load(std::memory_order_seq_cst);
    Stamp wanted = wanted_.load(std::memory_order_relaxed);
    while (wanted < stamp && !wanted_.compare_exchange_weak(wanted, stamp, std::memory_order_relaxed)) {}
    return stamp;
}

void GpuRetirement::Retire(IUnknown* object) {
    if (!object) return;
    std::lock_guard lock(mutex_);
    retired_.push_back({object, Now()});
}

void GpuRetirement::TakeSnapshotLocked() {
    // Closing the epoch before the signals: every stamp up to it was taken before any of them.
    snapshot_epoch_ = epoch_.fetch_add(1, std::memory_order_seq_cst);
    pending_.clear();
    for (auto& q : queues_) q.unsignaled = true;
    snapshot_active_ = true;
    snapshots_.fetch_add(1, std::memory_order_relaxed);
    (void)PlaceSignalsLocked();
}

bool GpuRetirement::PlaceSignalsLocked() {
    bool all = true;
    for (auto& q : queues_) {
        if (!q.unsignaled) continue;
        const std::uint64_t value = q.value + 1;
        HRESULT hr = S_OK;
        // PKT-28 (L-01): a wrapped queue places the signal behind the work it still holds in user mode, which was
        // submitted by the title before the retirement and may use the retired objects.
        const bool placed = q.signaller ? q.signaller(q.context, q.fence.Get(), value)
                                        : SUCCEEDED(hr = q.queue->Signal(q.fence.Get(), value));
        if (!placed) {
            if (FAILED(hr) && !signal_failure_logged_) {
                signal_failure_logged_ = true;
                char msg[96];
                std::snprintf(msg, sizeof(msg), "GPU retirement snapshot signal failed hr=0x%08lX", static_cast<unsigned long>(hr));
                XSX_LOG_ERROR("d3d12_xs.dll", msg);
            }
            all = false;
            continue;
        }
        q.value = value;
        q.unsignaled = false;
        pending_.push_back({q.fence, value});
    }
    return all;
}

void GpuRetirement::CollectLocked(std::vector<IUnknown*>& ready) {
    const Stamp done = completed_.load(std::memory_order_acquire);
    while (!retired_.empty() && retired_.front().stamp <= done) {
        ready.push_back(retired_.front().object);
        retired_.pop_front();
    }
}

void GpuRetirement::Poll() {
    std::vector<IUnknown*> ready;
    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;
        // Signals that could not be placed at the snapshot (a queue was busy) are placed now; the snapshot
        // completes only once every queue has its signal and all of them have completed.
        const bool placed = !snapshot_active_ || PlaceSignalsLocked();
        // AUD-28 (A28-04): a snapshot waits for every queue, also for title work held behind a gate; while it waits,
        // nothing retired after it is released. That is the required order (the held work was submitted before the
        // retirement); a wait of more than 10 s is reported so that a gate that never opens is seen.
        if (snapshot_active_) {
            const ULONGLONG now = GetTickCount64();
            if (!snapshot_started_) snapshot_started_ = now;
            if (now - snapshot_started_ > 10000u && now - snapshot_reported_ > 10000u) {
                snapshot_reported_ = now;
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "GPU retirement snapshot open for %llu ms (%zu signals pending, %zu objects waiting)",
                              static_cast<unsigned long long>(now - snapshot_started_), pending_.size(), retired_.size());
                XSX_LOG_WARN("d3d12_xs.dll", msg);
            }
        }
        if (snapshot_active_ && placed && std::all_of(pending_.begin(), pending_.end(), [](const Signal& s) {
                return s.fence->GetCompletedValue() >= s.value;
            })) {
            completed_.store(snapshot_epoch_, std::memory_order_release);
            pending_.clear();
            snapshot_active_ = false;
            snapshot_started_ = 0;
        }
        if (!snapshot_active_ && wanted_.load(std::memory_order_acquire) > completed_.load(std::memory_order_relaxed))
            TakeSnapshotLocked();
        CollectLocked(ready);
    }
    for (IUnknown* object : ready) object->Release();
}

bool GpuRetirement::Superseded(ID3D12Fence* fence, std::uint64_t value) const {
    std::lock_guard lock(mutex_);
    for (const auto& q : queues_)
        if (q.fence.Get() == fence) return value <= q.drained;
    return false;
}

void GpuRetirement::Drain() {
    std::vector<IUnknown*> ready;
    {
        std::lock_guard lock(mutex_);
        const Stamp closed = epoch_.fetch_add(1, std::memory_order_seq_cst);
        for (auto& q : queues_) {
            const std::uint64_t value = q.value + 1;
            if (SUCCEEDED(q.queue->Signal(q.fence.Get(), value))) {
                q.value = value;
                q.drained = value; // AUD-28 (A28-11): a held signal of a lower value must not lower the fence again
                if (q.fence->GetCompletedValue() < value) (void)q.fence->SetEventOnCompletion(value, nullptr);
            }
        }
        for (const auto& s : pending_)
            if (s.fence->GetCompletedValue() < s.value) (void)s.fence->SetEventOnCompletion(s.value, nullptr);
        pending_.clear();
        snapshot_active_ = false;
        for (auto& q : queues_) q.unsignaled = false;
        completed_.store(closed, std::memory_order_release);
        for (const auto& item : retired_) ready.push_back(item.object);
        retired_.clear();
    }
    for (IUnknown* object : ready) object->Release();
}

std::size_t GpuRetirement::RetiredCount() const {
    std::lock_guard lock(mutex_);
    return retired_.size();
}

GpuRetirement& GlobalGpuRetirement() {
    // Never destroyed: releasing D3D12 objects while the process unloads its modules is unsafe.
    static auto* const instance = new GpuRetirement();
    return *instance;
}

} // namespace xsx::d3d
