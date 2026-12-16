//! Worker-side longest processing time scheduling for retail 1.0.2.1.
//! Adapted from fixafail/Razor 1ff9956 + 4684b4b, larp-more-better,
//! cuddlyblanket/larp-frontier and skuza-oss/vodka v0.7.5 (GPL-3.0-or-later).
//! Keep SetEvent in place. Pick one ready task under the existing pop lock.
//! The producer still owns submission order and wakes every worker immediately.

use super::Subrender;
use std::cell::Cell;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering};
/// Retail `1.0.2.1` executable BLAKE3 digest (`larp_game::hooks`).
const RETAIL_1_0_2_1_BLAKE3: &str =
    "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";
const RETAIL_RUN_PHASES_RVA: usize = 0x43C_38A0;

/// Lighting (`phase=1`) and RT BVH (`phase=78`) critical-path functions.
const LIGHTING_FN_RVA: usize = 0x015B_4AA0;
const RT_BVH_PID: u32 = 0x4E;
const RT_BVH_FN_RVA: usize = 0x0093_CD10;

/// Critical-path subrender priority boost: strictly `ABOVE_NORMAL (+1)` so it
/// stays ahead of background work while remaining strictly below XMA audio
/// (`THREAD_PRIORITY_HIGHEST`, +2) and WASAPI (`TIME_CRITICAL`, +15).
const THREAD_PRIORITY_ABOVE_NORMAL: i32 = 1;
const THREAD_PRIORITY_HIGHEST: i32 = 2;
const THREAD_PRIORITY_ERROR_RETURN: i32 = i32::MAX;
const BOOST_PRIORITY: i32 = THREAD_PRIORITY_ABOVE_NORMAL;
const _: () = assert!(BOOST_PRIORITY < THREAD_PRIORITY_HIGHEST);

#[cfg(windows)]
#[link(name = "kernel32")]
unsafe extern "system" {
    fn GetCurrentThread() -> isize;
    fn GetThreadPriority(thread: isize) -> i32;
    fn SetThreadPriority(thread: isize, priority: i32) -> i32;
}

/// Returns true only for the exact byte-verified retail `1.0.2.1` executable.
fn is_retail_1_0_2_1(blake3_hex: &str, run_phases_rva: usize) -> bool {
    blake3_hex.eq_ignore_ascii_case(RETAIL_1_0_2_1_BLAKE3)
        && run_phases_rva == RETAIL_RUN_PHASES_RVA
}

#[derive(Clone, Copy)]
struct CallSitePatch {
    name: &'static str,
    rva: usize,
    expected: [u8; 5],
}

/// Formats bytes as lowercase hex for mismatch diagnostics.
fn hex_bytes(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        use std::fmt::Write as _;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}

/// Verifies every 5-byte `E8 rel32` call site at `base + rva` before any hook
/// in the group is installed. Fails closed on the first mismatch.
///
/// # Safety
/// Every `[base + site.rva .. base + site.rva + 5]` range must point to
/// readable mapped memory.
unsafe fn verify_call_sites(base: usize, sites: &[CallSitePatch]) -> Result<(), String> {
    for site in sites {
        if site.expected[0] != 0xE8 {
            return Err(format!(
                "{} at title+{:#x} is not a direct call (E8)",
                site.name, site.rva
            ));
        }
        // SAFETY: caller guarantees readable mapped memory for this image.
        let actual = unsafe { std::slice::from_raw_parts((base + site.rva) as *const u8, 5) };
        if actual != site.expected {
            return Err(format!(
                "{} at title+{:#x} byte mismatch (expected {}, got {})",
                site.name,
                site.rva,
                hex_bytes(&site.expected),
                hex_bytes(actual),
            ));
        }
    }
    Ok(())
}

/// Puts the original `E8 rel32` call back over a site placed by `call_site`.
///
/// # Safety
/// As [`install_sites`]; the site holds the five bytes `call_site` wrote.
unsafe fn restore_site(base: usize, site: &CallSitePatch) -> Result<(), larp_loader::DetourError> {
    let at = base + site.rva;
    // SAFETY: the five bytes `call_site` wrote, in mapped code.
    let now: [u8; 5] = unsafe { std::ptr::read_unaligned(at as *const [u8; 5]) };
    // SAFETY: as this function's contract.
    unsafe { larp_loader::patch(at, &now, &site.expected) }
}

/// Places every `E8 rel32` call-site hook in a group, or none: all sites are
/// verified before the first write, and if one fails those already placed are
/// restored to the title's original call.
///
/// # Safety
/// `base` is the mapped retail image the sites are for, and no title thread
/// runs yet.
unsafe fn install_sites(base: usize, sites: &[(CallSitePatch, usize)]) -> Result<(), String> {
    let checks: Vec<CallSitePatch> = sites.iter().map(|&(site, _)| site).collect();
    // SAFETY: as this function's contract.
    unsafe { verify_call_sites(base, &checks)? };
    for (n, &(site, target)) in sites.iter().enumerate() {
        // SAFETY: verified above; as this function's contract.
        if let Err(e) = unsafe { larp_loader::call_site(base + site.rva, &site.expected, target) } {
            for &(placed, _) in sites[..n].iter().rev() {
                // SAFETY: placed above by `call_site`.
                if let Err(undo) = unsafe { restore_site(base, &placed) } {
                    tracing::error!(
                        "subrender LPT: {} at title+{:#x} could not be restored ({undo}); stays as pass-through",
                        placed.name,
                        placed.rva,
                    );
                }
            }
            return Err(format!("{} at title+{:#x}: {e}", site.name, site.rva));
        }
    }
    Ok(())
}

// Retail 1.0.2.1 Ghidra-verified `E8 rel32` call sites (`FUN_1443c38a0` / `FUN_1443c4140`).
const SITE_LOCK: CallSitePatch = CallSitePatch {
    name: "room_for_sentinel",
    rva: 0x43C_3B41,
    expected: [0xE8, 0xFA, 0x7A, 0xAD, 0x00],
};
const SITE_WAKE: CallSitePatch = CallSitePatch {
    name: "original SetEvent",
    rva: 0x43C_407A,
    expected: [0xE8, 0xB1, 0x18, 0xC4, 0xFB],
};
const SITE_POP_LOCK: CallSitePatch = CallSitePatch {
    name: "lpt_worker_lock_and_pick",
    rva: 0x43C_42AC,
    expected: [0xE8, 0x8F, 0x73, 0xAD, 0x00],
};
const SITE_EXEC: CallSitePatch = CallSitePatch {
    name: "lpt_exec_task",
    rva: 0x43C_430F,
    expected: [0xE8, 0x5C, 0x00, 0x00, 0x00],
};

// Title ring-buffer and callee RVAs verified in `FUN_1443c38a0` / `FUN_1443c4140`.
#[cfg(test)]
const SET_EVENT_WRAPPER_RVA: usize = 0x0000_5930;
const QUEUE_LOCK_RVA: usize = 0x04E9_B640;
const EXEC_TASK_RVA: usize = 0x043C_4370;
const RING_BUF_RVA: usize = 0x09C3_BA30;
const RING_WRITE_IDX_RVA: usize = 0x09C3_BE48;
const RING_READ_IDX_RVA: usize = 0x09C3_BE4C;
const RING_COUNT_RVA: usize = 0x09C3_BE50;
const LPT_HEAVY_US: u32 = 1_200;
/// Mid-wave dynamic pop hoist threshold (microseconds).
const DYN_HEAVY_US: u32 = 3_000;
/// Outlier clamp (50 ms) for live EMA updates.
const LPT_EMA_CLAMP_US: u32 = 50_000;
const EMA_SLOTS: usize = 499;
static LPT_BASE: AtomicUsize = AtomicUsize::new(0);

thread_local! {
    static TLS_DYN_HOISTED: Cell<bool> = const { Cell::new(false) };
}
#[inline]
fn hoist_room(workers: u32, active: u32) -> usize {
    workers.saturating_sub(2).saturating_sub(active) as usize
}
#[inline]
fn ema_blend(old: u32, dt_us: u32) -> u32 {
    let clamped = dt_us.min(LPT_EMA_CLAMP_US);
    if old == 0 {
        clamped
    } else {
        ((old as u64 * 7 + clamped as u64) >> 3) as u32
    }
}

#[inline]
fn lpt_ema_slot(pid: u32, fn_rva: usize) -> usize {
    let h =
        ((pid as usize).wrapping_mul(0x9E37_79B9) ^ (fn_rva >> 4).wrapping_mul(0x85EB_CA6B)) >> 4;
    h % EMA_SLOTS
}

/// True for the two critical-path phases boosted to `ABOVE_NORMAL (+1)`:
/// Lighting (`0x15b4aa0`) and RT BVH (`pid=78`, `0x093cd10`).
#[inline]
fn is_critical_phase(pid: u32, fn_rva: usize) -> bool {
    (pid == 1 && fn_rva == LIGHTING_FN_RVA) || (pid == RT_BVH_PID && fn_rva == RT_BVH_FN_RVA)
}

/// The priority to restore after a boost to `target`, or `None` when no boost
/// is due: the old priority is unknown (`GetThreadPriority` failed) or already
/// at least `target` (never lowered).
#[inline]
fn boost_from(old: i32, target: i32) -> Option<i32> {
    (old != THREAD_PRIORITY_ERROR_RETURN && old < target).then_some(old)
}

#[inline]
fn boost_current_thread_priority() -> Option<i32> {
    #[cfg(windows)]
    // SAFETY: Win32 pseudo-handle for the calling thread.
    unsafe {
        let h = GetCurrentThread();
        let old = boost_from(GetThreadPriority(h), BOOST_PRIORITY)?;
        if SetThreadPriority(h, BOOST_PRIORITY) != 0 {
            Some(old)
        } else {
            static FAILED: AtomicBool = AtomicBool::new(false);
            if !FAILED.swap(true, Ordering::Relaxed) {
                tracing::warn!(
                    "subrender LPT: SetThreadPriority({BOOST_PRIORITY}) failed: {}; boost skipped",
                    std::io::Error::last_os_error()
                );
            }
            None
        }
    }
    #[cfg(not(windows))]
    {
        None
    }
}

#[inline]
fn restore_current_thread_priority(old: Option<i32>) {
    #[cfg(windows)]
    if let Some(old) = old {
        // SAFETY: Win32 pseudo-handle for the calling thread.
        let ok = unsafe { SetThreadPriority(GetCurrentThread(), old) } != 0;
        if !ok {
            static FAILED: AtomicBool = AtomicBool::new(false);
            if !FAILED.swap(true, Ordering::Relaxed) {
                tracing::warn!(
                    "subrender LPT: restoring thread priority {old} failed: {}",
                    std::io::Error::last_os_error()
                );
            }
        }
    }
    #[cfg(not(windows))]
    let _ = old;
}

const QUEUE_UNLOCK_RVA: usize = 0x04E9_B630;
const RING_CAP: usize = 128;
static WORKERS: AtomicU32 = AtomicU32::new(0);
static ACTIVE: AtomicU32 = AtomicU32::new(0);
static HOISTS: AtomicU64 = AtomicU64::new(0);

// One atomic snapshot per slot. The duration occupies the low 16 bits.
// A cold phase has no measured cost and cannot displace its peers.
static TIMES: [AtomicU64; EMA_SLOTS] = [const { AtomicU64::new(0) }; EMA_SLOTS];
#[derive(Clone, Copy)]
struct Phase {
    pid: u32,
    rva: usize,
}

impl Phase {
    fn slot(self) -> usize {
        lpt_ema_slot(self.pid, self.rva)
    }
    fn key(self) -> u64 {
        (u64::from(self.pid) << 48) | ((self.rva as u64) << 16)
    }
    fn weight(self, entry: u64) -> u32 {
        if entry & !0xffff == self.key() {
            u32::from(entry as u16)
        } else {
            0
        }
    }
    fn sample(self, micros: u32) {
        let cell = &TIMES[self.slot()];
        let _ = cell.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |entry| {
            Some(self.key() | u64::from(ema_blend(self.weight(entry), micros)))
        });
    }
}

// SAFETY: a live non-sentinel record in the title's locked ring, or the
// record belonging to this worker before its completion signal.
unsafe fn phase(task: usize, base: usize) -> Option<(Phase, bool)> {
    if task == 0 {
        return None;
    }
    unsafe {
        let phase = (task as *const usize).read();
        if phase == 0 {
            return None;
        }
        let pid = ((phase + 0x1c) as *const u32).read();
        let rva = ((phase + 8) as *const usize).read().checked_sub(base)?;
        if pid > u16::MAX as u32 || rva > u32::MAX as usize {
            return None;
        }
        // Two tasks can share a semaphore with only one permit. Don't move
        // either owner ahead of the other, even on a negative snapshot.
        let independent = (phase as *const usize).read() == 0;
        Some((Phase { pid, rva }, independent))
    }
}

fn select(
    count: usize,
    workers: u32,
    active: u32,
    mut inspect: impl FnMut(usize) -> Option<(u32, bool)>,
) -> usize {
    if !(2..=RING_CAP).contains(&count) || hoist_room(workers, active) == 0 {
        return 0;
    }
    let Some((head, _)) = inspect(0) else {
        return 0;
    };
    let threshold = if count <= workers as usize {
        LPT_HEAVY_US
    } else {
        DYN_HEAVY_US
    };
    let (mut best, mut cost) = (0, head);
    for j in 1..count {
        let Some((w, independent)) = inspect(j) else {
            break;
        };
        if independent && w >= threshold && w > cost {
            (best, cost) = (j, w);
        }
    }
    best
}

// SAFETY: ring is the 128-word array under the queue lock. Only the
// initialized prefix through best can be read. Leave all other slots alone.
unsafe fn promote(ring: *mut usize, first: usize, best: usize) {
    let at = |j| ring.wrapping_add((first + j) % RING_CAP);
    unsafe {
        let ptr = at(best).read();
        for j in (1..=best).rev() {
            at(j).write(at(j - 1).read());
        }
        at(0).write(ptr);
    }
}

fn sentinel_room_ready(count: usize, pending: usize) -> bool {
    count.saturating_add(pending) <= RING_CAP
}

// Each iteration goes through 0x1443c3b41 again. With native wakeups,
// reserving one slot at a time suffices. Return holding the original lock.
extern "system" fn room_for_sentinel(mutex: usize) {
    let base = LPT_BASE.load(Ordering::Acquire);
    // SAFETY: the two original title functions take this exact queue mutex.
    unsafe {
        let lock: extern "system" fn(usize) = std::mem::transmute(base + QUEUE_LOCK_RVA);
        let unlock: extern "system" fn(usize) = std::mem::transmute(base + QUEUE_UNLOCK_RVA);
        lock(mutex);
        if WORKERS.load(Ordering::Acquire) == 0 {
            return;
        }
        while !sentinel_room_ready(
            ((base + RING_COUNT_RVA) as *const u32).read_volatile() as usize,
            1,
        ) {
            unlock(mutex);
            std::thread::yield_now();
            lock(mutex);
        }
    }
}

extern "system" fn lpt_worker_lock_and_pick(mutex: usize) {
    let base = LPT_BASE.load(Ordering::Acquire);
    // SAFETY: this is the worker's original lock call at 0x1443c42ac.
    // The title increments read *after* this call and unlocks after pop.
    unsafe {
        let lock: extern "system" fn(usize) = std::mem::transmute(base + QUEUE_LOCK_RVA);
        lock(mutex);
        let workers = WORKERS.load(Ordering::Acquire);
        if workers == 0 {
            return;
        }
        let field = |rva: usize| ((base + rva) as *const u32).read_volatile() as usize;
        let (count, read, write) = (
            field(RING_COUNT_RVA),
            field(RING_READ_IDX_RVA),
            field(RING_WRITE_IDX_RVA),
        );
        if read >= RING_CAP || (read + count) % RING_CAP != write {
            return;
        }
        let first = (read + 1) % RING_CAP;
        let ring = (base + RING_BUF_RVA) as *mut usize;
        let best = select(count, workers, ACTIVE.load(Ordering::Acquire), |j| {
            let task = ring.add((first + j) % RING_CAP).read();
            let (phase, independent) = phase(task, base)?;
            Some((
                phase.weight(TIMES[phase.slot()].load(Ordering::Relaxed)),
                independent,
            ))
        });
        if best > 0 {
            promote(ring, first, best);
            ACTIVE.fetch_add(1, Ordering::AcqRel);
            TLS_DYN_HOISTED.with(|h| h.set(true));
        }
    }
}

extern "system" fn lpt_exec_task(task: usize, gctx: usize, async_ctx: usize) {
    let base = LPT_BASE.load(Ordering::Acquire);
    // SAFETY: original three arguments, before SetEvent(record+0x18).
    let exec: extern "system" fn(usize, usize, usize) =
        unsafe { std::mem::transmute(base + EXEC_TASK_RVA) };
    if WORKERS.load(Ordering::Acquire) == 0 {
        exec(task, gctx, async_ctx);
        return;
    }
    // SAFETY: worker owns the record up to its completion signal.
    let key = unsafe { phase(task, base) }.map(|(key, _)| key);
    let old = if key.is_some_and(|p| is_critical_phase(p.pid, p.rva)) {
        boost_current_thread_priority()
    } else {
        None
    };
    let start = std::time::Instant::now();
    exec(task, gctx, async_ctx);
    let elapsed = start
        .elapsed()
        .as_micros()
        .min(u128::from(LPT_EMA_CLAMP_US)) as u32;
    restore_current_thread_priority(old);
    if let Some(key) = key {
        key.sample(elapsed);
    }
    if TLS_DYN_HOISTED.with(|h| h.replace(false)) {
        ACTIVE.fetch_sub(1, Ordering::AcqRel);
        if HOISTS.fetch_add(1, Ordering::Relaxed) == 0 {
            tracing::info!("subrender LPT: first promoted phase completed");
        }
    }
}

pub(super) fn install(hash: &str, s: &Subrender, base: usize, threads: usize) {
    if !is_retail_1_0_2_1(hash, s.run_phases) || !(5..=8).contains(&threads) {
        return;
    }
    let sites = [
        (SITE_LOCK, room_for_sentinel as *const () as usize),
        (
            SITE_POP_LOCK,
            lpt_worker_lock_and_pick as *const () as usize,
        ),
        (SITE_EXEC, lpt_exec_task as *const () as usize),
    ];
    LPT_BASE.store(base, Ordering::Release);
    // SAFETY: same retail image as the recording thread setup. All workers
    // are still stopped. A partial installation stays in pass-through mode.
    let result =
        unsafe { verify_call_sites(base, &[SITE_WAKE]).and_then(|()| install_sites(base, &sites)) };
    match result {
        Ok(()) => {
            WORKERS.store(threads as u32, Ordering::Release);
            tracing::info!("subrender LPT: native wakes, {threads} workers, priority cap +1");
        }
        Err(e) => tracing::warn!("subrender LPT disabled: {e}"),
    }
}

#[cfg(test)]
mod lpt_tests {
    use super::*;

    #[repr(C, align(64))]
    struct FakeRagePhase {
        dep_sem: usize,
        fn_ptr: usize,
        this_ptr: usize,
        arg_u32: u32,
        phase_id: u32,
        _pad: [u64; 4],
    }

    #[test]
    fn byte_signature_verification_fails_closed_on_mismatches_and_non_retail_builds() {
        assert!(is_retail_1_0_2_1(
            RETAIL_1_0_2_1_BLAKE3,
            RETAIL_RUN_PHASES_RVA
        ));
        assert!(is_retail_1_0_2_1(
            &RETAIL_1_0_2_1_BLAKE3.to_ascii_uppercase(),
            RETAIL_RUN_PHASES_RVA
        ));
        assert!(!is_retail_1_0_2_1(
            "0000000000000000000000000000000000000000000000000000000000000000",
            RETAIL_RUN_PHASES_RVA
        ));
        assert!(!is_retail_1_0_2_1(
            RETAIL_1_0_2_1_BLAKE3,
            RETAIL_RUN_PHASES_RVA + 0x10
        ));

        let mut image = [0x90u8; 0x80];
        let site_a = CallSitePatch {
            name: "site_a",
            rva: 0x10,
            expected: [0xE8, 0x11, 0x22, 0x33, 0x44],
        };
        let site_b = CallSitePatch {
            name: "site_b",
            rva: 0x30,
            expected: [0xE8, 0xAA, 0xBB, 0xCC, 0xDD],
        };
        image[0x10..0x15].copy_from_slice(&site_a.expected);
        image[0x30..0x35].copy_from_slice(&site_b.expected);
        let base = image.as_ptr() as usize;

        // SAFETY: `image` covers 0..0x80.
        unsafe {
            assert!(verify_call_sites(base, &[site_a, site_b]).is_ok());
        }
        image[0x34] ^= 0x01;
        let base = image.as_ptr() as usize;
        let err = unsafe { verify_call_sites(base, &[site_a, site_b]) }.unwrap_err();
        assert!(
            err.contains("site_b") && err.contains("0x30"),
            "unexpected error: {err}"
        );
    }

    #[test]
    fn retail_lpt_call_site_displacements_resolve_to_ghidra_targets() {
        let target_of = |site: CallSitePatch| -> usize {
            assert_eq!(
                site.expected[0], 0xE8,
                "{} must be E8 call rel32",
                site.name
            );
            let rel = i32::from_le_bytes(site.expected[1..5].try_into().unwrap());
            (site.rva + 5).wrapping_add_signed(rel as isize)
        };
        assert_eq!(target_of(SITE_WAKE), SET_EVENT_WRAPPER_RVA);
        assert_eq!(target_of(SITE_LOCK), QUEUE_LOCK_RVA);
        assert_eq!(target_of(SITE_POP_LOCK), QUEUE_LOCK_RVA);
        assert_eq!(target_of(SITE_EXEC), EXEC_TASK_RVA);
    }
    #[test]
    fn critical_path_boost_stays_below_audio_and_restores_exact_priority() {
        assert_eq!(BOOST_PRIORITY, THREAD_PRIORITY_ABOVE_NORMAL);
        assert_eq!(boost_from(0, BOOST_PRIORITY), Some(0));
        assert_eq!(boost_from(-1, BOOST_PRIORITY), Some(-1));
        assert_eq!(boost_from(BOOST_PRIORITY, BOOST_PRIORITY), None);
        assert_eq!(boost_from(THREAD_PRIORITY_HIGHEST, BOOST_PRIORITY), None);
        assert_eq!(
            boost_from(THREAD_PRIORITY_ERROR_RETURN, BOOST_PRIORITY),
            None
        );

        #[cfg(windows)]
        {
            // SAFETY: Win32 pseudo-handle of calling thread.
            let before = unsafe { GetThreadPriority(GetCurrentThread()) };
            let old = boost_current_thread_priority();
            restore_current_thread_priority(old);
            // SAFETY: as above.
            assert_eq!(unsafe { GetThreadPriority(GetCurrentThread()) }, before);
        }
    }

    #[test]
    fn costs_belong_to_the_exact_registration() {
        let light = Phase {
            pid: 1,
            rva: LIGHTING_FN_RVA,
        };
        let other = (2..u16::MAX as u32)
            .map(|pid| Phase { pid, ..light })
            .find(|p| p.slot() == light.slot())
            .unwrap();
        let saved = light.key() | 12345;
        assert_eq!(light.weight(saved), 12345);
        assert_eq!(other.weight(saved), 0);
        assert!(is_critical_phase(1, LIGHTING_FN_RVA));
        assert!(!is_critical_phase(other.pid, LIGHTING_FN_RVA));
        assert!(is_critical_phase(0x4e, RT_BVH_FN_RVA));
        assert!(!is_critical_phase(0x25, RT_BVH_FN_RVA));
        assert_eq!(ema_blend(0, 120000), 50000);
        assert_eq!(ema_blend(8000, 4000), 7500);
    }

    #[test]
    fn never_reorder_two_owners_of_one_semaphore() {
        let sem = std::sync::atomic::AtomicI32::new(-1);
        let phase_data = FakeRagePhase {
            dep_sem: std::ptr::from_ref(&sem) as usize,
            fn_ptr: RT_BVH_FN_RVA,
            this_ptr: 0,
            arg_u32: 0,
            phase_id: RT_BVH_PID,
            _pad: [0; 4],
        };
        let record = std::ptr::from_ref(&phase_data) as usize;
        let addr = std::ptr::from_ref(&record) as usize;
        for value in [-1, 0, 1] {
            sem.store(value, Ordering::Relaxed);
            // SAFETY: both records refer to live local phase data.
            let (key, independent) = unsafe { phase(addr, 0) }.unwrap();
            assert_eq!(key.pid, RT_BVH_PID);
            assert!(!independent);
            assert_eq!(select(2, 5, 0, |j| Some((5000 * j as u32, independent))), 0);
        }
    }

    #[test]
    fn bounded_rotations_stop_at_sentinels_and_preserve_every_other_slot() {
        for workers in 5..=8 {
            for active in 0..=workers {
                for first in 0..RING_CAP {
                    let mut r = std::array::from_fn::<_, RING_CAP, _>(|i| i + 1);
                    r[(first + 4) % RING_CAP] = 0;
                    let best = select(6, workers, active, |j| match j {
                        0 => Some((100, true)),
                        1 => Some((20000, false)),
                        2 | 3 => Some((4000, true)),
                        4 => None,
                        _ => panic!("crossed sentinel"),
                    });
                    let allowed = active < workers - 2;
                    assert_eq!(best, if allowed { 2 } else { 0 });
                    let mut expected = r;
                    expected.rotate_left(first);
                    if allowed {
                        expected[..3].rotate_right(1);
                    }
                    expected.rotate_right(first);
                    // SAFETY: all slots initialized, exclusive access.
                    unsafe {
                        promote(r.as_mut_ptr(), first, best);
                    }
                    assert_eq!(r, expected);
                }
            }
        }
        assert_eq!(select(128, 8, 0, |_| None), 0);
        assert_eq!(select(129, 8, 0, |_| panic!()), 0);
    }

    #[test]
    fn full_ring_reserves_every_end_marker() {
        for workers in 5..=8 {
            for start in 0..=RING_CAP {
                let mut count = start;
                let mut popped = 0;
                for _ in 0..workers {
                    if !sentinel_room_ready(count, 1) {
                        count -= 1;
                        popped += 1;
                    }
                    assert!(sentinel_room_ready(count, 1));
                    count += 1;
                }
                assert_eq!(count + popped, start + workers);
                assert!(count <= RING_CAP);
            }
        }
    }
}
