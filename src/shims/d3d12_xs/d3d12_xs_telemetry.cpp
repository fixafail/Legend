#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include "shims/d3d12_xs/draw_input_capture.h"
#ifdef XSX_ENABLE_TRACE_OP
#include "shims/d3d12_xs/d3d12_draw_probe.h"
#endif

#include "common/logger.h"
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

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

void RecordDesktopPresent(std::uint64_t frame) noexcept {
    static const std::unique_ptr<FILE, decltype(&std::fclose)> file([]() -> FILE* {
        wchar_t path[32768]{};
        const auto length = GetEnvironmentVariableW(L"XSX_PRESENT_TIMES", path, static_cast<DWORD>(std::size(path)));
        FILE* out = nullptr;
        if (!length || length >= std::size(path) || _wfopen_s(&out, path, L"wb")) return nullptr;
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        std::fprintf(out, "qpc_frequency,%lld\nframe,qpc,draws,mesh,indirect,dispatch\n", frequency.QuadPart);
        return out;
    }(), std::fclose);
    if (!file) return;
    const auto tick = xsx::QueryQpcNow();
    const auto& t = xsx::GlobalTelemetry();
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    std::fprintf(file.get(), "%llu,%lld,%llu,%llu,%llu,%llu\n", frame, tick,
        t.draws_executed.load(std::memory_order_relaxed), t.mesh_dispatches_executed.load(std::memory_order_relaxed),
        t.indirect_executed.load(std::memory_order_relaxed), t.dispatches_executed.load(std::memory_order_relaxed));
    static ULONGLONG last_flush = 0;
    const auto now = GetTickCount64();
    if (now - last_flush >= 1000) {
        std::fflush(file.get());
        last_flush = now;
    }
}

bool DredShaderMarkersEnabled() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_D3D12_SHADER_MARKERS", nullptr, 0) != 0;
    return enabled;
}

namespace {
struct SubmittedShaderMarkers {
    std::uint64_t submit_seq;
    ID3D12GraphicsCommandList* list;
    std::vector<std::string> markers;
};
std::mutex submitted_mutex;
std::deque<SubmittedShaderMarkers> submitted_markers;
std::size_t marker_count = 0;
std::uint64_t next_submit_seq = 0;
}

void RecordSubmittedShaderMarkers(ID3D12GraphicsCommandList* list, const std::vector<std::string>& markers) {
    if (markers.empty() || markers.size() > 65536) return;
    std::lock_guard lock(submitted_mutex);
    submitted_markers.push_back({++next_submit_seq, list, markers});
    marker_count += markers.size();
    while (marker_count > 65536 || submitted_markers.size() > 1024) {
        marker_count -= submitted_markers.front().markers.size();
        submitted_markers.pop_front();
    }
}

// Some runtimes retain marker opcodes without their PIX strings. Match the
// actual native list and its full marker count. Report the newest submission's
// active and remaining markers explicitly alongside any older recordings on the
// same reused ID3D12GraphicsCommandList*.
static void LogSubmittedShaderMarkers(ID3D12GraphicsCommandList* list, const D3D12_AUTO_BREADCRUMB_OP* ops,
                                      UINT done, UINT total) {
    if (!DredShaderMarkersEnabled() || !ops || !done || total > 65536) return;
    const auto before = std::count(ops, ops + done, D3D12_AUTO_BREADCRUMB_OP_SETMARKER);
    const auto count = before + std::count(ops + done, ops + total, D3D12_AUTO_BREADCRUMB_OP_SETMARKER);
    if (!before) return;
    std::vector<std::string> candidates;
    std::uint64_t newest_seq = 0;
    std::vector<std::string> newest_markers;
    {
        std::lock_guard lock(submitted_mutex);
        for (auto it = submitted_markers.rbegin(); it != submitted_markers.rend(); ++it) {
            if (it->list != list || it->markers.size() != static_cast<std::size_t>(count)) continue;
            if (!newest_seq) {
                newest_seq = it->submit_seq;
                newest_markers = it->markers;
            }
            auto end = it->markers.begin() + before;
            auto last = std::find_if(std::make_reverse_iterator(end), it->markers.rend(),
                                     [](const auto& marker) { return !marker.empty(); });
            if (last != it->markers.rend() && std::find(candidates.begin(), candidates.end(), *last) == candidates.end())
                candidates.push_back(*last);
        }
    }
    const bool has_hung_op = done < total;
    const unsigned hung_op = has_hung_op ? static_cast<unsigned>(ops[done]) : 0u;
    const bool is_compute_op = has_hung_op &&
        (ops[done] == D3D12_AUTO_BREADCRUMB_OP_DISPATCH ||
         ops[done] == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT);
    XSX_LOG_ERROR("d3d12_xs.dll", "DRED submitted markers " + std::to_string(before) + "/" +
        std::to_string(count) + " newest_submit_seq=" + std::to_string(newest_seq) +
        (has_hung_op ? (" active_op_index=" + std::to_string(done) + " active_op=" + std::to_string(hung_op)) : std::string()) +
        " distinct shader candidates=" + std::to_string(candidates.size()));
    for (std::size_t ci = 0; ci < candidates.size(); ++ci) {
        std::string prefix = is_compute_op
            ? ("DRED active op #" + std::to_string(done) + " (op=" + std::to_string(hung_op) +
               (ci == 0 ? ", newest) " : ", older reused list) "))
            : std::string(ci == 0 ? "DRED bound stages (newest) " : "DRED bound stages (older reused list) ");
        XSX_LOG_ERROR("d3d12_xs.dll", prefix + candidates[ci]);
    }
    if (!newest_markers.empty()) {
        const std::size_t start_m = before > 2 ? static_cast<std::size_t>(before - 2) : 0u;
        const std::size_t end_m = (std::min)(newest_markers.size(), static_cast<std::size_t>(before + 6));
        std::string window;
        for (std::size_t mi = start_m; mi < end_m; ++mi) {
            if (!window.empty()) window += " | ";
            if (mi + 1 == static_cast<std::size_t>(before)) window += "*";
            window += "#" + std::to_string(mi + 1) + "=" + (newest_markers[mi].empty() ? "<keep>" : newest_markers[mi]);
        }
        XSX_LOG_ERROR("d3d12_xs.dll", "DRED newest marker window: " + window);
    }
}

template<class Node>
static void LogBreadcrumbs(const Node* node) {
    unsigned completed = 0, active = 0, pending = 0;
    for (; node; node = node->pNext) {
        const UINT total = node->BreadcrumbCount;
        const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
        if (done >= total) { ++completed; continue; }
        if (done ? ++active > 24 : ++pending > 6) continue;
        const UINT history_start = total > 65536 ? total - 65536 : 0;
        const UINT first = (std::max)(history_start, done > 12 ? done - 12 : 0);
        const UINT end = done + (std::min)(32u, total - done);
        std::string ops;
        for (UINT i = first; node->pCommandHistory && i < end; ++i) {
            if (i != first) ops += ',';
            if (i == done) ops += '*';
            ops += std::to_string(static_cast<unsigned>(node->pCommandHistory[i % 65536]));
        }
        const wchar_t* context = L"";
        if constexpr (requires { node->pBreadcrumbContexts; }) {
            UINT nearest = 0;
            for (UINT j = 0; node->pBreadcrumbContexts && j < node->BreadcrumbContextsCount; ++j) {
                const auto& entry = node->pBreadcrumbContexts[j];
                if (entry.BreadcrumbIndex <= done && entry.BreadcrumbIndex >= nearest && entry.pContextString) {
                    nearest = entry.BreadcrumbIndex;
                    context = entry.pContextString;
                }
            }
        }
        char line[1024]{};
        std::snprintf(line, sizeof(line), "DRED list=%p %s%.72ls queue=%s%.72ls completed=%u/%u ops@%u=[%s] context=%.240ls",
            static_cast<void*>(node->pCommandList),
            node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "?",
            node->pCommandListDebugNameW ? node->pCommandListDebugNameW : L"",
            node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "?",
            node->pCommandQueueDebugNameW ? node->pCommandQueueDebugNameW : L"",
            done, total, first, ops.c_str(), context);
        XSX_LOG_ERROR("d3d12_xs.dll", line);
        if (done) LogSubmittedShaderMarkers(node->pCommandList, node->pCommandHistory, done, total);
    }
    XSX_LOG_ERROR("d3d12_xs.dll", "DRED command lists completed=" + std::to_string(completed) +
        " partially executed=" + std::to_string(active) + " pending=" + std::to_string(pending));
}

void LogDredReportOnce(ID3D12Device* dev) noexcept {
    PollDrawInputCapture();
    static std::atomic<bool> done{false};
    if (!dev || done.exchange(true)) return;
    auto& telem = xsx::GlobalTelemetry();
    telem.dred_collection_state.store(1u, std::memory_order_release);
    struct DredFlushGuard {
        xsx::TelemetrySharedBlock& blk;
        ~DredFlushGuard() noexcept {
            xsx::FlushLogFile();
            blk.dred_collection_state.store(2u, std::memory_order_release);
        }
    } guard{telem};
    char hdr[96]{};
    std::snprintf(hdr, sizeof(hdr), "Device removed: reason=0x%08lX",
                  static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
    XSX_LOG_ERROR("d3d12_xs.dll", hdr);
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData), reinterpret_cast<void**>(&dred))) || !dred) {
        XSX_LOG_WARN("d3d12_xs.dll", "DRED data unavailable (set XSX_D3D12_DRED=1)");
        return;
    }
    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc1{};
    if (SUCCEEDED(dred->QueryInterface(IID_PPV_ARGS(&dred1))) && SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&bc1))) {
        LogBreadcrumbs(bc1.pHeadAutoBreadcrumbNode);
    } else {
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc))) LogBreadcrumbs(bc.pHeadAutoBreadcrumbNode);
    }
    if (dred1) dred1->Release();
    D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf))) {
        char line[128]{};
        std::snprintf(line, sizeof(line), "DRED page fault VA=0x%llX existing=%p freed=%p",
                      static_cast<unsigned long long>(pf.PageFaultVA),
                      static_cast<const void*>(pf.pHeadExistingAllocationNode),
                      static_cast<const void*>(pf.pHeadRecentFreedAllocationNode));
        XSX_LOG_ERROR("d3d12_xs.dll", line);
    }
    dred->Release();
}


void ScopedPsoTelemetry::Finish(bool created_native, bool failed_d3d_or_compile) noexcept {
    if (finished_) return;
    finished_ = true;
    auto& t = xsx::GlobalTelemetry();
    const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - start_qpc_);
    t.pso_create_calls.fetch_add(1u, std::memory_order_relaxed);
    t.pso_create_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
    if (created_native) {
        t.psos_native.fetch_add(1u, std::memory_order_relaxed);
    } else {
        t.psos_dummy.fetch_add(1u, std::memory_order_relaxed);
        t.workaround_dummy_pso.fetch_add(1u, std::memory_order_relaxed);
        if (failed_d3d_or_compile) {
            t.psos_failed.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    xsx::MaybeTick1Hz();
}

void RecordDrawTelemetry(bool executed) noexcept {
    auto& t = xsx::GlobalTelemetry();
    if (executed) {
        t.draws_executed.fetch_add(1u, std::memory_order_relaxed);
    } else {
        t.draws_skipped.fetch_add(1u, std::memory_order_relaxed);
        t.workaround_draw_skip.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordDispatchTelemetry(bool executed) noexcept {
    auto& t = xsx::GlobalTelemetry();
    if (executed) {
        t.dispatches_executed.fetch_add(1u, std::memory_order_relaxed);
    } else {
        t.dispatches_skipped.fetch_add(1u, std::memory_order_relaxed);
        t.workaround_draw_skip.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordIndirectTelemetry(bool executed) noexcept {
    auto& t = xsx::GlobalTelemetry();
    if (executed) {
        t.indirect_executed.fetch_add(1u, std::memory_order_relaxed);
    } else {
        t.indirect_skipped.fetch_add(1u, std::memory_order_relaxed);
        t.workaround_draw_skip.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordMeshDispatchTelemetry(bool executed) noexcept {
    auto& t = xsx::GlobalTelemetry();
    if (executed) {
        t.mesh_dispatches_executed.fetch_add(1u, std::memory_order_relaxed);
    } else {
        t.mesh_dispatches_skipped.fetch_add(1u, std::memory_order_relaxed);
        t.workaround_draw_skip.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordFormatSanitizeTelemetry(DXGI_FORMAT before_fmt, DXGI_FORMAT after_fmt) noexcept {
    if (before_fmt != after_fmt) {
        xsx::GlobalTelemetry().workaround_format_sanitize.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordTopologyApproxTelemetry() noexcept {
    xsx::GlobalTelemetry().workaround_topology_approx.fetch_add(1u, std::memory_order_relaxed);
}

namespace {
struct DeviceRemovalWatchState {
    std::mutex mutex;
    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    HANDLE wait = nullptr;
};
DeviceRemovalWatchState g_dev_watch;

VOID CALLBACK OnDeviceRemoved(PVOID context, BOOLEAN) {
    PollDeviceRemovedTelemetry(static_cast<ID3D12Device*>(context));
}
} // namespace

void WatchDeviceRemoval(ID3D12Device* native_dev) noexcept {
    if (!native_dev) return;
    std::lock_guard lock(g_dev_watch.mutex);
    if (g_dev_watch.device != nullptr) return;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE wait = nullptr;
    if (!event || FAILED(native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        FAILED(fence->SetEventOnCompletion(UINT64_MAX, event)) ||
        !RegisterWaitForSingleObject(&wait, event, OnDeviceRemoved, native_dev, INFINITE, WT_EXECUTEONLYONCE)) {
        XSX_LOG_WARN("d3d12_xs.dll", "Device-removal watch unavailable; DRED is logged on the next failing call");
        if (wait) (void)UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
        if (event) CloseHandle(event);
        return;
    }
    g_dev_watch.device = native_dev;
    g_dev_watch.fence = std::move(fence);
    g_dev_watch.event = event;
    g_dev_watch.wait = wait;
}

void UnwatchDeviceRemoval(ID3D12Device* native_dev) noexcept {
    if (!native_dev) return;
    HANDLE wait = nullptr;
    HANDLE event = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    {
        std::lock_guard lock(g_dev_watch.mutex);
        if (g_dev_watch.device != native_dev) return;
        g_dev_watch.device = nullptr;
        wait = std::exchange(g_dev_watch.wait, nullptr);
        event = std::exchange(g_dev_watch.event, nullptr);
        fence = std::move(g_dev_watch.fence);
    }
    if (wait) (void)UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
    if (event) CloseHandle(event);
    fence.Reset();
}

void PollDeviceRemovedTelemetry(ID3D12Device* native_dev) noexcept {
    if (!native_dev) return;
    const HRESULT reason = native_dev->GetDeviceRemovedReason();
    if (FAILED(reason)) {
        auto& t = xsx::GlobalTelemetry();
        const auto hr_u = static_cast<std::uint32_t>(reason);
        const std::uint32_t prev = t.last_device_removed_hr.exchange(hr_u, std::memory_order_acq_rel);
        if (prev != hr_u) {
            t.device_removed_count.fetch_add(1u, std::memory_order_relaxed);
            LogDredReportOnce(native_dev);
            DumpTracedIndirectFolds();
#ifdef XSX_ENABLE_TRACE_OP
            PollDrawProbes();
#endif
        }
    }
}

} // namespace xsx::d3d
