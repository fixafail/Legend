//! The title's life cycle. A console title is never told it is closing:
//! quitting it or launching a new game first suspends it (its suspend
//! routines run, and it has a second to save) and then ends the process.
//! Closing the title's window does the same here; a new launch then starts
//! `larp` again, which waits for this process to be gone.
#![allow(non_snake_case)]
#![allow(clippy::not_unsafe_ptr_arg_deref)]
#![allow(clippy::too_many_arguments)]

use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicUsize, Ordering};
use std::sync::{Condvar, LazyLock, Mutex};
use std::thread::ThreadId;
use std::time::Duration;

use windows_sys::Win32::Foundation::{
    GetLastError, HINSTANCE, HWND, LPARAM, LRESULT, RECT, SetLastError, WPARAM,
};
use windows_sys::Win32::System::Threading::{GetCurrentProcess, TerminateProcess};
use windows_sys::Win32::UI::WindowsAndMessaging::{self as wm, HMENU};
use windows_sys::core::{PCSTR, PCWSTR};

use crate::{HleModule, hle_export};

type Routine = extern "system" fn(quiesced: u8, context: *mut c_void);

// Port of VIctory's constrained-before-quiesced delivery. A desktop host
// does not deliver the constrained notification on a title window close.
type Registration = (usize, Routine, usize);
struct Subscribers {
    entries: Vec<Registration>,
    running: Vec<(usize, ThreadId)>,
}
struct Notifications {
    subscribers: Mutex<Subscribers>,
    done: Condvar,
}
impl Notifications {
    const fn new() -> Self {
        Self { subscribers: Mutex::new(Subscribers { entries: Vec::new(), running: Vec::new() }), done: Condvar::new() }
    }

    fn register(&self, routine: Option<Routine>, context: *mut c_void, out: *mut usize) -> u32 {
        let Some(routine) = routine else { return ERROR_INVALID_PARAMETER };
        if out.is_null() { return ERROR_INVALID_PARAMETER; }
        static NEXT: AtomicUsize = AtomicUsize::new(1);
        let id = NEXT.fetch_add(1, Ordering::Relaxed);
        let mut state = self.subscribers.lock().unwrap_or_else(|e| e.into_inner());
        // SAFETY: the title provides room for its token; publish it before the callback can run.
        unsafe { out.write(id) };
        state.entries.push((id, routine, context as usize));
        0
    }

    fn unregister(&self, id: usize) {
        let me = std::thread::current().id();
        let mut state = self.subscribers.lock().unwrap_or_else(|e| e.into_inner());
        state.entries.retain(|entry| entry.0 != id);
        while state.running.iter().any(|t| t.0 == id && t.1 != me) {
            state = self.done.wait(state).unwrap_or_else(|e| e.into_inner());
        }
    }

    fn notify(&self) {
        let ids: Vec<_> = self.subscribers.lock().unwrap_or_else(|e| e.into_inner()).entries.iter().map(|e| e.0).collect();
        let me = std::thread::current().id();
        for id in ids {
            let mut state = self.subscribers.lock().unwrap_or_else(|e| e.into_inner());
            let Some((_, routine, context)) = state.entries.iter().find(|e| e.0 == id).copied() else { continue };
            state.running.push((id, me));
            drop(state);
            routine(1, context as *mut c_void);
            let mut state = self.subscribers.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(i) = state.running.iter().rposition(|v| *v == (id, me)) { state.running.swap_remove(i); }
            drop(state);
            self.done.notify_all();
        }
    }
}

static CONSTRAINED: Notifications = Notifications::new();
static ROUTINES: Notifications = Notifications::new();

fn constrain_then_suspend(constrained: &Notifications, suspend: &Notifications) {
    constrained.notify();
    suspend.notify();
}

#[cfg(test)]
mod suspend_tests {
    use super::*;

    #[test]
    fn constrain_precedes_quiesce_and_can_cancel_a_later_callback() {
        struct State { suspend: Notifications, cancel: usize, calls: Mutex<Vec<u8>> }
        extern "system" fn prepare(flag: u8, ctx: *mut c_void) {
            // SAFETY: these callbacks run on this test's thread while the state lives.
            let s = unsafe { &*ctx.cast::<State>() };
            s.calls.lock().unwrap().push(flag);
            s.suspend.unregister(s.cancel);
        }
        extern "system" fn save(flag: u8, ctx: *mut c_void) {
            // SAFETY: same caller-owned test context as `prepare`.
            unsafe { &*ctx.cast::<State>() }.calls.lock().unwrap().push(1 + flag);
        }
        let mut s = State { suspend: Notifications::new(), cancel: 0, calls: Default::default() };
        let ctx = std::ptr::from_mut(&mut s).cast();
        let constrained = Notifications::new();
        let mut id = 0;
        assert_eq!(constrained.register(Some(prepare), ctx, &mut id), 0);
        assert_eq!(s.suspend.register(Some(save), ctx, &mut s.cancel), 0);
        assert_eq!(s.suspend.register(Some(save), ctx, &mut id), 0);
        constrain_then_suspend(&constrained, &s.suspend);
        assert_eq!(*s.calls.lock().unwrap(), [1, 2]);
    }
}

/// How long the console lets suspend routines run before it ends the title.
const SUSPEND_DEADLINE: Duration = Duration::from_secs(1);

const ERROR_INVALID_PARAMETER: u32 = 87;

pub extern "system" fn RegisterAppStateChangeNotification(
    routine: Option<Routine>,
    context: *mut c_void,
    registration: *mut usize,
) -> u32 {
    ROUTINES.register(routine, context, registration)
}

pub extern "system" fn UnregisterAppStateChangeNotification(registration: usize) {
    ROUTINES.unregister(registration);
}

pub extern "system" fn RegisterAppConstrainedChangeNotification(
    routine: Option<Routine>, context: *mut c_void, registration: *mut usize,
) -> u32 {
    CONSTRAINED.register(routine, context, registration)
}

pub extern "system" fn UnregisterAppConstrainedChangeNotification(registration: usize) {
    CONSTRAINED.unregister(registration);
}

/// The window procedure each subclassed title window had before ours, keyed by
/// `hwnd as usize`. Kept in process-local storage rather than a Win32 window
/// property (`SetPropW`), because `SetPropW` allocates a global atom and fails
/// with `ERROR_NOT_ENOUGH_MEMORY` when the session's global atom table is
/// exhausted (#2155).
static TITLE_PROCS: LazyLock<Mutex<HashMap<usize, isize>>> =
    LazyLock::new(|| Mutex::new(HashMap::new()));

pub extern "system" fn CreateWindowExW(
    ex_style: u32,
    class: PCWSTR,
    name: PCWSTR,
    style: u32,
    x: i32,
    y: i32,
    width: i32,
    height: i32,
    parent: HWND,
    menu: HMENU,
    instance: HINSTANCE,
    param: *const c_void,
) -> HWND {
    let (x, y, width, height) = fit(parent, x, y, width, height);
    // SAFETY: the title's own arguments, forwarded (the size fitted).
    let hwnd = unsafe {
        wm::CreateWindowExW(
            ex_style, class, name, style, x, y, width, height, parent, menu, instance, param,
        )
    };
    hook(hwnd);
    hwnd
}

/// See [`CreateWindowExW`].
pub extern "system" fn CreateWindowExA(
    ex_style: u32,
    class: PCSTR,
    name: PCSTR,
    style: u32,
    x: i32,
    y: i32,
    width: i32,
    height: i32,
    parent: HWND,
    menu: HMENU,
    instance: HINSTANCE,
    param: *const c_void,
) -> HWND {
    let (x, y, width, height) = fit(parent, x, y, width, height);
    // SAFETY: the title's own arguments, forwarded (the size fitted).
    let hwnd = unsafe {
        wm::CreateWindowExA(
            ex_style, class, name, style, x, y, width, height, parent, menu, instance, param,
        )
    };
    hook(hwnd);
    hwnd
}

/// A console title sizes its window to its render target (
/// the title: 3840x2160 on a Series X), which can exceed the host's screen.
/// A top-level window larger than the work area is shrunk to fit, keeping
/// its proportions, and centred; what it shows is scaled to it (the swap
/// chain stretches).
fn fit(parent: HWND, x: i32, y: i32, width: i32, height: i32) -> (i32, i32, i32, i32) {
    let mut area = RECT::default();
    // SAFETY: `area` receives the primary monitor's work area.
    let known =
        unsafe { wm::SystemParametersInfoW(wm::SPI_GETWORKAREA, 0, (&raw mut area).cast(), 0) };
    let fitted = fit_into(&area, width, height);
    if !parent.is_null() || known == 0 || fitted == (width, height) {
        return (x, y, width, height);
    }
    tracing::debug!(width, height, to = ?fitted, "title window: fitted to the screen");
    let (w, h) = fitted;
    let left = area.left + (area.right - area.left - w) / 2;
    let top = area.top + (area.bottom - area.top - h) / 2;
    (left, top, w, h)
}

/// `width` x `height` scaled down to fit `area`, or unchanged if it fits
/// (or is `CW_USEDEFAULT`).
fn fit_into(area: &RECT, width: i32, height: i32) -> (i32, i32) {
    let (aw, ah) = (area.right - area.left, area.bottom - area.top);
    if width <= 0 || height <= 0 || aw <= 0 || ah <= 0 || (width <= aw && height <= ah) {
        return (width, height);
    }
    let scale = f64::min(
        f64::from(aw) / f64::from(width),
        f64::from(ah) / f64::from(height),
    );
    (
        (f64::from(width) * scale) as i32,
        (f64::from(height) * scale) as i32,
    )
}

/// Puts our procedure in front of the title's.
fn hook(hwnd: HWND) {
    #[cfg(windows)]
    {
        larp_gpu::on_presenter_message(Some(super::gameinput::mouse::handle_window_message));
    }
    if hwnd.is_null() {
        return;
    }
    let ours = window_proc as *const () as isize;
    // SAFETY: a window this thread just created. The title's procedure is
    // recorded before installing `window_proc`, so every forwarded message
    // reaches it without relying on Win32 window properties (`SetPropW`).
    unsafe {
        let previous = wm::GetWindowLongPtrW(hwnd, wm::GWLP_WNDPROC);
        if previous == 0 || previous == ours {
            return;
        }
        TITLE_PROCS
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(hwnd as usize, previous);
        SetLastError(0);
        let replaced = wm::SetWindowLongPtrW(hwnd, wm::GWLP_WNDPROC, ours);
        if replaced == 0 && GetLastError() != 0 {
            TITLE_PROCS
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .remove(&(hwnd as usize));
            tracing::warn!(
                hwnd = hwnd as usize,
                error = %std::io::Error::last_os_error(),
                "title window: failed to install window procedure; leaving original intact"
            );
            return;
        }
        if replaced != 0 && replaced != previous && replaced != ours {
            TITLE_PROCS
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .insert(hwnd as usize, replaced);
        }
    }
    super::theme::apply(hwnd);
    detach_ime(hwnd);
}

/// Detaches the Windows IME from `hwnd` so CJK input methods (MS Pinyin,
/// Sogou, etc.) never pop up candidate boxes or intercept WASD/Shift keys
/// during gameplay. Opt out with `LARP_IME_DETACH=0`.
fn detach_ime(hwnd: HWND) {
    static ENABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    let enabled = *ENABLED.get_or_init(|| {
        std::env::var("LARP_IME_DETACH").ok().as_deref().map(str::trim) != Some("0")
    });
    if !enabled || hwnd.is_null() {
        return;
    }
    #[link(name = "imm32")]
    unsafe extern "system" {
        fn ImmAssociateContextEx(hwnd: HWND, himc: *mut c_void, flags: u32) -> i32;
    }
    // SAFETY: `hwnd` is a valid window handle on this thread; passing a null
    // HIMC with flags=0 detaches the IME only from this window.
    unsafe {
        let _ = ImmAssociateContextEx(hwnd, std::ptr::null_mut(), 0);
    }
}

extern "system" fn window_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    // A user close (close button, Alt+F4, window or taskbar menu); a
    // console title never sees one, nor a WM_CLOSE from it.
    if message == wm::WM_SYSCOMMAND && wparam & 0xFFF0 == wm::SC_CLOSE as usize {
        end_title("window closed", Box::new(|| {}));
        return 0;
    }
    // Alt or F10 puts a window into menu mode: the system runs a modal menu
    // loop on the thread that owns the window, which is the title's. The
    // title then stops (no frames, no input) until a key ends the loop, and
    // nothing shows it, since the window has no menu bar;
    // the title aborts itself about half a minute later. A console has no window
    // menu. The mouse still opens it from the title bar.
    if message == wm::WM_SYSCOMMAND && wparam & 0xFFF0 == wm::SC_KEYMENU as usize {
        return 0;
    }
    // Alt+Enter is the layer's (a console title has no such key): the
    // window the picture is shown in becomes a borderless one over its
    // monitor, or goes back.
    if message == wm::WM_SETTINGCHANGE {
        super::theme::apply_for_setting(hwnd, lparam);
    }
    if message == wm::WM_SETFOCUS {
        detach_ime(hwnd);
    }
    if larp_gpu::alt_enter(hwnd, message, wparam, lparam) {
        return 0;
    }
    if super::gameinput::mouse::handle_window_message(hwnd, message, wparam, lparam) {
        return 0;
    }
    let title = {
        let mut procs = TITLE_PROCS.lock().unwrap_or_else(|e| e.into_inner());
        if message == wm::WM_NCDESTROY {
            procs.remove(&(hwnd as usize))
        } else {
            procs.get(&(hwnd as usize)).copied()
        }
    };
    // SAFETY: `title` is the procedure or Win32 ANSI/Unicode call-proc token
    // saved by `hook`. Fall back to `DefWindowProcW` if absent rather than
    // calling `CallWindowProcW(NULL, ...)`.
    unsafe {
        match title.filter(|&p| p != 0) {
            Some(proc) => {
                let proc = std::mem::transmute::<isize, wm::WNDPROC>(proc);
                wm::CallWindowProcW(proc, hwnd, message, wparam, lparam)
            }
            None => wm::DefWindowProcW(hwnd, message, wparam, lparam),
        }
    }
}

/// Who ends the title: one only, whoever asks first (the menu, the window's close button, the title
/// itself). What goes before the end, a new run's start, is part of the same turn: nobody else can
/// end the title or start another run in between.
struct Gate {
    turn: Mutex<()>,
    taken: AtomicBool,
}

impl Gate {
    const fn new() -> Self {
        Self { turn: Mutex::new(()), taken: AtomicBool::new(false) }
    }

    /// Runs `first` and takes the end of the title; `Ok(true)` for the one who has it now. Without
    /// running `first`, `Ok(false)` if somebody has it. If `first` fails, the end stays free. Waits
    /// for another's `first`.
    fn take_after<E>(&self, first: impl FnOnce() -> Result<(), E>) -> Result<bool, E> {
        let _turn = self.turn.lock().unwrap_or_else(|e| e.into_inner());
        if self.taken.load(Ordering::Acquire) {
            return Ok(false);
        }
        first()?;
        self.taken.store(true, Ordering::Release);
        Ok(true)
    }
}

static GATE: Gate = Gate::new();

/// Whether final shutdown has started, including the title's suspend callbacks.
pub fn title_ending() -> bool {
    GATE.taken.load(Ordering::Acquire)
}

/// What is left to do once the title is suspended.
type Then = Box<dyn FnOnce() + Send>;

/// How long `then` and our own clean-up may take before the process is cut
/// off. Longer than their own limits together (5 s for a save on its way to
/// the disk, 2 s for the pipeline records, about 2 s for the GPU to go idle),
/// shorter than the 30 s a relaunched `larp` waits for this process
/// ([`wait_for_previous`]).
const FINISH_DEADLINE: Duration = Duration::from_secs(12);

enum Stage {
    /// The title's suspend routines run.
    Suspending(Then),
    /// Somebody took `then` and ends the process.
    Finishing,
    /// The process should be gone; only a test gets this far.
    Over,
}

/// The end of the title. The suspend routines and the deadline may both get
/// to the last part; the stage says who does it. Nothing runs while the
/// stage is locked, so a `then` that hangs holds nobody up.
struct Ending {
    stage: Mutex<Stage>,
    moved: Condvar,
}

impl Ending {
    /// What is left to do, for the first who asks.
    fn take(&self) -> Option<Then> {
        let mut stage = self.stage.lock().unwrap_or_else(|e| e.into_inner());
        match std::mem::replace(&mut *stage, Stage::Finishing) {
            Stage::Suspending(then) => Some(then),
            other => {
                *stage = other;
                None
            }
        }
    }

    /// Runs `then` and `end` if nobody else does; `end` does not return, but
    /// in a test.
    fn finish(&self, how: &str, end: &(dyn Fn() + Send + Sync)) {
        let Some(then) = self.take() else { return };
        tracing::info!("title: ending ({how})");
        then();
        end();
        *self.stage.lock().unwrap_or_else(|e| e.into_inner()) = Stage::Over;
        self.moved.notify_all();
    }

    /// Whether the process was ended within `limit`.
    fn over_within(&self, limit: Duration) -> bool {
        let stage = self.stage.lock().unwrap_or_else(|e| e.into_inner());
        let (stage, _) = self
            .moved
            .wait_timeout_while(stage, limit, |s| !matches!(s, Stage::Over))
            .unwrap_or_else(|e| e.into_inner());
        matches!(*stage, Stage::Over)
    }

    /// Runs `suspend`, then `then` and `end`, each on a thread that nobody
    /// waits for without a limit: after `suspend_for` the rest goes ahead
    /// without the routines, and `finish_for` later `cut` is called if the
    /// process is still there.
    fn run(
        then: Then,
        suspend: impl FnOnce() + Send + 'static,
        end: std::sync::Arc<dyn Fn() + Send + Sync>,
        cut: impl FnOnce() + Send + 'static,
        suspend_for: Duration,
        finish_for: Duration,
    ) {
        let ending = std::sync::Arc::new(Self { stage: Mutex::new(Stage::Suspending(then)), moved: Condvar::new() });
        {
            let (ending, end) = (ending.clone(), end.clone());
            // Not on the calling thread: titles hand the suspend to their window
            // thread and wait for it inside the routine.
            std::thread::spawn(move || {
                larp_tracy::thread_name("larp: title suspend routines");
                suspend();
                ending.finish("suspended", &*end);
            });
        }
        std::thread::spawn(move || {
            if ending.over_within(suspend_for) {
                return;
            }
            // On a thread of its own, so that this one is left to look at the time.
            let late = ending.clone();
            std::thread::spawn(move || late.finish("did not finish suspending in time", &*end));
            if !ending.over_within(finish_for) {
                cut();
            }
        });
    }
}

/// Suspends the title as the console does when it ends it, runs `then`
/// (once), then ends the process. Returns at once; later calls do nothing.
pub(crate) fn end_title(why: &'static str, then: Then) {
    if GATE.take_after(|| Ok::<(), std::convert::Infallible>(())) == Ok(true) {
        suspend_and_end(why, then);
    }
}

/// Starts a new run with `start`, then ends the title as [`end_title`] does. Nothing is started if
/// the title is ending already (the menu still takes presses then), and a start that fails leaves
/// the title as it is: that must not cost the player the game.
#[cfg(not(test))]
pub(crate) fn restart_title(why: &'static str, start: impl FnOnce() -> std::io::Result<()>) -> std::io::Result<()> {
    if GATE.take_after(start)? {
        suspend_and_end(why, Box::new(|| {}));
    }
    Ok(())
}

/// For the one who has the [`GATE`].
fn suspend_and_end(why: &'static str, then: Then) {
    Ending::run(
        then,
        || {
            super::placement::title_thread();
            constrain_then_suspend(&CONSTRAINED, &ROUTINES);
        },
        std::sync::Arc::new(end),
        || {
            // On a thread of its own, if there can be one: the log itself may be what hangs.
            let _ = std::thread::Builder::new().spawn(|| {
                tracing::error!(
                    "title: the clean-up did not end in {} s; the process is cut off (exit code {EXIT_CUT_OFF})",
                    FINISH_DEADLINE.as_secs()
                );
            });
            std::thread::sleep(Duration::from_millis(200));
            terminate(EXIT_CUT_OFF);
        },
        SUSPEND_DEADLINE,
        FINISH_DEADLINE,
    );
    // Only now that the time is looked at: a log that hangs must not keep the process.
    tracing::info!("title: constraining then suspending ({why})");
}

/// Set in the environment of a relaunched `larp`: an inherited handle
/// of the process it replaces.
pub const RELAUNCHED_FROM: &str = "LARP_RELAUNCHED_FROM";

/// `exe` with `args`, without the environment variables `without`, told to
/// wait for the process `from` (an inherited handle).
fn relaunch_command(
    exe: std::path::PathBuf,
    args: &[std::ffi::OsString],
    without: &[&str],
    from: usize,
) -> std::process::Command {
    let mut command = std::process::Command::new(exe);
    command.args(args);
    for name in without {
        command.env_remove(name);
    }
    command.env(RELAUNCHED_FROM, from.to_string());
    command
}

/// Starts `larp` again with `args` and without the environment variables
/// `without`; the new process waits until this one has ended
/// ([`wait_for_previous`]), so it may be started before the title is
/// suspended. Nothing is started that could not wait.
pub(crate) fn relaunch(args: &[std::ffi::OsString], without: &[&str]) -> std::io::Result<()> {
    use windows_sys::Win32::Foundation::{CloseHandle, DUPLICATE_SAME_ACCESS, DuplicateHandle, HANDLE};
    let mut me: HANDLE = std::ptr::null_mut();
    // SAFETY: an inheritable duplicate of our own process handle.
    let duplicated = unsafe {
        DuplicateHandle(
            GetCurrentProcess(),
            GetCurrentProcess(),
            GetCurrentProcess(),
            &mut me,
            0,
            1,
            DUPLICATE_SAME_ACCESS,
        )
    } != 0;
    if !duplicated {
        let e = std::io::Error::last_os_error();
        tracing::warn!(%e, "relaunch: not started, without a handle of this process it could not wait for its end");
        return Err(e);
    }
    let spawned = std::env::current_exe().and_then(|exe| relaunch_command(exe, args, without, me as usize).spawn());
    // SAFETY: our own duplicate; a child that started has its own by now.
    unsafe { CloseHandle(me) };
    match spawned {
        Ok(child) => {
            tracing::info!(pid = child.id(), ?args, "relaunch: started");
            Ok(())
        }
        Err(e) => {
            tracing::warn!(%e, "relaunch: failed");
            Err(e)
        }
    }
}

/// How long a relaunched `larp` waits for the process it replaces: longer
/// than that one takes at most ([`SUSPEND_DEADLINE`], [`FINISH_DEADLINE`]).
const PREVIOUS_DEADLINE: Duration = Duration::from_secs(30);

/// In a relaunched `larp`: waits for the process it replaces to be gone, so
/// the two never share the title's files. Stop on an uncertain wait or an
/// explicitly incomplete shutdown. A run that replaces none does not wait.
pub fn wait_for_previous() -> Result<(), String> {
    let Some(handle) = std::env::var_os(RELAUNCHED_FROM) else { return Ok(()) };
    // SAFETY: removing our own variable before any other thread reads it.
    unsafe { std::env::remove_var(RELAUNCHED_FROM) };
    previous_handle(&handle)
        .and_then(|handle| wait_for_end(handle, PREVIOUS_DEADLINE))
        .map_err(|e| format!("Restart stopped. {e}. Please check the last saved game before continuing."))
}

/// The process handle in [`RELAUNCHED_FROM`]'s value.
fn previous_handle(value: &std::ffi::OsStr) -> Result<usize, String> {
    let handle = value.to_str().and_then(|v| v.parse().ok()).filter(|&h| h != 0);
    handle.ok_or_else(|| format!("{RELAUNCHED_FROM}={value:?} names no process"))
}

/// Waits for the process `handle` to end, `limit` at most, and closes the handle.
fn wait_for_end(handle: usize, limit: Duration) -> Result<(), String> {
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, WAIT_OBJECT_0, WAIT_TIMEOUT};
    use windows_sys::Win32::System::Threading::{GetExitCodeProcess, WaitForSingleObject};
    let handle = handle as HANDLE;
    // SAFETY: a process handle this process inherited; one that is none fails the wait.
    let result = match unsafe { WaitForSingleObject(handle, limit.as_millis() as u32) } {
        WAIT_OBJECT_0 => {
            // Legend[FAC] (FiXaFAiL): a signalled process can have timed out
            // with a pending save. Check before the new run opens the old slot.
            let mut code = 0;
            // SAFETY: relaunch duplicated this process handle with query access.
            // The wait completed, the handle is still open and code is writable.
            if unsafe { GetExitCodeProcess(handle, &mut code) } == 0 {
                Err(format!("Could not verify the previous exit ({})", std::io::Error::last_os_error()))
            } else {
                match code {
                    EXIT_SAVE_LOST => Err(format!("The previous save did not finish in time (exit {code})")),
                    EXIT_CUT_OFF => Err(format!("The previous game did not shut down cleanly (exit {code})")),
                    _ => Ok(()),
                }
            }
        }
        WAIT_TIMEOUT => Err(format!("The previous game is still running after {} s", limit.as_secs())),
        _ => return Err(format!("Waiting for the previous game failed ({})", std::io::Error::last_os_error())),
    };
    // SAFETY: our inherited process handle, validated by the wait and used here only.
    unsafe { CloseHandle(handle) };
    result
}

/// The process' exit code at [`end`].
static EXIT_CODE: AtomicU32 = AtomicU32::new(0);
/// The exit code of a run that could not start the one that was to follow it.
pub(crate) const EXIT_NO_RELAUNCH: u32 = 79;
/// The exit code of a process that was cut off in its clean-up.
const EXIT_CUT_OFF: u32 = 80;
/// The exit code of a process that ended with a save that was not on the disk yet.
const EXIT_SAVE_LOST: u32 = 81;

/// Has the process end with `code`.
pub(crate) fn end_with(code: u32) {
    EXIT_CODE.store(code, Ordering::Relaxed);
}

/// How long the end waits for saves the title has handed over, all in all. With the rest of [`end`]
/// inside [`FINISH_DEADLINE`].
const SAVE_DEADLINE: Duration = Duration::from_secs(5);

fn end() {
    let saved = saved_after(super::xgamesave::all_written, SAVE_DEADLINE, || {
        // Release any stiff DualSense triggers and stop pad rumble before terminating.
        super::gameinput::shutdown();
        // Compiled host pipelines kept for the next run.
        larp_gpu::pipeline::save_pipeline_cache();
        // Cleanly shut down NVIDIA NGX and Streamline before terminating the process.
        larp_gpu::shutdown_nvidia();
    });
    if !saved {
        // The code first: the log may hang.
        end_with(EXIT_SAVE_LOST);
        tracing::error!(
            "title: a save was still being written after {} s and is lost; the one before it is whole (exit code \
             {EXIT_SAVE_LOST})",
            SAVE_DEADLINE.as_secs()
        );
    }
    larp_gpu::finish_debug_messages();
    terminate(EXIT_CODE.load(Ordering::Relaxed));
}

/// Runs `clean_up`; whether every save was on the disk after it. The routines may have been left
/// behind at their deadline, with a save on its way or still to come: `written` waits for those there
/// are before `clean_up` and for those that came during it, `limit` all in all.
fn saved_after(written: impl Fn(Duration) -> bool, limit: Duration, clean_up: impl FnOnce()) -> bool {
    let began = std::time::Instant::now();
    written(limit);
    let left = limit.saturating_sub(began.elapsed());
    clean_up();
    written(left)
}

fn terminate(code: u32) {
    // SAFETY: ends this process, as the console ends a suspended title.
    unsafe { TerminateProcess(GetCurrentProcess(), code) };
}

pub(crate) fn module() -> HleModule {
    HleModule {
        name: "lifecycle",
        dlls: &[
            "api-ms-win-core-psm-appnotify-*",
            "ext-ms-win-rtcore-ntuser-window-*",
        ],
        exports: vec![
            hle_export!(RegisterAppStateChangeNotification),
            hle_export!(UnregisterAppStateChangeNotification),
            hle_export!(RegisterAppConstrainedChangeNotification),
            hle_export!(UnregisterAppConstrainedChangeNotification),
            hle_export!(CreateWindowExW),
            hle_export!(CreateWindowExA),
        ],
    }
}

#[cfg(test)]
mod ending_tests {
    use super::*;
    use std::sync::Arc;
    use std::sync::mpsc::{Receiver, Sender, channel};

    /// Long enough to never pass in a test that works.
    const NEVER: Duration = Duration::from_secs(60);
    const SOON: Duration = Duration::from_millis(30);

    /// Runs an ending whose suspend routines and `then` last until told to go
    /// on; what happens is sent to the receiver.
    fn ending(suspend_for: Duration, finish_for: Duration) -> (Receiver<&'static str>, Sender<()>, Sender<()>) {
        let (said, says) = channel();
        let (suspended, suspend_waits) = channel::<()>();
        let (done, then_waits) = channel::<()>();
        let (then, end, cut) = (said.clone(), said.clone(), said);
        Ending::run(
            Box::new(move || {
                let _ = then.send("then");
                let _ = then_waits.recv();
            }),
            move || {
                let _ = suspend_waits.recv();
            },
            Arc::new(move || {
                let _ = end.send("end");
            }),
            move || {
                let _ = cut.send("cut");
            },
            suspend_for,
            finish_for,
        );
        (says, suspended, done)
    }

    /// The end waits for a save before it cleans up and for one that came while it did, not longer
    /// than its limit together, and only what is not on the disk at the very end is lost.
    #[test]
    fn the_end_waits_for_saves_before_and_after_the_clean_up() {
        use std::cell::{Cell, RefCell};
        let limit = Duration::from_secs(5);
        let run = |answers: [bool; 2], first_takes: Duration| {
            let (asked, cleaned) = (RefCell::new(Vec::new()), Cell::new(0));
            let written = |limit| {
                let nth = asked.borrow().len();
                asked.borrow_mut().push((limit, cleaned.get()));
                if nth == 0 {
                    std::thread::sleep(first_takes);
                }
                answers[nth]
            };
            let saved = saved_after(written, limit, || cleaned.set(cleaned.get() + 1));
            assert_eq!(cleaned.get(), 1, "cleaned up whatever came of the saves");
            (saved, asked.into_inner())
        };
        let (saved, asked) = run([true, true], Duration::ZERO);
        assert!(saved && asked.len() == 2 && asked[0] == (limit, 0) && asked[1].1 == 1);
        assert!(asked[1].0 <= limit && asked[1].0 > limit / 2);
        // The first wait uses up the second one's time.
        let (_, asked) = run([true, true], SOON);
        assert!(asked[1].0 <= limit - SOON);
        assert!(!run([true, false], Duration::ZERO).0, "one that came late and is not done");
        assert!(run([false, true], Duration::ZERO).0, "one that got done during the clean-up");
    }

    #[test]
    fn a_suspended_title_is_finished_once_and_not_cut_off() {
        let (says, suspended, done) = ending(NEVER, NEVER);
        assert!(says.recv_timeout(SOON).is_err(), "nothing before the routines are through");
        suspended.send(()).unwrap();
        assert_eq!(says.recv_timeout(NEVER), Ok("then"));
        done.send(()).unwrap();
        assert_eq!(says.recv_timeout(NEVER), Ok("end"));
        // Every sender is gone: the deadline's thread left without a word.
        assert_eq!(says.recv(), Err(std::sync::mpsc::RecvError));
    }

    #[test]
    fn routines_that_hang_do_not_hold_up_the_end() {
        let (says, suspended, done) = ending(SOON, NEVER);
        assert_eq!(says.recv_timeout(NEVER), Ok("then"));
        // The routines come back while `then` runs: it is not run again and the process does not
        // end halfway through it.
        suspended.send(()).unwrap();
        assert!(says.recv_timeout(SOON).is_err());
        done.send(()).unwrap();
        assert_eq!(says.recv_timeout(NEVER), Ok("end"));
        assert_eq!(says.recv(), Err(std::sync::mpsc::RecvError));
    }

    #[test]
    fn a_then_that_hangs_is_cut_off() {
        // Taken by the routines' thread, then by the deadline's.
        for suspend_for in [Duration::from_millis(300), SOON] {
            let (says, suspended, done) = ending(suspend_for, SOON);
            if suspend_for != SOON {
                suspended.send(()).unwrap();
            }
            assert_eq!(says.recv_timeout(NEVER), Ok("then"));
            assert_eq!(says.recv_timeout(NEVER), Ok("cut"), "the limit holds while `then` hangs");
            drop((suspended, done));
        }
    }

    #[test]
    fn a_relaunch_leaves_out_the_menus_variables_and_names_the_old_process() {
        use std::ffi::{OsStr, OsString};
        let args: Vec<OsString> = vec!["run".into(), "a b.exe".into()];
        let command = relaunch_command("larp.exe".into(), &args, &["LARP_A", "LARP_B"], 77);
        assert_eq!(command.get_args().collect::<Vec<_>>(), args);
        let envs: HashMap<_, _> = command.get_envs().collect();
        assert_eq!(envs.len(), 3);
        assert_eq!(envs[OsStr::new("LARP_A")], None);
        assert_eq!(envs[OsStr::new("LARP_B")], None);
        assert_eq!(envs[OsStr::new(RELAUNCHED_FROM)], Some(OsStr::new("77")));
    }

    /// A new run that cannot be started leaves the end to the next who asks; one that was started
    /// takes it, and after it nobody starts or ends anything.
    #[test]
    fn the_end_is_taken_once_and_only_with_the_new_run_started() {
        let gate = Gate::new();
        assert_eq!(gate.take_after(|| Err("no such file")), Err("no such file"));
        assert_eq!(gate.take_after(|| Ok::<(), ()>(())), Ok(true));
        assert_eq!(gate.take_after(|| -> Result<(), ()> { panic!("a second new run") }), Ok(false));
    }

    /// Two at once, the second while the first one's new run is still being started: the second
    /// waits for how that comes out. It starts nothing if it came out well and has its turn if not.
    #[test]
    fn who_asks_while_a_new_run_is_started_waits_for_it() {
        for started in [true, false] {
            let gate = Gate::new();
            let (starting, starts) = channel();
            let (go_on, waits) = channel::<()>();
            let second_started = AtomicBool::new(false);
            std::thread::scope(|s| {
                let first = s.spawn(|| {
                    gate.take_after(move || {
                        starting.send(()).unwrap();
                        waits.recv().unwrap();
                        if started { Ok(()) } else { Err(()) }
                    })
                });
                starts.recv().unwrap();
                let second = s.spawn(|| {
                    gate.take_after(|| {
                        second_started.store(true, Ordering::SeqCst);
                        Ok::<(), ()>(())
                    })
                });
                std::thread::sleep(SOON);
                assert!(!second.is_finished() && !second_started.load(Ordering::SeqCst), "in the other's turn");
                go_on.send(()).unwrap();
                assert_eq!(first.join().unwrap(), if started { Ok(true) } else { Err(()) });
                assert_eq!(second.join().unwrap(), Ok(!started));
                assert_eq!(second_started.load(Ordering::SeqCst), !started);
            });
        }
    }

    /// Many at once, as the menu, the window and the title might: one new run, one end.
    #[test]
    fn of_many_at_once_one_has_the_end() {
        let gate = Gate::new();
        let runs = AtomicUsize::new(0);
        let together = std::sync::Barrier::new(16);
        let ends = std::thread::scope(|s| {
            let all: Vec<_> = (0..16)
                .map(|_| {
                    s.spawn(|| {
                        together.wait();
                        gate.take_after(|| {
                            runs.fetch_add(1, Ordering::SeqCst);
                            Ok::<(), ()>(())
                        })
                    })
                })
                .collect();
            all.into_iter().map(|t| t.join().unwrap()).filter(|r| *r == Ok(true)).count()
        });
        assert_eq!((runs.into_inner(), ends), (1, 1));
    }

    #[test]
    fn a_restart_stops_on_an_incomplete_shutdown_or_save() {
        use std::os::windows::io::IntoRawHandle;
        for (code, reason) in [(0, None), (EXIT_CUT_OFF, Some("shut down")), (EXIT_SAVE_LOST, Some("save"))] {
            let child = std::process::Command::new("cmd.exe")
                .args(["/d", "/c", "exit", "/b", &code.to_string()])
                .spawn()
                .unwrap();
            let result = wait_for_end(child.into_raw_handle() as usize, NEVER);
            match reason {
                None => assert_eq!(result, Ok(())),
                Some(why) => {
                    let error = result.unwrap_err();
                    assert!(error.contains(why) && error.contains(&code.to_string()), "{error}");
                }
            }
        }
    }

    /// Only an end that was seen lets the new run go on.
    #[test]
    fn a_new_run_goes_on_only_after_the_old_process_has_ended() {
        use std::ffi::OsStr;
        use std::os::windows::io::IntoRawHandle;
        assert_eq!(previous_handle(OsStr::new("77")), Ok(77));
        for wrong in ["", " ", "0", "-1", "x", "77 "] {
            assert!(previous_handle(OsStr::new(wrong)).unwrap_err().contains("names no process"), "{wrong:?}");
        }
        let process = |line: &[&str]| {
            let mut command = std::process::Command::new("cmd.exe");
            command.args(line).stdin(std::process::Stdio::piped()).stdout(std::process::Stdio::null());
            command.spawn().unwrap()
        };
        // Waits for a line from us.
        let mut old = process(&["/d", "/c", "set /p x="]);
        let another = || {
            use std::os::windows::io::AsHandle;
            old.as_handle().try_clone_to_owned().unwrap().into_raw_handle() as usize
        };
        let (first, second, third) = (another(), another(), another());
        assert!(wait_for_end(first, SOON).unwrap_err().contains("still running"));
        let waits = std::thread::spawn(move || wait_for_end(second, NEVER));
        std::thread::sleep(SOON);
        assert!(!waits.is_finished());
        drop(old.stdin.take());
        assert_eq!(waits.join().unwrap(), Ok(()));
        old.wait().unwrap();
        assert_eq!(wait_for_end(third, SOON), Ok(()), "one that is gone already");
        // No handle of this process: the wait fails, and that is no end.
        assert!(wait_for_end(0x7fff_fffc, SOON).unwrap_err().contains("failed"));
    }
}

#[cfg(test)]
mod wndproc_tests {
    use super::*;
    use std::ffi::CString;
    use windows_sys::Win32::Graphics::Gdi::{
        BeginPaint, EndPaint, GetUpdateRect, InvalidateRect, PAINTSTRUCT,
    };
    use windows_sys::Win32::System::LibraryLoader::GetModuleHandleA;
    use windows_sys::core::w;

    const CUSTOM_MSG: u32 = wm::WM_APP + 0x42;
    static PAINT_COUNT: AtomicUsize = AtomicUsize::new(0);
    static CUSTOM_COUNT: AtomicUsize = AtomicUsize::new(0);

    extern "system" fn ansi_title_proc(
        hwnd: HWND,
        message: u32,
        wparam: WPARAM,
        lparam: LPARAM,
    ) -> LRESULT {
        if message == wm::WM_PAINT {
            PAINT_COUNT.fetch_add(1, Ordering::SeqCst);
            let mut ps = PAINTSTRUCT::default();
            // SAFETY: valid HWND inside WM_PAINT.
            unsafe {
                BeginPaint(hwnd, &mut ps);
                EndPaint(hwnd, &ps);
            }
            return 0;
        }
        if message == CUSTOM_MSG {
            CUSTOM_COUNT.fetch_add(1, Ordering::SeqCst);
            return 0x1234;
        }
        // SAFETY: forwarding unhandled messages to the ANSI default procedure.
        unsafe { wm::DefWindowProcA(hwnd, message, wparam, lparam) }
    }

    #[test]
    fn subclassed_ansi_window_forwards_paint_and_cleans_up_without_window_props() {
        // `CreateWindowExA` hooks the window into `mouse::handle_window_message`
        // and registers the presenter callback; serialize with `mouse` tests that
        // install process-global `MockOsGuard` / capture state under `MOUSE_TEST_LOCK`.
        let _mouse_guard = crate::modules::gameinput::mouse::test_lock();
        PAINT_COUNT.store(0, Ordering::SeqCst);
        CUSTOM_COUNT.store(0, Ordering::SeqCst);

        let class_name = CString::new(format!("larp_lifecycle_test_{}", std::process::id())).unwrap();
        // SAFETY: registering a temporary ANSI window class for this test process.
        let instance = unsafe { GetModuleHandleA(std::ptr::null()) };
        let wc = wm::WNDCLASSA {
            lpfnWndProc: Some(ansi_title_proc),
            hInstance: instance,
            lpszClassName: class_name.as_ptr().cast(),
            ..Default::default()
        };
        let atom = unsafe { wm::RegisterClassA(&wc) };
        assert_ne!(atom, 0, "RegisterClassA failed: {}", std::io::Error::last_os_error());

        // CreateWindowExA hooks the window via `hook(hwnd)` and produces a
        // Win32 ANSI->Unicode call-proc handle from `GetWindowLongPtrW`.
        let hwnd = CreateWindowExA(
            0,
            class_name.as_ptr().cast(),
            c"larp-test".as_ptr().cast(),
            wm::WS_OVERLAPPEDWINDOW,
            0,
            0,
            64,
            64,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            instance,
            std::ptr::null(),
        );
        assert!(!hwnd.is_null(), "CreateWindowExA failed: {}", std::io::Error::last_os_error());

        // Must not depend on `SetPropW(hwnd, L"larp.wndproc", ...)`.
        // SAFETY: querying property on a live HWND we own.
        assert!(unsafe { wm::GetPropW(hwnd, w!("larp.wndproc")) }.is_null());

        // Invalidate and dispatch WM_PAINT: must reach `ansi_title_proc` and
        // clear the pending update region.
        // SAFETY: valid HWND we own.
        unsafe {
            InvalidateRect(hwnd, std::ptr::null(), 0);
            wm::SendMessageW(hwnd, wm::WM_PAINT, 0, 0);
        }
        assert_eq!(PAINT_COUNT.load(Ordering::SeqCst), 1);
        let mut rect = RECT::default();
        // SAFETY: valid HWND we own.
        assert_eq!(unsafe { GetUpdateRect(hwnd, &mut rect, 0) }, 0, "update region must be validated");

        // Custom message reaches the original ANSI procedure.
        // SAFETY: valid HWND we own.
        assert_eq!(unsafe { wm::SendMessageW(hwnd, CUSTOM_MSG, 0, 0) }, 0x1234);
        assert_eq!(CUSTOM_COUNT.load(Ordering::SeqCst), 1);

        // Hooking the same window a second time must be a no-op (no recursion).
        hook(hwnd);
        // SAFETY: valid HWND we own.
        assert_eq!(unsafe { wm::SendMessageW(hwnd, CUSTOM_MSG, 0, 0) }, 0x1234);
        assert_eq!(CUSTOM_COUNT.load(Ordering::SeqCst), 2);

        // Destroying the window removes its entry on WM_NCDESTROY.
        // SAFETY: valid HWND we own.
        assert_ne!(unsafe { wm::DestroyWindow(hwnd) }, 0);
        assert!(
            !TITLE_PROCS.lock().unwrap_or_else(|e| e.into_inner()).contains_key(&(hwnd as usize)),
            "WM_NCDESTROY must remove the TITLE_PROCS entry"
        );

        // SAFETY: unregistering our test class after its window is destroyed.
        unsafe { wm::UnregisterClassA(class_name.as_ptr().cast(), instance) };
    }
}
