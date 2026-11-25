#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdlib>
#include <new>

// The swapchain retains the source dimensions. Layout changes only the HWND's
// client in physical desktop pixels, including when Win32 maximizes its frame.
namespace xsx::d3d::desktop_window {

inline LONG Width(const RECT& r) noexcept { return r.right - r.left; }
inline LONG Height(const RECT& r) noexcept { return r.bottom - r.top; }

inline LONG MaxScale(LONG available_width, LONG available_height) noexcept {
    return (std::max)(0L, (std::min)({120L, available_width / 16, available_height / 9}));
}

inline RECT CenteredCanvas(const RECT& available) noexcept {
    const LONG scale = MaxScale(Width(available), Height(available));
    if (!scale) return available;
    const LONG left = available.left + (Width(available) - scale * 16) / 2;
    const LONG top = available.top + (Height(available) - scale * 9) / 2;
    return {left, top, left + scale * 16, top + scale * 9};
}

struct PhysicalPixels {
    DPI_AWARENESS_CONTEXT previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ~PhysicalPixels() { if (previous) SetThreadDpiAwarenessContext(previous); }
};

struct Geometry {
    RECT outer{}, client{}, work{};
    LONG trim_w{}, trim_h{};
    bool Read(HWND hwnd) noexcept {
        WINDOWINFO window{sizeof(WINDOWINFO)};
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (!GetWindowInfo(hwnd, &window) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
        outer = window.rcWindow;
        client = window.rcClient;
        work = monitor.rcWork;
        trim_w = (std::max)(0L, Width(outer) - Width(client));
        trim_h = (std::max)(0L, Height(outer) - Height(client));
        return true;
    }
    LONG Limit() const noexcept { return MaxScale(Width(work) - trim_w, Height(work) - trim_h); }
    RECT Restored(bool initial) const noexcept {
        const LONG limit = Limit();
        if (!limit) return outer;
        const bool already_widescreen = Width(client) == (Height(client) / 9) * 16 && Height(client) % 9 == 0;
        const LONG scale = initial && !already_widescreen ? limit : std::clamp((Width(client) + 8) / 16, 1L, limit);
        const LONG width = scale * 16 + trim_w, height = scale * 9 + trim_h;
        const LONG left = std::clamp(outer.left, work.left, work.right - width);
        const LONG top = std::clamp(outer.top, work.top, work.bottom - height);
        return {left, top, left + width, top + height};
    }
    void SizeDrag(RECT& r, WPARAM edge) const noexcept {
        const LONG limit = Limit();
        if (!limit) return;
        const LONG width = Width(r) - trim_w, height = Height(r) - trim_h;
        const bool vertical = edge == WMSZ_TOP || edge == WMSZ_BOTTOM;
        const bool corner = edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT ||
                            edge == WMSZ_BOTTOMLEFT || edge == WMSZ_BOTTOMRIGHT;
        const bool use_height = vertical || (corner && 16LL * std::abs(height - Height(client)) >
                                                       9LL * std::abs(width - Width(client)));
        const LONG scale = std::clamp(use_height ? (height + 4) / 9 : (width + 8) / 16, 1L, limit);
        const LONG w = 16 * scale + trim_w, h = 9 * scale + trim_h;
        if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) r.left = r.right - w;
        else r.right = r.left + w;
        if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) r.top = r.bottom - h;
        else r.bottom = r.top + h;
    }
};

inline bool ConvertRect(HWND hwnd, RECT& r, bool to_physical) noexcept {
    const auto context = GetWindowDpiAwarenessContext(hwnd);
    if (GetAwarenessFromDpiAwarenessContext(context) == DPI_AWARENESS_PER_MONITOR_AWARE) return true;
    // The point-conversion APIs reject proposed resize coordinates outside the current HWND.
    // Anchor the scale conversion at its current frame and extrapolate into the proposed rectangle.
    RECT logical{}, physical{};
    const auto previous = SetThreadDpiAwarenessContext(context);
    const bool valid = GetWindowRect(hwnd, &logical) != 0;
    if (previous) SetThreadDpiAwarenessContext(previous);
    if (!valid) return false;
    UINT dx{}, dy{};
    const UINT logical_dpi = GetDpiForWindow(hwnd);
    {
        PhysicalPixels units;
        using GetMonitorDpi = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static const auto get_monitor_dpi = [] {
            const auto lib = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return lib ? reinterpret_cast<GetMonitorDpi>(GetProcAddress(lib, "GetDpiForMonitor")) : nullptr;
        }();
        if (!GetWindowRect(hwnd, &physical) || !get_monitor_dpi || !logical_dpi ||
            FAILED(get_monitor_dpi(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), 0, &dx, &dy)) ||
            !dx || !dy) return false;
    }
    const auto project = [&](LONG value, LONG logical_origin, LONG physical_origin, UINT monitor_dpi) {
        return to_physical ? physical_origin + MulDiv(value - logical_origin, monitor_dpi, logical_dpi) :
                             logical_origin + MulDiv(value - physical_origin, logical_dpi, monitor_dpi);
    };
    r = {project(r.left, logical.left, physical.left, dx), project(r.top, logical.top, physical.top, dy),
         project(r.right, logical.left, physical.left, dx), project(r.bottom, logical.top, physical.top, dy)};
    return true;
}

inline void Fit(HWND hwnd, bool initial = false) noexcept {
    if (!IsWindow(hwnd) || IsIconic(hwnd)) return;
    PhysicalPixels units;
    if (IsZoomed(hwnd)) {
        if (initial) SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return;
    }
    Geometry g;
    if (!g.Read(hwnd) || Width(g.client) <= 0 || Height(g.client) <= 0) return;
    const RECT result = g.Restored(initial);
    if (!EqualRect(&result, &g.outer))
        SetWindowPos(hwnd, nullptr, result.left, result.top, Width(result), Height(result),
                     SWP_NOZORDER | SWP_NOACTIVATE);
}

inline bool SizeDrag(HWND hwnd, RECT& logical, WPARAM edge) noexcept {
    if (IsZoomed(hwnd)) return false;
    RECT r = logical;
    if (!ConvertRect(hwnd, r, true)) return false;
    {
        PhysicalPixels units;
        Geometry g;
        if (!g.Read(hwnd)) return false;
        g.SizeDrag(r, edge);
    }
    if (!ConvertRect(hwnd, r, false)) return false;
    logical = r;
    return true;
}

inline constexpr wchar_t bars_property[] = L"XSX.DesktopPresentation.Bars";
struct Bars { RECT available{}, canvas{}; };

inline void ClearBars(HWND hwnd) noexcept {
    delete static_cast<Bars*>(RemovePropW(hwnd, bars_property));
}

inline bool MaximizedClient(HWND hwnd, const RECT& outer, RECT& client) noexcept {
    if (!IsZoomed(hwnd)) { ClearBars(hwnd); return false; }
    RECT room = client;
    if (!ConvertRect(hwnd, room, true)) return false;
    RECT result = CenteredCanvas(room);
    if (EqualRect(&room, &result)) { ClearBars(hwnd); return false; }
    if (!ConvertRect(hwnd, result, false)) return false;
    auto* bars = static_cast<Bars*>(GetPropW(hwnd, bars_property));
    if (!bars) {
        bars = new (std::nothrow) Bars;
        if (!bars) return false;
        if (!SetPropW(hwnd, bars_property, bars)) { delete bars; return false; }
    }
    bars->available = client;
    bars->canvas = result;
    OffsetRect(&bars->available, -outer.left, -outer.top);
    OffsetRect(&bars->canvas, -outer.left, -outer.top);
    client = result;
    return true;
}

inline bool InLetterbox(HWND hwnd, LPARAM position) noexcept {
    auto* bars = static_cast<const Bars*>(GetPropW(hwnd, bars_property));
    if (!bars) return false;
    RECT outer{};
    if (!GetWindowRect(hwnd, &outer)) return false;
    const POINT point{static_cast<short>(LOWORD(position)) - outer.left,
                      static_cast<short>(HIWORD(position)) - outer.top};
    return PtInRect(&bars->available, point) && !PtInRect(&bars->canvas, point);
}

inline void PaintBars(HWND hwnd) noexcept {
    auto* bars = static_cast<const Bars*>(GetPropW(hwnd, bars_property));
    if (!bars) return;
    const HDC dc = GetWindowDC(hwnd);
    if (!dc) return;
    const auto& c = bars->canvas;
    const int save = SaveDC(dc);
    if (save) {
        ExcludeClipRect(dc, c.left, c.top, c.right, c.bottom);
        FillRect(dc, &bars->available, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        RestoreDC(dc, save);
    }
    ReleaseDC(hwnd, dc);
}

} // namespace xsx::d3d::desktop_window
