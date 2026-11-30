#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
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

void RecordDesktopPresent(std::uint64_t frame) noexcept {
    static const std::unique_ptr<FILE, decltype(&std::fclose)> file([]() -> FILE* {
        // PKT-31 (C-08): on the heap; the first present runs on a title thread.
        const DWORD needed = GetEnvironmentVariableW(L"XSX_PRESENT_TIMES", nullptr, 0u);
        if (!needed) return nullptr;
        std::wstring path(needed, L'\0');
        const auto length = GetEnvironmentVariableW(L"XSX_PRESENT_TIMES", path.data(), needed);
        FILE* out = nullptr;
        if (!length || length >= needed || _wfopen_s(&out, path.c_str(), L"wb")) return nullptr;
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

// PKT-27 (K-06): what the emulator knows about a faulting GPU address (d3d12_xs_wrappers.cpp).
std::string DescribeFaultAddress(std::uint64_t va) noexcept;

namespace {
// Names, types and objects of a DRED allocation list (the first 16).
void LogDredAllocations(const char* list, const D3D12_DRED_ALLOCATION_NODE1* node) noexcept {
    for (unsigned i = 0; node && i < 16u; ++i, node = node->pNext) {
        char name[160] = "";
        if (node->ObjectNameA) std::snprintf(name, sizeof(name), "%s", node->ObjectNameA);
        else if (node->ObjectNameW) WideCharToMultiByte(CP_UTF8, 0, node->ObjectNameW, -1, name, sizeof(name), nullptr, nullptr);
        char line[256]{};
        std::snprintf(line, sizeof(line), "DRED page fault %s allocation #%u type=%u object=%p name=%s", list, i,
                      static_cast<unsigned>(node->AllocationType), static_cast<const void*>(node->pObject), name[0] ? name : "-");
        XSX_LOG_ERROR("d3d12_xs.dll", line);
    }
}
} // namespace

void LogDredReportOnce(ID3D12Device* dev) noexcept {
    PollDrawInputCapture();
    static std::atomic<bool> done{false};
    if (!dev || done.exchange(true)) return;
    auto& telem = xsx::GlobalTelemetry();
    telem.dred_collection_state.store(1u, std::memory_order_release);
    struct DredFlushGuard {
        xsx::TelemetrySharedBlock& blk;
        ~DredFlushGuard() noexcept {
            FlushGpuAllocationTrace();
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
    HRESULT bc_hr = E_NOINTERFACE;
    if (SUCCEEDED(dred->QueryInterface(IID_PPV_ARGS(&dred1))) && SUCCEEDED(bc_hr = dred1->GetAutoBreadcrumbsOutput1(&bc1))) {
        LogBreadcrumbs(bc1.pHeadAutoBreadcrumbNode);
    } else {
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
        if (SUCCEEDED(bc_hr = dred->GetAutoBreadcrumbsOutput(&bc))) LogBreadcrumbs(bc.pHeadAutoBreadcrumbNode);
    }
    // PKT-35 (run #10f): the interface answers even when DRED was never enabled, and its outputs then
    // fail; that used to end in silence and a log line that called the report "flushed".
    if (FAILED(bc_hr)) {
        char line[224]{};
        std::snprintf(line, sizeof(line),
                      "DRED auto-breadcrumbs unavailable (hr=0x%08lX), usually because DRED was not enabled before the "
                      "device was created (XSX_D3D12_DRED=1; the launcher sets it for controlled runs)",
                      static_cast<unsigned long>(bc_hr));
        XSX_LOG_WARN("d3d12_xs.dll", line);
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf1{};
    HRESULT pf_hr = E_NOINTERFACE;
    if (dred1 && SUCCEEDED(pf_hr = dred1->GetPageFaultAllocationOutput1(&pf1))) {
        char line[128]{};
        std::snprintf(line, sizeof(line), "DRED page fault VA=0x%llX existing=%p freed=%p",
                      static_cast<unsigned long long>(pf1.PageFaultVA),
                      static_cast<const void*>(pf1.pHeadExistingAllocationNode),
                      static_cast<const void*>(pf1.pHeadRecentFreedAllocationNode));
        XSX_LOG_ERROR("d3d12_xs.dll", line);
        LogDredAllocations("existing", pf1.pHeadExistingAllocationNode);
        LogDredAllocations("recently freed", pf1.pHeadRecentFreedAllocationNode);
        if (pf1.PageFaultVA) XSX_LOG_ERROR("d3d12_xs.dll", "DRED page fault address: " + DescribeFaultAddress(pf1.PageFaultVA));
    } else {
        D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
        if (SUCCEEDED(pf_hr = dred->GetPageFaultAllocationOutput(&pf))) {
            char line[128]{};
            std::snprintf(line, sizeof(line), "DRED page fault VA=0x%llX existing=%p freed=%p",
                          static_cast<unsigned long long>(pf.PageFaultVA),
                          static_cast<const void*>(pf.pHeadExistingAllocationNode),
                          static_cast<const void*>(pf.pHeadRecentFreedAllocationNode));
            XSX_LOG_ERROR("d3d12_xs.dll", line);
            if (pf.PageFaultVA) XSX_LOG_ERROR("d3d12_xs.dll", "DRED page fault address: " + DescribeFaultAddress(pf.PageFaultVA));
        }
    }
    if (FAILED(pf_hr)) {
        char line[128]{};
        std::snprintf(line, sizeof(line), "DRED page-fault data unavailable (hr=0x%08lX)", static_cast<unsigned long>(pf_hr));
        XSX_LOG_WARN("d3d12_xs.dll", line);
    }
    if (dred1) dred1->Release();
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
            DrainNetReportsForNative(native_dev, "device removed");
            DumpTracedIndirectFolds();
#ifdef XSX_ENABLE_TRACE_OP
            PollDrawProbes();
#endif
        }
    }
}

} // namespace xsx::d3d
