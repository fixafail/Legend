#pragma once

#include "common/logger.h"
#include <windows.h>
#include <array>
#include <cstdio>
#include <mutex>
#include <set>

namespace xsx {

inline void TraceTextureLayout(const char* source, UINT dimension, UINT64 width, UINT height, UINT depth_or_array,
                               UINT mips, UINT format, UINT mode, UINT flags, UINT samples, UINT64 alignment,
                               UINT64 size) {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_TEXTURE_LAYOUT", nullptr, 0) != 0;
    if (!enabled || dimension < 2) return;
    static std::mutex mutex;
    static std::set<std::array<UINT64, 11>> seen;
    {
        std::lock_guard lock(mutex);
        if (!seen.insert({dimension, width, height, depth_or_array, mips, format, mode, flags, samples, alignment, size}).second) return;
    }
    char text[256]{};
    std::snprintf(text, sizeof(text), "Guest texture layout dim=%u %llux%ux%u mips=%u fmt=%u mode=0x%X flags=0x%X samples=%u alignment=%llu bytes=%llu",
                  dimension, width, height, depth_or_array, mips, format, mode, flags, samples, alignment, size);
    XSX_LOG_INFO(source, text);
}

} // namespace xsx
