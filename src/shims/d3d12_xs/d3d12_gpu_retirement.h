#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace xsx::d3d {

// DEC-200: GPU progress over every registered native queue, for objects that GPU work submitted earlier
// may still use (a texture that a descriptor named before it was rewritten, a resource the title released).
// An object retired now is released once every queue has finished the work submitted to it before the
// retirement. Work submitted afterwards cannot reach the object any more.
//
// Progress is counted in epochs. A snapshot closes the current epoch and then signals a fence of its own
// on every registered queue, behind the work submitted so far; once all those signals have completed,
// every stamp up to the closed epoch has completed. Snapshots are only taken while a stamp waits for one.
class GpuRetirement {
public:
    using Stamp = std::uint64_t;

    GpuRetirement() = default;
    ~GpuRetirement();
    GpuRetirement(const GpuRetirement&) = delete;
    GpuRetirement& operator=(const GpuRetirement&) = delete;

    // Puts a signal of fence to value on a queue behind every operation submitted to it so far, including
    // operations the queue holds in user mode (DEC-199a). False when that cannot be done right now; the
    // snapshot then tries again at the next Poll (PKT-28, L-01).
    using Signaller = bool (*)(void* context, ID3D12Fence* fence, std::uint64_t value) noexcept;
    // The queue takes part in every later snapshot. False when its progress fence cannot be created. Without a
    // signaller the snapshot signals the native queue directly.
    bool AddQueue(ID3D12CommandQueue* queue, Signaller signaller = nullptr, void* context = nullptr);
    // Waits until the queue has finished the work of every snapshot it took part in, then forgets it.
    void RemoveQueue(ID3D12CommandQueue* queue);
    // The epoch of what is retired now: everything the caller did before this call. Requests a snapshot.
    Stamp Now() noexcept;
    bool Completed(Stamp stamp) const noexcept { return stamp <= completed_.load(std::memory_order_acquire); }
    // Takes over one reference of object and releases it once the stamp of this call has completed.
    void Retire(IUnknown* object);
    // Advances without waiting: completes the pending snapshot, starts the next one while stamps wait,
    // and releases the objects whose stamp has completed. Returns at once while another caller polls.
    void Poll();
    // Waits for every registered queue to finish its work and releases every retired object.
    void Drain();
    // AUD-28 (A28-11): whether a Drain already signaled this retirement fence to `value` or beyond.
    bool Superseded(ID3D12Fence* fence, std::uint64_t value) const;
    std::size_t RetiredCount() const;
    std::uint64_t Snapshots() const noexcept { return snapshots_.load(std::memory_order_relaxed); }

private:
    struct Queue {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t value = 0;
        Signaller signaller = nullptr;
        void* context = nullptr;
        bool unsignaled = false; // the current snapshot's signal is not placed yet
        std::uint64_t drained = 0; // the value a Drain signaled natively
    };
    struct Signal {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t value = 0;
    };
    struct Retired {
        IUnknown* object = nullptr;
        Stamp stamp = 0;
    };
    void TakeSnapshotLocked();
    // Places the current snapshot's signals that could not be placed yet. True once every queue has one.
    bool PlaceSignalsLocked();
    void CollectLocked(std::vector<IUnknown*>& ready);

    mutable std::mutex mutex_;
    std::vector<Queue> queues_;
    std::vector<Signal> pending_;
    bool snapshot_active_ = false;
    unsigned long long snapshot_started_ = 0;  // GetTickCount64 when the open snapshot began (AUD-28, A28-04)
    unsigned long long snapshot_reported_ = 0;
    Stamp snapshot_epoch_ = 0;
    bool signal_failure_logged_ = false;
    std::deque<Retired> retired_;
    std::atomic<Stamp> epoch_{1}, completed_{0}, wanted_{0};
    std::atomic<std::uint64_t> snapshots_{0};
};

// One instance for every device: retired native objects may belong to any of them.
GpuRetirement& GlobalGpuRetirement();

} // namespace xsx::d3d
