#pragma once

#include <windows.h>

namespace xsx {
inline constexpr char kDrawSubmitCheckpoint[] = "XSX diagnostic draw ready for native submit";
inline constexpr char kTracedSubmitCheckpoint[] = "XSX diagnostic traced submission reached";
inline constexpr DWORD kCaptureCheckpointExit = 125;
inline constexpr char kBackingChangedCheckpoint[] = "XSX diagnostic buffer backing changed";
inline constexpr DWORD kBackingChangedExit = 126;

inline bool StopBeforeCapturedDraw() noexcept {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"XSX_STOP_BEFORE_CAPTURED_DRAW", value, 2) == 1 && value[0] == L'1';
}
inline bool TracedSubmitCheckpointEnabled() noexcept {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"XSX_STOP_BEFORE_TRACED_SUBMIT", value, 2) == 1 && value[0] == L'1';
}
} // namespace xsx
