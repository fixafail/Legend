#include "shims/d3d12_xs/d3d12_pipe_markers.h"
#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include <cstdio>

namespace xsx::d3d {
namespace {
bool Publish(const PipeMarker& mark) noexcept {
    if (!mark.destination) return false;
    std::uint64_t val = mark.value;
    if (mark.is_timestamp) {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        val = static_cast<std::uint64_t>(qpc.QuadPart);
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
    return AfterRetirement(device, queue, [marks = std::move(marks)] {
        for (const auto& mark : marks) {
            if (!Publish(mark)) XSX_LOG_ERROR("D3D12", "A bottom-of-pipe destination expired before GPU retirement");
        }
    });
}

HRESULT PipeMarkerQueue::AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action) {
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
