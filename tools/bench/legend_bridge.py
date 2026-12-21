#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

"""Legend Runtime, Capture & A/B Telemetry Bridge.

Lives strictly outside all source repos (`i:\\1-gta6xbox\\legend-run\\`) and treats
`i:\\1-gta6xbox\\GTA6\\` and `i:\\1-gta6xbox\\larp\\` as strictly read-only.

Subcommands:
  check       Verify binaries, DLLs, paths, and isolated runtime folders (does not launch).
  sync-saves  One-time read-only copy of saves/settings from larp\\data into legend-run\\data.
  run         Launch Legend (or a baseline binary), sample RAM, capture logs/PNGs/video, and evaluate.
  analyze     Parse an existing run directory or play.log into structured telemetry + summary.json.
  compare     Side-by-side A/B comparison of two analyzed runs with config-mismatch guards.
  splitscreen Render a frame-synced side-by-side NVENC comparison video from two recorded runs.
"""

from __future__ import annotations

import argparse
import csv
import ctypes
from ctypes import wintypes
from datetime import datetime, timezone
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import threading
import time
from typing import Any

RUN_ROOT = Path(r"I:\1-gta6xbox\legend-run")
GAME_DIR = Path(r"I:\1-gta6xbox\GTA6")
GAME_EXE = GAME_DIR / "game_scarlett_master.exe"
LEGEND_REPO = Path(__file__).resolve().parents[2]
DEFAULT_EXE = LEGEND_REPO / "target" / "release" / "Legend-FAC.exe"
DEFAULT_SHADER_REPLACE = LEGEND_REPO / "target" / "shader-replace"
FRAME_REPORT_PY = LEGEND_REPO / "tools" / "frame-report" / "frame_report.py"
DEFAULT_BENCH_ROUTE = Path(__file__).resolve().parent / "routes" / "deck_orbit_44s.flight"
DEFAULT_BENCH_PAD = DEFAULT_BENCH_ROUTE.with_name("deck_orbit.pad")

# Read-only reference runtime assets (never modified by this bridge).
REF_LARP_ROOT = Path(r"I:\1-gta6xbox\larp")
REF_LARP_BIN = REF_LARP_ROOT / "bin"
REF_LARP_DATA = REF_LARP_ROOT / "data"
LEGEND_DIST = Path(r"I:\1-gta6xbox\Legend-dist")

DATA_DIR = RUN_ROOT / "data"
RUNS_DIR = RUN_ROOT / "runs"

ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")

NVENC_ENCODERS = {
    "h264": "h264_nvenc",
    "hevc": "hevc_nvenc",
    "av1": "av1_nvenc",
}

DEFAULT_VIDEO_FONT = Path(r"C:\Windows\Fonts\segoeuib.ttf")

EXIT_CODE_HINTS = {
    0: "OK (clean exit)",
    78: "Unsupported GPU (missing DXR 1.1 / Mesh Shaders / SV_Barycentrics)",
    0x887A0005: "DXGI_ERROR_DEVICE_REMOVED",
    0x887A0006: "DXGI_ERROR_DEVICE_HUNG",
    0x887A0007: "DXGI_ERROR_DEVICE_RESET",
    0x887E0003: "D3D12_ERROR_INVALID_SDK_VERSION",
    0xC0000005: "ACCESS_VIOLATION",
    0xC0000409: "STATUS_STACK_BUFFER_OVERRUN (fast-fail)",
    0x80000003: "STATUS_BREAKPOINT",
}

AUDIT_PATTERNS = {
    "errors": re.compile(r"\bERROR\b"),
    "warnings": re.compile(r"\bWARN\b"),
    "panics": re.compile(r"panicked at|caught panic|panic\s*=", re.IGNORECASE),
    "device_removed": re.compile(r"0x887a000[567]|device removed|DRED", re.IGNORECASE),
    "stalls": re.compile(r"stall watcher|without a new frame", re.IGNORECASE),
    "pipeline_blobs": re.compile(r"pipeline blobs:|queue_peak|queue_skipped", re.IGNORECASE),
    "alias_pool": re.compile(r"alias pool|poolheap", re.IGNORECASE),
    "placed_heaps": re.compile(r"no heap for placed buffers|heaps:", re.IGNORECASE),
    "watch_locks": re.compile(r"LOCK_WAITS|HELD_US|CARD_CLOCK_US|write watch|guards:", re.IGNORECASE),
    "memory_lines": re.compile(r"\bmemory:|title memory:|card memory,", re.IGNORECASE),
}


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


def sample_process_memory(pid: int) -> dict[str, float] | None:
    """Return WorkingSet / PeakWorkingSet / PrivateCommit in MiB for a Windows PID."""
    if os.name != "nt":
        return None
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    PROCESS_VM_READ = 0x0010
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, False, pid)
    if not handle:
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return None
    try:
        counters = PROCESS_MEMORY_COUNTERS_EX()
        counters.cb = ctypes.sizeof(counters)
        ok = kernel32.K32GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb)
        if not ok:
            return None
        mib = 1024.0 * 1024.0
        return {
            "working_set_mb": round(counters.WorkingSetSize / mib, 2),
            "peak_working_set_mb": round(counters.PeakWorkingSetSize / mib, 2),
            "private_commit_mb": round(counters.PrivateUsage / mib, 2),
            "peak_commit_mb": round(counters.PeakPagefileUsage / mib, 2),
        }
    finally:
        kernel32.CloseHandle(handle)


def send_wm_close_to_pid(pid: int) -> int:
    """Ask all top-level windows belonging to `pid` to close cleanly (WM_CLOSE)."""
    if os.name != "nt":
        return 0
    WM_CLOSE = 0x0010
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    sent = 0
    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(hwnd: int, _lparam: int) -> bool:
        nonlocal sent
        win_pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(win_pid))
        if win_pid.value == pid and user32.IsWindowVisible(hwnd):
            user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
            sent += 1
        return True

    user32.EnumWindows(WNDENUMPROC(cb), 0)
    return sent


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def benchmark_input(env: dict[str, str], key: str) -> tuple[str | None, str | None]:
    """The child runs in a different directory. Fingerprint the file it will open."""
    if not env.get(key):
        return None, None
    path = Path(env[key]).resolve()
    if not path.is_file():
        raise FileNotFoundError(f"{key} input file missing at {path}")
    env[key] = str(path)
    return env[key], sha256_file(path)


def git_info_for_repo(repo: Path) -> dict[str, str]:
    if not (repo / ".git").exists():
        return {}
    info: dict[str, str] = {}
    for key, args in [
        ("head", ["rev-parse", "--short", "HEAD"]),
        ("branch", ["rev-parse", "--abbrev-ref", "HEAD"]),
        ("dirty", ["status", "--porcelain"]),
    ]:
        try:
            r = subprocess.run(
                ["git", "-C", str(repo), *args],
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            if r.returncode == 0:
                val = r.stdout.strip()
                info[key] = ("dirty" if val else "clean") if key == "dirty" else val
        except OSError:
            pass
    return info


def load_frame_report_module():
    if not FRAME_REPORT_PY.is_file():
        return None
    spec = importlib.util.spec_from_file_location("legend_frame_report", str(FRAME_REPORT_PY))
    if spec is None or spec.loader is None:
        return None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def decode_exit_code(code: int | None) -> str:
    if code is None:
        return "unknown"
    u32 = code & 0xFFFFFFFF
    hint = EXIT_CODE_HINTS.get(code) or EXIT_CODE_HINTS.get(u32)
    if hint:
        return f"{code} (0x{u32:08X}) — {hint}"
    return f"{code} (0x{u32:08X})"


def detect_runtime_assets(exe_path: Path) -> dict[str, Path | None]:
    exe_dir = exe_path.parent
    d3d12_core = exe_dir / "D3D12" / "D3D12Core.dll"
    if not d3d12_core.is_file():
        d3d12_core = None

    shader_replace = None
    for cand in [
        exe_dir / "shader-replace",
        exe_dir.parent / "shader-replace",
        LEGEND_DIST / "shader-replace",
        DEFAULT_SHADER_REPLACE,
    ]:
        if cand.is_dir() and any(cand.glob("*.dxil")):
            shader_replace = cand
            break

    def find_dir(name: str, marker: str) -> Path | None:
        for base in [exe_dir, LEGEND_DIST, REF_LARP_BIN]:
            cand = base / name
            if (cand / marker).is_file():
                return cand
        return None

    sdl_dir = None
    for base in [exe_dir, LEGEND_DIST, REF_LARP_BIN]:
        if (base / "SDL3.dll").is_file():
            sdl_dir = base
            break

    return {
        "d3d12_core": d3d12_core,
        "shader_replace": shader_replace,
        "dlss": find_dir("dlss", "nvngx_dlss.dll"),
        "fsr": find_dir("fsr", "amd_fidelityfx_loader_dx12.dll"),
        "streamline": find_dir("streamline", "sl.interposer.dll"),
        "sdl": sdl_dir,
    }


def detect_ffmpeg_nvenc() -> dict[str, Any]:
    """Check whether ffmpeg/ffprobe, ddagrab, and NVENC hardware encoders are available."""
    ffmpeg = shutil.which("ffmpeg")
    ffprobe = shutil.which("ffprobe")
    info: dict[str, Any] = {
        "ffmpeg": ffmpeg,
        "ffprobe": ffprobe,
        "ddagrab": False,
        "nvenc": [],
    }
    if not ffmpeg:
        return info
    try:
        r_f = subprocess.run(
            [ffmpeg, "-hide_banner", "-filters"],
            capture_output=True, text=True, timeout=5, check=False,
        )
        info["ddagrab"] = "ddagrab" in (r_f.stdout or "")
        r_e = subprocess.run(
            [ffmpeg, "-hide_banner", "-encoders"],
            capture_output=True, text=True, timeout=5, check=False,
        )
        enc_txt = r_e.stdout or ""
        info["nvenc"] = [k for k, v in NVENC_ENCODERS.items() if v in enc_txt]
    except OSError:
        pass
    return info


def probe_video(path: Path) -> dict[str, Any] | None:
    """Return codec/dimensions/duration/frames/size for a recorded MP4 using ffprobe."""
    ffprobe = shutil.which("ffprobe")
    if not ffprobe or not path.is_file():
        return None
    try:
        r = subprocess.run(
            [
                ffprobe, "-v", "error", "-select_streams", "v:0",
                "-show_entries", "stream=codec_name,width,height,pix_fmt,avg_frame_rate,duration,nb_frames",
                "-of", "json", str(path),
            ],
            capture_output=True, text=True, timeout=8, check=False,
        )
        if r.returncode != 0 or not r.stdout.strip():
            return None
        data = json.loads(r.stdout)
        streams = data.get("streams") or []
        if not streams:
            return None
        st = streams[0]
        dur = float(st["duration"]) if st.get("duration") not in (None, "N/A") else None
        frames = int(st["nb_frames"]) if st.get("nb_frames") not in (None, "N/A") else None
        return {
            "codec": st.get("codec_name"),
            "width": st.get("width"),
            "height": st.get("height"),
            "pix_fmt": st.get("pix_fmt"),
            "duration_s": round(dur, 3) if dur is not None else None,
            "frames": frames,
            "size_mb": round(path.stat().st_size / (1024.0 * 1024.0), 2),
        }
    except (OSError, ValueError, json.JSONDecodeError):
        return None


def _enable_dpi_awareness() -> None:
    """Ensure Win32 window/monitor coordinates are real physical pixels (not DPI-scaled)."""
    if os.name != "nt":
        return
    try:
        user32 = ctypes.WinDLL("user32", use_last_error=True)
        # DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == -4
        user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    except Exception:  # noqa: BLE001
        pass


def find_process_window_capture_region(
    pid: int,
    *,
    monitor_override: int | None = None,
) -> dict[str, int] | None:
    """Locate the main visible client area of `pid` mapped to its DXGI monitor & offset.

    Returns `{output_idx, offset_x, offset_y, width, height}` in physical monitor-local
    pixels (even dimensions for YUV420 NVENC), or None if no suitable window is visible yet.
    """
    if os.name != "nt":
        return None
    _enable_dpi_awareness()
    user32 = ctypes.WinDLL("user32", use_last_error=True)

    class RECT(ctypes.Structure):
        _fields_ = [
            ("left", wintypes.LONG),
            ("top", wintypes.LONG),
            ("right", wintypes.LONG),
            ("bottom", wintypes.LONG),
        ]

    class POINT(ctypes.Structure):
        _fields_ = [("x", wintypes.LONG), ("y", wintypes.LONG)]

    class MONITORINFOEXW(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("rcMonitor", RECT),
            ("rcWork", RECT),
            ("dwFlags", wintypes.DWORD),
            ("szDevice", wintypes.WCHAR * 32),
        ]

    # Enumerate monitors and order primary first (matching DXGI Adapter::EnumOutputs).
    monitors: list[tuple[int, str, int, tuple[int, int, int, int]]] = []
    MONPROC = ctypes.WINFUNCTYPE(
        wintypes.BOOL, wintypes.HMONITOR, wintypes.HDC, ctypes.POINTER(RECT), wintypes.LPARAM
    )

    def mon_cb(hmon: int, _hdc: int, _lprc: Any, _lp: int) -> bool:
        mi = MONITORINFOEXW()
        mi.cbSize = ctypes.sizeof(mi)
        if user32.GetMonitorInfoW(hmon, ctypes.byref(mi)):
            is_primary = 0 if (mi.dwFlags & 1) else 1
            rect = (mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom)
            monitors.append((is_primary, mi.szDevice, int(hmon), rect))
        return True

    user32.EnumDisplayMonitors(0, 0, MONPROC(mon_cb), 0)
    monitors.sort(key=lambda m: (m[0], m[1]))
    mon_index_by_handle = {m[2]: (idx, m[3]) for idx, m in enumerate(monitors)}

    best: tuple[int, int, tuple[int, int, int, int]] | None = None  # (area, hwnd, screen_client_rect)
    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def wnd_cb(hwnd: int, _lp: int) -> bool:
        nonlocal best
        win_pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(win_pid))
        if win_pid.value != pid or not user32.IsWindowVisible(hwnd) or user32.IsIconic(hwnd):
            return True
        cr = RECT()
        if not user32.GetClientRect(hwnd, ctypes.byref(cr)):
            return True
        cw, ch = int(cr.right - cr.left), int(cr.bottom - cr.top)
        if cw < 320 or ch < 200:
            return True
        pt = POINT(0, 0)
        if not user32.ClientToScreen(hwnd, ctypes.byref(pt)):
            return True
        area = cw * ch
        if best is None or area > best[0]:
            best = (area, int(hwnd), (int(pt.x), int(pt.y), int(pt.x) + cw, int(pt.y) + ch))
        return True

    user32.EnumWindows(WNDENUMPROC(wnd_cb), 0)
    if best is None:
        return None

    _area, hwnd, (wx0, wy0, wx1, wy1) = best
    MONITOR_DEFAULTTONEAREST = 2
    hmon = int(user32.MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST))
    if monitor_override is not None and 0 <= monitor_override < len(monitors):
        out_idx = monitor_override
        mx0, my0, mx1, my1 = monitors[monitor_override][3]
    elif hmon in mon_index_by_handle:
        out_idx, (mx0, my0, mx1, my1) = mon_index_by_handle[hmon]
    elif monitors:
        out_idx, (mx0, my0, mx1, my1) = 0, monitors[0][3]
    else:
        return None

    # Clip window client rect to the target monitor and align to even dimensions for YUV420.
    cx0 = max(wx0, mx0)
    cy0 = max(wy0, my0)
    cx1 = min(wx1, mx1)
    cy1 = min(wy1, my1)
    width = (cx1 - cx0) & ~1
    height = (cy1 - cy0) & ~1
    if width < 64 or height < 64:
        return None
    return {
        "output_idx": int(out_idx),
        "offset_x": int(cx0 - mx0),
        "offset_y": int(cy0 - my0),
        "width": int(width),
        "height": int(height),
    }


def query_monitor_hdr_sdr_multiplier(monitor_idx: int) -> tuple[bool, float]:
    """Return `(hdr_enabled, sdr_white_multiplier)` for the active display path `monitor_idx`.

    When Windows HDR (`AdvancedColorEnabled`) is on, DWM scales SDR swapchains into linear
    16-bit FP16 scRGB by `SDRWhiteLevel / 1000.0` (e.g. `3.050x` at 244 nits). Querying this
    exact Win32 factor lets `ddagrab` (`rgbaf16` + `libplacebo`) recover 1:1 0-255 sRGB
    without clipping bright daylight highlights.
    """
    if os.name != "nt":
        return False, 1.0
    try:
        class LUID(ctypes.Structure):
            _fields_ = [("LowPart", wintypes.DWORD), ("HighPart", wintypes.LONG)]

        class HEADER(ctypes.Structure):
            _fields_ = [
                ("type", wintypes.UINT), ("size", wintypes.UINT),
                ("adapterId", LUID), ("id", wintypes.UINT),
            ]

        class ADV(ctypes.Structure):
            _fields_ = [
                ("header", HEADER), ("value", wintypes.UINT),
                ("colorEncoding", wintypes.UINT), ("bitsPerColorChannel", wintypes.UINT),
            ]

        class SDR(ctypes.Structure):
            _fields_ = [("header", HEADER), ("SDRWhiteLevel", wintypes.ULONG)]

        class SRC(ctypes.Structure):
            _fields_ = [
                ("adapterId", LUID), ("id", wintypes.UINT),
                ("modeInfoIdx", wintypes.UINT), ("statusFlags", wintypes.UINT),
            ]

        class RAT(ctypes.Structure):
            _fields_ = [("Numerator", wintypes.UINT), ("Denominator", wintypes.UINT)]

        class TGT(ctypes.Structure):
            _fields_ = [
                ("adapterId", LUID), ("id", wintypes.UINT), ("modeInfoIdx", wintypes.UINT),
                ("outputTechnology", wintypes.UINT), ("rotation", wintypes.UINT),
                ("scaling", wintypes.UINT), ("refreshRate", RAT),
                ("scanLineOrdering", wintypes.UINT), ("targetAvailable", wintypes.BOOL),
                ("statusFlags", wintypes.UINT),
            ]

        class PATH(ctypes.Structure):
            _fields_ = [
                ("sourceInfo", SRC), ("targetInfo", TGT), ("flags", wintypes.UINT),
            ]

        class MODE(ctypes.Structure):
            _fields_ = [
                ("infoType", wintypes.UINT), ("id", wintypes.UINT),
                ("adapterId", LUID), ("pad", ctypes.c_byte * 48),
            ]

        user32 = ctypes.WinDLL("user32")
        np, nm = wintypes.UINT(), wintypes.UINT()
        QDC_ONLY_ACTIVE_PATHS = 2
        if user32.GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, ctypes.byref(np), ctypes.byref(nm)) != 0 or np.value == 0:
            return False, 1.0
        paths = (PATH * np.value)()
        modes = (MODE * nm.value)()
        if user32.QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, ctypes.byref(np), paths, ctypes.byref(nm), modes, None) != 0:
            return False, 1.0
        idx = monitor_idx if 0 <= monitor_idx < np.value else 0
        tgt = paths[idx].targetInfo

        adv = ADV()
        adv.header.type = 9  # DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO
        adv.header.size = ctypes.sizeof(adv)
        adv.header.adapterId = tgt.adapterId
        adv.header.id = tgt.id
        if user32.DisplayConfigGetDeviceInfo(ctypes.byref(adv)) != 0:
            return False, 1.0
        hdr_on = bool(adv.value & 2)  # advancedColorEnabled
        if not hdr_on:
            return False, 1.0

        sdr = SDR()
        sdr.header.type = 11  # DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL
        sdr.header.size = ctypes.sizeof(sdr)
        sdr.header.adapterId = tgt.adapterId
        sdr.header.id = tgt.id
        if user32.DisplayConfigGetDeviceInfo(ctypes.byref(sdr)) != 0 or sdr.SDRWhiteLevel == 0:
            return True, 1.0
        return True, float(sdr.SDRWhiteLevel) / 1000.0
    except Exception:
        return False, 1.0


def parse_bitrate_mbps(spec: str | None) -> float | None:
    """Parse bitrate strings like '20M', '20', '20000k' into Mbps; '0' returns None (constqp)."""
    if not spec:
        return None
    s = spec.strip().lower()
    if s in ("0", "off", "qp", "constqp"):
        return None
    if s.endswith("m") or s.endswith("mbps"):
        num = s.removesuffix("mbps").removesuffix("m")
        return max(1.0, float(num))
    if s.endswith("k") or s.endswith("kbps"):
        num = s.removesuffix("kbps").removesuffix("k")
        return max(0.5, float(num) / 1000.0)
    return max(1.0, float(s))


class NvencRecorder:
    """Zero-copy DXGI Desktop Duplication (ddagrab -> d3d11) to NVIDIA NVENC recorder.

    Captures the game window's exact client area (zero GDI overhead, no taskbar/borders)
    directly on GPU via DXGI Desktop Duplication and encodes on dedicated NVENC silicon
    with 0 CUDA-core features (`multipass=disabled`, `rc-lookahead=0`, `spatial-aq=0`,
    `temporal-aq=0`) at ~20 Mbps VBR (or constqp when `--record-bitrate 0`).
    """

    def __init__(
        self,
        out_path: Path,
        log_path: Path,
        *,
        codec: str = "h264",
        fps: int = 60,
        bitrate_mbps: float | None = 20.0,
        qp: int = 20,
        monitor: int | None = None,
        draw_mouse: bool = False,
        window_capture: bool = True,
    ) -> None:
        self.out_path = out_path
        self.log_path = log_path
        self.codec = codec
        self.encoder = NVENC_ENCODERS[codec]
        self.fps = fps
        self.bitrate_mbps = bitrate_mbps
        self.qp = qp
        self.monitor = monitor
        self.draw_mouse = draw_mouse
        self.window_capture = window_capture
        self._lock = threading.Lock()
        self._proc: subprocess.Popen[bytes] | None = None
        self._log_file: Any = None
        self.started_mono: float | None = None
        self.started_utc: str | None = None
        self.stopped_mono: float | None = None
        self.stopped_utc: str | None = None
        self.exit_code: int | None = None
        self.trigger: str | None = None
        self.capture_region: dict[str, int] | None = None

    def is_started(self) -> bool:
        with self._lock:
            return self.started_mono is not None

    def is_running(self) -> bool:
        with self._lock:
            return self._proc is not None and self._proc.poll() is None

    def start(self, trigger: str, *, target_pid: int | None = None) -> bool:
        with self._lock:
            if self.started_mono is not None:
                return False
            ffmpeg = shutil.which("ffmpeg")
            if not ffmpeg:
                print("[legend-bridge] WARNING: ffmpeg not found in PATH — skipping video capture.", file=sys.stderr)
                return False

            region: dict[str, int] | None = None
            if self.window_capture and target_pid is not None:
                region = find_process_window_capture_region(target_pid, monitor_override=self.monitor)
            self.capture_region = region

            # Event-driven DXGI capture (`dup_frames=0` + `-fps_mode passthrough`): emit
            # exactly one captured frame per actual game Present() at its true timestamp.
            # Eliminates asynchronous polling 1-3-1-3 judder and artificial CFR duplicate
            # hitches while cutting PCIe/filter work to the real game frame rate.
            poll_hz = max(int(self.fps), 120)
            if region is not None:
                mon_idx = region["output_idx"]
                dda_base = (
                    f"ddagrab=framerate={poll_hz}:dup_frames=0"
                    f":draw_mouse={1 if self.draw_mouse else 0}"
                    f":output_idx={mon_idx}"
                    f":offset_x={region['offset_x']}"
                    f":offset_y={region['offset_y']}"
                    f":video_size={region['width']}x{region['height']}"
                )
                region_desc = (
                    f"window {region['width']}x{region['height']}@({region['offset_x']},{region['offset_y']}) "
                    f"mon={mon_idx}"
                )
            else:
                mon_idx = self.monitor if self.monitor is not None else 0
                dda_base = (
                    f"ddagrab=framerate={poll_hz}:dup_frames=0"
                    f":draw_mouse={1 if self.draw_mouse else 0}"
                    f":output_idx={mon_idx}"
                )
                region_desc = f"desktop mon={mon_idx}"

            # With event-driven VFR (`dup_frames=0` + `-fps_mode passthrough`), NVENC's VBR
            # rate controller assumes `poll_hz` (120 fps) and starves bitrate to ~1/4. Use
            # high-quality constant QP (qp=16) so every real captured frame gets full crispness.
            if self.bitrate_mbps is not None:
                vfr_qp = min(self.qp, 16)
                rc_args = ["-rc", "constqp", "-qp", str(vfr_qp), "-b:v", "0"]
                rc_desc = f"constqp qp={vfr_qp} (VFR)"
            else:
                rc_args = ["-rc", "constqp", "-qp", str(self.qp), "-b:v", "0"]
                rc_desc = f"constqp qp={self.qp}"

            self.log_path.parent.mkdir(parents=True, exist_ok=True)
            hdr_on, sdr_mult = query_monitor_hdr_sdr_multiplier(mon_idx)
            if hdr_on and sdr_mult > 1.001:
                inv = 1.0 / sdr_mult
                hook_path = self.log_path.parent / "sdr_undo.hook"
                hook_path.write_text(
                    f"//!HOOK MAIN\n"
                    f"//!BIND HOOKED\n"
                    f"//!DESC Undo Windows DWM SDRWhiteLevel ({sdr_mult:.4f}x)\n"
                    f"vec4 hook() {{\n"
                    f"    vec4 c = HOOKED_texOff(0);\n"
                    f"    c.rgb *= {inv:.8f};\n"
                    f"    return c;\n"
                    f"}}\n",
                    encoding="utf-8",
                )
                hook_esc = str(hook_path).replace("\\", "/").replace(":", "\\:")
                filt = (
                    f"{dda_base}:output_fmt=rgbaf16,"
                    f"hwdownload,format=rgbaf16le,"
                    f"libplacebo=custom_shader_path='{hook_esc}':tonemapping=clip:peak_detect=0:"
                    f"colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv:format=nv12,"
                    f"setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=limited"
                )
                color_desc = f"HDR-aware rgbaf16/{sdr_mult:.3f}x -> Rec.709 1:1"
            else:
                # SDR desktop: convert DXGI full-range BGRA explicitly into standard Rec.709
                # limited-range NV12 with clean VUI metadata (avoids illegal `gbr`+`pc` tags).
                filt = (
                    f"{dda_base}:output_fmt=bgra,"
                    "hwdownload,format=bgra,"
                    "scale=in_range=pc:out_color_matrix=bt709:out_range=tv,"
                    "format=nv12,"
                    "setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=limited"
                )
                color_desc = "SDR bgra -> Rec.709 1:1"

            cmd = [
                ffmpeg, "-hide_banner", "-loglevel", "warning", "-y",
                "-filter_threads", "8",
                "-filter_complex", filt,
                "-fps_mode", "passthrough",
                "-c:v", self.encoder,
                "-preset", "p4", "-tune", "hq",
                *rc_args,
                "-multipass", "disabled",
                "-rc-lookahead", "0",
                "-spatial-aq", "0", "-temporal-aq", "0",
                "-movflags", "+faststart",
                str(self.out_path),
            ]
            self._log_file = self.log_path.open("wb")
            try:
                self._proc = subprocess.Popen(
                    cmd,
                    stdin=subprocess.PIPE,
                    stdout=subprocess.DEVNULL,
                    stderr=self._log_file,
                )
            except OSError as exc:
                self._log_file.close()
                self._log_file = None
                print(f"[legend-bridge] WARNING: failed to start ffmpeg NVENC: {exc}", file=sys.stderr)
                return False
            self.started_mono = time.monotonic()
            self.started_utc = datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")
            self.trigger = trigger
            print(
                f"[legend-bridge] NVENC rec  : STARTED ({self.encoder} @ {self.fps}fps {rc_desc}, "
                f"{region_desc}, {color_desc}, trigger={trigger}) -> {self.out_path.name}",
                flush=True,
            )
            return True

    def stop(self) -> dict[str, Any] | None:
        with self._lock:
            proc = self._proc
            log_file = self._log_file
            self._proc = None
            self._log_file = None
        if proc is None:
            return self.metadata()
        try:
            if proc.poll() is None and proc.stdin is not None:
                try:
                    proc.stdin.write(b"q\n")
                    proc.stdin.flush()
                    proc.stdin.close()
                except OSError:
                    pass
            try:
                proc.wait(timeout=12)
            except subprocess.TimeoutExpired:
                proc.terminate()
                try:
                    proc.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        finally:
            if log_file is not None:
                try:
                    log_file.close()
                except OSError:
                    pass
        self.stopped_mono = time.monotonic()
        self.stopped_utc = datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")
        self.exit_code = proc.returncode
        meta = self.metadata()
        if meta and meta.get("probe"):
            p = meta["probe"]
            print(
                f"[legend-bridge] NVENC rec  : STOPPED rc={self.exit_code} | "
                f"{p.get('width')}x{p.get('height')} {p.get('codec')} | "
                f"{p.get('duration_s')}s ({p.get('frames')} frames, {p.get('size_mb')} MiB)",
                flush=True,
            )
        else:
            print(f"[legend-bridge] NVENC rec  : STOPPED rc={self.exit_code}", flush=True)
        return meta

    def metadata(self, *, bench_start_mono: float | None = None, bench_end_mono: float | None = None) -> dict[str, Any] | None:
        if self.started_mono is None:
            return None
        trim_start_s = 0.0
        if bench_start_mono is not None and bench_start_mono > self.started_mono:
            trim_start_s = round(bench_start_mono - self.started_mono, 3)
        flight_duration_s = None
        if bench_start_mono is not None and bench_end_mono is not None and bench_end_mono > bench_start_mono:
            flight_duration_s = round(bench_end_mono - bench_start_mono, 3)
        wall_s = round((self.stopped_mono or time.monotonic()) - self.started_mono, 3)
        return {
            "path": str(self.out_path),
            "filename": self.out_path.name,
            "codec": self.codec,
            "encoder": self.encoder,
            "fps": self.fps,
            "bitrate_mbps": self.bitrate_mbps,
            "qp": self.qp,
            "monitor": self.capture_region["output_idx"] if self.capture_region else (self.monitor or 0),
            "window_capture": bool(self.window_capture),
            "capture_region": self.capture_region,
            "draw_mouse": self.draw_mouse,
            "zero_cuda": True,
            "trigger": self.trigger,
            "started_utc": self.started_utc,
            "stopped_utc": self.stopped_utc,
            "duration_wall_s": wall_s,
            "trim_start_s": trim_start_s,
            "flight_duration_s": flight_duration_s,
            "exit_code": self.exit_code,
            "probe": probe_video(self.out_path) if self.stopped_mono is not None else None,
        }


def cmd_check(args: argparse.Namespace) -> int:
    exe = Path(args.exe)
    assets = detect_runtime_assets(exe)
    saves_in_legend = list((DATA_DIR / "7952987A" / "saves").glob("*")) if (DATA_DIR / "7952987A" / "saves").is_dir() else []
    saves_in_ref = list((REF_LARP_DATA / "7952987A" / "saves").glob("*")) if (REF_LARP_DATA / "7952987A" / "saves").is_dir() else []

    print("=== Legend Bridge Preflight Check (read-only) ===")
    print(f"Bridge root    : {RUN_ROOT}")
    print(f"Game exe (RO)  : {GAME_EXE} [{'OK' if GAME_EXE.is_file() else 'MISSING'}]")
    print(f"Target binary  : {exe} [{'OK' if exe.is_file() else 'MISSING'}]")
    if exe.is_file():
        st = exe.stat()
        mtime = datetime.fromtimestamp(st.st_mtime).strftime("%Y-%m-%d %H:%M:%S")
        print(f"  Size / MTime : {st.st_size / (1024*1024):.2f} MiB | {mtime}")
    print(f"Legend Git     : {git_info_for_repo(LEGEND_REPO)}")
    print(f"frame_report.py: {FRAME_REPORT_PY} [{'OK' if FRAME_REPORT_PY.is_file() else 'MISSING'}]")
    for key, val in assets.items():
        print(f"Asset {key:<14}: {val if val else 'NOT FOUND'}")
    print(f"Isolated saves : {len(saves_in_legend)} in {DATA_DIR / '7952987A' / 'saves'}")
    print(f"Ref larp saves : {len(saves_in_ref)} in {REF_LARP_DATA / '7952987A' / 'saves'} (read-only)")

    existing_runs = sorted(RUNS_DIR.glob("*")) if RUNS_DIR.is_dir() else []
    print(f"Recorded runs  : {len(existing_runs)} in {RUNS_DIR}")
    ff = detect_ffmpeg_nvenc()
    if ff["ffmpeg"] and ff["ddagrab"] and ff["nvenc"]:
        print(f"FFmpeg / NVENC : OK (ddagrab + {', '.join(ff['nvenc'])}_nvenc)")
    else:
        print(f"FFmpeg / NVENC : NOT READY (ffmpeg={bool(ff['ffmpeg'])}, ddagrab={ff['ddagrab']}, nvenc={ff['nvenc']})")
    return 0 if (GAME_EXE.is_file() and exe.is_file()) else 1


def cmd_sync_saves(args: argparse.Namespace) -> int:
    src = REF_LARP_DATA / "7952987A"
    dst = DATA_DIR / "7952987A"
    if not src.is_dir():
        print(f"Source data directory not found: {src}", file=sys.stderr)
        return 1
    if dst.exists() and not args.force:
        print(f"Destination already exists: {dst} (pass --force to overwrite; source stays read-only)")
        return 0
    dst.mkdir(parents=True, exist_ok=True)
    copied = []
    for sub in ["saves", "storage"]:
        s_sub = src / sub
        d_sub = dst / sub
        if s_sub.is_dir():
            if d_sub.exists():
                shutil.rmtree(d_sub)
            shutil.copytree(s_sub, d_sub)
            copied.append(sub)
    for fname in ["settings.ini", "controls.ini"]:
        s_file = src / fname
        if s_file.is_file():
            shutil.copy2(s_file, dst / fname)
            copied.append(fname)
    print(f"Copied (read-only from {src}) -> {dst}: {', '.join(copied) if copied else 'nothing found'}")
    return 0


def parse_bench_flight(lines: list[str]) -> dict[str, Any] | None:
    """Extract `[bench-flight]` markers and exact per-frame metrics from a play.log."""
    info: dict[str, Any] = {}
    kv_re = re.compile(r"(\w+)=([^\s]+(?:\s+[^\s=]+)*?)(?=\s+\w+=|$)")
    ts_re = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?Z)")

    def parse_kv(tail: str) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for m in kv_re.finditer(tail):
            k, v = m.group(1), m.group(2).strip()
            if re.fullmatch(r"-?\d+", v):
                out[k] = int(v)
            elif re.fullmatch(r"-?\d+\.\d+", v):
                out[k] = float(v)
            else:
                out[k] = v
        return out

    for raw in lines:
        clean = ANSI_RE.sub("", raw).strip()
        if "[bench-flight]" not in clean:
            continue
        ts_m = ts_re.match(clean)
        ts = ts_m.group(1) if ts_m else None
        if "BENCHMARK_START " in clean:
            tail = clean.split("BENCHMARK_START ", 1)[1]
            info["start_utc"] = ts
            info["start"] = parse_kv(tail)
        elif "BENCHMARK_METRICS " in clean:
            tail = clean.split("BENCHMARK_METRICS ", 1)[1]
            info["metrics_utc"] = ts
            info["metrics"] = parse_kv(tail)
        elif "PLAYER_RESTORED " in clean:
            info["player_return"] = parse_kv(clean.split("PLAYER_RESTORED ", 1)[1])
        elif "BENCHMARK_END " in clean:
            tail = clean.split("BENCHMARK_END ", 1)[1]
            info["end_utc"] = ts
            info["end"] = parse_kv(tail)
    return info or None


def analyze_log(
    log_path: Path,
    *,
    meta: dict[str, Any] | None = None,
    start_iso: str | None = None,
    end_iso: str | None = None,
    out_dir: Path | None = None,
    exe_for_startup_report: Path | None = None,
) -> dict[str, Any]:
    raw_bytes = log_path.read_bytes()
    encoding = "utf-16" if raw_bytes[:2] in (b"\xff\xfe", b"\xfe\xff") else "utf-8-sig"
    text = raw_bytes.decode(encoding, errors="replace")
    lines = text.splitlines()

    bench_flight = parse_bench_flight(lines)

    # 1. Run official frame_report parser for exact FPS/P95/pacing/GPU/VRAM windows.
    fr = load_frame_report_module()
    frame_summary: dict[str, Any] | None = None
    frame_error: str | None = None
    rows: list[dict[str, Any]] = []
    eff_start = start_iso
    eff_end = end_iso
    if not eff_start and not eff_end and bench_flight and bench_flight.get("start_utc") and bench_flight.get("end_utc"):
        # 5-second windows are logged at the *end* of each window; shift start by +4.0s
        # and end by +1.5s so every included window belongs cleanly to the flight.
        if fr is not None:
            from datetime import timedelta
            s_dt = fr.timestamp(bench_flight["start_utc"]) + timedelta(seconds=4.0)
            e_dt = fr.timestamp(bench_flight["end_utc"]) + timedelta(seconds=1.5)
            eff_start = s_dt.isoformat().replace("+00:00", "Z")
            eff_end = e_dt.isoformat().replace("+00:00", "Z")

    if fr is not None:
        try:
            if eff_start and eff_end:
                s_bound, e_bound = fr.time_bound(eff_start), fr.time_bound(eff_end)
                rows = list(fr.windows(lines, s_bound[0], e_bound[0], start_tick=s_bound[1], end_tick=e_bound[1]))
            else:
                rows = list(fr.windows(lines))
            if rows:
                frame_summary = fr.summarize(rows)
                if out_dir is not None:
                    csv_path = out_dir / "windows.csv"
                    cols = [
                        "utc", "frames", "ms", "prep", "p50", "p95", "worst",
                        "interval_change_p95_ms", "draws", "dropped",
                        "gpu", "unsent", "queued", "copy_wait", "bvh",
                        "vram_used_mb", "vram_budget_mb", "shared_used_mb", "shared_budget_mb",
                    ]
                    with csv_path.open("w", newline="", encoding="utf-8") as cf:
                        w = csv.DictWriter(cf, fieldnames=cols, extrasaction="ignore")
                        w.writeheader()
                        w.writerows(rows)
        except Exception as exc:  # noqa: BLE001
            frame_error = str(exc)

    # 2. Scan log lines for stability, crash, memory, blob-queue & lock audit signals.
    counts: dict[str, int] = {k: 0 for k in AUDIT_PATTERNS}
    samples: dict[str, list[str]] = {k: [] for k in AUDIT_PATTERNS}
    for raw_line in lines:
        clean = ANSI_RE.sub("", raw_line).strip()
        if not clean:
            continue
        for key, pat in AUDIT_PATTERNS.items():
            if pat.search(clean):
                counts[key] += 1
                if len(samples[key]) < 8:
                    samples[key].append(clean)

    # Extract latest pipeline blob queue metrics if present.
    blob_stats: dict[str, int] = {}
    for line in reversed(samples["pipeline_blobs"]):
        for metric in ("queue_now", "queue_peak", "queue_skipped", "written_bytes", "write_failed"):
            m = re.search(rf"{metric}\s*=\s*(\d+)", line)
            if m and metric not in blob_stats:
                blob_stats[metric] = int(m.group(1))

    # 3. Run `larp.exe startup-report --log <log_path>` when available.
    startup_report_text: str | None = None
    exe = exe_for_startup_report or (Path(meta["exe"]) if meta and meta.get("exe") else DEFAULT_EXE)
    if exe.is_file():
        try:
            sr = subprocess.run(
                [str(exe), "startup-report", "--log", str(log_path)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=15,
                check=False,
            )
            out_txt = (sr.stdout or "").strip()
            if out_txt:
                startup_report_text = out_txt
        except OSError:
            pass

    captures: list[str] = []
    if out_dir is not None and (out_dir / "captures").is_dir():
        captures = sorted(str(p.name) for p in (out_dir / "captures").glob("*.png"))

    summary: dict[str, Any] = {
        "analyzed_utc": datetime.now(timezone.utc).isoformat().replace("+00:00", "Z"),
        "log_path": str(log_path),
        "log_lines": len(lines),
        "meta": meta or {},
        "bench_flight": bench_flight,
        "frame_report": frame_summary,
        "frame_report_error": frame_error,
        "audit_counts": counts,
        "audit_samples": {k: v for k, v in samples.items() if v},
        "blob_stats": blob_stats,
        "startup_report": startup_report_text,
        "captures_count": len(captures),
        "captures_sample": captures[:12],
    }

    if out_dir is not None:
        (out_dir / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return summary


def print_summary(summary: dict[str, Any]) -> None:
    meta = summary.get("meta") or {}
    fr = summary.get("frame_report")
    counts = summary.get("audit_counts") or {}

    print("\n================ LEGEND RUN EVALUATION ================")
    if meta:
        print(f"Label / Mode   : {meta.get('label', '?')} / {meta.get('mode', '?')} ({meta.get('console', '?')})")
        print(f"Binary         : {meta.get('exe', '?')} (git: {meta.get('git', {}).get('head', '?')}, sha256: {str(meta.get('exe_sha256', ''))[:12]})")
        print(f"Config         : upscaler={meta.get('upscaler')} card_times={meta.get('card_times')} card_budget={meta.get('card_budget_mb')} stream_budget={meta.get('stream_budget_mb')}")
        print(f"Duration / Exit: {meta.get('duration_s', '?')} s | exit={decode_exit_code(meta.get('exit_code'))}")
        ram = meta.get("ram_peak") or {}
        if ram:
            print(f"Host RAM Peak  : WorkingSet={ram.get('peak_working_set_mb')} MiB | Commit={ram.get('peak_commit_mb')} MiB")
    print(f"Log            : {summary.get('log_path')} ({summary.get('log_lines')} lines)")

    bf = summary.get("bench_flight")
    if bf and bf.get("metrics"):
        bm = bf["metrics"]
        bs = bf.get("start") or {}
        be = bf.get("end") or {}
        if bs.get("mode") == "orbit":
            print("\n--- Native camera orbit ---")
            print(f"{bs.get('route')} | turn {be.get('turn_deg')} deg | "
                  f"max displacement {be.get('max_displacement_m')} m | valid={be.get('valid')}")
        elif bs.get("mode") == "gameplay":
            print("\n--- Native gameplay ---")
            print(f"{bs.get('route')} | player path {be.get('dist_m')} m | "
                  f"max displacement {be.get('max_displacement_m')} m | valid={be.get('valid')}")
        else:
            if bs.get("mode") == "player_flight":
                print(f"Player flight  : {bf.get('player_return') or 'restore unconfirmed'}")
            print("\n--- Scripted Flythrough Benchmark (Exact Per-Frame) ---")
            print(
                f"Route / Speed  : {bm.get('route', bs.get('route', '?'))} | "
                f"{be.get('speed_kmh', bs.get('speed_kmh', '?'))} km/h | "
                f"{be.get('dist_m', '?')} m in {bm.get('total_s', be.get('elapsed_s', '?'))} s | "
                f"clock={bs.get('clock', '?')}"
            )
            print(f"Start -> End   : {bs.get('pos', '?')} -> {be.get('pos', '?')}")
        print(
            f"Avg FPS / ms   : {bm.get('avg_fps')} FPS ({bm.get('avg_ms')} ms/frame) | "
            f"{bm.get('frames')} frames"
        )
        print(
            f"Lows (1%/0.1%) : 1% Low = {bm.get('low1_fps')} FPS | "
            f"0.1% Low = {bm.get('low01_fps')} FPS | delta-P95 = {bm.get('delta_p95_ms')} ms"
        )
        print(
            f"Percentiles    : Best={bm.get('best_ms')} ms | P50={bm.get('p50_ms')} ms | "
            f"P95={bm.get('p95_ms')} ms | P99={bm.get('p99_ms')} ms | "
            f"P99.9={bm.get('p999_ms')} ms | Worst={bm.get('worst_ms')} ms"
        )

    if fr:
        print("\n--- Frame Timing & Smoothness (frame_report.py) ---")
        print(f"Windows/Frames : {fr['windows']} windows / {fr['frames']} frames ({fr['start']} .. {fr['end']})")
        print(f"FPS / ms       : {fr['fps']} FPS | {fr['ms']} ms/frame | CPU prep={fr.get('prep')} ms | draws={fr.get('draws')} | dropped={fr.get('dropped')}")
        print(f"Pacing / Spikes: median P95={fr.get('median_window_p95')} ms | worst={fr.get('worst')} ms | delta-P95={fr.get('median_window_interval_change_p95_ms')} ms")
        if any(fr.get(k) is not None for k in ("gpu", "unsent", "queued", "copy_wait", "bvh")):
            print(f"GPU Zones (ms) : gpu={fr.get('gpu')} | unsent={fr.get('unsent')} | queued={fr.get('queued')} | copy_wait={fr.get('copy_wait')} | bvh={fr.get('bvh')}")
        print(f"VRAM / Shared  : VRAM peak={fr.get('peak_vram_used_mb')} MB ({fr.get('peak_vram_budget_percent')}%) | Shared peak={fr.get('peak_shared_used_mb')} MB ({fr.get('peak_shared_budget_percent')}%)")
    else:
        print("\n--- Frame Timing ---")
        print(f"No complete frame-timing windows found ({summary.get('frame_report_error') or 'short run or menu-only'}).")

    print("\n--- Stability & Audit Counters ---")
    print(
        f"ERROR={counts.get('errors', 0)} | WARN={counts.get('warnings', 0)} | "
        f"PANIC={counts.get('panics', 0)} | DEVICE_REMOVED/DRED={counts.get('device_removed', 0)} | "
        f"STALLS={counts.get('stalls', 0)}"
    )
    if summary.get("blob_stats"):
        print(f"Blob Queue     : {summary['blob_stats']}")
    if summary.get("captures_count"):
        print(f"PNG Captures   : {summary['captures_count']} saved ({', '.join(summary['captures_sample'][:5])})")
    rec = (meta or {}).get("recording")
    if rec:
        rp = rec.get("probe") or {}
        rc_info = f"~{rec['bitrate_mbps']:g}M vbr" if rec.get("bitrate_mbps") else f"qp={rec.get('qp')}"
        cap_kind = "window" if rec.get("capture_region") else "desktop"
        print(
            f"Video Capture  : {rec.get('path')} | {rec.get('encoder')} {rc_info} ({cap_kind}, "
            f"{rp.get('width')}x{rp.get('height')}, {rp.get('duration_s')}s, {rp.get('size_mb')} MiB, "
            f"trim_start={rec.get('trim_start_s')}s)"
        )
    if summary.get("startup_report"):
        print("\n--- Startup Report ---")
        print(summary["startup_report"])
    for key in ("panics", "device_removed", "stalls", "errors"):
        s = (summary.get("audit_samples") or {}).get(key)
        if s:
            print(f"\n--- Sample {key.upper()} (first {len(s)}) ---")
            for line in s[:5]:
                print(f"  {line}")
    print("=======================================================\n")


def cmd_run(args: argparse.Namespace) -> int:
    exe = Path(args.exe).resolve()
    if not exe.is_file():
        print(f"Target executable not found: {exe}", file=sys.stderr)
        return 1
    if not GAME_EXE.is_file():
        print(f"Read-only game executable not found: {GAME_EXE}", file=sys.stderr)
        return 1

    assets = detect_runtime_assets(exe)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    safe_label = re.sub(r"[^A-Za-z0-9._-]+", "-", args.label).strip("-") or "run"
    run_dir = RUNS_DIR / f"{stamp}-{safe_label}"
    run_dir.mkdir(parents=True, exist_ok=True)
    cache_tag = re.sub(r"[^A-Za-z0-9._-]+", "-", args.cache_tag or safe_label).strip("-") or "default"
    cache_dir = RUN_ROOT / f"cache-{cache_tag}"
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    cache_dir.mkdir(parents=True, exist_ok=True)

    # Clean environment: strip all inherited LARP_* variables for reproducibility.
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("LARP_")}
    env["LARP_DATA_DIR"] = str(DATA_DIR)
    env["LARP_CACHE_DIR"] = str(cache_dir)
    if assets["shader_replace"]:
        env["LARP_SHADER_REPLACE"] = str(assets["shader_replace"])
    if assets["dlss"]:
        env["LARP_DLSS_PATH"] = str(assets["dlss"])
    if assets["fsr"]:
        env["LARP_FSR_PATH"] = str(assets["fsr"])
    if assets["streamline"]:
        env["LARP_STREAMLINE_DIR"] = str(assets["streamline"])
    if assets["sdl"]:
        env["LARP_SDL_PATH"] = str(assets["sdl"])

    if args.upscaler:
        env["LARP_UPSCALER"] = args.upscaler
    if args.resolution:
        env["LARP_RESOLUTION"] = args.resolution
    if args.display_mode:
        env["LARP_DISPLAY_MODE"] = args.display_mode
    if args.frame_rate:
        env["LARP_FRAME_RATE"] = str(args.frame_rate)
    if args.perf_overlay:
        env["LARP_PERF_OVERLAY"] = args.perf_overlay

    card_times = args.mode in ("profile", "smoke") or args.card_times
    if card_times:
        env["LARP_CARD_TIMES"] = "1"
    if args.mode == "smoke" or args.dred:
        env["LARP_D3D12_DRED"] = "1"
    if args.debug_layer:
        env["LARP_D3D12_DEBUG"] = "1"
    if args.skip_intro:
        env["LARP_SKIP_INTRO"] = "1"

    capture_world = args.mode == "smoke" or args.capture_world
    if capture_world or args.capture_keyframes:
        cap_dir = run_dir / "captures"
        cap_dir.mkdir(parents=True, exist_ok=True)
        env["LARP_CAPTURE"] = str(cap_dir)
        if capture_world:
            env["LARP_CAPTURE_WORLD"] = "1"

    if args.bench_flight:
        env["LARP_BENCH_FLIGHT"] = args.bench_flight
    if args.bench_scout:
        env["LARP_BENCH_SCOUT"] = "1"
    if args.input_script:
        env["LARP_INPUT_SCRIPT"] = args.input_script

    try:
        env_overrides = parse_env_overrides(args.env)
    except ValueError as e:
        print(e, file=sys.stderr)
        return 1
    env.update(env_overrides)

    # Select the matching stick script only for the bundled deck route.
    route = env.get("LARP_BENCH_FLIGHT")
    if route and Path(route).resolve() == DEFAULT_BENCH_ROUTE:
        env.setdefault("LARP_INPUT_SCRIPT", str(DEFAULT_BENCH_PAD))

    # Record effective inputs after command-line overrides, before the launch.
    try:
        route_file, route_hash = benchmark_input(env, "LARP_BENCH_FLIGHT")
        pad_file, pad_hash = benchmark_input(env, "LARP_INPUT_SCRIPT")
    except OSError as exc:
        print(f"Cannot read benchmark inputs. {exc}", file=sys.stderr)
        return 1
    cmd = [str(exe), "run", str(GAME_EXE), "--execute", "--console", args.console]
    if args.card_budget:
        cmd.extend(["--card-budget", str(args.card_budget)])
    if args.stream_budget:
        cmd.extend(["--stream-budget", str(args.stream_budget)])
    if args.skip_intro:
        cmd.extend(["--", "-skipToIIS"])

    log_path = run_dir / "play.log"
    start_utc = datetime.now(timezone.utc)
    t0 = time.monotonic()

    effective_timeout = args.timeout
    if effective_timeout is None and route_file is not None:
        effective_timeout = 180

    print(f"[legend-bridge] Run folder : {run_dir}")
    print(f"[legend-bridge] Binary     : {exe}")
    print(f"[legend-bridge] Mode       : {args.mode} (LARP_CARD_TIMES={'1' if card_times else 'unset'})")
    print(f"[legend-bridge] Cache      : {cache_dir}")
    print(f"[legend-bridge] Data (RO!) : {DATA_DIR} (game dir {GAME_DIR} strictly read-only)")
    if route_file is not None:
        print(f"[legend-bridge] BenchRoute : {route_file}")
    print(f"[legend-bridge] Command    : {' '.join(cmd)}")
    if env_overrides:
        print(f"[legend-bridge] --env      : {format_env_overrides(env_overrides)}")
    if effective_timeout:
        print(f"[legend-bridge] Timeout    : {effective_timeout} s (graceful WM_CLOSE first)")

    recorder: NvencRecorder | None = None
    if args.record:
        ff = detect_ffmpeg_nvenc()
        if not (ff["ffmpeg"] and ff["ddagrab"] and args.record_codec in ff["nvenc"]):
            print(
                f"NVENC recording requested (--record --record-codec {args.record_codec}), "
                f"but prerequisites missing: {ff}",
                file=sys.stderr,
            )
            return 1
        bitrate_mbps = parse_bitrate_mbps(args.record_bitrate)
        recorder = NvencRecorder(
            run_dir / "flight.mp4",
            run_dir / "ffmpeg_record.log",
            codec=args.record_codec,
            fps=args.record_fps,
            bitrate_mbps=bitrate_mbps,
            qp=args.record_qp,
            monitor=args.record_monitor,
            draw_mouse=bool(args.record_cursor),
            window_capture=not bool(args.record_desktop),
        )
        sync_mode = "full-run" if (args.record_full_run or route_file is None) else "bench-flight synced (0.6s preroll)"
        rc_str = f"~{bitrate_mbps:g}M vbr" if bitrate_mbps is not None else f"constqp qp={recorder.qp}"
        cap_str = "desktop" if args.record_desktop else "game-window (zero-copy ddagrab crop)"
        print(
            f"[legend-bridge] Video Rec  : ENABLED ({recorder.encoder} @ {recorder.fps}fps {rc_str}, "
            f"{cap_str}, 0 CUDA, {sync_mode})"
        )

    ram_peak: dict[str, float] = {}
    stop_sampler = threading.Event()
    timed_out = False
    bench_completed = False
    bench_start_mono: float | None = None
    bench_end_mono: float | None = None

    with log_path.open("w", encoding="utf-8", errors="replace") as log_file:
        proc = subprocess.Popen(
            cmd,
            cwd=str(run_dir),
            env=env,
            stdout=log_file,
            stderr=subprocess.STDOUT,
        )

        immediate_record = recorder is not None and (args.record_full_run or route_file is None)
        if immediate_record and args.record_desktop:
            recorder.start("launch")

        def sampler() -> None:
            nonlocal bench_completed, bench_start_mono, bench_end_mono
            seen_end_at: float | None = None
            warmup_seen_at: float | None = None
            warmup_target_s: float | None = None
            rec_stopped_after_end = False
            log_offset = 0
            pending_line = ""
            last_ram_sample = 0.0
            poll_interval = 0.05 if (route_file is not None or recorder is not None) else 1.0
            warmup_re = re.compile(r"warmup_s=([0-9.]+)")

            while not stop_sampler.is_set():
                now = time.monotonic()
                if now - last_ram_sample >= 1.0:
                    last_ram_sample = now
                    sample = sample_process_memory(proc.pid)
                    if sample:
                        for k, v in sample.items():
                            ram_peak[k] = max(ram_peak.get(k, 0.0), v)

                # For non-bench or --record-full-run window capture, start as soon as the game window appears.
                if immediate_record and recorder is not None and not recorder.is_started():
                    if find_process_window_capture_region(proc.pid, monitor_override=recorder.monitor) is not None:
                        recorder.start("window-ready", target_pid=proc.pid)

                if route_file is not None:
                    try:
                        with log_path.open("rb") as rf:
                            rf.seek(log_offset)
                            chunk = rf.read()
                            log_offset += len(chunk)
                        if chunk:
                            text = pending_line + chunk.decode("utf-8", errors="replace")
                            lines_chunk = text.splitlines(keepends=True)
                            if lines_chunk and not lines_chunk[-1].endswith(("\n", "\r")):
                                pending_line = lines_chunk.pop()
                            else:
                                pending_line = ""
                            for raw_ln in lines_chunk:
                                if "[bench-flight]" not in raw_ln:
                                    continue
                                clean_ln = ANSI_RE.sub("", raw_ln)
                                if "WARMUP_START " in clean_ln and warmup_seen_at is None:
                                    warmup_seen_at = now
                                    m_w = warmup_re.search(clean_ln)
                                    warmup_target_s = float(m_w.group(1)) if m_w else None
                                elif "BENCHMARK_START " in clean_ln and bench_start_mono is None:
                                    bench_start_mono = now
                                    if recorder is not None and not recorder.is_started():
                                        recorder.start("BENCHMARK_START", target_pid=proc.pid)
                                elif "BENCHMARK_END " in clean_ln and seen_end_at is None:
                                    seen_end_at = now
                                    bench_end_mono = now
                    except OSError:
                        pass

                    # Start NVENC ~0.6s before warmup ends so encoder init completes before frame 0.
                    if (
                        recorder is not None
                        and not recorder.is_started()
                        and warmup_seen_at is not None
                        and warmup_target_s is not None
                        and warmup_target_s >= 2.0
                        and (now - warmup_seen_at) >= (warmup_target_s - 0.6)
                    ):
                        recorder.start("warmup-preroll", target_pid=proc.pid)

                    # Give the last flight frame 0.35s to flush into NVENC, then finalize cleanly.
                    if (
                        recorder is not None
                        and recorder.is_running()
                        and not args.record_full_run
                        and seen_end_at is not None
                        and not rec_stopped_after_end
                        and (now - seen_end_at) >= 0.35
                    ):
                        rec_stopped_after_end = True
                        recorder.stop()

                    if seen_end_at is not None and not bench_completed and (now - seen_end_at) >= 5.0:
                        bench_completed = True
                        send_wm_close_to_pid(proc.pid)

                stop_sampler.wait(poll_interval)

        t_samp = threading.Thread(target=sampler, daemon=True)
        t_samp.start()

        try:
            if effective_timeout:
                try:
                    proc.wait(timeout=effective_timeout)
                except subprocess.TimeoutExpired:
                    timed_out = True
                    print(f"[legend-bridge] Timeout ({effective_timeout}s) reached — sending WM_CLOSE for clean flush...")
                    send_wm_close_to_pid(proc.pid)
                    try:
                        proc.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        print("[legend-bridge] Still running after WM_CLOSE — terminating process.")
                        proc.terminate()
                        try:
                            proc.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            proc.wait()
            else:
                proc.wait()
        except KeyboardInterrupt:
            print("\n[legend-bridge] Ctrl-C received — sending WM_CLOSE for clean log flush...")
            send_wm_close_to_pid(proc.pid)
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                proc.terminate()
                proc.wait(timeout=5)
        finally:
            stop_sampler.set()
            t_samp.join(timeout=2.0)
            if recorder is not None:
                recorder.stop()

    duration_s = round(time.monotonic() - t0, 2)
    end_utc = datetime.now(timezone.utc)
    recording_meta = (
        recorder.metadata(bench_start_mono=bench_start_mono, bench_end_mono=bench_end_mono)
        if recorder is not None
        else None
    )

    meta = {
        "label": safe_label,
        "mode": args.mode,
        "exe": str(exe),
        "exe_sha256": sha256_file(exe),
        "git": git_info_for_repo(LEGEND_REPO) if str(exe).lower().startswith(str(LEGEND_REPO).lower()) else {},
        "console": args.console,
        "upscaler": args.upscaler,
        "resolution": args.resolution,
        "frame_rate": args.frame_rate,
        "card_times": bool(card_times),
        "card_budget_mb": args.card_budget,
        "stream_budget_mb": args.stream_budget,
        "dred": bool(args.mode == "smoke" or args.dred),
        "debug_layer": bool(args.debug_layer),
        "capture_world": bool(capture_world),
        "capture_keyframes": bool(args.capture_keyframes),
        "recorded": bool(args.record),
        "recording": recording_meta,
        "bench_flight": route_file,
        "route_sha256": route_hash,
        "input_script": pad_file,
        "input_sha256": pad_hash,
        "display_mode": env.get("LARP_DISPLAY_MODE"),
        "bench_time": env.get("LARP_BENCH_TIME"),
        "bench_weather": env.get("LARP_BENCH_WEATHER"),
        "bench_scout": bool(args.bench_scout),
        "cache_dir": env.get("LARP_CACHE_DIR"),
        "data_dir": env.get("LARP_DATA_DIR"),
        # Only what --env names, never the process's whole environment.
        "env_overrides": env_overrides,
        "cmd": cmd,
        "start_utc": start_utc.isoformat().replace("+00:00", "Z"),
        "end_utc": end_utc.isoformat().replace("+00:00", "Z"),
        "duration_s": duration_s,
        "timed_out": timed_out,
        "exit_code": proc.returncode,
        "ram_peak": ram_peak,
    }
    (run_dir / "meta.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")

    summary = analyze_log(log_path, meta=meta, out_dir=run_dir, exe_for_startup_report=exe)
    print_summary(summary)
    status = run_status(summary)
    if route_file and status and not proc.returncode:
        print("[legend-bridge] Route incomplete or rejected. Excluding this sample.", file=sys.stderr)
    return status


def resolve_summary(target: Path, start_iso: str | None = None, end_iso: str | None = None) -> dict[str, Any]:
    if target.is_dir():
        meta_path = target / "meta.json"
        meta = json.loads(meta_path.read_text(encoding="utf-8")) if meta_path.is_file() else {}
        log_path = target / "play.log"
        if not log_path.is_file():
            raise FileNotFoundError(f"No play.log found in {target}")
        return analyze_log(log_path, meta=meta, start_iso=start_iso, end_iso=end_iso, out_dir=target)
    if target.is_file() and target.suffix.lower() == ".json":
        return json.loads(target.read_text(encoding="utf-8"))
    if target.is_file():
        return analyze_log(target, start_iso=start_iso, end_iso=end_iso)
    raise FileNotFoundError(f"Path not found: {target}")


def cmd_analyze(args: argparse.Namespace) -> int:
    summary = resolve_summary(Path(args.target), args.start, args.end)
    print_summary(summary)
    return 0


def route_mode(summary: dict[str, Any]) -> str:
    flight = summary.get("bench_flight") or {}
    return (flight.get("start") or {}).get("mode", "flight")


def completed_route(summary: dict[str, Any]) -> bool:
    meta = summary.get("meta") or {}
    flight = summary.get("bench_flight") or {}
    start = flight.get("start") or {}
    end = flight.get("end") or {}
    if meta.get("timed_out") or meta.get("exit_code") not in (0, None):
        return False
    if "hovers" in end:
        # A hover survey only reports an end marker.
        return bool(end.get("route")) and isinstance(end["hovers"], int) and end["hovers"] > 0 and not start
    if not start.get("route") or start["route"] != end.get("route"):
        return False
    metrics = flight.get("metrics") or {}
    frames = metrics.get("frames")
    if metrics.get("route") != start["route"] or not isinstance(frames, int) or frames <= 0:
        return False
    duration = start.get("duration_s")
    elapsed = end.get("elapsed_s")
    # Start and end are printed with two and three decimals respectively.
    if not isinstance(duration, (float, int)) or not isinstance(elapsed, (float, int)):
        return False
    if duration <= 0 or elapsed + 0.0055 < duration:
        return False
    mode = route_mode(summary)
    if mode != end.get("mode", "flight"):
        return False
    if mode == "orbit":
        turn, displacement = end.get("turn_deg"), end.get("max_displacement_m")
        return (end.get("valid") == "true" and end.get("discontinuity") == "false"
                and end.get("left_gameplay") == "false" and bool(meta.get("input_sha256"))
                and isinstance(turn, (int, float)) and abs(turn) >= 360
                and isinstance(displacement, (int, float)) and 0 <= displacement <= 1)
    if mode == "gameplay":
        return str(end.get("valid")).lower() == "true"
    if mode == "player_flight":
        returned = flight.get("player_return") or {}
        samples = returned.get("samples")
        ticks = end.get("ticks")
        separation = returned.get("min_behind_m")
        return (returned.get("valid") == "true" and returned.get("restored") == "true"
                and isinstance(samples, int) and isinstance(ticks, int) and ticks > 0
                and samples == ticks + 1 and isinstance(separation, (int, float))
                and separation >= 1.0)
    return mode == "flight"


def run_status(summary: dict[str, Any]) -> int:
    meta = summary["meta"]
    if not meta.get("bench_flight"):
        # A manually timed non-route recording still ends with WM_CLOSE.
        return 0 if meta.get("timed_out") else meta["exit_code"]
    if meta.get("timed_out"):
        return 124
    return meta["exit_code"] or (0 if completed_route(summary) else 2)


def parse_env_overrides(entries: list[str] | None) -> dict[str, str]:
    """The NAME=VAL entries of --env by name, sorted; of a name given twice the last counts.
    Names are upper-cased: Windows does not tell `larp_rr` from `LARP_RR`, and the child would get
    both, with one of them in effect. Two names that differ only in case are refused."""
    pairs: dict[str, str] = {}
    spelled: dict[str, str] = {}
    for kv in entries or []:
        name, sep, value = kv.partition("=")
        name = name.strip()
        if not sep or not name:
            raise ValueError(f"Invalid --env entry (expected NAME=VAL): {kv}")
        key = name.upper()
        if spelled.setdefault(key, name) != name:
            raise ValueError(f"--env names {spelled[key]} and {name} differ only in case; Windows takes them as one")
        pairs[key] = value.strip()
    return dict(sorted(pairs.items()))


def normalized_env_overrides(pairs: dict[str, str]) -> tuple[dict[str, str], set[str]]:
    """Recorded --env overrides with upper-case names, as `parse_env_overrides` gives them; runs
    from before that may have names that differ only in case. The second part names those of them
    with different values: which one the run had is not known."""
    out: dict[str, str] = {}
    unknown: set[str] = set()
    for name, value in pairs.items():
        key = name.upper()
        if key in out and out[key] != value:
            unknown.add(key)
        out[key] = value
    return out, unknown


def format_env_overrides(pairs: dict[str, str]) -> str:
    return " ".join(f"{k}={v}" for k, v in sorted(pairs.items())) or "none"


def env_difference(ma: dict[str, Any], mb: dict[str, Any], vary: tuple[str, ...] = ()) -> str | None:
    """Why the runs' --env overrides do not allow a comparison, if they do not. The variables in
    `vary` are the ones the two runs are meant to differ in. Runs from before the overrides were
    recorded compare with each other only."""
    ea, eb = ma.get("env_overrides"), mb.get("env_overrides")
    if ea is None and eb is None:
        return None
    if ea is None or eb is None:
        return f"env_overrides not recorded in {'A' if ea is None else 'B'}"
    meant = {name.upper() for name in vary}
    (ea, unknown_a), (eb, unknown_b) = normalized_env_overrides(ea), normalized_env_overrides(eb)
    reasons = [
        f"env_overrides ambiguous in {side} ({', '.join(names)})"
        for side, unknown in (("A", unknown_a), ("B", unknown_b))
        if (names := sorted(unknown - meant))
    ]
    said = meant | unknown_a | unknown_b
    names = sorted(k for k in ea.keys() | eb.keys() if ea.get(k) != eb.get(k) and k not in said)
    if names:
        reasons.append(f"env_overrides differs ({', '.join(names)})")
    return ", ".join(reasons) or None


def comparison_issues(a: dict[str, Any], b: dict[str, Any], vary: tuple[str, ...] = ()) -> list[str]:
    reasons = []
    ma, mb = (s.get("meta") or {} for s in (a, b))
    if route_mode(a) != route_mode(b):
        reasons.append("different camera modes")
    for label, run, meta in (("A", a, ma), ("B", b, mb)):
        if (meta.get("bench_flight") or run.get("bench_flight")) and not completed_route(run):
            reasons.append(f"{label} incomplete or rejected")
    for key in ("mode", "card_times", "recorded", "console", "upscaler", "resolution", "frame_rate",
                "card_budget_mb", "stream_budget_mb", "dred", "debug_layer", "capture_world",
                "capture_keyframes", "input_sha256", "route_sha256", "display_mode",
                "bench_time", "bench_weather"):
        if ma.get(key) != mb.get(key):
            reasons.append(f"{key} differs")
    if env := env_difference(ma, mb, vary):
        reasons.append(env)
    # Also covers historical logs without metadata, including hover surveys.
    routes = [((s.get("bench_flight") or {}).get("end") or {}).get("route") for s in (a, b)]
    if routes[0] != routes[1]:
        reasons.append("different routes")
    return reasons


def cmd_compare(args: argparse.Namespace) -> int:
    a = resolve_summary(Path(args.run_a))
    b = resolve_summary(Path(args.run_b))
    ma, mb = a.get("meta") or {}, b.get("meta") or {}

    print("\n================ A/B COMPARISON ================")
    print(f"A: {ma.get('label', args.run_a)} ({ma.get('git', {}).get('head', '?')}) | {a.get('log_path')}")
    print(f"B: {mb.get('label', args.run_b)} ({mb.get('git', {}).get('head', '?')}) | {b.get('log_path')}")

    for label, meta in (("A", ma), ("B", mb)):
        if meta.get("env_overrides"):
            print(f"{label} --env: {format_env_overrides(meta['env_overrides'])}")

    mismatches = comparison_issues(a, b, tuple(args.vary or ()))
    if mismatches:
        print("Comparison refused. " + ", ".join(mismatches), file=sys.stderr)
        return 2
    if a.get("bench_flight") and not ma.get("route_sha256"):
        print("Historical run. Route contents and pad input cannot be verified.")

    fa, fb = a.get("frame_report") or {}, b.get("frame_report") or {}
    ba = (a.get("bench_flight") or {}).get("metrics") or {}
    bb = (b.get("bench_flight") or {}).get("metrics") or {}
    ra, rb = ma.get("ram_peak") or {}, mb.get("ram_peak") or {}

    if ba and bb and ba.get("route") != bb.get("route"):
        print(f"\n[WARNING] Different benchmark routes: A={ba.get('route')!r} vs B={bb.get('route')!r}")

    if ba and bb:
        rows = [
            ("Bench Avg FPS (exact)", ba.get("avg_fps"), bb.get("avg_fps"), "FPS"),
            ("Bench 1% Low FPS", ba.get("low1_fps"), bb.get("low1_fps"), "FPS"),
            ("Bench 0.1% Low FPS", ba.get("low01_fps"), bb.get("low01_fps"), "FPS"),
            ("Bench Avg Frame Time", ba.get("avg_ms"), bb.get("avg_ms"), "ms"),
            ("Bench Median (P50)", ba.get("p50_ms"), bb.get("p50_ms"), "ms"),
            ("Bench P95", ba.get("p95_ms"), bb.get("p95_ms"), "ms"),
            ("Bench P99", ba.get("p99_ms"), bb.get("p99_ms"), "ms"),
            ("Bench P99.9", ba.get("p999_ms"), bb.get("p999_ms"), "ms"),
            ("Bench Worst Frame", ba.get("worst_ms"), bb.get("worst_ms"), "ms"),
            ("Bench Delta-P95", ba.get("delta_p95_ms"), bb.get("delta_p95_ms"), "ms"),
            ("Bench Frames", ba.get("frames"), bb.get("frames"), ""),
            ("CPU prep (5s windows)", fa.get("prep"), fb.get("prep"), "ms"),
            ("Draws/frame", fa.get("draws"), fb.get("draws"), ""),
            ("Peak VRAM", fa.get("peak_vram_used_mb"), fb.get("peak_vram_used_mb"), "MB"),
            ("Peak Shared GPU Mem", fa.get("peak_shared_used_mb"), fb.get("peak_shared_used_mb"), "MB"),
            ("Peak Host RAM (WS)", ra.get("peak_working_set_mb"), rb.get("peak_working_set_mb"), "MiB"),
            ("Peak Host Commit", ra.get("peak_commit_mb"), rb.get("peak_commit_mb"), "MiB"),
        ]
    else:
        rows = [
            ("FPS (higher better)", fa.get("fps"), fb.get("fps"), "FPS"),
            ("Frame time (lower better)", fa.get("ms"), fb.get("ms"), "ms"),
            ("CPU prep (lower better)", fa.get("prep"), fb.get("prep"), "ms"),
            ("Median P95 (lower better)", fa.get("median_window_p95"), fb.get("median_window_p95"), "ms"),
            ("Delta-P95 smoothness", fa.get("median_window_interval_change_p95_ms"), fb.get("median_window_interval_change_p95_ms"), "ms"),
            ("Worst spike", fa.get("worst"), fb.get("worst"), "ms"),
            ("GPU graphics queue", fa.get("gpu"), fb.get("gpu"), "ms"),
            ("Unsent wait", fa.get("unsent"), fb.get("unsent"), "ms"),
            ("Copy wait", fa.get("copy_wait"), fb.get("copy_wait"), "ms"),
            ("Peak VRAM", fa.get("peak_vram_used_mb"), fb.get("peak_vram_used_mb"), "MB"),
            ("Peak Shared GPU Mem", fa.get("peak_shared_used_mb"), fb.get("peak_shared_used_mb"), "MB"),
            ("Peak Host RAM (WS)", ra.get("peak_working_set_mb"), rb.get("peak_working_set_mb"), "MiB"),
            ("Peak Host Commit", ra.get("peak_commit_mb"), rb.get("peak_commit_mb"), "MiB"),
        ]
    print(f"\n{'Metric':<28} {'Run A':>12} {'Run B':>12} {'Delta':>14}")
    print("-" * 70)
    for label, va, vb, unit in rows:
        if va is None and vb is None:
            continue
        sa = f"{va} {unit}" if va is not None else "n/a"
        sb = f"{vb} {unit}" if vb is not None else "n/a"
        if isinstance(va, (int, float)) and isinstance(vb, (int, float)) and va != 0:
            diff = vb - va
            pct = (diff / va) * 100.0
            sd = f"{diff:+.2f} ({pct:+.1f}%)"
        else:
            sd = "n/a"
        print(f"{label:<28} {sa:>12} {sb:>12} {sd:>14}")

    ca, cb = a.get("audit_counts") or {}, b.get("audit_counts") or {}
    print(f"\nErrors/Warns   : A(E={ca.get('errors', 0)}, W={ca.get('warnings', 0)}) vs B(E={cb.get('errors', 0)}, W={cb.get('warnings', 0)})")
    print("================================================\n")
    return 0


def _escape_drawtext(text: str) -> str:
    return (
        text.replace("\\", "\\\\")
        .replace(":", "\\:")
        .replace("'", "\\'")
    )


def _resolve_video_input(target: Path) -> tuple[Path, float, float | None, str, dict[str, Any]]:
    """Return (mp4_path, trim_start_s, flight_duration_s, default_label, bench_metrics)."""
    if target.is_file():
        return target, 0.0, None, target.stem, {}
    if not target.is_dir():
        raise FileNotFoundError(f"Run folder or video not found: {target}")
    meta_path = target / "meta.json"
    meta = json.loads(meta_path.read_text(encoding="utf-8")) if meta_path.is_file() else {}
    rec = meta.get("recording") or {}
    mp4 = Path(rec["path"]) if rec.get("path") and Path(rec["path"]).is_file() else (target / "flight.mp4")
    if not mp4.is_file():
        raise FileNotFoundError(f"No recorded flight.mp4 found in {target}")
    trim_start = float(rec.get("trim_start_s") or 0.0)
    dur = float(rec["flight_duration_s"]) if rec.get("flight_duration_s") is not None else None
    label = str(meta.get("label") or target.name)
    metrics: dict[str, Any] = {}
    sum_path = target / "summary.json"
    if sum_path.is_file():
        summary = json.loads(sum_path.read_text(encoding="utf-8"))
        metrics = ((summary.get("bench_flight") or {}).get("metrics")) or {}
    return mp4, trim_start, dur, label, metrics


def cmd_splitscreen(args: argparse.Namespace) -> int:
    ff = detect_ffmpeg_nvenc()
    if not ff["ffmpeg"]:
        print("ffmpeg not found in PATH.", file=sys.stderr)
        return 1
    va, trim_a, dur_a, def_la, ma = _resolve_video_input(Path(args.run_a))
    vb, trim_b, dur_b, def_lb, mb = _resolve_video_input(Path(args.run_b))
    label_a = args.label_a or def_la
    label_b = args.label_b or def_lb
    if args.show_metrics:
        if ma.get("avg_fps") is not None:
            label_a = f"{label_a}  |  {ma['avg_fps']} FPS  |  1% Low {ma.get('low1_fps', '?')}  |  dP95 {ma.get('delta_p95_ms', '?')} ms"
        if mb.get("avg_fps") is not None:
            label_b = f"{label_b}  |  {mb['avg_fps']} FPS  |  1% Low {mb.get('low1_fps', '?')}  |  dP95 {mb.get('delta_p95_ms', '?')} ms"

    out_path = Path(args.out).resolve() if args.out else (RUNS_DIR / f"splitscreen-{datetime.now().strftime('%Y%m%d-%H%M%S')}.mp4")
    out_path.parent.mkdir(parents=True, exist_ok=True)

    w = args.width
    h = args.height
    half_w = w // 2
    font_opt = f"fontfile='{str(DEFAULT_VIDEO_FONT).replace(chr(92), '/').replace(':', chr(92) + ':')}':" if DEFAULT_VIDEO_FONT.is_file() else ""
    dt_a = (
        f"drawtext={font_opt}expansion=none:text='{_escape_drawtext(label_a)}':fontsize=26:fontcolor=white:"
        f"box=1:boxcolor=black@0.65:boxborderw=10:x=24:y=22"
    )
    dt_b = (
        f"drawtext={font_opt}expansion=none:text='{_escape_drawtext(label_b)}':fontsize=26:fontcolor=white:"
        f"box=1:boxcolor=black@0.65:boxborderw=10:x=w-tw-24:y=22"
    )

    if args.layout == "split":
        fc = (
            f"[0:v]scale={w}:{h}:flags=lanczos,crop={half_w}:{h}:0:0,setsar=1[left];"
            f"[1:v]scale={w}:{h}:flags=lanczos,crop={half_w}:{h}:{half_w}:0,setsar=1[right];"
            f"[left][right]hstack=inputs=2,"
            f"drawbox=x={half_w - 1}:y=0:w=2:h={h}:color=white@0.85:t=fill,"
            f"{dt_a},{dt_b},format=yuv420p[v]"
        )
    else:
        sub_h = h // 2
        fc = (
            f"[0:v]scale={half_w}:{sub_h}:flags=lanczos,setsar=1[left];"
            f"[1:v]scale={half_w}:{sub_h}:flags=lanczos,setsar=1[right];"
            f"[left][right]hstack=inputs=2,"
            f"drawbox=x={half_w - 1}:y=0:w=2:h={sub_h}:color=white@0.85:t=fill,"
            f"{dt_a},{dt_b},format=yuv420p[v]"
        )

    enc = NVENC_ENCODERS[args.codec] if args.codec in ff["nvenc"] else "libx264"
    cmd = [ff["ffmpeg"], "-hide_banner", "-loglevel", "warning", "-y"]
    if trim_a > 0.0:
        cmd.extend(["-ss", f"{trim_a:.3f}"])
    cmd.extend(["-i", str(va)])
    if trim_b > 0.0:
        cmd.extend(["-ss", f"{trim_b:.3f}"])
    cmd.extend(["-i", str(vb)])
    eff_dur = args.duration or (min(d for d in (dur_a, dur_b) if d is not None) if (dur_a or dur_b) else None)
    cmd.extend(["-filter_complex", fc, "-map", "[v]", "-shortest"])
    if eff_dur is not None:
        cmd.extend(["-t", f"{eff_dur:.3f}"])
    if enc.endswith("_nvenc"):
        split_mbps = parse_bitrate_mbps(args.bitrate)
        if split_mbps is not None:
            bv = int(round(split_mbps * 1000))
            maxrate = int(round(split_mbps * 1250))
            bufsize = int(round(split_mbps * 2000))
            cmd.extend([
                "-c:v", enc, "-preset", "p4", "-tune", "hq",
                "-rc", "vbr", "-b:v", f"{bv}k", "-maxrate", f"{maxrate}k", "-bufsize", f"{bufsize}k",
                "-multipass", "disabled", "-rc-lookahead", "0",
                "-spatial-aq", "0", "-temporal-aq", "0",
            ])
        else:
            cmd.extend([
                "-c:v", enc, "-preset", "p4", "-tune", "hq",
                "-rc", "constqp", "-qp", str(args.qp), "-b:v", "0",
                "-multipass", "disabled", "-rc-lookahead", "0",
                "-spatial-aq", "0", "-temporal-aq", "0",
            ])
    else:
        cmd.extend(["-c:v", "libx264", "-crf", str(args.qp), "-preset", "fast"])
    cmd.extend(["-movflags", "+faststart", str(out_path)])

    print(f"[legend-bridge] Splitscreen: {va.name} (ss={trim_a:.3f}s) vs {vb.name} (ss={trim_b:.3f}s) -> {out_path}")
    r = subprocess.run(cmd, check=False)
    if r.returncode == 0:
        p = probe_video(out_path)
        print(f"[legend-bridge] Done       : {out_path} ({p})")
    return r.returncode


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Legend isolated runtime, capture & telemetry bridge.")
    sub = p.add_subparsers(dest="cmd", required=True)

    pc = sub.add_parser("check", help="Preflight check of binaries, assets, and folders (read-only).")
    pc.add_argument("--exe", default=str(DEFAULT_EXE))

    ps = sub.add_parser("sync-saves", help="Copy saves/settings read-only from larp\\data into legend-run\\data.")
    ps.add_argument("--force", action="store_true")

    pr = sub.add_parser("run", help="Launch Legend or a baseline binary in an isolated run folder and evaluate it.")
    pr.add_argument("--label", default="legend", help="Run label (used for run folder and default cache tag).")
    pr.add_argument("--exe", default=str(DEFAULT_EXE), help="Path to larp.exe to execute.")
    pr.add_argument("--cache-tag", default=None, help="Isolated cache tag (legend-run\\cache-<tag>).")
    pr.add_argument("--mode", choices=["fps", "profile", "smoke"], default="smoke",
                    help="fps: unskewed FPS (CARD_TIMES unset); profile: CARD_TIMES=1; smoke: CARD_TIMES+DRED+PNG captures.")
    pr.add_argument("--console", choices=["series-s", "series-x"], default="series-x")
    pr.add_argument("--upscaler", default="dlss")
    pr.add_argument("--resolution", default=None)
    pr.add_argument("--display-mode", choices=["borderless", "windowed"], default="borderless",
                    help="Startup display mode (LARP_DISPLAY_MODE, default borderless for DWM-free Independent Flip).")
    pr.add_argument("--frame-rate", type=int, default=144, help="LARP_FRAME_RATE cap (default 144 to match 143 Hz monitor without 60 FPS bottleneck).")
    pr.add_argument("--card-budget", type=int, default=None, help="Cap VRAM budget in MiB (e.g. 8192 to test 8 GB cards).")
    pr.add_argument("--stream-budget", type=int, default=None, help="Cap streaming budget in MiB.")
    pr.add_argument("--perf-overlay", default="mini", help="Overlay mode: mini, medium, or off (pass '' to disable).")
    pr.add_argument("--card-times", action="store_true", help="Force LARP_CARD_TIMES=1 even in fps mode.")
    pr.add_argument("--dred", action="store_true", help="Enable LARP_D3D12_DRED=1.")
    pr.add_argument("--debug-layer", action="store_true", help="Enable LARP_D3D12_DEBUG=1.")
    pr.add_argument("--capture-world", action="store_true", help="Capture world PNG screenshots.")
    pr.add_argument("--capture-keyframes", action="store_true", help="Capture named benchmark keyframe PNGs only (low overhead).")
    pr.add_argument("--record", action="store_true", help="Zero-copy game-window DXGI -> NVENC hardware video capture (0 CUDA cores, ~20M VBR) synced to bench-flight.")
    pr.add_argument("--record-codec", choices=["h264", "hevc", "av1"], default="h264", help="NVENC codec for --record (default h264 for universal playback).")
    pr.add_argument("--record-fps", type=int, default=60, help="Target capture framerate for --record (default 60).")
    pr.add_argument("--record-bitrate", default="20M", help="Target VBR bitrate for --record (default 20M; pass '0' to use constqp --record-qp).")
    pr.add_argument("--record-qp", type=int, default=20, help="Constant QP quality when --record-bitrate 0 (lower=higher quality, default 20).")
    pr.add_argument("--record-monitor", type=int, default=None, help="Override DXGI output_idx monitor index (default: auto-detect monitor of game window).")
    pr.add_argument("--record-desktop", action="store_true", help="Capture full monitor desktop instead of cropping to the game window's client area.")
    pr.add_argument("--record-cursor", action="store_true", help="Include mouse cursor in --record capture (hidden by default).")
    pr.add_argument("--record-full-run", action="store_true", help="Record entire process lifetime instead of auto-syncing to BENCHMARK_START..END.")
    pr.add_argument("--bench-flight", nargs="?", const=str(DEFAULT_BENCH_ROUTE), metavar="ROUTE",
                    help="Run the 44 s deck orbit with its pad, or supply an explicit .flight route.")
    pr.add_argument("--bench-scout", action="store_true", help="Enable passive coordinate scouting logger (LARP_BENCH_SCOUT=1).")
    pr.add_argument("--input-script", default=None, help="Optional LARP_INPUT_SCRIPT file.")
    pr.add_argument("--timeout", type=int, default=None, help="Auto-stop after N seconds via graceful WM_CLOSE.")
    pr.add_argument("--with-intro", dest="skip_intro", action="store_false", default=True)
    pr.add_argument("--env", action="append", help="Extra env override NAME=VALUE (repeatable).")

    pa = sub.add_parser("analyze", help="Analyze an existing run directory or play.log.")
    pa.add_argument("target", help="Run folder, play.log, or summary.json.")
    pa.add_argument("--start", default=None, help="Optional UTC ISO start bound.")
    pa.add_argument("--end", default=None, help="Optional UTC ISO end bound.")

    px = sub.add_parser("compare", help="Compare two run directories or summary.json files side by side.")
    px.add_argument("run_a")
    px.add_argument("run_b")
    px.add_argument("--vary", action="append", metavar="NAME",
                    help="An --env variable the two runs are meant to differ in (repeatable).")

    psplit = sub.add_parser("splitscreen", help="Render a frame-synced side-by-side comparison MP4 from two recorded runs.")
    psplit.add_argument("run_a", help="Run folder (with flight.mp4) or MP4 path for left side.")
    psplit.add_argument("run_b", help="Run folder (with flight.mp4) or MP4 path for right side.")
    psplit.add_argument("--out", default=None, help="Output MP4 path (default: legend-run\\runs\\splitscreen-<stamp>.mp4).")
    psplit.add_argument("--label-a", default=None, help="Top-left overlay label.")
    psplit.add_argument("--label-b", default=None, help="Top-right overlay label.")
    psplit.add_argument("--no-metrics", dest="show_metrics", action="store_false", default=True, help="Do not append benchmark FPS/Low stats to labels.")
    psplit.add_argument("--layout", choices=["split", "side"], default="split", help="split: 50/50 Digital Foundry crop (default); side: full frames side-by-side.")
    psplit.add_argument("--codec", choices=["h264", "hevc", "av1"], default="h264")
    psplit.add_argument("--bitrate", default="20M", help="Target VBR bitrate for splitscreen output (default 20M; '0' for constqp).")
    psplit.add_argument("--qp", type=int, default=19)
    psplit.add_argument("--width", type=int, default=2560)
    psplit.add_argument("--height", type=int, default=1440)
    psplit.add_argument("--duration", type=float, default=None, help="Optional max duration in seconds.")
    return p


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8")
        except Exception:  # noqa: BLE001
            pass
    args = build_parser().parse_args()
    if args.cmd == "check":
        return cmd_check(args)
    if args.cmd == "sync-saves":
        return cmd_sync_saves(args)
    if args.cmd == "run":
        return cmd_run(args)
    if args.cmd == "analyze":
        return cmd_analyze(args)
    if args.cmd == "compare":
        return cmd_compare(args)
    if args.cmd == "splitscreen":
        return cmd_splitscreen(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
