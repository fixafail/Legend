"""Exercise the local PlayerOne selection on the test process and saved profile."""
import ctypes as c
from ctypes import wintypes as w
from pathlib import Path
import os
import re
import sys
import time
from pipeline_warmup import PipelineWarmup

pid = int(sys.argv[1])
log = Path(sys.argv[2])
u = c.windll.user32
u.GetWindowThreadProcessId.argtypes = [w.HWND, c.POINTER(w.DWORD)]
u.GetDlgItem.argtypes = [w.HWND, c.c_int]
u.GetDlgItem.restype = w.HWND
u.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
enum = c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
u.GetForegroundWindow.restype = w.HWND
u.OpenInputDesktop.restype = w.HANDLE
u.GetThreadDesktop.restype = w.HANDLE
u.SetThreadDesktop.argtypes = [w.HANDLE]
u.EnumDesktopWindows.argtypes = [w.HANDLE, c.c_void_p, w.LPARAM]

def desktop_name(handle):
    buffer = c.create_unicode_buffer(256)
    needed = w.DWORD()
    u.GetUserObjectInformationW(handle, 2, buffer, c.sizeof(buffer), c.byref(needed))
    return buffer.value

# Foreground ownership is defined per desktop. Measure it on the desktop that receives the user's input.
own_desktop = u.GetThreadDesktop(c.windll.kernel32.GetCurrentThreadId())
input_desktop = u.OpenInputDesktop(0, False, 0x0001 | 0x0040 | 0x0080)
if input_desktop and u.SetThreadDesktop(input_desktop):
    print(f'Window checks on input desktop {desktop_name(input_desktop)} '
          f'(launcher desktop {desktop_name(own_desktop)})', flush=True)
else:
    print(f'Input desktop unavailable; window checks stay on {desktop_name(own_desktop)}', flush=True)
u.SetForegroundWindow.argtypes = [w.HWND]
u.ShowWindow.argtypes = [w.HWND, c.c_int]
u.IsIconic.argtypes = [w.HWND]
u.IsWindowVisible.argtypes = [w.HWND]

def foreground_pid():
    owner = w.DWORD()
    hwnd = u.GetForegroundWindow()
    if hwnd:
        u.GetWindowThreadProcessId(hwnd, c.byref(owner))
    return owner.value

def ensure_foreground(hwnd, stage):
    """Restore the render window of the controlled PID and verify that it owns the foreground."""
    if u.IsIconic(hwnd):
        u.ShowWindow(hwnd, 9)  # SW_RESTORE
    if foreground_pid() != pid:
        u.ShowWindow(hwnd, 5)  # SW_SHOW
        if not u.SetForegroundWindow(hwnd):
            # The foreground lock admits a switch after a user-level key event; tap ALT once.
            u.keybd_event(0x12, 0, 0, 0)
            u.keybd_event(0x12, 0, 2, 0)
            u.SetForegroundWindow(hwnd)
        time.sleep(0.25)
    visible = bool(u.IsWindowVisible(hwnd)) and not u.IsIconic(hwnd)
    owner = foreground_pid()
    ok = visible and owner == pid
    print(f'Foreground check {stage}: hwnd=0x{int(hwnd or 0):x} visible={int(visible)} '
          f'foreground_pid={owner} title_pid={pid} ok={int(ok)}', flush=True)
    return ok

def windows():
    result = []
    @enum
    def each(hwnd, _):
        owner = w.DWORD()
        u.GetWindowThreadProcessId(hwnd, c.byref(owner))
        if owner.value == pid and u.IsWindowVisible(hwnd):
            title = c.create_unicode_buffer(256)
            klass = c.create_unicode_buffer(128)
            u.GetWindowTextW(hwnd, title, len(title))
            u.GetClassNameW(hwnd, klass, len(klass))
            result.append((hwnd, title.value, klass.value))
        return True
    u.EnumWindows(each, 0)
    if not result and own_desktop:
        u.EnumDesktopWindows(own_desktop, each, 0)
    return result

def tail():
    if not log.exists():
        return b''
    with log.open('rb') as reader:
        reader.seek(max(0, reader.seek(0, 2) - 262144))
        data = reader.read()
    if b'Controlled process finished' in data:
        raise SystemExit('Title exited before selection')
    return data

def key(hwnd, vk):
    if not u.PostMessageW(hwnd, 0x100, vk, 1):
        raise RuntimeError('Test window rejected key press')
    time.sleep(0.30)
    if not u.PostMessageW(hwnd, 0x101, vk, 0xc0000001):
        raise RuntimeError('Test window rejected key release')

launch_deadline = time.monotonic() + (int(sys.argv[3]) / 1000 if len(sys.argv) > 3 else 470)
warmup_limit = int(sys.argv[4]) if len(sys.argv) > 4 else -1
warmup_deadline = time.monotonic() + warmup_limit if warmup_limit >= 0 else None
deadline = launch_deadline
quiet = None
previous = None
checked_start = False
families = [name for name in os.environ.get('XSX_REQUIRED_PSO_PROGRAM', '').split(',') if name]
required = PipelineWarmup(families) if families else None
while time.monotonic() < deadline:
    data = tail()
    if required:
        required.observe(log)
    counts = re.findall(rb'\basync=(\d+)/(\d+)', data)
    app = next((h for h, t, k in windows() if (t == 'Americas' and k == 'sgaWindowClass') or
                'XSX' in t or 'Scarlett' in t or 'XSX' in k or 'RAGE' in k), None)
    if app and not checked_start:
        checked_start = ensure_foreground(app, 'start') or True
    if counts and app:
        done, queued = map(int, counts[-1])
        exact = re.findall(rb'Previously bound pipeline jobs (\d+)/(\d+)', data)
        warm, total = map(int, exact[-1]) if exact else (0, 0)
        # A cold cache can present the account menu with no pipeline prewarm jobs.
        # Require a progressing presentation loop as well as completed warmup.
        presenting = re.search(rb'\[1Hz t=[^\]]+\] frames=\d+ \(\+[1-9]\d*,', data)
        if required and not required.complete():
            quiet = None
            time.sleep(0.4)
            continue
        bounded = warmup_deadline is not None and time.monotonic() >= warmup_deadline
        if presenting and bounded and not required:
            print(f'Continuing at the profile menu after bounded prewarm ({warm}/{total} exact pipelines)', flush=True)
            break
        progress = (queued, total, required.counts() if required else ())
        pool_ready = done == queued or (not required and total and warm == total)
        if presenting and (bounded or pool_ready):
            if previous != progress or quiet is None: quiet = time.monotonic()
            if time.monotonic() - quiet >= 15: break
        else: quiet = None
        previous = progress
    time.sleep(0.4)
else:
    if required:
        for name, variants in required.families.items():
            print(f'{name.decode()}: {len(variants & required.ready)}/{len(variants)} native variants ready', flush=True)
    raise SystemExit('Title window or pipeline warmup pending')

if required:
    ready, declared = required.counts()
    print(f'Required native pipelines ready {ready}/{declared} before profile selection', flush=True)

deadline = min(launch_deadline, time.monotonic() + 90)
next_y = 0
while time.monotonic() < deadline:
    tail()
    picker = next((h for h, t, k in windows() if t == 'Lokales Spielerprofil' and k == '#32770'), None)
    if picker: break
    if time.monotonic() >= next_y:
        key(app, 89)
        next_y = time.monotonic() + 3
    time.sleep(.1)
else:
    raise SystemExit('Local profile choice did not appear')
accept = u.GetDlgItem(picker, 1)
label = c.create_unicode_buffer(64)
u.GetWindowTextW(accept, label, len(label))
if label.value != 'PlayerOne': raise SystemExit('Unexpected local profile label')
if not u.PostMessageW(picker, 0x111, 1, accept): raise SystemExit('Profile command was rejected')
time.sleep(1.25)
key(app, 13)
print('PlayerOne selected in controlled title', flush=True)
ensure_foreground(app, 'after-profile')

# Keep the single controlled instance visible through loading and the world transition.
world = None
last_ok = None
while True:
    try:
        data = tail()
    except SystemExit:
        break
    if world is None and re.search(rb'First bind waiting [^\n]*MS_VS_Transform|Controlled checkpoint before native submission', data):
        world = ensure_foreground(app, 'world-transition')
    ok = foreground_pid() == pid and u.IsWindowVisible(app) and not u.IsIconic(app)
    if ok != last_ok:
        if not ok:
            ok = ensure_foreground(app, 'restore')
        else:
            print('Foreground held by controlled title', flush=True)
        last_ok = ok
    time.sleep(2)
