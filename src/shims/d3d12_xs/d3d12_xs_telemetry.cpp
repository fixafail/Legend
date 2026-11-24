#include "shims/d3d12_xs/d3d12_xs_telemetry.h"

namespace xsx::d3d {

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

void PollDeviceRemovedTelemetry(ID3D12Device* native_dev) noexcept {
    if (!native_dev) return;
    const HRESULT reason = native_dev->GetDeviceRemovedReason();
    if (FAILED(reason)) {
        auto& t = xsx::GlobalTelemetry();
        const auto hr_u = static_cast<std::uint32_t>(reason);
        const std::uint32_t prev = t.last_device_removed_hr.exchange(hr_u, std::memory_order_acq_rel);
        if (prev != hr_u) {
            t.device_removed_count.fetch_add(1u, std::memory_order_relaxed);
        }
    }
}

} // namespace xsx::d3d
