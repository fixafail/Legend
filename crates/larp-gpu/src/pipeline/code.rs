// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! The host code of translated shaders, in memory the system may take.
//!
//! Every listed pipeline is named by its stages' code at the start, so the
//! code of all 19,700 programs is read then: 704 MB. Afterwards only a
//! pipeline's making reads its own stages' again, and a flight makes few.
//! The shader cache has all of it on disk.
//!
//! So from [`rest`] on (the start's pipelines are made) code nobody reads is
//! offered to the system (`OfferVirtualMemory`): it leaves the working set,
//! is never written to the page file, and stays as it is while the PC has
//! memory to spare. [`Code::hold`] takes it back. If the system took it
//! meanwhile, the bytes come from the shader cache again (or the translator,
//! which makes the same ones from the same container) and are checked.
//!
//! Each code has an allocation of its own: taking a part of a large one back
//! costs the system a walk of all of it (3 ms in 512 MB, 9 us in 64 KB).

use std::ffi::c_void;
use std::ops::Deref;
use std::ptr::NonNull;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering::Relaxed};

use windows_sys::Win32::Foundation::{ERROR_BUSY, ERROR_SUCCESS};
use windows_sys::Win32::System::Memory::{
    MEM_COMMIT, MEM_RELEASE, MEM_RESERVE, OfferVirtualMemory, PAGE_READWRITE, ReclaimVirtualMemory, VmOfferPriorityLow,
    VirtualAlloc, VirtualFree,
};

const PAGE: usize = 4096;

/// Code nobody holds is offered ([`rest`]).
static RESTING: AtomicBool = AtomicBool::new(false);
/// Bytes offered now, and how often the system had taken one's memory.
static OFFERED: AtomicU64 = AtomicU64::new(0);
static READ_AGAIN: AtomicU64 = AtomicU64::new(0);

/// MB offered now, and codes read again since the start.
pub(crate) fn offered() -> (u64, u64) {
    (OFFERED.load(Relaxed) >> 20, READ_AGAIN.load(Relaxed))
}

/// From now on code nobody holds is offered.
pub(super) fn rest() {
    RESTING.store(true, Relaxed);
}

pub(crate) enum Code {
    /// Ours for the run: what nothing on disk gives again (a replacement's),
    /// and what is smaller than a page.
    Own(Vec<u8>),
    Lent(Lent),
}

pub(crate) struct Lent {
    at: NonNull<u8>,
    len: usize,
    full: blake3::Hash,
    state: Mutex<State>,
}

#[derive(Default)]
struct State {
    holders: u32,
    offered: bool,
    /// The system took the memory and the bytes are not back in it.
    lost: bool,
}

// SAFETY: the bytes are written only under `state`'s lock with no holder, and
// read only by holders.
unsafe impl Send for Lent {}
// SAFETY: as above.
unsafe impl Sync for Lent {}

impl Code {
    /// Keeps `bytes`; `again`: whether [`Code::hold`]'s caller can make them again.
    pub(super) fn new(bytes: Vec<u8>, again: bool) -> Code {
        if !again || bytes.len() < PAGE || crate::host::on_wine() {
            return Code::Own(bytes);
        }
        match Lent::new(&bytes) {
            Some(lent) => Code::Lent(lent),
            None => Code::Own(bytes),
        }
    }

    /// The bytes, there until the answer is dropped. `again` makes them if
    /// the system took their memory.
    pub(crate) fn hold(&self, again: impl FnOnce() -> Result<Vec<u8>, String>) -> Result<Held<'_>, String> {
        match self {
            Code::Own(bytes) => Ok(Held::Own(bytes)),
            Code::Lent(lent) => lent.hold(reclaim, again),
        }
    }

    /// Offers the bytes now, if nobody holds them.
    pub(super) fn offer(&self) {
        if let Code::Lent(lent) = self {
            lent.offer(&mut lent.state.lock().unwrap_or_else(|e| e.into_inner()));
        }
    }
}

/// Code in use.
pub(crate) enum Held<'a> {
    Own(&'a [u8]),
    Lent(&'a Lent),
    /// Made again and not the bytes first kept, or with no memory to put them in.
    Made(Vec<u8>),
}

impl Deref for Held<'_> {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        match self {
            Held::Own(bytes) => bytes,
            // SAFETY: `len` bytes of the allocation, written before the hold
            // was given out and not offered while there is a holder.
            Held::Lent(lent) => unsafe { std::slice::from_raw_parts(lent.at.as_ptr(), lent.len) },
            Held::Made(bytes) => bytes,
        }
    }
}

impl Drop for Held<'_> {
    fn drop(&mut self) {
        if let Held::Lent(lent) = self {
            lent.let_go(RESTING.load(Relaxed));
        }
    }
}

/// What the system says of memory taken back.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Back {
    Whole,
    Taken,
    /// Not given back: it must not be touched.
    Refused,
}

fn reclaim(at: *const c_void, size: usize) -> Back {
    // SAFETY: the whole of an allocation of ours that was offered.
    match unsafe { ReclaimVirtualMemory(at, size) } {
        ERROR_SUCCESS => Back::Whole,
        ERROR_BUSY => Back::Taken,
        _ => Back::Refused,
    }
}

impl Lent {
    fn new(bytes: &[u8]) -> Option<Lent> {
        // SAFETY: a new allocation, freed by `drop`.
        let at = unsafe {
            VirtualAlloc(std::ptr::null(), bytes.len().next_multiple_of(PAGE), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
        };
        let at = NonNull::new(at.cast::<u8>())?;
        // SAFETY: `at` has room for `bytes`.
        unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), at.as_ptr(), bytes.len()) };
        Some(Lent { at, len: bytes.len(), full: blake3::hash(bytes), state: Mutex::default() })
    }

    fn size(&self) -> usize {
        self.len.next_multiple_of(PAGE)
    }

    fn hold(
        &self,
        reclaim: impl FnOnce(*const c_void, usize) -> Back,
        again: impl FnOnce() -> Result<Vec<u8>, String>,
    ) -> Result<Held<'_>, String> {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if state.offered {
            match reclaim(self.at.as_ptr().cast(), self.size()) {
                Back::Whole => {}
                Back::Taken => state.lost = true,
                Back::Refused => return again().map(Held::Made),
            }
            state.offered = false;
            OFFERED.fetch_sub(self.size() as u64, Relaxed);
        }
        if state.lost {
            READ_AGAIN.fetch_add(1, Relaxed);
            let bytes = again()?;
            if bytes.len() != self.len || blake3::hash(&bytes) != self.full {
                tracing::error!(
                    was = self.len,
                    now = bytes.len(),
                    "shader code: made again, it is not the code first made; the new one is used"
                );
                return Ok(Held::Made(bytes));
            }
            // SAFETY: the allocation is ours again and nobody holds it: a
            // holder would have kept it from being offered.
            unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), self.at.as_ptr(), self.len) };
            state.lost = false;
        }
        state.holders += 1;
        Ok(Held::Lent(self))
    }

    fn let_go(&self, resting: bool) {
        let mut state = self.state.lock().unwrap_or_else(|e| e.into_inner());
        state.holders -= 1;
        if resting {
            self.offer(&mut state);
        }
    }

    fn offer(&self, state: &mut State) {
        if state.holders != 0 || state.offered {
            return;
        }
        // SAFETY: the whole of an allocation of ours that nobody reads.
        if unsafe { OfferVirtualMemory(self.at.as_ptr().cast(), self.size(), VmOfferPriorityLow) } == ERROR_SUCCESS {
            state.offered = true;
            OFFERED.fetch_add(self.size() as u64, Relaxed);
        }
    }
}

impl Drop for Lent {
    fn drop(&mut self) {
        if self.state.get_mut().unwrap_or_else(|e| e.into_inner()).offered {
            OFFERED.fetch_sub(self.size() as u64, Relaxed);
        }
        // SAFETY: the allocation `new` made; offered memory may be freed.
        unsafe { VirtualFree(self.at.as_ptr().cast(), 0, MEM_RELEASE) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn bytes(seed: u32, len: usize) -> Vec<u8> {
        (0..len as u32).map(|i| (i.wrapping_mul(2_654_435_761).wrapping_add(seed) >> 13) as u8).collect()
    }

    fn never() -> Result<Vec<u8>, String> {
        panic!("the bytes were there")
    }

    #[test]
    fn offered_code_comes_back_as_it_was() {
        for len in [PAGE, PAGE + 1, 36_871, 700_001] {
            let want = bytes(len as u32, len);
            let Code::Lent(lent) = Code::new(want.clone(), true) else { panic!("not lent") };
            for _ in 0..3 {
                let held = lent.hold(reclaim, never).unwrap();
                assert_eq!(&held[..], &want[..]);
                std::mem::forget(held);
                lent.let_go(true);
                assert!(lent.state.lock().unwrap().offered);
            }
        }
    }

    #[test]
    fn code_the_system_took_is_made_again_and_once() {
        let want = bytes(7, 20_000);
        let lent = Lent::new(&want).unwrap();
        lent.offer(&mut lent.state.lock().unwrap());
        // Given back with other bytes in it, as the system may.
        let taken = |at: *const c_void, size: usize| {
            assert!(reclaim(at, size) != Back::Refused);
            // SAFETY: `lent`'s memory, just taken back.
            unsafe { std::ptr::write_bytes(at.cast_mut().cast::<u8>(), 0xCC, size) };
            Back::Taken
        };
        // (Nothing to make it from: refused, and asked for again later.)
        assert!(lent.hold(taken, || Err("no cache".into())).is_err());
        assert_eq!(lent.state.lock().unwrap().holders, 0);
        let held = lent.hold(|_, _| panic!("not offered"), || Ok(want.clone())).unwrap();
        assert_eq!(&held[..], &want[..]);
        drop(held);
        assert_eq!(&lent.hold(reclaim, never).unwrap()[..], &want[..]);
    }

    #[test]
    fn other_bytes_are_used_but_not_kept() {
        let (want, other) = (bytes(1, 9000), bytes(2, 9000));
        let lent = Lent::new(&want).unwrap();
        lent.state.lock().unwrap().lost = true;
        assert_eq!(&lent.hold(reclaim, || Ok(other.clone())).unwrap()[..], &other[..]);
        assert_eq!(&lent.hold(reclaim, || Ok(want.clone())).unwrap()[..], &want[..]);
        // Memory the system does not give back is not touched.
        lent.offer(&mut lent.state.lock().unwrap());
        assert_eq!(&lent.hold(|_, _| Back::Refused, || Ok(want.clone())).unwrap()[..], &want[..]);
        assert!(lent.state.lock().unwrap().offered);
        assert_eq!(&lent.hold(reclaim, never).unwrap()[..], &want[..]);
    }

    #[test]
    fn held_code_is_not_offered() {
        let want = bytes(3, 50_000);
        let code = Code::new(want.clone(), true);
        let Code::Lent(lent) = &code else { panic!("not lent") };
        let (first, second) = (code.hold(never).unwrap(), code.hold(never).unwrap());
        code.offer();
        assert!(!lent.state.lock().unwrap().offered);
        drop(first);
        code.offer();
        assert!(!lent.state.lock().unwrap().offered);
        assert_eq!(&second[..], &want[..]);
        drop(second);
        code.offer();
        assert!(lent.state.lock().unwrap().offered);
    }

    #[test]
    fn threads_that_hold_and_let_go_read_the_code() {
        let want = bytes(4, 30_000);
        let lent = Lent::new(&want).unwrap();
        std::thread::scope(|s| {
            for t in 0..8u32 {
                let (lent, want) = (&lent, &want);
                s.spawn(move || {
                    for i in 0..400u32 {
                        let held = lent.hold(
                            |at, size| if (i + t).is_multiple_of(5) { reclaim(at, size); Back::Taken } else { reclaim(at, size) },
                            || Ok(want.clone()),
                        );
                        let held = held.unwrap();
                        assert!(held[..] == want[..]);
                        std::mem::forget(held);
                        lent.let_go(true);
                    }
                });
            }
        });
        assert_eq!(lent.state.lock().unwrap().holders, 0);
    }

    #[test]
    fn what_cannot_be_made_again_is_ours() {
        assert!(matches!(Code::new(bytes(5, 90_000), false), Code::Own(_)));
        assert!(matches!(Code::new(bytes(5, 100), true), Code::Own(_)));
    }
}
