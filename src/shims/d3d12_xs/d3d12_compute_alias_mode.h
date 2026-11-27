#pragma once

#include <windows.h>
#include <atomic>
#include <cstring>

namespace xsx::d3d {

enum class ComputeAliasMode { disabled, automatic, snapshot };
inline std::atomic<int>& ComputeAliasModeOverride() noexcept {
    static std::atomic<int> override_mode{-1};
    return override_mode;
}
inline ComputeAliasMode ControlledComputeAliasMode() noexcept {
    const int ov = ComputeAliasModeOverride().load(std::memory_order_relaxed);
    if (ov == 0) return ComputeAliasMode::disabled;
    if (ov == 1) return ComputeAliasMode::automatic;
    if (ov == 2) return ComputeAliasMode::snapshot;
    static const auto mode = [] {
        char value[16]{};
        if (!GetEnvironmentVariableA("XSX_COMPUTE_BUFFER_ALIASES", value, sizeof(value)))
            return ComputeAliasMode::disabled;
        if (!std::strcmp(value, "auto"))
            return ComputeAliasMode::automatic;
        if (!std::strcmp(value, "snapshot"))
            return ComputeAliasMode::snapshot;
        return ComputeAliasMode::disabled;
    }();
    return mode;
}

} // namespace xsx::d3d
