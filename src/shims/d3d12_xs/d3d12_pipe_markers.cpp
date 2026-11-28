#include "shims/d3d12_xs/d3d12_pipe_markers.h"
#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include <intrin.h>
#include <algorithm>
#include <cstdio>

namespace xsx::d3d {
namespace {
// Converts a QueryPerformanceCounter reading into queue timestamp ticks.
struct GpuClock {
    std::uint64_t gpu = 0, cpu = 0, gpu_frequency = 0, cpu_frequency = 0;
    std::uint64_t At(std::uint64_t qpc) const noexcept {
        if (!cpu_frequency) return gpu;
        const auto elapsed = qpc > cpu ? qpc - cpu : 0ULL;
        std::uint64_t high = 0;
        const auto low = _umul128(elapsed, gpu_frequency, &high);
        if (high >= cpu_frequency) return UINT64_MAX;
        std::uint64_t remainder = 0;
        return gpu + _udiv128(high, low, cpu_frequency, &remainder);
    }
};

bool Publish(const PipeMarker& mark, const GpuClock& clock) noexcept {
    if (!mark.destination) return false;
    std::uint64_t val = mark.value;
    if (mark.kind != PipeValue::literal) {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        val = static_cast<std::uint64_t>(qpc.QuadPart);
        if (mark.kind == PipeValue::gpu_timestamp) val = clock.At(val);
    }
    __try {
        if (mark.is_64bit) {
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(mark.destination), static_cast<LONG64>(val));
        } else {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(mark.destination), static_cast<LONG>(val));
        }
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
}

PipeWriteLedger& PipeWriteLedger::Instance() {
    static PipeWriteLedger ledger;
    return ledger;
}

void PipeWriteLedger::Record(ID3D12Fence* published, std::uint64_t serial, const std::vector<PipeMarker>& marks) {
    std::lock_guard lock(mutex_);
    for (const auto& mark : marks) {
        const auto address = reinterpret_cast<std::uintptr_t>(mark.destination);
        const std::size_t bytes = mark.is_64bit ? 8u : 4u;
        // A later write replaces every earlier write it overlaps.
        auto it = writes_.lower_bound(address >= 7u ? address - 7u : 0u);
        while (it != writes_.end() && it->first < address + bytes) {
            if (it->first + it->second.bytes > address) it = writes_.erase(it);
            else ++it;
        }
        writes_[address] = {{published, serial, mark.value, mark.is_64bit, mark.kind}, bytes};
    }
}

std::optional<PipeWrite> PipeWriteLedger::Last(std::uintptr_t address, std::size_t bytes, bool& overlap) const {
    overlap = false;
    std::lock_guard lock(mutex_);
    std::optional<PipeWrite> exact;
    for (auto it = writes_.lower_bound(address >= 7u ? address - 7u : 0u);
         it != writes_.end() && it->first < address + bytes; ++it) {
        if (it->first + it->second.bytes <= address) continue;
        if (it->first == address && it->second.bytes == bytes) exact = it->second.write;
        else overlap = true;
    }
    return exact;
}

PipeMarkerQueue::~PipeMarkerQueue() { Drain(); }

void PipeMarkerQueue::Drain() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    changed_.notify_one();
    if (worker_.joinable()) worker_.join();
}

HRESULT PipeMarkerQueue::Enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, std::vector<PipeMarker> marks) {
    if (marks.empty()) return S_OK;
    GpuClock clock;
    if (std::any_of(marks.begin(), marks.end(), [](const PipeMarker& m) { return m.kind == PipeValue::gpu_timestamp; })) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        clock.cpu_frequency = static_cast<std::uint64_t>(frequency.QuadPart);
        if (FAILED(queue->GetTimestampFrequency(&clock.gpu_frequency)) ||
            FAILED(queue->GetClockCalibration(&clock.gpu, &clock.cpu))) return E_FAIL;
    }
    std::vector<PipeMarker> recorded = marks;
    std::uint64_t serial = 0;
    const auto hr = AfterRetirement(device, queue, [marks = std::move(marks), clock] {
        for (const auto& mark : marks) {
            if (!Publish(mark, clock)) XSX_LOG_ERROR("D3D12", "A bottom-of-pipe destination expired before GPU retirement");
        }
    }, &serial);
    if (SUCCEEDED(hr)) PipeWriteLedger::Instance().Record(published_.Get(), serial, recorded);
    return hr;
}

HRESULT PipeMarkerQueue::AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action,
                                         std::uint64_t* serial_out) {
    std::unique_lock lock(mutex_);
    if (!retired_) {
        const auto hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retired_));
        if (FAILED(hr)) return hr;
    }
    if (!published_) {
        const auto hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&published_));
        if (FAILED(hr)) return hr;
    }
    try {
        if (!worker_.joinable()) worker_ = std::thread(&PipeMarkerQueue::Run, this);
        jobs_.push_back({++serial_, std::move(action)});
    } catch (const std::exception&) {
        return E_OUTOFMEMORY;
    }
    const auto serial = serial_;
    const auto hr = queue->Signal(retired_.Get(), serial);
    if (FAILED(hr)) {
        jobs_.pop_back();
        return hr;
    }
    if (serial_out) *serial_out = serial;
    lock.unlock();
    changed_.notify_one();
    return queue->Wait(published_.Get(), serial);
}

void PipeMarkerQueue::Run() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return closing_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        auto completed = retired_->GetCompletedValue();
        HRESULT wait_hr = S_OK;
        if (completed < job.serial && SUCCEEDED(wait_hr = retired_->SetEventOnCompletion(job.serial, nullptr)))
            completed = retired_->GetCompletedValue();
        if (completed >= job.serial && completed != UINT64_MAX) {
            job.publish();
        } else {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (SUCCEEDED(retired_->GetDevice(IID_PPV_ARGS(&device)))) PollDeviceRemovedTelemetry(device.Get());
            char message[180];
            std::snprintf(message, sizeof(message), "GPU marker retirement failed: fence=%llu expected=%llu wait=0x%08lX reason=0x%08lX",
                completed, job.serial, static_cast<unsigned long>(wait_hr),
                static_cast<unsigned long>(device ? device->GetDeviceRemovedReason() : E_NOINTERFACE));
            XSX_LOG_ERROR("D3D12", message);
        }
        (void)published_->Signal(job.serial);
    }
}
} // namespace xsx::d3d
