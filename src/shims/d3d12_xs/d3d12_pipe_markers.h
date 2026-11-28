#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace xsx::d3d {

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

// The last bottom-of-pipe write enqueued for a guest address, in submission order.
struct PipeWrite {
    Microsoft::WRL::ComPtr<ID3D12Fence> published; // reaches serial once the value is in memory
    std::uint64_t serial = 0;
    std::uint64_t value = 0;
    bool is_64bit = false;
    PipeValue kind = PipeValue::literal;
};

// Owned by the device: it holds queue fences, which must not outlive the native device.
class PipeWriteLedger {
public:
    void Record(ID3D12Fence* published, std::uint64_t serial, const std::vector<PipeMarker>& marks);
    // The write to exactly [address, address + bytes). A write that only partly
    // covers the range sets overlap; no exact write returns nullopt.
    std::optional<PipeWrite> Last(std::uintptr_t address, std::size_t bytes, bool& overlap) const;
private:
    struct Entry { PipeWrite write; std::size_t bytes = 0; };
    mutable std::mutex mutex_;
    std::map<std::uintptr_t, Entry> writes_;
};

// Host-only UMA words cannot be supplied to a desktop driver as GPU addresses.
// Publish them after retirement, before later signals or work on the same queue.
class PipeMarkerQueue {
public:
    ~PipeMarkerQueue();
    void Drain();
    HRESULT AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action,
                            std::uint64_t* serial_out = nullptr);
    HRESULT Enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, std::vector<PipeMarker> marks,
                    PipeWriteLedger& ledger);
private:
    struct Job { std::uint64_t serial; std::function<void()> publish; };
    void Run();
    Microsoft::WRL::ComPtr<ID3D12Fence> retired_, published_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> jobs_;
    std::thread worker_;
    std::uint64_t serial_ = 0;
    bool closing_ = false;
};

} // namespace xsx::d3d
