"""Trace WDDM local and non-local budgets for one process, including during a render stall."""
import argparse
import csv
import ctypes as ct
import datetime
from pathlib import Path
import time
from ctypes import wintypes as wt


class Adapter(ct.Structure):
    _fields_ = [("handle", wt.UINT), ("luid_low", wt.DWORD), ("luid_high", wt.LONG),
                ("sources", wt.ULONG), ("precise_present", wt.BOOL)]


class Adapters(ct.Structure):
    _fields_ = [("count", wt.ULONG), ("list", ct.POINTER(Adapter))]


class MemoryInfo(ct.Structure):
    _fields_ = [("process", wt.HANDLE), ("adapter", wt.UINT), ("group", wt.UINT),
                ("budget", ct.c_uint64), ("usage", ct.c_uint64),
                ("reservation", ct.c_uint64), ("available", ct.c_uint64), ("physical", wt.UINT)]


def trace(pid, output, interval):
    kernel = ct.WinDLL("kernel32", use_last_error=True)
    gdi = ct.WinDLL("gdi32")
    kernel.OpenProcess.argtypes = (wt.DWORD, wt.BOOL, wt.DWORD)
    kernel.OpenProcess.restype = wt.HANDLE
    kernel.CloseHandle.argtypes = (wt.HANDLE,)
    kernel.WaitForSingleObject.argtypes = (wt.HANDLE, wt.DWORD)
    kernel.WaitForSingleObject.restype = wt.DWORD
    gdi.D3DKMTEnumAdapters2.argtypes = (ct.POINTER(Adapters),)
    gdi.D3DKMTCloseAdapter.argtypes = (ct.POINTER(wt.UINT),)
    gdi.D3DKMTQueryVideoMemoryInfo.argtypes = (ct.POINTER(MemoryInfo),)
    process = kernel.OpenProcess(0x0400 | 0x00100000, False, pid)  # QUERY_INFORMATION | SYNCHRONIZE
    if not process:
        raise ct.WinError(ct.get_last_error())
    items = []
    try:
        request = Adapters()
        if gdi.D3DKMTEnumAdapters2(ct.byref(request)) < 0 or not request.count:
            raise OSError("Could not enumerate WDDM adapters")
        data = (Adapter * request.count)()
        request.list = data
        if gdi.D3DKMTEnumAdapters2(ct.byref(request)) < 0:
            raise OSError("WDDM adapter list changed during enumeration")
        items = list(data[:request.count])
        with output.open("x", newline="", encoding="ascii") as f:
            writer = csv.writer(f)
            writer.writerow(("wall_local", "qpc_ns", "pid", "adapter_luid", "local_usage",
                             "local_budget", "nonlocal_usage", "nonlocal_budget"))
            while True:
                wall = datetime.datetime.now().isoformat(timespec="milliseconds")
                tick = time.perf_counter_ns()
                for a in items:
                    local = MemoryInfo(process, a.handle, 0)
                    shared = MemoryInfo(process, a.handle, 1)
                    if gdi.D3DKMTQueryVideoMemoryInfo(ct.byref(local)) < 0 or not local.budget:
                        continue
                    if gdi.D3DKMTQueryVideoMemoryInfo(ct.byref(shared)) < 0:
                        continue
                    writer.writerow((wall, tick, pid, f"{a.luid_high & 0xffffffff:08x}_{a.luid_low:08x}",
                                     local.usage, local.budget, shared.usage, shared.budget))
                f.flush()
                result = kernel.WaitForSingleObject(process, interval)
                if result == 0:
                    break
                if result != 258:  # WAIT_TIMEOUT
                    raise ct.WinError(ct.get_last_error())
    finally:
        for a in items:
            gdi.D3DKMTCloseAdapter(ct.byref(wt.UINT(a.handle)))
        kernel.CloseHandle(process)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pid", type=int)
    parser.add_argument("output", type=Path)
    parser.add_argument("--interval-ms", type=int, default=500)
    args = parser.parse_args()
    if args.interval_ms < 1:
        parser.error("The sampling interval must be positive")
    trace(args.pid, args.output, args.interval_ms)
