#pragma once

#include <windows.h>
#include <cstring>

namespace xsx::d3d {

enum class ComputeAliasMode { disabled, automatic, snapshot };
inline ComputeAliasMode ControlledComputeAliasMode() noexcept {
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
