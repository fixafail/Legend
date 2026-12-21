// Streaming and allocation work adapted from fixafail/Razor a64bf95 + a63a53d (GPL-3.0-or-later).
// Queue and upload bookkeeping adapted from fixafail/Razor 3ef9129 (GPL-3.0-or-later).
// Host safety changes adapted from fixafail/Razor 5bc2047 (GPL-3.0-or-later). See CREDITS.md.
//! Upload memory for bytes the CPU sends to buffers in the card's memory.
//! A user cuts a piece of `n` bytes, writes the bytes into it, and queues a
//! copy out of it; the submission that takes the copy marks the piece taken
//! by its number. Pieces are cut from arenas of [`ARENA`] bytes, and an arena
//! is cut from again once nothing waits in it and the highest submission
//! that took a piece of it has finished. A piece of more than
//! [`ARENA_PIECE_MOST`] bytes is an upload buffer of its own, which the
//! caller retires once its copy is on a queue.
//!
//! Each user keeps its own [`Staging`] behind its own lock (the buffer
//! objects' uploads, `crate::shadow`; the fed heap, `crate::heapfeed`): the
//! arenas are written only under it.
//!
//! The lock protects the arenas; the host's call that makes upload memory is
//! made with no lock held, since the submitting thread waits for the users'
//! locks. So [`Staging::cut`] never makes memory: where no arena has room
//! and none is free, or the piece is a buffer of its own, it says what is
//! wanted ([`Want`]). The user lets its lock go, has it made
//! ([`Want::make`]), takes the lock again and cuts the piece from what was
//! made ([`Staging::cut_with`]). An arena made by a thread that another
//! thread's arena overtook meanwhile is a spare. Idle spares go back
//! after the load ([`Staging::trim`]).
//!
//! What the users keep for it: a piece's bytes are read and its copy queued
//! in one section of the user's lock, the cut included, so that a later
//! copy holds later bytes whichever threads make them.

use windows::Win32::Graphics::Direct3D12::ID3D12Resource;

use crate::host::host;

/// Bytes of an upload arena.
const ARENA: u64 = 16 << 20;
/// An upload of more than this gets a buffer of its own.
const ARENA_PIECE_MOST: u64 = 4 << 20;
const IDLE_MS: u64 = 5_000;
/// Maximum number of reusable idle arenas kept in reserve alongside `current`;
/// excess completed arenas are released promptly on `trim()` instead of waiting
/// `IDLE_MS`.
const MAX_IDLE_ARENAS: usize = 4;

/// Upload memory cut for one upload: the CPU writes the piece, and the
/// copy of the submission that takes it reads it.
pub(crate) struct Piece {
    pub(crate) buffer: ID3D12Resource,
    /// Where the piece begins in `buffer`.
    pub(crate) offset: u64,
    /// Where the CPU writes it (`buffer`'s mapping at `offset`).
    pub(crate) data: *mut u8,
    /// The arena it was cut from; none for a buffer of its own.
    pub(crate) arena: Option<usize>,
}

/// One arena of upload memory.
struct Arena {
    buffer: ID3D12Resource,
    data: *mut u8,
    /// Bytes cut since it was last (re)started.
    used: u64,
    usage: Usage,
}

#[derive(Default)]
struct Usage {
    /// Pieces cut and not yet taken by a submission.
    waiting: u32,
    /// The highest submission that took a piece of it: it is used again
    /// once that one has finished and nothing waits in it.
    sent_in: u64,
    idle_since: Option<u64>,
}

fn piece_bytes(len: u64) -> u64 {
    len.max(1).next_multiple_of(16)
}

impl Usage {
    /// Called once per abandoned reservation under the staging lock. An
    /// outstanding reservation pins the arena even when a newer one filled
    /// it. Only reclaim a contiguous tail of the current arena. No change
    /// to the highest fence of submitted pieces.
    fn abandon(&mut self, used: &mut u64, current: bool, offset: u64, len: u64) {
        if self.waiting == 0 {
            return;
        }
        self.waiting -= 1;
        if current && len <= ARENA_PIECE_MOST && offset.checked_add(piece_bytes(len)) == Some(*used) {
            *used = offset;
        }
    }


    fn reusable(&self, finished: u64) -> bool {
        self.waiting == 0 && self.sent_in <= finished
    }

    fn expired(&mut self, finished: u64, now: u64) -> bool {
        self.reusable(finished) && now.saturating_sub(*self.idle_since.get_or_insert(now)) >= IDLE_MS
    }
}

/// A user's arenas.
pub(crate) struct Staging {
    // Keep indices stable while queued pieces still refer to them.
    arenas: Vec<Option<Arena>>,
    pub(crate) r24: [u64; 6],
    /// The arena pieces are cut from now.
    current: Option<usize>,
    /// The name its arenas are given on the host.
    name: &'static str,
    /// Told of every upload buffer made: whether an arena, and its bytes.
    made: fn(bool, u64),
}

// SAFETY: the arenas' mappings are written only by the holder of the
// `Staging` (each user keeps it behind its own lock); D3D12 objects are
// free-threaded.
unsafe impl Send for Staging {}

impl Staging {
    /// No arenas yet. `name`: what its arenas are called on the host;
    /// `made`: told of each upload buffer made (whether an arena, bytes).
    pub(crate) const fn new(name: &'static str, made: fn(bool, u64)) -> Staging {
        Staging { arenas: Vec::new(), current: None, name, made, r24: [0; 6] }
    }

    /// Upload memory for `len` bytes: from an arena, or a buffer of its own
    /// over [`ARENA_PIECE_MOST`]. Makes nothing: where that takes upload
    /// memory not yet made, what is wanted, which the caller makes with its
    /// lock let go and cuts from with [`Staging::cut_with`].
    pub(crate) fn cut(&mut self, len: u64) -> Result<Piece, Want> {
        let (name, made) = (self.name, self.made);
        let want = |own| Want { len, own, name, made };
        if len > ARENA_PIECE_MOST {
            return Err(want(true));
        }
        let piece = piece_bytes(len);
        if !self.has_room(piece) {
            let finished = crate::host::finished();
            let free = self
                .arenas
                .iter()
                .position(|a| a.as_ref().is_some_and(|a| a.usage.reusable(finished)));
            let Some(i) = free else {
                return Err(want(false));
            };
            self.arenas[i].as_mut().unwrap().used = 0;
            self.r24[0] += 1;
            self.r24[1] += u64::from(self.current != Some(i));
            self.current = Some(i);
        }
        Ok(self.cut_current(piece))
    }

    /// Upload memory for `len` bytes from `made` (a [`Want`]'s, made with
    /// no lock held): a buffer of its own is the piece; an arena is added
    /// to the arenas, becomes the current one if that has no room for the
    /// piece, and the piece is cut from the current one. `Err(made)`, with
    /// nothing changed, where `made` cannot hold the piece (an arena for a
    /// piece over [`ARENA_PIECE_MOST`], a buffer of its own shorter than
    /// `len`): never for the `len` of the [`Want`] it was made for. The
    /// caller drops it with its lock let go.
    pub(crate) fn cut_with(&mut self, len: u64, made: Made) -> Result<Piece, Made> {
        if made.own {
            if made.len < len {
                return Err(made);
            }
            return Ok(Piece { buffer: made.buffer, offset: 0, data: made.data, arena: None });
        }
        if len > ARENA_PIECE_MOST {
            return Err(made);
        }
        self.r24[2] += 1;
        let arena = Some(Arena { buffer: made.buffer, data: made.data, used: 0, usage: Usage::default() });
        let i = self.arenas.iter().position(Option::is_none).unwrap_or(self.arenas.len());
        if i == self.arenas.len() {
            self.arenas.push(arena);
        } else {
            self.arenas[i] = arena;
        }
        let piece = piece_bytes(len);
        if !self.has_room(piece) {
            self.r24[0] += 1;
            self.r24[1] += u64::from(self.current != Some(i));
            self.current = Some(i);
        }
        self.r24[3] = self.r24[3].max(self.arenas.iter().flatten().count() as u64);
        Ok(self.cut_current(piece))
    }

    /// [`Staging::cut_with`] of `made` where there is some and it holds the
    /// piece, else [`Staging::cut`]. What of `made` is not used stays in it,
    /// for the caller to drop with its lock let go.
    pub(crate) fn cut_from(&mut self, len: u64, made: &mut Option<Made>) -> Result<Piece, Want> {
        match made.take().map(|m| self.cut_with(len, m)) {
            Some(Ok(piece)) => Ok(piece),
            Some(Err(m)) => {
                *made = Some(m);
                self.cut(len)
            }
            None => self.cut(len),
        }
    }

    fn has_room(&self, piece: u64) -> bool {
        self.current.is_some_and(|i| self.arenas[i].as_ref().unwrap().used + piece <= ARENA)
    }

    /// A piece of `piece` bytes (on 16) from the current arena, which has
    /// room for it.
    fn cut_current(&mut self, piece: u64) -> Piece {
        let i = self.current.expect("an arena with room is current");
        let a = self.arenas[i].as_mut().unwrap();
        let at = a.used;
        a.used += piece;
        a.usage.waiting += 1;
        a.usage.idle_since = None;
        // SAFETY: inside the arena's mapping (`ARENA` bytes).
        Piece { buffer: a.buffer.clone(), offset: at, data: unsafe { a.data.add(at as usize) }, arena: Some(i) }
    }

    /// A piece cut from arena `arena` (a [`Piece`]'s) is taken by
    /// submission `number`: the arena is used again once that one has
    /// finished. Nothing for a buffer of its own.
    pub(crate) fn taken(&mut self, arena: Option<usize>, number: u64) {
        if let Some(i) = arena {
            let usage = &mut self.arenas[i].as_mut().unwrap().usage;
            usage.waiting = usage.waiting.saturating_sub(1);
            usage.sent_in = usage.sent_in.max(number);
        }
    }

    /// Release a piece after its last CPU access, only if no copy of it
    /// was published. Dedicated resources are released by their owner.
    pub(crate) fn give_back(&mut self, arena: Option<usize>, offset: u64, len: u64) {
        if let Some(i) = arena {
            let a = self.arenas[i].as_mut().unwrap();
            let high = a.used;
            a.usage.abandon(&mut a.used, self.current == Some(i), offset, len);
            self.r24[4] += u64::from(high != a.used);
            self.r24[5] += high - a.used;
        }
    }

    /// Takes spare arenas beyond [`MAX_IDLE_ARENAS`] or unused for [`IDLE_MS`].
    /// Keep the current arena ready for the next cut. The caller drops the
    /// returned buffers outside its lock.
    pub(crate) fn trim(&mut self, finished: u64, now: u64) -> Vec<ID3D12Resource> {
        let mut idle = 0usize;
        let mut released = Vec::new();
        for (i, slot) in self.arenas.iter_mut().enumerate() {
            if Some(i) == self.current {
                continue;
            }
            let Some(arena) = slot.as_mut() else {
                continue;
            };
            if arena.usage.reusable(finished) {
                if arena.usage.expired(finished, now) || idle >= MAX_IDLE_ARENAS {
                    released.push(slot.take().unwrap().buffer);
                } else {
                    idle += 1;
                }
            }
        }
        while self.arenas.last().is_some_and(Option::is_none) {
            self.arenas.pop();
        }
        if self.arenas.is_empty() && self.arenas.capacity() > MAX_IDLE_ARENAS {
            self.arenas.shrink_to_fit();
        }
        released
    }
}

/// Upload memory a [`Staging::cut`] wants made: an arena, or a buffer of
/// its own of `len` bytes.
pub(crate) struct Want {
    len: u64,
    own: bool,
    name: &'static str,
    made: fn(bool, u64),
}

/// Allocates CPU-written, GPU-read staging memory.
///
/// Under Wine/Proton (`on_wine == true`) while local card memory stays within
/// the placeable budget (`within_budget() == true`, i.e. `cardmem::may_place`,
/// `<= 80%` of the active local VRAM budget), prefers a card-mapped buffer
/// (`D3D12_HEAP_TYPE_GPU_UPLOAD` / ReBAR, matching `host::scratch_buffer` and
/// `descriptor::host`) and falls back to a standard `UPLOAD` buffer when
/// unavailable or out of VRAM. In vkd3d-proton (`libs/vkd3d/memory.c`), once
/// any buffer is allocated on `GPU_UPLOAD_HEAP`, automatic `UPLOAD -> ReBAR`
/// promotion is disabled (`has_used_gpu_upload_heap = 1`) and subsequent
/// `UPLOAD` allocations lose `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`; requesting
/// `card_mapped_buffer` directly keeps write-only staging arenas in ReBAR VRAM
/// instead of stranding upload reads across PCIe, while the `cardmem::may_place`
/// guard keeps VRAM-constrained (e.g. 8 GiB) adapters on host `UPLOAD` memory
/// once local usage nears budget.
///
/// On native Windows (`on_wine == false`), keeps the existing `UPLOAD` path
/// unchanged until native Windows ReBAR / 8 GiB VRAM behavior is separately
/// verified.
fn allocate_staging<T>(
    on_wine: bool,
    within_budget: impl FnOnce() -> bool,
    try_card: impl FnOnce() -> Option<T>,
    try_upload: impl FnOnce() -> Option<T>,
) -> Option<T> {
    if on_wine && within_budget() {
        try_card().or_else(try_upload)
    } else {
        try_upload()
    }
}

impl Want {
    fn bytes(&self) -> u64 {
        if self.own { self.len.max(1) } else { ARENA }
    }

    /// A close must capture the bytes now, before the caller reuses them.
    /// If a whole arena fails under memory pressure, retry just this piece
    /// as a dedicated upload buffer, still outside any lock.
    /// Adapted from `skuza-oss/vodka` (GPL-3.0-or-later).
    pub(crate) fn make_for_close(self) -> Option<Made> {
        self.make_for_close_with(Self::make)
    }

    fn make_for_close_with<T>(self, mut make: impl FnMut(Self) -> Option<T>) -> Option<T> {
        if self.own {
            return make(self);
        }
        let dedicated = Self { own: true, ..self };
        make(self).or_else(|| make(dedicated))
    }

    /// Makes it on the host, with no lock of the user's held (the host's
    /// call may wait). `None` if the host made no upload buffer.
    pub(crate) fn make(self) -> Option<Made> {
        let host = host()?;
        let bytes = self.bytes();
        let reservation = std::cell::Cell::new(None);
        let (buffer, data) = allocate_staging(
            crate::host::on_wine(),
            || {
                let res = crate::cardmem::may_place(bytes);
                let ok = res.is_some();
                reservation.set(res);
                ok
            },
            || {
                let got = host.card_mapped_buffer(crate::hostmem::Pool::Upload, bytes);
                if got.is_some() {
                    if let Some(r) = reservation.take() {
                        r.commit();
                    }
                } else {
                    drop(reservation.take());
                }
                got
            },
            || host.upload_buffer(crate::hostmem::Pool::Upload, bytes),
        )?;
        if !self.own {
            let name = self.name;
            crate::host::name(&buffer, || name.into());
        }
        (self.made)(!self.own, bytes);
        Some(Made { buffer, data, own: self.own, len: bytes })
    }
}

/// Upload memory made for a [`Want`], for [`Staging::cut_with`].
pub(crate) struct Made {
    buffer: ID3D12Resource,
    data: *mut u8,
    own: bool,
    len: u64,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_a_current_unsent_tail_can_be_cut_again() {
        for len in [0, 1, 16, 17, ARENA_PIECE_MOST] {
            let mut u = Usage { waiting: 1, sent_in: 18, idle_since: None };
            let mut used = 32 + piece_bytes(len);
            u.abandon(&mut used, true, 32, len);
            assert_eq!(used, 32);
            assert!(!u.reusable(17));
            assert!(u.reusable(18));
        }
    }

    #[test]
    fn abandoning_an_earlier_piece_preserves_later_work_and_inactive_arenas() {
        let mut u = Usage { waiting: 2, ..Usage::default() };
        let mut used = 48;
        u.abandon(&mut used, true, 0, 17);
        assert_eq!((used, u.waiting), (48, 1));
        assert!(!u.reusable(u64::MAX));
        u.abandon(&mut used, false, 32, 1);
        assert_eq!((used, u.waiting), (48, 0));
        u.abandon(&mut used, true, 32, 1);
        assert_eq!(used, 48);
    }

    #[test]
    fn abandoned_tails_in_reverse_order_release_exactly_their_own_bytes() {
        let mut u = Usage { waiting: 2, ..Usage::default() };
        let mut used = 80;
        u.abandon(&mut used, true, 64, 1);
        assert_eq!((used, u.waiting), (64, 1));
        u.abandon(&mut used, true, 32, 31);
        assert_eq!((used, u.waiting), (32, 0));
    }

    #[test]
    #[ignore = "requires D3D12 upload buffers"]
    fn abandoned_piece_reuses_offset_and_keeps_a_submitted_prefix() {
        let mut staging = Staging::new("upload return", |_, _| {});
        let made = Want { len: 17, own: false, name: "upload return", made: |_, _| {} }.make().unwrap();
        let first = staging.cut_with(17, made).ok().unwrap();
        staging.taken(first.arena, 7);
        let last = staging.cut(19).ok().unwrap();
        staging.give_back(last.arena, last.offset, 19);
        let reused = staging.cut(30).ok().unwrap();
        assert_eq!((reused.arena, reused.offset), (last.arena, 32));
        assert_eq!(reused.data, last.data);
        staging.give_back(reused.arena, reused.offset, 30);
        assert_eq!(staging.arenas[0].as_ref().unwrap().usage.sent_in, 7);
    }

    #[test]
    fn make_for_close_falls_back_to_dedicated_piece_when_arena_fails() {
        const SMALL: u64 = 4099;
        const LARGE: u64 = ARENA_PIECE_MOST + 1;
        for (len, succeeds_on, expected) in [
            (0, Some(2), &[(false, ARENA), (true, 1)][..]),
            (SMALL, Some(1), &[(false, ARENA)][..]),
            (SMALL, Some(2), &[(false, ARENA), (true, SMALL)][..]),
            (SMALL, None, &[(false, ARENA), (true, SMALL)][..]),
            (LARGE, Some(1), &[(true, LARGE)][..]),
        ] {
            let want = Want {
                own: len > ARENA_PIECE_MOST,
                len,
                name: "test",
                made: |_, _| {},
            };
            let mut attempts = Vec::new();
            let made = want.make_for_close_with(|request| {
                attempts.push((request.own, request.bytes()));
                (Some(attempts.len()) == succeeds_on).then_some(request.bytes())
            });
            assert_eq!(attempts, expected);
            assert_eq!(made, succeeds_on.map(|i| expected[i - 1].1));
        }
    }

    #[test]
    fn a_spare_waits_for_every_piece_and_its_last_submission() {
        let mut usage = Usage { waiting: 1, sent_in: 12, idle_since: None };
        assert!(!usage.expired(12, 0));
        assert!(!usage.expired(12, IDLE_MS));
        usage.waiting = 0;
        usage.sent_in = 14;
        assert!(!usage.expired(13, 2 * IDLE_MS));
        let idle_since = 3 * IDLE_MS;
        assert!(!usage.expired(14, idle_since));
        assert!(!usage.expired(14, idle_since + IDLE_MS - 1));
        assert!(usage.expired(14, idle_since + IDLE_MS));
    }

    #[test]
    fn allocate_staging_gates_card_mapped_on_wine_budget_and_falls_back_to_upload() {
        let mut fallback_called = false;
        let got = allocate_staging(
            true,
            || true,
            || Some("card_mapped"),
            || {
                fallback_called = true;
                Some("upload")
            },
        );
        assert_eq!(got, Some("card_mapped"));
        assert!(!fallback_called, "fallback must not run when card-mapped allocation succeeds");

        let got = allocate_staging(true, || true, || None, || Some("upload"));
        assert_eq!(got, Some("upload"));

        let got: Option<&str> = allocate_staging(true, || true, || None, || None);
        assert_eq!(got, None);

        // Over local VRAM budget under Wine: must skip card-mapped and stay on host UPLOAD.
        let mut card_called = false;
        let got = allocate_staging(
            true,
            || false,
            || {
                card_called = true;
                Some("card_mapped")
            },
            || Some("upload"),
        );
        assert_eq!(got, Some("upload"));
        assert!(!card_called, "over-budget Wine path must not try card-mapped allocation");

        // Native Windows: must neither query the Wine budget gate nor try card-mapped.
        let mut budget_called = false;
        let mut card_called = false;
        let got = allocate_staging(
            false,
            || {
                budget_called = true;
                true
            },
            || {
                card_called = true;
                Some("card_mapped")
            },
            || Some("upload"),
        );
        assert_eq!(got, Some("upload"));
        assert!(!budget_called, "native Windows path must not query the Wine budget gate");
        assert!(!card_called, "native Windows path must not try card-mapped allocation");
    }

    #[test]
    #[ignore = "requires D3D12 upload buffers"]
    fn dedicated_fallback_keeps_the_entire_payload_in_this_cut() {
        let mut staging = Staging::new("test fallback", |_, _| {});
        for n in [1, 15, 16, 17, 4099, ARENA_PIECE_MOST] {
            let want = Want { len: n, own: false, name: "test fallback", made: |_, _| {} };
            let made = want.make_for_close_with(|req| if req.own { req.make() } else { None }).unwrap();
            let cut = staging.cut_with(n, made).ok().unwrap();
            assert!(cut.arena.is_none());
            assert_eq!(cut.offset, 0);
            // SAFETY: this test holds the live, mapped dedicated allocation of exactly n bytes.
            assert_eq!(unsafe { cut.buffer.GetDesc() }.Width, n);
        }
        assert!(staging.arenas.is_empty());
    }

    #[test]
    #[ignore = "requires D3D12 upload buffers"]
    fn trimming_a_spare_preserves_the_indices_of_queued_uploads() {
        let mut staging = Staging::new("test upload", |_, _| {});
        let make = || Want { len: ARENA_PIECE_MOST, own: false, name: "test upload", made: |_, _| {} }.make().unwrap();
        let first = staging.cut_with(ARENA_PIECE_MOST, make()).ok().unwrap();
        for _ in 1..ARENA / ARENA_PIECE_MOST {
            let piece = staging.cut(ARENA_PIECE_MOST).ok().unwrap();
            staging.taken(piece.arena, 7);
        }
        let active = staging.cut_with(ARENA_PIECE_MOST, make()).ok().unwrap();
        assert_eq!(first.arena, Some(0));
        assert_eq!(active.arena, Some(1));

        assert!(staging.trim(7, IDLE_MS).is_empty());
        staging.taken(first.arena, 8);
        assert!(staging.trim(7, IDLE_MS * 2).is_empty());
        assert!(staging.trim(8, IDLE_MS * 3).is_empty());
        let released = staging.trim(8, IDLE_MS * 4);
        assert_eq!(released.as_slice(), &[first.buffer]);
        assert!(staging.arenas[0].is_none());
        staging.taken(active.arena, 9);
        let _ = staging.cut_with(ARENA_PIECE_MOST, make()).ok().unwrap();
        assert_eq!(staging.arenas.len(), 2);
        assert_eq!(staging.arenas[1].as_ref().unwrap().usage.sent_in, 9);
    }

    #[test]
    #[ignore = "requires D3D12 upload buffers"]
    fn only_finished_spares_count_against_the_idle_limit() {
        let mut staging = Staging::new("upload limit", |_, _| {});
        let mut pieces = Vec::new();
        // One active arena and seven spares. Arena 0 has a future
        // fence, arena 1 a pending upload. Neither may be reclaimed.
        for _ in 0..8 {
            let buffer = Want { len: ARENA_PIECE_MOST, own: false, name: "upload limit", made: |_, _| {} }.make().unwrap();
            let piece = staging.cut_with(ARENA_PIECE_MOST, buffer).ok().unwrap();
            pieces.push(piece);
        }
        let current = staging.current.unwrap();
        for piece in pieces {
            staging.taken(piece.arena, 5);
        }
        staging.arenas[0].as_mut().unwrap().usage.sent_in = 6;
        staging.arenas[1].as_mut().unwrap().usage.waiting = 1;
        assert_eq!(staging.trim(5, 0).len(), 1);
        assert!(staging.arenas[0].is_some() && staging.arenas[1].is_some());
        assert_eq!(staging.trim(5, IDLE_MS).len(), MAX_IDLE_ARENAS);
        assert_eq!(staging.current, Some(current));
        assert!(staging.arenas[current].is_some());
        staging.taken(Some(1), 6);
        assert!(staging.trim(6, IDLE_MS).is_empty());
        assert_eq!(staging.trim(6, 2 * IDLE_MS).len(), 2);
    }
}
