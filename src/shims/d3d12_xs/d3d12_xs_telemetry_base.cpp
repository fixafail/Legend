#include "shims/d3d12_xs/d3d12_xs_telemetry.h"

#include "common/logger.h"
#include "common/telemetry.h"

#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Telemetry that needs no device state: queue fence traces and workaround counters.
namespace xsx::d3d {

struct QueueFenceTrace::State {
    struct Observation {
        UINT id;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 target, started;
        bool reported_pending = false;
    };
    const void* queue;
    D3D12_COMMAND_LIST_TYPE type;
    static inline std::atomic<UINT64> next_queue{0};
    const UINT64 lifetime = ++next_queue;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Observation> pending;
    bool closing = false;
    UINT serial = 0;
    std::thread worker;

    explicit State(ID3D12CommandQueue* q) : queue(q), type(q->GetDesc().Type), worker([this] { Sample(); }) {}
    ~State() {
        { std::lock_guard lock(mutex); closing = true; }
        changed.notify_one();
        worker.join();
    }
    void LogValue(const Observation& o, UINT64 done, const char* status) const {
        char line[220]{};
        std::snprintf(line, sizeof(line), "%s queue=%p lifetime=%llu type=%u id=%u fence=%p target=%llu native=%llu",
                      status, queue, lifetime, static_cast<UINT>(type), o.id, o.fence.Get(), o.target, done);
        XSX_LOG_INFO("GPU_QUEUE", line);
    }
    void Sample() {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [this] { return closing || !pending.empty(); });
            const auto now = GetTickCount64();
            std::erase_if(pending, [&](Observation& o) {
                const auto done = o.fence->GetCompletedValue();
                if (done == UINT64_MAX || done >= o.target) {
                    LogValue(o, done, done == UINT64_MAX ? "device-removed" : "target-reached");
                    return true;
                }
                if (closing || (!o.reported_pending && now - o.started >= 1000)) {
                    LogValue(o, done, closing ? "pending-at-close" : "pending");
                    o.reported_pending = true;
                }
                return false;
            });
            if (closing) return;
            if (!pending.empty())
                changed.wait_for(lock, std::chrono::milliseconds(100), [this] { return closing; });
        }
    }
};

QueueFenceTrace::QueueFenceTrace(ID3D12CommandQueue* queue) : state_(std::make_unique<State>(queue)) {}
QueueFenceTrace::~QueueFenceTrace() = default;

void QueueFenceTrace::Observe(const char* operation, ID3D12Fence* fence, UINT64 target, HRESULT result,
                             const std::string& lists) {
    auto& s = *state_;
    std::lock_guard lock(s.mutex);
    const auto id = ++s.serial;
    if (id > 256) {
        if (id == 257) XSX_LOG_INFO("GPU_QUEUE", "Queue trace reached 256 fence operations on one queue");
        return;
    }
    char line[220]{};
    std::snprintf(line, sizeof(line), "%s queue=%p lifetime=%llu type=%u id=%u fence=%p target=%llu hr=0x%08lX",
                  operation, s.queue, s.lifetime, static_cast<UINT>(s.type), id, fence, target, static_cast<unsigned long>(result));
    XSX_LOG_INFO("GPU_QUEUE", std::string(line) + lists);
    if (FAILED(result) || !fence) return;
    State::Observation observation{id, fence, target, GetTickCount64()};
    const auto done = fence->GetCompletedValue();
    if (done == UINT64_MAX || done >= target) {
        s.LogValue(observation, done, done == UINT64_MAX ? "device-removed" : "target-reached");
        return;
    }
    s.pending.push_back(std::move(observation));
    s.changed.notify_one();
}

void RecordFormatSanitizeTelemetry(DXGI_FORMAT before_fmt, DXGI_FORMAT after_fmt) noexcept {
    if (before_fmt != after_fmt) {
        xsx::GlobalTelemetry().workaround_format_sanitize.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordTopologyApproxTelemetry() noexcept {
    xsx::GlobalTelemetry().workaround_topology_approx.fetch_add(1u, std::memory_order_relaxed);
}

} // namespace xsx::d3d
