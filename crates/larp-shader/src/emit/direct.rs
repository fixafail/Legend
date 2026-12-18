//! Direct constants (`LARP_SHADER_DIRECT`): a compute program reads the constants of a
//! table's constant view at offsets its code fixes through a root constant buffer, instead
//! of loading the view's list word through `t<SLOT_TABLES>`, telling where its bytes lie and
//! loading them through a raw view, each load waiting on the one before.
//!
//! Every translation of a compute program notes these views ([`super::HostShader::direct_views`]):
//! the table entry (root parameter, dword in the table, as [`Lower::table_place`]) and the
//! end of the bytes read there. The direct variant ([`translate_direct`]) reads them through
//! `b<k>` in [`DIRECT_SPACE`], view `k` at position `k` of that list; the ordinary
//! translation reads them as before, and its code does not change.
//!
//! The host binds a view's root constant buffer only where that shows the bytes the raw view
//! would give, and runs the ordinary translation everywhere else (`larp-gpu` `draw/direct.rs`).
//! With `LARP_DIRECT_VERIFY=1` the variant reads both, uses the raw view's value and counts on
//! the card, in the root UAV `u0` of [`DIRECT_SPACE`], the dwords it compared and those that
//! differ ([`CHECK_DIFFERENT`], [`CHECK_COMPARED`]).
//!
//! The approach follows oplite/Larp-Lite (GPL-3.0-or-later: `emit/direct.rs`,
//! `emit/lower/directreads.rs`), which credits larp-more-better (GPL-3.0). Legend takes only
//! the constant views: no block of list words, no rows to skip (a view off 256 bytes is
//! refused by the host), compute programs only.
//!
//! [`Lower::table_place`]: super::lower

use std::cell::Cell;

/// The register space of the direct reads' root constant buffers and of the verify counter.
pub const DIRECT_SPACE: u32 = 2;
/// Constant views read through root constant buffers, at most.
pub const MOST_VIEWS: usize = 8;
/// The bytes of a view read through its root constant buffer, at most: what a constant
/// buffer shows from its first byte.
pub const REACH: u32 = 65_536;
/// Dwords of the verify counter: dwords whose two reads differ, dwords compared, and two
/// spare.
pub const CHECK_DWORDS: u32 = 4;
/// Dword of the verify counter: lanes' dwords whose two reads differ.
pub const CHECK_DIFFERENT: u32 = 0;
/// Dword of the verify counter: lanes' dwords compared.
pub const CHECK_COMPARED: u32 = 1;

/// A constant view read through a root constant buffer: the table entry that names it
/// (`slot`, the root parameter; `dword`, the dword of its descriptor in the table, whose
/// list word is that of entry `dword / 8`), and the end of the bytes the code reads of it.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct DirectView {
    pub slot: u8,
    pub dword: u32,
    pub end: u32,
}

impl DirectView {
    /// The entry of the table's list whose word names the view, as the old path loads it
    /// (`Lower::heap_index`: the address's dword over 8).
    pub fn entry(&self) -> u32 {
        self.dword / 8
    }
}

/// What a translation does with the direct views it notes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Mode {
    /// Notes them and reads as before (every ordinary translation).
    Note,
    /// Reads them through their root constant buffers.
    Read,
    /// Reads both ways, uses the old value and counts where they differ.
    Verify,
}

thread_local! {
    static MODE: Cell<Mode> = const { Cell::new(Mode::Note) };
}

/// The mode of translations on this thread.
pub fn mode() -> Mode {
    MODE.get()
}

/// Runs `f` with translations on this thread in `mode` (the offline translator's
/// `LARP_HOST_DIRECT`, and [`translate_direct`]).
pub fn with_mode<R>(mode: Mode, f: impl FnOnce() -> R) -> R {
    let was = MODE.replace(mode);
    let r = f();
    MODE.set(was);
    r
}

/// The direct variant of a compute program's translation: as [`super::translate`], with the
/// constant views of [`super::HostShader::direct_views`] read through root constant buffers
/// (`verify`: read both ways, see the module). Programs of other stages translate as by
/// [`super::translate`].
pub fn translate_direct(container: &[u8], verify: bool) -> Result<super::HostShader, crate::ShaderError> {
    with_mode(if verify { Mode::Verify } else { Mode::Read }, || super::translate(container))
}

/// The list of views a lowering keeps: view `k` is `b<k>`.
#[derive(Debug, Default, Clone)]
pub(crate) struct Views(pub Vec<DirectView>);

impl Views {
    /// The register of the view at (`slot`, `dword`) for a read of its bytes up to `end`: its
    /// own, a new one, or none (the read goes the old way in every translation).
    pub(crate) fn view(&mut self, slot: u8, dword: u32, end: u32) -> Option<u32> {
        if end > REACH {
            return None;
        }
        if let Some(k) = self.0.iter().position(|v| (v.slot, v.dword) == (slot, dword)) {
            self.0[k].end = self.0[k].end.max(end);
            return Some(k as u32);
        }
        if self.0.len() == MOST_VIEWS {
            return None;
        }
        self.0.push(DirectView { slot, dword, end });
        Some(self.0.len() as u32 - 1)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn views_take_their_register_until_the_count_and_reach() {
        let mut v = Views::default();
        for k in 0..MOST_VIEWS as u32 {
            assert_eq!(v.view(1, 8 * k, 16), Some(k));
        }
        assert_eq!(v.view(1, 999, 16), None, "no register left");
        assert_eq!(v.view(1, 16, 64), Some(2), "its own register");
        assert_eq!(v.view(1, 16, 32), Some(2));
        assert_eq!(v.0[2].end, 64, "the furthest end");
        assert_eq!(v.view(1, 16, REACH), Some(2));
        assert_eq!(v.view(1, 16, REACH + 4), None, "past what a constant buffer shows");
        assert_eq!(v.0[2].end, REACH);
        assert_eq!(v.0[2].entry(), 2);
    }

    #[test]
    fn the_mode_is_the_threads_and_comes_back() {
        assert_eq!(mode(), Mode::Note);
        with_mode(Mode::Verify, || {
            assert_eq!(mode(), Mode::Verify);
            with_mode(Mode::Read, || assert_eq!(mode(), Mode::Read));
            assert_eq!(mode(), Mode::Verify);
        });
        assert_eq!(mode(), Mode::Note);
    }
}
