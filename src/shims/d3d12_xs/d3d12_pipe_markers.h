#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace xsx::d3d {

// DEC-199a: wakes the threads that hold queue operations in user mode once something they may wait for
// has happened: a value wait released, a host publication made, a fence signal handed to a native queue
// or made by the CPU. Wake takes only this object's lock.
class QueueGates {
public:
    void Wake() noexcept;
    std::uint64_t Epoch() const noexcept;
    // Returns once Wake has been called after Epoch() returned seen.
    void WaitChanged(std::uint64_t seen) noexcept;
private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t epoch_ = 0;
};

// What a bottom-of-pipe write stores: the given value or a 64-bit timestamp.
enum class PipeValue : std::uint8_t {
    literal,
    gpu_timestamp,    // ticks of the queue timestamp frequency
    system_timestamp, // QueryPerformanceCounter ticks
};

struct PipeMarker {
    void* destination = nullptr;
    std::uint64_t value = 0ULL;
    bool is_64bit = false;
    PipeValue kind = PipeValue::literal;
};

// Host-only UMA words cannot be supplied to a desktop driver as GPU addresses. A host thread
// publishes them once the queue's earlier work has retired, in submission order. The native queue
// does not wait for a publication (DEC-199a): a bottom-of-pipe write lands after the work before it
// and does not hold the work after it; a consumer waits for it explicitly. What has to follow a
// publication waits in user mode until PublishedThrough(serial).
class ValueWaitWatcher;
class PipeMarkerQueue {
public:
    ~PipeMarkerQueue();
    void Drain();
    // Told after every publication; set before the first job.
    void SetObserver(ValueWaitWatcher* observer, QueueGates* gates) noexcept {
        observer_ = observer;
        gates_ = gates;
    }
    // Runs action once the queue's earlier work has retired. serial_out receives the value
    // Published() reaches once action has run.
    HRESULT AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action,
                            std::uint64_t* serial_out = nullptr);
    HRESULT Enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, std::vector<PipeMarker> marks,
                    std::uint64_t* serial_out = nullptr);
    ID3D12Fence* Published() const noexcept { return published_.Get(); }
    // Whether the job with this serial and every job before it has run (or the device was lost).
    bool PublishedThrough(std::uint64_t serial) const noexcept;
    // Whether a job submitted so far has not run yet.
    bool Unpublished() noexcept;
private:
    struct Job { std::uint64_t serial; std::function<void()> publish; };
    void Run();
    ValueWaitWatcher* observer_ = nullptr;
    QueueGates* gates_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> retired_, published_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> jobs_;
    std::thread worker_;
    std::uint64_t serial_ = 0;
    bool closing_ = false;
};

// A guest wait (slots 73/74): the queue holds later work until (value & mask) <func> reference
// holds for the aligned 32- or 64-bit word at address.
struct ValueWait {
    std::uintptr_t address = 0;
    std::uint64_t reference = 0, mask = 0;
    D3D12_COMPARISON_FUNC func = D3D12_COMPARISON_FUNC_ALWAYS;
    bool is_64bit = false;
    const void* caller = nullptr;
};

bool ValueSatisfies(std::uint64_t value, const ValueWait& wait) noexcept;
// Why no word value can satisfy the wait, or nullptr.
const char* UnsatisfiableReason(const ValueWait& wait) noexcept;
// An aligned volatile load of the guest word; false when the address cannot be read.
bool ReadGuestValue(std::uintptr_t address, bool is_64bit, std::uint64_t& value) noexcept;
// Stops the title with the wait, its condition and the word's current value.
[[noreturn]] void AbortValueWait(const ValueWait& wait, const char* reason) noexcept;

// Guest memory that a later host publication writes: a bottom-of-pipe word or a copy write-back.
struct GuestWrite {
    std::uintptr_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t value = 0;
    PipeValue kind = PipeValue::literal;
    bool copy = false; // the bytes come from a GPU copy; value is unknown
};

// What the queue's later work waits for after a value wait (DEC-199a): nothing, a ticket that the
// watcher releases, or the publication of the queue's own pending write that satisfies the wait.
struct ValueWaitGate {
    std::uint64_t ticket = 0;      // open until ValueWaitWatcher::Released
    std::uint64_t publication = 0; // the queue's marker serial to publish first
};

// A title fence wait that a queue holds in user mode.
struct DeferredFenceWait {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t value = 0;
};

// Value waits whose producer is not known at submission. Owned by the device; each queue
// registers once. A wait that neither memory nor the queue's own pending write settles becomes
// a ticket: the queue signals a reached fence at the wait and holds its later work in user mode
// (DEC-199a); no native queue waits for the ticket. A host thread releases the ticket once the
// queue has reached it and guest memory satisfies the wait, then wakes the queue gates. The thread
// wakes after every publication and every reached signal, and polls every millisecond while
// tickets are open, which covers producers on the CPU.
class ValueWaitWatcher {
public:
    struct Stats {
        std::uint64_t immediate = 0; // memory satisfied the wait at submission
        std::uint64_t fifo = 0;      // the queue's own pending write satisfies it
        std::uint64_t tickets = 0;   // left to the watcher
        std::uint64_t satisfied = 0; // tickets the watcher released
    };
    explicit ValueWaitWatcher(QueueGates* gates = nullptr);
    ~ValueWaitWatcher();
    ValueWaitWatcher(const ValueWaitWatcher&) = delete;
    ValueWaitWatcher& operator=(const ValueWaitWatcher&) = delete;
    // Stops the thread; called before the device releases its native device.
    void Drain();
    // A publication may have changed guest memory.
    void Notify();
    std::uint64_t AddQueue(D3D12_COMMAND_LIST_TYPE type);
    // The queue's state goes once its tickets are released and its writes published.
    void RemoveQueue(std::uint64_t queue);
    // Writes that the queue's marker queue publishes once published reaches serial.
    void RecordWrites(std::uint64_t queue, ID3D12Fence* published, std::uint64_t serial,
                      const std::vector<GuestWrite>& writes);
    // A title fence wait holds the queue's later work until fence reaches value.
    void RecordQueueWait(std::uint64_t queue, ID3D12Fence* fence, std::uint64_t value);
    // The writes and title fence waits of the operations the queue holds in user mode, in order.
    // Replaces what the queue reported before.
    void SetDeferred(std::uint64_t queue, std::vector<GuestWrite> writes, std::vector<DeferredFenceWait> waits);
    // Decides the wait at the current end of the native queue. A ticket signals the reached fence
    // there. Stops the title when the wait cannot be placed.
    ValueWaitGate Submit(ID3D12Device* device, std::uint64_t queue, ID3D12CommandQueue* native, const ValueWait& wait);
    // Whether memory satisfies all waits now and nothing on the queue can change the words first:
    // no open ticket or title fence wait, no unpublished write of the queue and none of pending, the
    // writes of lists submitted before the waits that are not yet recorded. Counted as immediate.
    bool Settled(std::uint64_t queue, std::span<const ValueWait> waits, std::span<const GuestWrite> pending);
    // Whether the watcher has released the ticket.
    bool Released(std::uint64_t queue, std::uint64_t ticket) const;
    Stats GetStats() const;
private:
    struct Write {
        std::uint64_t order = 0, serial = 0;
        GuestWrite write;
    };
    struct Ticket {
        std::uint64_t value = 0, order = 0;
        ValueWait wait;
        // The queue's newest pending write to the word at submission: the ticket is evaluated
        // only after its publication.
        Microsoft::WRL::ComPtr<ID3D12Fence> prerequisite;
        std::uint64_t prerequisite_value = 0;
        bool same_queue_producer = false; // a later write on this queue satisfies the wait
        bool reached = false, warned = false, deadlocked = false;
        std::chrono::steady_clock::time_point reached_at{}, deadlocked_since{};
    };
    struct TitleWait {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t value = 0, order = 0;
    };
    struct Queue {
        D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        bool removed = false, device_removed = false;
        Microsoft::WRL::ComPtr<ID3D12Fence> reached, published;
        std::uint64_t next_ticket = 0, released = 0, order = 0, last_serial = 0;
        std::deque<Ticket> tickets;          // open, in submission order
        std::deque<Write> writes;            // not yet published, in submission order
        std::vector<TitleWait> title_waits;  // not yet completed
        // Held in user mode behind the queue's gate (DEC-199a), in order.
        std::vector<GuestWrite> deferred_writes;
        std::vector<DeferredFenceWait> deferred_waits;
    };
    static void CALLBACK OnReached(void* context, BOOLEAN timed_out);
    static void Prune(Queue& queue);
    static void NoteLaterWrites(Queue& queue, const std::vector<GuestWrite>& writes);
    bool OthersPending(std::uint64_t queue) const;
    // The stalled ticket, its queue and caller, and what every queue still holds.
    void LogStall(std::uint64_t queue, const Queue& owner, const Ticket& ticket) const;
    // True when a ticket was released.
    bool Evaluate();
    void Run();
    QueueGates* gates_ = nullptr;
    std::chrono::milliseconds deadlock_grace_{5000};
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::uint64_t, Queue> queues_;
    std::uint64_t next_queue_ = 0;
    Stats stats_;
    HANDLE reached_event_ = nullptr, reached_wait_ = nullptr;
    std::thread worker_;
    bool dirty_ = false, closing_ = false;
};

} // namespace xsx::d3d
