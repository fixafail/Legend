#include "shims/xgameruntime/profile_picker.h"

#include <xinput.h>
#include <array>

namespace xsx::xgr {
namespace {

struct PickerState {
    const std::atomic<bool>& cancelled;
    std::array<WORD, XUSER_MAX_COUNT> previous{};
};

BOOL CALLBACK FindTitleWindow(HWND hwnd, LPARAM out) {
    DWORD process = 0;
    GetWindowThreadProcessId(hwnd, &process);
    if (process != GetCurrentProcessId() || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    *reinterpret_cast<HWND*>(out) = hwnd;
    return FALSE;
}

void PollControllers(HWND hwnd, PickerState& state, bool accept_input) {
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE pad{};
        const WORD held = XInputGetState(i, &pad) == ERROR_SUCCESS ? pad.Gamepad.wButtons : 0;
        const WORD down = held & ~state.previous[i];
        state.previous[i] = held;
        if (!accept_input) continue;
        if (down & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_A)) {
            EndDialog(hwnd, (down & XINPUT_GAMEPAD_B) || GetFocus() == GetDlgItem(hwnd, IDCANCEL) ? IDCANCEL : IDOK);
            return;
        }
        if (down & (XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT))
            SetFocus(GetDlgItem(hwnd, GetFocus() == GetDlgItem(hwnd, IDOK) ? IDCANCEL : IDOK));
    }
}

INT_PTR CALLBACK PickerProc(HWND hwnd, UINT msg, WPARAM key, LPARAM param) {
    if (msg == WM_INITDIALOG) {
        auto& state = *reinterpret_cast<PickerState*>(param);
        SetWindowLongPtrW(hwnd, DWLP_USER, param);
        PollControllers(hwnd, state, false);
        if (!SetTimer(hwnd, 1, 32, nullptr)) EndDialog(hwnd, IDCANCEL);
        return TRUE;
    }
    if (msg == WM_TIMER) {
        auto& state = *reinterpret_cast<PickerState*>(GetWindowLongPtrW(hwnd, DWLP_USER));
        if (state.cancelled.load()) EndDialog(hwnd, IDCANCEL);
        else PollControllers(hwnd, state, GetForegroundWindow() == hwnd);
        return TRUE;
    }
    if (msg == WM_COMMAND && (LOWORD(key) == IDOK || LOWORD(key) == IDCANCEL)) {
        EndDialog(hwnd, LOWORD(key));
        return TRUE;
    }
    if (msg == WM_CLOSE) {
        EndDialog(hwnd, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

} // namespace

HRESULT PickLocalProfile(const std::atomic<bool>& cancelled) {
    if (cancelled.load()) return E_ABORT;
    HWND owner = nullptr;
    EnumWindows(FindTitleWindow, reinterpret_cast<LPARAM>(&owner));
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&PickerProc), &module)) return HRESULT_FROM_WIN32(GetLastError());
    PickerState state{cancelled};
    const INT_PTR result = DialogBoxParamW(module, L"LOCAL_PROFILE", owner, PickerProc, reinterpret_cast<LPARAM>(&state));
    if (result == -1) return HRESULT_FROM_WIN32(GetLastError());
    return result == IDOK ? S_OK : E_ABORT;
}

} // namespace xsx::xgr
