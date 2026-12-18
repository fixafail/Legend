//! Direct constants, the host's side (`LARP_SHADER_DIRECT`, `larp_shader::emit::direct`): a
//! compute program's constant views that its code reads at fixed offsets
//! (`HostShader::direct_views`) are bound as root constant buffers, and the dispatch runs the
//! program's direct variant, where that is shown to read the bytes the ordinary translation
//! reads; everywhere else the ordinary translation runs, as without the switch.
//!
//! `LARP_SHADER_DIRECT=1` (or `read`): the direct variant. `=verify`: the variant that reads
//! both ways, keeps the old value and counts on the card the dwords it compared and those that
//! differ ([`ListCheck`]); `LARP_DIRECT_VERIFY_WRONG=1` binds each view 256 bytes late there, the
//! negative control that must count differences. Off by default.
//!
//! What a dispatch must show for each view (`crate::draw`'s `direct_dispatch`), from the very
//! list words its bind made for the ordinary translation:
//!
//! - **Where.** The word names bytes in the heap view (`CONSTANTS_IN_HEAP`: the fed heap's card
//!   buffer, from its first byte), or a slot this list made a raw view of constants at
//!   ([`Slot`], noted as the slot is made), or the null view (zeros, as the raw view reads).
//!   Any other word is not followed.
//! - **Alignment.** A root constant buffer begins on 256 bytes.
//! - **Bounds.** A raw view reads zeros past its end, a root constant buffer what follows: the
//!   furthest byte the code reads of the view, to the end of its row of 16 bytes, must lie
//!   inside the raw view.
//! - **Lifetime.** The heap view's buffer lives as long as the process; a slot's buffer is
//!   kept by the list until it has run, as the raw view needs it.
//! - **Caches.** Constant buffer reads go through another cache than raw views. Bytes the
//!   processor wrote are seen by both from the submission on; the layer's own copies on the
//!   card end in barriers or states that take constant reads (`crate::barriers`
//!   `card_copy_barriers_after`, `crate::host` `read_state_for_list`); bytes the title's
//!   shaders wrote are ordered by the title's barriers, and with the switch on each title
//!   barrier entry that lets compute shaders read or write after it lets them read constants
//!   too ([`constants_too`]).
//!
//! The ordinary pipeline's root signature holds the views' parameters too, so the variant
//! shares it (`crate::pipeline::host`), and a bind leaves the pipeline to be set after it
//! (`crate::draw`'s `direct`): the variant, where every view is shown, else the pipeline with
//! the views' parameters given zeros, which its program does not read. The variant is made in
//! the background at a dispatch's first ask and never waited for
//! (`crate::pipeline::make::ready_direct`): until it is made, the pipeline runs. Indirect
//! dispatches run the pipeline.
//!
//! A program that stores into the bytes of a constant view it reads in the same dispatch is
//! not refused: its HLSL declares the view a constant buffer, constant for the dispatch, and the
//! console reads it through the scalar cache, which the program's own vector stores do not
//! update.
//!
//! The six largest programs of the city are left out ([`left_out`]): their direct variants'
//! gain was not shown apart from them (Opus' twin series) and their translations are the
//! slowest to make.
//!
//! After oplite/Larp-Lite `draw/direct.rs` (GPL-3.0-or-later), constant views only.

use std::sync::OnceLock;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

use larp_shader::emit::CONSTANTS_IN_HEAP;
use windows::Win32::Graphics::Direct3D12::ID3D12Resource;

/// What the switch asks for.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Mode {
    Off,
    Read,
    Verify,
}

/// The switch, read once.
pub(crate) fn mode() -> Mode {
    static MODE: OnceLock<Mode> = OnceLock::new();
    *MODE.get_or_init(|| {
        let mode = match larp_core::switch::word("LARP_SHADER_DIRECT", &["0", "off", "1", "on", "read", "verify"]) {
            Some("1" | "on" | "read") => Mode::Read,
            Some("verify") => Mode::Verify,
            _ => Mode::Off,
        };
        if mode != Mode::Off {
            tracing::info!(
                ?mode,
                wrong = wrong_of(mode),
                "direct constants: compute programs' fixed constant reads through root constant buffers where shown"
            );
        }
        mode
    })
}

/// Whether the switch is on.
pub(crate) fn on() -> bool {
    mode() != Mode::Off
}

/// `LARP_DIRECT_VERIFY_WRONG=1` with `verify`: each view bound 256 bytes late.
pub(crate) fn wrong() -> bool {
    static WRONG: OnceLock<bool> = OnceLock::new();
    *WRONG.get_or_init(|| wrong_of(mode()))
}

fn wrong_of(mode: Mode) -> bool {
    mode == Mode::Verify && larp_core::switch::on("LARP_DIRECT_VERIFY_WRONG")
}

/// The programs left out (hash as logged): the six largest of the city's.
const LEFT_OUT: [&str; 6] = [
    "a53a7977fe762268",
    "2fe078146e7045ff",
    "5a51983c7d66607b",
    "2bf91065944bcff4",
    "0926a680fc26dcba",
    "ab5455fc6abb804f",
];

/// Whether the program `hash` is left out ([`LEFT_OUT`]).
pub(crate) fn left_out(hash: &str) -> bool {
    LEFT_OUT.iter().any(|h| h.eq_ignore_ascii_case(hash))
}

/// What a raw view of constants this list made at a slot shows: the host address of its first
/// byte (0: the null view, zeros) and its bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Slot {
    pub(crate) gpu: u64,
    pub(crate) len: u64,
}

/// Why a dispatch ran the ordinary translation.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(usize)]
pub(crate) enum Why {
    /// The direct variant's pipeline is not made (yet), or cannot be.
    NotMade,
    /// Its root signature is not the ordinary pipeline's.
    OtherRoot,
    /// No list of this bind holds the view's entry.
    NoWord,
    /// The word names the heap view and there is none.
    NoHeapView,
    /// The word names a slot that shows no raw view of constants this list made.
    OtherSlot,
    /// The bytes do not begin on 256 bytes.
    Unaligned,
    /// The code reads past the raw view's end.
    PastEnd,
    /// The buffer of zeros (or the verify counter) could not be made.
    NoMemory,
    /// A pipeline's root signature had no room for the views' root parameters (counted when
    /// the pipeline is made, not by dispatch).
    NoRoom,
}

const WHYS: usize = 9;
const WHY_NAMES: [&str; WHYS] = [
    "not made",
    "other root",
    "no word",
    "no heap view",
    "other slot",
    "not on 256 bytes",
    "read past the end",
    "no memory",
    "pipelines without room in the root signature",
];

/// Since the start: dispatches given direct constants; their views in the heap view, at slots,
/// reading zeros; dispatches refused, by [`Why`].
static GIVEN: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];
static REFUSED: [AtomicU64; WHYS] = [const { AtomicU64::new(0) }; WHYS];

/// Where a view's bytes are, by kind, for the counts.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Kind {
    InHeap = 1,
    Slot = 2,
    Zeros = 3,
}

/// A dispatch given direct constants, with the kind of each view.
pub(crate) fn given(kinds: impl Iterator<Item = Kind>) {
    GIVEN[0].fetch_add(1, Relaxed);
    for k in kinds {
        GIVEN[k as usize].fetch_add(1, Relaxed);
    }
}

/// A dispatch refused for `why`.
pub(crate) fn refused(why: Why) {
    REFUSED[why as usize].fetch_add(1, Relaxed);
}

/// The host address a direct view's root constant buffer is bound at, for list word `word` of
/// its entry and the furthest byte `end` the code reads of it: the heap view at `heap_view`
/// (its first byte's host address and its bytes), a slot as `slot` says, or the buffer of
/// zeros `zeros` (its host address and bytes) for the null view (`null`, the slot of no view,
/// or a slot made for the null constant view). The code reads a constant buffer by rows of 16
/// bytes: the bytes up to the end of the row of `end` must be shown.
pub(crate) fn place_of(
    word: u32,
    end: u32,
    heap_view: Option<(u64, u64)>,
    null: u32,
    slot: impl FnOnce(u32) -> Option<Slot>,
    zeros: Option<(u64, u64)>,
) -> Result<(u64, Kind), Why> {
    let end = u64::from(end).next_multiple_of(16);
    if word & CONSTANTS_IN_HEAP != 0 {
        let (gpu, len) = heap_view.ok_or(Why::NoHeapView)?;
        // (As the translation reads it: the word's low 28 bits, in units of 16 bytes.)
        let at = u64::from(word & 0x0fff_ffff) * 16;
        if at.checked_add(end).is_none_or(|e| e > len) {
            return Err(Why::PastEnd);
        }
        let gpu = gpu + at;
        return if gpu.is_multiple_of(256) { Ok((gpu, Kind::InHeap)) } else { Err(Why::Unaligned) };
    }
    let zeros = || {
        let (gpu, len) = zeros.ok_or(Why::NoMemory)?;
        if end > len { Err(Why::PastEnd) } else { Ok((gpu, Kind::Zeros)) }
    };
    // (As the translation reads it: the slot without the bits of a raw view's packed shift,
    // which constants are not read with.)
    let word = word & 0x0fff_ffff;
    if word == null {
        return zeros();
    }
    let s = slot(word).ok_or(Why::OtherSlot)?;
    if s.gpu == 0 {
        return zeros();
    }
    if end > s.len {
        return Err(Why::PastEnd);
    }
    if s.gpu.is_multiple_of(256) { Ok((s.gpu, Kind::Slot)) } else { Err(Why::Unaligned) }
}

/// The access after a title barrier entry with sync `sync` after it and access `access`: with
/// constant reads added where it lets compute shaders read or write after it (the module's
/// caches).
pub(crate) fn constants_too(sync: u32, access: u32) -> u32 {
    const SYNC_ALL: u32 = 0x1;
    const SYNC_COMPUTE_SHADING: u32 = 0x80;
    const SYNC_ALL_SHADING: u32 = 0x1000;
    const SYNC_NON_PIXEL_SHADING: u32 = 0x2000;
    const ACCESS_CONSTANT_BUFFER: u32 = 0x2;
    const ACCESS_UNORDERED_ACCESS: u32 = 0x10;
    const ACCESS_SHADER_RESOURCE: u32 = 0x80;
    const ACCESS_NO_ACCESS: u32 = 0x8000_0000;
    let compute = sync & (SYNC_ALL | SYNC_COMPUTE_SHADING | SYNC_ALL_SHADING | SYNC_NON_PIXEL_SHADING) != 0;
    if compute && access & ACCESS_NO_ACCESS == 0 && access & (ACCESS_SHADER_RESOURCE | ACCESS_UNORDERED_ACCESS) != 0 {
        access | ACCESS_CONSTANT_BUFFER
    } else {
        access
    }
}

/// Title barrier entries given constant reads too since the start ([`constants_too`]).
pub(crate) static WIDENED: AtomicU64 = AtomicU64::new(0);

/// Direct variants made since the start, and those that could not be made.
static MADE: [AtomicU64; 2] = [const { AtomicU64::new(0) }; 2];

/// A direct variant was made (`made`), or could not be.
pub(crate) fn made(made: bool) {
    MADE[usize::from(!made)].fetch_add(1, Relaxed);
}

/// The fed heap's card buffer (`crate::heapfeed::card_buffer`, made once and kept for the run,
/// the heap view a raw view of it from its first byte): its first byte's host address and the
/// title address that byte holds.
pub(crate) fn card_buffer_at() -> Option<(u64, u64)> {
    static AT: OnceLock<(u64, u64)> = OnceLock::new();
    if let Some(&at) = AT.get() {
        return Some(at);
    }
    let (buffer, from, _) = crate::heapfeed::card_buffer()?;
    // SAFETY: a live buffer.
    let gpu = unsafe { buffer.GetGPUVirtualAddress() };
    Some(*AT.get_or_init(|| (gpu, from)))
}

/// The bytes of a verify counter (`larp_shader::emit::direct::CHECK_DWORDS` dwords).
const CHECK_BYTES: u64 = larp_shader::emit::direct::CHECK_DWORDS as u64 * 4;

/// A host list's verify counter (`Mode::Verify`), kept with the list: in the card's memory, so
/// the dispatches' atomics stay on the card, and added to by that list's dispatches alone (one
/// writer: a list runs on one queue, and again only after its submission has run). It is zeroed
/// before the first verify dispatch of each recording, copied at the list's close into the
/// list's own read-back buffer, and that is read and emptied when the list opens again, its
/// submission run ([`opened`]).
pub(crate) struct ListCheck {
    counter: ID3D12Resource,
    gpu: u64,
    back: ID3D12Resource,
    back_data: *mut u32,
    /// The recording binds it: zeroed, and copied at the close.
    used: bool,
    /// The close copied it: read at the next open.
    copied: bool,
    /// A recording before used it (the counter's and the read-back buffer's last accesses).
    ever: bool,
}

// SAFETY: D3D12 objects are free-threaded; the mapping lives as long as the buffer, and the list
// holds its check under a lock.
unsafe impl Send for ListCheck {}

impl ListCheck {
    fn new() -> Option<ListCheck> {
        let host = crate::host::host()?;
        let counter = host.uav_buffer(crate::hostmem::Pool::Bind, CHECK_BYTES)?;
        crate::host::name(&counter, || "direct constants: a list's verify counter".into());
        let (back, data) = host.shared_buffer(crate::hostmem::Pool::Bind, CHECK_BYTES)?;
        crate::host::name(&back, || "direct constants: a list's verify counter, read back".into());
        // SAFETY: the fresh mapping of that many bytes.
        unsafe { std::ptr::write_bytes(data, 0, CHECK_BYTES as usize) };
        // SAFETY: a live buffer.
        let gpu = unsafe { counter.GetGPUVirtualAddress() };
        Some(ListCheck { counter, gpu, back, back_data: data.cast(), used: false, copied: false, ever: false })
    }
}

/// A buffer of zeros nothing writes, what a list's verify counter is zeroed from.
fn zero_source() -> Option<&'static ID3D12Resource> {
    static ZEROS: OnceLock<Option<ID3D12Resource>> = OnceLock::new();
    ZEROS
        .get_or_init(|| {
            let (buffer, data) = crate::host::host()?.shared_buffer(crate::hostmem::Pool::Bind, CHECK_BYTES)?;
            // SAFETY: the fresh mapping of that many bytes.
            unsafe { std::ptr::write_bytes(data, 0, CHECK_BYTES as usize) };
            crate::host::name(&buffer, || "direct constants: zeros for the verify counters".into());
            Some(buffer)
        })
        .as_ref()
}

/// The host address of the verify counter `list`'s dispatches add to in this recording, made at
/// the list's first and zeroed at the recording's first (`None`: it could not be made).
pub(crate) fn check_for(list: &crate::host::HostList) -> Option<u64> {
    let mut held = list.direct_check.lock().unwrap_or_else(|e| e.into_inner());
    if held.is_none() {
        *held = Some(ListCheck::new()?);
    }
    let check = held.as_mut()?;
    if !check.used {
        crate::barriers::direct_check_zero(list, &check.counter, zero_source()?, CHECK_BYTES, check.ever);
        check.used = true;
    }
    Some(check.gpu)
}

/// `list` closes: the verify counter its recording used is copied into its read-back buffer.
pub(crate) fn closing(list: &crate::host::HostList) {
    if mode() != Mode::Verify {
        return;
    }
    let mut held = list.direct_check.lock().unwrap_or_else(|e| e.into_inner());
    let Some(check) = held.as_mut().filter(|c| c.used && !c.copied) else { return };
    crate::barriers::direct_check_copy(list, &check.counter, &check.back, CHECK_BYTES, check.ever);
    check.copied = true;
    check.ever = true;
}

/// Since the start: dwords that differed and dwords compared in the recordings read back, the
/// recordings, and the most dwords one recording compared (its counter holds 32 bits).
static TOTAL: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];

/// `list` opens for a recording, its last submission run: the counts its last recording's copy
/// holds are added to the totals ([`TOTAL`]) and the copy emptied (a recording closed but never
/// submitted adds nothing).
pub(crate) fn opened(list: &crate::host::HostList) {
    if mode() != Mode::Verify {
        return;
    }
    let mut held = list.direct_check.lock().unwrap_or_else(|e| e.into_inner());
    let Some(check) = held.as_mut() else { return };
    if std::mem::take(&mut check.copied) {
        let at = |dword: u32| check.back_data.wrapping_add(dword as usize);
        let (different, compared) = (at(larp_shader::emit::direct::CHECK_DIFFERENT), at(larp_shader::emit::direct::CHECK_COMPARED));
        // SAFETY: inside the read-back buffer's mapping; the copy into it has run.
        let [d, n] = unsafe { [different.read_volatile(), compared.read_volatile()] };
        for p in [different, compared] {
            // SAFETY: as above; nothing on the card writes it until the list's next close.
            unsafe { p.write_volatile(0) };
        }
        TOTAL[0].fetch_add(u64::from(d), Relaxed);
        TOTAL[1].fetch_add(u64::from(n), Relaxed);
        TOTAL[2].fetch_add(1, Relaxed);
        TOTAL[3].fetch_max(u64::from(n), Relaxed);
    }
    check.used = false;
}

/// The line of the counts since the start, with the frame report while the switch is on.
pub(crate) fn report() {
    if !on() {
        return;
    }
    let given: [u64; 4] = std::array::from_fn(|k| GIVEN[k].load(Relaxed));
    let refused: Vec<String> = (0..WHYS)
        .filter_map(|k| {
            let n = REFUSED[k].load(Relaxed);
            (n > 0).then(|| format!("{} {n}", WHY_NAMES[k]))
        })
        .collect();
    let check = if mode() == Mode::Verify {
        let [different, compared, recordings, most] = std::array::from_fn(|k| TOTAL[k].load(Relaxed));
        format!(
            "{different} of {compared} compared dwords differ{} ({recordings} recordings read back, at most {most} \
             compared in one)",
            if wrong() { " (bound wrong on purpose)" } else { "" }
        )
    } else {
        "not verified".to_owned()
    };
    tracing::info!(
        "  direct constants: {} variants made, {} not; {} dispatches given ({} views in the heap view, {} at slots, \
         {} zeros); ordinary: {}; {} title barrier entries given constant reads; {check}",
        MADE[0].load(Relaxed),
        MADE[1].load(Relaxed),
        given[0],
        given[1],
        given[2],
        given[3],
        if refused.is_empty() { "none".to_owned() } else { refused.join(", ") },
        WIDENED.load(Relaxed),
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_view_is_placed_only_where_its_bytes_are_shown() {
        let heap = Some((0x10_0000, 0x1_0000));
        let none = |_| None;
        // The heap view: on 256 bytes, inside it.
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0x20, 64, heap, 7, none, None), Ok((0x10_0200, Kind::InHeap)));
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0x21, 64, heap, 7, none, None), Err(Why::Unaligned));
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0xff0, 256, heap, 7, none, None), Ok((0x10_ff00, Kind::InHeap)));
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0xff0, 260, heap, 7, none, None), Err(Why::PastEnd));
        assert_eq!(place_of(CONSTANTS_IN_HEAP, 16, None, 7, none, None), Err(Why::NoHeapView));
        // (The flag's neighbours are not offset bits.)
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0x7000_0000, 16, heap, 7, none, None), Ok((0x10_0000, Kind::InHeap)));
        // A slot of this list's: its raw view's bytes; the null view and no view read zeros.
        // (Up to the end of the row of the last byte read.)
        let short = Some((0x10_0000, 0x1_0008));
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0xff0, 0x104, short, 7, none, None), Err(Why::PastEnd));
        assert_eq!(place_of(CONSTANTS_IN_HEAP | 0xff0, 0x100, short, 7, none, None), Ok((0x10_ff00, Kind::InHeap)));
        // A slot of this list's: its raw view's bytes; the null view and no view read zeros.
        let zeros = Some((0xaa00, 0x1_0000));
        let slot = |s| (s == 9).then_some(Slot { gpu: 0x2000_0100, len: 512 });
        assert_eq!(place_of(9, 512, heap, 7, slot, zeros), Ok((0x2000_0100, Kind::Slot)));
        assert_eq!(place_of(9, 500, heap, 7, slot, zeros), Ok((0x2000_0100, Kind::Slot)));
        assert_eq!(place_of(9, 516, heap, 7, slot, zeros), Err(Why::PastEnd));
        assert_eq!(place_of(8, 16, heap, 7, slot, zeros), Err(Why::OtherSlot));
        assert_eq!(place_of(0x3000_0009, 16, heap, 7, slot, zeros), Ok((0x2000_0100, Kind::Slot)));
        assert_eq!(place_of(0x1000_0007, 16, heap, 7, slot, zeros), Ok((0xaa00, Kind::Zeros)));
        assert_eq!(place_of(7, 16, heap, 7, slot, zeros), Ok((0xaa00, Kind::Zeros)));
        assert_eq!(place_of(7, 16, heap, 7, slot, None), Err(Why::NoMemory));
        assert_eq!(place_of(7, 0x1_0000, heap, 7, slot, Some((0xaa00, 0xff00))), Err(Why::PastEnd));
        let null = |_| Some(Slot { gpu: 0, len: 0 });
        assert_eq!(place_of(5, 4096, heap, 7, null, zeros), Ok((0xaa00, Kind::Zeros)));
        let off = |_| Some(Slot { gpu: 0x2000_0010, len: 512 });
        assert_eq!(place_of(5, 16, heap, 7, off, zeros), Err(Why::Unaligned));
    }

    #[test]
    fn constant_reads_are_added_where_compute_reads_or_writes_after() {
        const CB: u32 = 0x2;
        const UAV: u32 = 0x10;
        const SRV: u32 = 0x80;
        const COPY_DEST: u32 = 0x400;
        const COMPUTE: u32 = 0x80;
        const PIXEL: u32 = 0x10;
        assert_eq!(constants_too(COMPUTE, SRV), SRV | CB);
        assert_eq!(constants_too(COMPUTE, UAV), UAV | CB);
        assert_eq!(constants_too(0x1, SRV | COPY_DEST), SRV | COPY_DEST | CB);
        assert_eq!(constants_too(0x1000, SRV), SRV | CB);
        assert_eq!(constants_too(0x2000, UAV), UAV | CB);
        assert_eq!(constants_too(PIXEL, SRV), SRV, "no compute after it");
        assert_eq!(constants_too(COMPUTE, COPY_DEST), COPY_DEST);
        assert_eq!(constants_too(COMPUTE, 0), 0, "common takes every access already");
        assert_eq!(constants_too(COMPUTE, 0x8000_0000), 0x8000_0000);
        assert_eq!(constants_too(COMPUTE, CB | SRV), CB | SRV);
    }

    #[test]
    fn the_left_out_programs_are_the_six() {
        assert!(left_out("a53a7977fe762268") && left_out("AB5455FC6ABB804F"));
        assert!(!left_out("34fb51b8a0000000"));
        assert_eq!(LEFT_OUT.len(), 6);
    }
}
