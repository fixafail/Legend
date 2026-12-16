// Adapted from fixafail/Razor c5d0e1b + 4684b4b and skuza-oss/vodka v0.7.4–v0.7.5 (GPL-3.0-or-later).
//! A title function run again for threads the title was not built for.
//!
//! The title keeps a copy of its render state per recording thread ("slot")
//! and its state setters have two ways through them: on a recording thread
//! (a flag byte in the thread's TLS block is 1) a setter changes that
//! thread's slot, found by an index byte beside the flag; on any other
//! thread it changes every slot, with code written out for the slots the
//! build has. Slots added behind the title's back are reached by the first
//! way and not by the second.
//!
//! So each such function is detoured to a thunk. On a recording thread the
//! thunk is a jump to the function. Elsewhere it first calls the function
//! once for every added slot with the thread's TLS bytes saying "recording
//! thread, that slot", so the function does for the added slot what it is
//! about to do for the title's own, by its own code; then, with the bytes
//! as they were, it calls it as the title did, last, so that what the
//! function leaves in the calling thread's own state is what the title
//! leaves there. Functions the function calls meanwhile see the same bytes
//! and follow. A detoured function entered while another one's call is
//! under way on the thread (flag 0) is not run again by itself: the outer
//! one's added runs went through it, once per slot.
//!
//! Some setters store to the calling thread's slot only and mark every
//! slot dirty. Those are not run again: the thunk sets their dirty bits in
//! the added slots' words after the call.
//!
//! What must hold of a function for this to be the same as a longer loop in
//! it is the caller's to know: that it does nothing else that a repeat with
//! the same arguments would change.
//!
//! The thunk passes on rcx, rdx, r8, r9, r10, xmm0 to xmm3 and eight
//! stack arguments, afresh for each run, and returns the last run's rax and
//! xmm0.

use std::cell::Cell;
use std::sync::atomic::{AtomicU8, AtomicUsize, Ordering};

use iced_x86::{Decoder, DecoderOptions, FlowControl};
use windows_sys::Win32::System::Diagnostics::Debug::FlushInstructionCache;
use windows_sys::Win32::System::Memory::{
    MEM_COMMIT, MEM_RESERVE, PAGE_EXECUTE_READ, PAGE_READWRITE, VirtualAlloc, VirtualProtect,
};
use windows_sys::Win32::System::Threading::GetCurrentProcess;

use crate::detour::{DetourError, detour};

/// The most slots that can be added.
pub const MAX_ADDED: usize = 16;

/// Where the thread's TLS array holds the title's block (the index by 8),
/// and the offsets in the block of the flag and the index bytes.
static TLS_SLOT: AtomicUsize = AtomicUsize::new(0);
static FLAG_AT: AtomicUsize = AtomicUsize::new(0);
static INDEX_AT: AtomicUsize = AtomicUsize::new(0);
/// The index byte of each added slot's thread, and how many there are.
static ADDED: [AtomicU8; MAX_ADDED] = [const { AtomicU8::new(0) }; MAX_ADDED];
static ADDED_COUNT: AtomicUsize = AtomicUsize::new(0);
/// Calls that were run again (diagnostics).
static REPLAYED: AtomicUsize = AtomicUsize::new(0);

thread_local! {
    /// Detoured functions under way on this thread with the flag 0, and the
    /// index byte the thread had before its first added run.
    static DEPTH: Cell<u32> = const { Cell::new(0) };
    /// The number of added slots captured by the outermost `begin`.
    static ADDED_SNAPSHOT: Cell<usize> = const { Cell::new(0) };
    static INDEX_WAS: Cell<u8> = const { Cell::new(0) };
    /// The thread's two bytes are an added slot's now.
    static FAKED: Cell<bool> = const { Cell::new(false) };
}

/// Where the three rows of the slots' dirty words are (a word per slot).
static DIRTY_ROWS: [AtomicUsize; 3] = [const { AtomicUsize::new(0) }; 3];

/// A detoured function: what runs it as it was. The thunk reads this at +0.
#[repr(C)]
struct Entry {
    original: AtomicUsize,
    /// Not 0: the function is not run again; these bits are set in the
    /// added slots' dirty words after it instead (off a recording thread it
    /// stores to the first slot only and marks every slot).
    dirty: u32,
}

/// The calling thread's block of the title's static TLS.
fn block() -> usize {
    let array: usize;
    // SAFETY: reads the TEB's pointer to the calling thread's TLS array.
    unsafe { std::arch::asm!("mov {}, gs:[0x58]", out(reg) array, options(nostack, readonly, preserves_flags)) };
    // SAFETY: the array has a slot for every TLS index of the process.
    unsafe { ((array + TLS_SLOT.load(Ordering::Relaxed)) as *const usize).read() }
}

/// Called by the thunk with the flag 0, before the function's first run:
/// how many more runs follow it.
extern "C" fn begin() -> u32 {
    let depth = DEPTH.get();
    DEPTH.set(depth + 1);
    if depth > 0 {
        return 0;
    }
    snapshot_added_count() as u32
}

fn snapshot_added_count() -> usize {
    let count = ADDED_COUNT.load(Ordering::Acquire);
    ADDED_SNAPSHOT.with(|snapshot| snapshot.set(count));
    count
}

fn replay_slot(left: u32) -> Option<usize> {
    ADDED_SNAPSHOT.with(|snapshot| snapshot.get().checked_sub(left as usize))
}

/// Before each added run (`left` of them still to make, this one counted):
/// the thread's bytes say it records for that slot.
extern "C" fn pass(left: u32) {
    let Some(slot) = replay_slot(left) else {
        return;
    };
    let block = block();
    // SAFETY: the title's TLS block of this thread, which a thread running
    // title code has, at the offsets of the title's two bytes.
    unsafe {
        let index = (block + INDEX_AT.load(Ordering::Relaxed)) as *mut u8;
        if slot == 0 {
            INDEX_WAS.set(index.read());
            FAKED.set(true);
            REPLAYED.fetch_add(1, Ordering::Relaxed);
        }
        index.write(ADDED[slot].load(Ordering::Relaxed));
        ((block + FLAG_AT.load(Ordering::Relaxed)) as *mut u8).write(1);
    }
}

/// After the added runs, before the function runs as the title called it
/// (last, so what it leaves in the calling thread's own state is what the
/// title left there): the thread's two bytes as they were.
extern "C" fn restore() {
    if !FAKED.replace(false) {
        return;
    }
    let block = block();
    // SAFETY: as in `pass`.
    unsafe {
        ((block + INDEX_AT.load(Ordering::Relaxed)) as *mut u8).write(INDEX_WAS.get());
        ((block + FLAG_AT.load(Ordering::Relaxed)) as *mut u8).write(0);
    }
}

extern "C" fn end() {
    let depth = DEPTH.get() - 1;
    DEPTH.set(depth);
    if depth == 0 {
        ADDED_SNAPSHOT.with(|snapshot| snapshot.set(0));
    }
}

extern "C" fn end_dirty(entry: *const Entry) {
    // SAFETY: an entry of `replay_install`, never freed.
    let dirty = unsafe { (*entry).dirty };
    for added in &ADDED[..ADDED_COUNT.load(Ordering::Acquire)] {
        let slot = added.load(Ordering::Relaxed) as usize + 1;
        for row in &DIRTY_ROWS {
            // SAFETY: a dirty word of an added slot, in memory the caller
            // of `replay_dirty` keeps for good; its thread clears bits in
            // it meanwhile.
            unsafe { (*((row.load(Ordering::Relaxed) + slot * 4) as *const std::sync::atomic::AtomicU32)).fetch_or(dirty, Ordering::Relaxed) };
        }
    }
}

/// One run of the function at [rbx] with the arguments the thunk saved.
macro_rules! run {
    () => {
        "
        lea rsi, [rbp + 0x30]
        lea rdi, [rsp + 0x20]
        mov ecx, 8
        rep movsq
        mov rcx, [rsp + 0x80]
        mov rdx, [rsp + 0x88]
        mov r8, [rsp + 0x90]
        mov r9, [rsp + 0x98]
        mov r10, [rsp + 0xA0]
        movaps xmm0, [rsp + 0xB0]
        movaps xmm1, [rsp + 0xC0]
        movaps xmm2, [rsp + 0xD0]
        movaps xmm3, [rsp + 0xE0]
        call qword ptr [rbx]
        "
    };
}

// Recording threads (and threads whose static TLS array/block is null) jump
// directly to the original function in both thunks.
macro_rules! recording_jump {
    () => {
        "
        mov rax, gs:[0x58]
        test rax, rax
        jz 5f
        add rax, [rip + {tls_slot}]
        mov rax, [rax]
        test rax, rax
        jz 5f
        add rax, [rip + {flag_at}]
        cmp byte ptr [rax], 0
        jne 5f
        jmp 2f
    5:
        jmp qword ptr [r11]
    2:
        "
    };
}

// In: r11 = the function's `Entry`; everything else as the function's
// caller left it. rax and r11 carry nothing between functions in the
// title's calling convention.
std::arch::global_asm!(
    concat!(
        "
        .globl larp_replay_thunk
        .def larp_replay_thunk; .scl 2; .type 32; .endef
        .seh_proc larp_replay_thunk
    larp_replay_thunk:
        ",
        recording_jump!(),
        "
        push rbp
        .seh_pushreg rbp
        mov rbp, rsp
        .seh_setframe rbp, 0
        push rbx
        .seh_pushreg rbx
        push rsi
        .seh_pushreg rsi
        push rdi
        .seh_pushreg rdi
        push r12
        .seh_pushreg r12
        sub rsp, 0x100
        .seh_stackalloc 0x100
        .seh_endprologue
        mov [rsp + 0x80], rcx
        mov [rsp + 0x88], rdx
        mov [rsp + 0x90], r8
        mov [rsp + 0x98], r9
        mov [rsp + 0xA0], r10
        movaps [rsp + 0xB0], xmm0
        movaps [rsp + 0xC0], xmm1
        movaps [rsp + 0xD0], xmm2
        movaps [rsp + 0xE0], xmm3
        mov rbx, r11
        call {begin}
        mov r12d, eax
    3:
        test r12d, r12d
        jz 4f
        mov ecx, r12d
        call {pass}
        ",
        run!(),
        "
        dec r12d
        jmp 3b
    4:
        call {restore}
        ",
        run!(),
        "
        mov [rsp + 0xA8], rax
        movaps [rsp + 0xF0], xmm0
        call {end}
        mov rax, [rsp + 0xA8]
        movaps xmm0, [rsp + 0xF0]
        add rsp, 0x100
        pop r12
        pop rdi
        pop rsi
        pop rbx
        pop rbp
        ret
        .seh_endproc
        "
    ),
    tls_slot = sym TLS_SLOT,
    flag_at = sym FLAG_AT,
    begin = sym begin,
    pass = sym pass,
    restore = sym restore,
    end = sym end,
);

// A dirty setter runs just once, without changing DEPTH or the TLS bytes.
// Its nested setters can still replay. Keep the register arguments live and
// forward the eight stack arguments into the new Win64 call frame using
// volatile xmm4/5 with `movups` (zero alignment-fault risk on x86-64).
std::arch::global_asm!(
    concat!(
        "
        .globl larp_replay_dirty_thunk
        .def larp_replay_dirty_thunk; .scl 2; .type 32; .endef
        .seh_proc larp_replay_dirty_thunk
    larp_replay_dirty_thunk:
        ",
        recording_jump!(),
        "
        sub rsp, 0x68
        .seh_stackalloc 0x68
        .seh_endprologue
        mov [rsp + 0x60], r11
        movups xmm4, [rsp + 0x90]
        movups xmm5, [rsp + 0xA0]
        movups [rsp + 0x20], xmm4
        movups [rsp + 0x30], xmm5
        movups xmm4, [rsp + 0xB0]
        movups xmm5, [rsp + 0xC0]
        movups [rsp + 0x40], xmm4
        movups [rsp + 0x50], xmm5
        call qword ptr [r11]
        mov [rsp + 0x20], rax
        movups [rsp + 0x30], xmm0
        mov rcx, [rsp + 0x60]
        call {end_dirty}
        mov rax, [rsp + 0x20]
        movups xmm0, [rsp + 0x30]
        add rsp, 0x68
        ret
        .seh_endproc
        "
    ),
    tls_slot = sym TLS_SLOT,
    flag_at = sym FLAG_AT,
    end_dirty = sym end_dirty,
);

unsafe extern "C" {
    fn larp_replay_thunk();
    fn larp_replay_dirty_thunk();
}

/// The first whole instructions of the function at `target`, five bytes or
/// more, with the offsets of the 32-bit fields that are relative to the
/// instruction's end (RIP-relative operands, direct calls): what a detour
/// displaces. `None` if they hold a branch, or if code of the function up
/// to `end` branches into them.
///
/// # Safety
/// `[target, end)` is mapped code that starts at an instruction.
unsafe fn displaced(target: usize, end: usize) -> Option<(Vec<u8>, Vec<usize>)> {
    let code_len = end.checked_sub(target)?;
    if target == 0 || code_len < 5 {
        return None;
    }
    // SAFETY: by contract, `[target, end)` is mapped code.
    let code = unsafe { std::slice::from_raw_parts(target as *const u8, code_len) };
    displaced_in(code, target as u64)
}

fn displaced_in(code: &[u8], target: u64) -> Option<(Vec<u8>, Vec<usize>)> {
    if code.len() < 5 {
        return None;
    }
    let mut decoder = Decoder::with_ip(64, code, target, DecoderOptions::NONE);
    let mut len = 0;
    let mut relative = Vec::new();
    while len < 5 {
        if !decoder.can_decode() {
            return None;
        }
        let ins = decoder.decode();
        if ins.is_invalid() {
            return None;
        }
        let offsets = decoder.get_constant_offsets(&ins);
        match ins.flow_control() {
            FlowControl::Next => {
                if ins.is_ip_rel_memory_operand() {
                    if offsets.displacement_size() != 4 {
                        return None;
                    }
                    relative.push(len + offsets.displacement_offset());
                }
            }
            // `call rel32`: its field is aimed like a RIP-relative one.
            FlowControl::Call if ins.len() == 5 && code[len] == 0xE8 => relative.push(len + 1),
            _ => return None,
        }
        len += ins.len();
    }
    let displaced_end = target.checked_add(len as u64)?;
    while decoder.can_decode() {
        let ins = decoder.decode();
        if ins.is_invalid() {
            break;
        }
        if matches!(ins.flow_control(), FlowControl::ConditionalBranch | FlowControl::UnconditionalBranch) {
            let to = ins.near_branch_target();
            if to >= target && to < displaced_end {
                return None;
            }
        }
    }
    Some((code[..len].to_vec(), relative))
}

/// [`detour`] with the displaced instructions found by decoding the function
/// `[target, end)`: refused if its first five bytes hold a branch or are
/// branched into.
///
/// # Safety
/// As [`detour`]; `[target, end)` is a whole function of mapped code.
pub unsafe fn detour_found(target: usize, end: usize, hook: usize, original: &AtomicUsize) -> Result<(), DetourError> {
    // SAFETY: by contract.
    unsafe {
        match displaced(target, end) {
            Some((bytes, relative)) => detour(target, &bytes, &relative, hook, original),
            None => Err(DetourError::OtherCode(target)),
        }
    }
}

/// Says which TLS bytes the thunk and its helpers read: the title's TLS
/// index, and the offsets of the flag and the index bytes in its block.
pub fn replay_bytes(tls_index: u32, flag_at: usize, index_at: usize) {
    TLS_SLOT.store(tls_index as usize * 8, Ordering::Relaxed);
    FLAG_AT.store(flag_at, Ordering::Relaxed);
    INDEX_AT.store(index_at, Ordering::Relaxed);
}

/// The index bytes of the added slots' threads: from now on a detoured
/// function called off the recording threads runs once more for each.
pub fn replay_for(index_bytes: &[u8]) {
    let count = index_bytes.len().min(MAX_ADDED);
    for (slot, &byte) in ADDED.iter().zip(&index_bytes[..count]) {
        slot.store(byte, Ordering::Relaxed);
    }
    ADDED_COUNT.store(count, Ordering::Release);
}

/// Says where the three rows of the slots' dirty words are.
pub fn replay_dirty(rows: [usize; 3]) {
    for (to, row) in DIRTY_ROWS.iter().zip(rows) {
        to.store(row, Ordering::Relaxed);
    }
}

/// Calls run again since the process started.
pub fn replayed() -> usize {
    REPLAYED.load(Ordering::Relaxed)
}

/// Detours each function of `functions` (its start, its end, and the dirty
/// bits it sets in the added slots instead of running again, or 0) to the
/// replay thunk. Returns the ones that could not be detoured, with why.
/// [`replay_bytes`] is called first.
///
/// # Safety
/// Each range is a whole function of mapped title code; no title code runs
/// yet.
pub unsafe fn replay_install(functions: &[(usize, usize, u32)]) -> Vec<(usize, DetourError)> {
    // One stub per function: `mov r11, entry; mov rax, thunk; jmp rax`.
    const STUB: usize = 24;
    let entries: &'static [Entry] = Vec::leak(functions.iter().map(|&(.., dirty)| Entry { original: AtomicUsize::new(0), dirty }).collect());
    let bytes = (functions.len() * STUB).max(1);
    // SAFETY: a fresh allocation of ours.
    let stubs = unsafe { VirtualAlloc(std::ptr::null(), bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) } as usize;
    let mut failed = Vec::new();
    if stubs == 0 {
        return functions.iter().map(|&(target, ..)| (target, DetourError::NoRoom(target))).collect();
    }
    for (i, entry) in entries.iter().enumerate() {
        let mut code = [0xCCu8; STUB];
        code[..2].copy_from_slice(&[0x49, 0xBB]);
        code[2..10].copy_from_slice(&(entry as *const Entry as u64).to_le_bytes());
        code[10..12].copy_from_slice(&[0x48, 0xB8]);
        let thunk = entry.thunk();
        code[12..20].copy_from_slice(&(thunk as *const () as u64).to_le_bytes());
        code[20..22].copy_from_slice(&[0xFF, 0xE0]);
        // SAFETY: inside the allocation above, still writable.
        unsafe { std::ptr::copy_nonoverlapping(code.as_ptr(), (stubs + i * STUB) as *mut u8, STUB) };
    }
    let mut old = 0u32;
    // SAFETY: the allocation above.
    unsafe {
        VirtualProtect(stubs as *const _, bytes, PAGE_EXECUTE_READ, &mut old);
        FlushInstructionCache(GetCurrentProcess(), stubs as *const _, bytes);
    }
    for (i, &(target, end, _)) in functions.iter().enumerate() {
        // SAFETY: a whole function of mapped code, by contract; the detour
        // displaces whole instructions with no branch among them and none
        // into them, found by decoding.
        let placed = unsafe {
            match displaced(target, end) {
                Some((bytes, relative)) => detour(target, &bytes, &relative, stubs + i * STUB, &entries[i].original),
                None => Err(DetourError::OtherCode(target)),
            }
        };
        if let Err(e) = placed {
            failed.push((target, e));
        }
    }
    failed
}

impl Entry {
    fn thunk(&self) -> unsafe extern "C" fn() {
        if self.dirty == 0 { larp_replay_thunk } else { larp_replay_dirty_thunk }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Serializes tests that mutate process-global `ADDED_COUNT`/`DIRTY_ROWS`/`TLS_SLOT`.
    static TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    struct ReplayResetGuard {
        prev_count: usize,
        prev_snapshot: usize,
        prev_bytes: [usize; 3],
        prev_dirty: [usize; 3],
        prev_added: [u8; MAX_ADDED],
        prev_replayed: usize,
    }

    impl ReplayResetGuard {
        fn new() -> Self {
            Self {
                prev_count: ADDED_COUNT.load(Ordering::Relaxed),
                prev_bytes: [&TLS_SLOT, &FLAG_AT, &INDEX_AT].map(|a| a.load(Ordering::Relaxed)),
                prev_dirty: DIRTY_ROWS.each_ref().map(|a| a.load(Ordering::Relaxed)),
                prev_added: ADDED.each_ref().map(|a| a.load(Ordering::Relaxed)),
                prev_replayed: replayed(),
                prev_snapshot: ADDED_SNAPSHOT.with(|s| s.get()),
            }
        }
    }

    impl Drop for ReplayResetGuard {
        fn drop(&mut self) {
            replay_for(&[]);
            replay_dirty(self.prev_dirty);
            let [slot, flag, index] = self.prev_bytes;
            replay_bytes((slot / 8) as u32, flag, index);
            for (to, value) in ADDED.iter().zip(self.prev_added) {
                to.store(value, Ordering::Relaxed);
            }
            REPLAYED.store(self.prev_replayed, Ordering::Relaxed);
            ADDED_SNAPSHOT.with(|s| s.set(self.prev_snapshot));
            ADDED_COUNT.store(self.prev_count, Ordering::Relaxed);
        }
    }

    #[test]
    fn replay_passes_use_the_count_captured_by_begin() {
        let _lock = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _guard = ReplayResetGuard::new();
        ADDED_COUNT.store(2, Ordering::Relaxed);
        ADDED_SNAPSHOT.with(|snapshot| snapshot.set(0));

        let captured = snapshot_added_count();
        ADDED_COUNT.store(4, Ordering::Relaxed);
        let slots = [
            replay_slot(2),
            replay_slot(1),
            replay_slot(0),
            replay_slot(3),
        ];

        assert_eq!(captured, 2);
        assert_eq!(slots, [Some(0), Some(1), Some(2), None]);
    }

    #[test]
    fn displaced_rejects_inverted_null_and_too_short_ranges() {
        // SAFETY: invalid/short ranges return `None` before creating any slice.
        unsafe {
            assert_eq!(displaced(0, 16), None);
            assert_eq!(displaced(0x1000, 0x0ff0), None);
            assert_eq!(displaced(0x1000, 0x1004), None);
        }
        assert_eq!(displaced_in(&[0x90; 4], 0x1000), None);
    }

    #[test]
    fn displaced_rejects_internal_branches_into_entry_and_interior_only() {
        let target = 0x1_4000_1000u64;
        // Prologue: `sub rsp, 0x28` (4 B) + `test rcx, rcx` (3 B) -> 7 displaced bytes.
        let prologue = [0x48, 0x83, 0xEC, 0x28, 0x48, 0x85, 0xC9];

        // Conditional branch back to `target` itself (`jne -9`).
        let mut cond_to_entry = prologue.to_vec();
        cond_to_entry.extend_from_slice(&[0x75, 0xF7, 0xC3]);
        assert_eq!(displaced_in(&cond_to_entry, target), None);

        // Unconditional loop back to `target` (`jmp -9`).
        let mut jmp_to_entry = prologue.to_vec();
        jmp_to_entry.extend_from_slice(&[0xEB, 0xF7, 0xC3]);
        assert_eq!(displaced_in(&jmp_to_entry, target), None);

        // Conditional branch into displaced interior `target + 4` (`jne -5`).
        let mut cond_to_interior = prologue.to_vec();
        cond_to_interior.extend_from_slice(&[0x75, 0xFB, 0xC3]);
        assert_eq!(displaced_in(&cond_to_interior, target), None);

        // Branch right after the displaced prefix (`target + 7`) is safe to detour.
        let mut branch_after_prefix = prologue.to_vec();
        branch_after_prefix.extend_from_slice(&[0x90, 0x75, 0xFD, 0xC3]);
        assert_eq!(displaced_in(&branch_after_prefix, target), Some((prologue.to_vec(), Vec::new())));
    }

    #[test]
    fn displaced_tracks_rip_relative_and_direct_call_offsets_and_guards_overflow() {
        let target = 0x1_4000_2000u64;

        // `mov rax, [rip + 0x10]; ret` -> 7 bytes, disp32 at offset 3.
        let rip_rel = [0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00, 0xC3];
        assert_eq!(displaced_in(&rip_rel, target), Some((rip_rel[..7].to_vec(), vec![3])));

        // `call rel32; ret` -> 5 bytes, rel32 at offset 1.
        let direct_call = [0xE8, 0x20, 0x00, 0x00, 0x00, 0xC3];
        assert_eq!(displaced_in(&direct_call, target), Some((direct_call[..5].to_vec(), vec![1])));

        // `target + len` overflowing u64 must be refused rather than wrapping.
        assert_eq!(displaced_in(&rip_rel, u64::MAX - 4), None);
    }

    thread_local! {
        static TEST_FLAG: Cell<u8> = const { Cell::new(0) };
        static TEST_INDEX: Cell<u8> = const { Cell::new(3) };
        static TEST_CALLS: std::cell::RefCell<Vec<(u8, u8, u32)>> = const { std::cell::RefCell::new(Vec::new()) };
    }

    #[unsafe(naked)]
    unsafe extern "C" fn invoke_thunk(
        _: *const Entry, _: unsafe extern "C" fn(), _: f64, _: u64,
        _: u64, _: u64, _: u64, _: u64, _: u64, _: u64, _: u64, _: u64,
    ) -> f64 {
        std::arch::naked_asm!("mov r11, rcx", "jmp rdx");
    }

    extern "C" fn test_setter(
        _: *const Entry, _: unsafe extern "C" fn(), value: f64, n: u64,
        a: u64, b: u64, c: u64, d: u64, e: u64, f: u64, g: u64, h: u64,
    ) -> f64 {
        TEST_CALLS.with_borrow_mut(|calls| calls.push((TEST_FLAG.get(), TEST_INDEX.get(), DEPTH.get())));
        if [n, a, b, c, d, e, f, g, h] == [4, 5, 6, 7, 8, 9, 10, 11, 12] { value } else { -1.0 }
    }

    #[test]
    fn dirty_and_full_thunks_forward_arguments_and_respect_recording_slots() {
        use std::sync::atomic::AtomicU32;
        let _lock = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _guard = ReplayResetGuard::new();
        let before = replayed();
        let base = block();
        replay_bytes(
            0,
            TEST_FLAG.with(|v| (v.as_ptr() as usize).wrapping_sub(base)),
            TEST_INDEX.with(|v| (v.as_ptr() as usize).wrapping_sub(base)),
        );
        let rows = [const { [const { AtomicU32::new(1) }; 9] }; 3];
        replay_dirty(std::array::from_fn(|i| rows[i].as_ptr() as usize));
        replay_for(&[5, 7]);
        let call = |dirty| {
            let entry = Entry { original: AtomicUsize::new(test_setter as *const () as usize), dirty };
            // SAFETY: `invoke_thunk` and `test_setter` share the exact Win64 signature,
            // and `entry`, TLS, and `rows` remain live until the thunk returns.
            let result = unsafe { invoke_thunk(&entry, entry.thunk(), 2.5, 4, 5, 6, 7, 8, 9, 10, 11, 12) };
            assert_eq!(result, 2.5);
            TEST_CALLS.take()
        };
        TEST_FLAG.set(1);
        assert_eq!(call(4), [(1, 3, 0)]);
        TEST_FLAG.set(0);
        assert_eq!(call(2), [(0, 3, 0)]);
        for row in &rows {
            assert_eq!(row.each_ref().map(|v| v.load(Ordering::Relaxed)), [1, 1, 1, 1, 1, 1, 3, 1, 3]);
        }
        assert_eq!(call(0), [(1, 5, 1), (1, 7, 1), (0, 3, 1)]);
        assert_eq!(DEPTH.get(), 0);
        assert_eq!(ADDED_SNAPSHOT.get(), 0);
        assert_eq!(replayed().wrapping_sub(before), 1);
    }
}
