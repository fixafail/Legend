#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace xsx::d3d {

struct PipeMarker {
    void* destination = nullptr;
    std::uint64_t value = 0ULL;
    bool is_64bit = false;
    bool is_timestamp = false;
};

// Host-only UMA words cannot be supplied to a desktop driver as GPU addresses.
// Publish them after retirement, before later signals or work on the same queue.
class PipeMarkerQueue {
public:
    ~PipeMarkerQueue();
    void Drain();
    HRESULT AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action);
    HRESULT Enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, std::vector<PipeMarker> marks);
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
