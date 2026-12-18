//! Rules for single programs, keyed by hash: what the general forms cannot give a program, and
//! what in its console code justifies the exception. The title is never updated, so a program's
//! code never changes and a rule here is for good. A rule belongs here when only that program
//! needs it; what many programs need is a rule of the translation itself.
//!
//! Three kinds of rule, each with the key available where it is consulted:
//!
//! - Replaced code ([`CODE`]): a stretch of the program's GFX10 code is swapped for other
//!   GFX10 code before the program is decoded (a program may have several such stretches),
//!   on a host of 32-lane waves or on every host as the rule says ([`replace_code`],
//!   consulted from [`crate::native::NativeProgram::patched_code`], which every translation
//!   path builds its IR from). Code that needs more room than the stretch has goes behind the
//!   program's end, reached and left by the far jump the title's compiler writes. What follows –
//!   IR, structurisation, lowering – then treats the program like any other. The key is the
//!   length and FNV-1a of the code, the only bytes that path holds.
//!   The shadow atlas' two writers have a second table per [`ShadowAtlasForm`]
//!   ([`SHADOW_ATLAS_LAYOUT`], [`SHADOW_ATLAS_LINEAR`]), chained after [`CODE`] in the form the
//!   loader of the replacements settled ([`set_shadow_atlas_form`]); each program's cache key
//!   takes the rules of its form, so toggling a switch re-translates only those two.
//! - Lowering rules ([`Rules`], [`TABLE`]): what the lowering does differently for the
//!   program ([`rules`], entered in `emit` for every form tried). The key is the first 8
//!   bytes of the BLAKE3 hash of the container's `DXIL` part (the console code and its stage
//!   data): the 16 hex digits whose first 8 the `translate` tool prints as `~code` beside a
//!   container's `#hash`.
//!
//! - Rules by the program's own hash ([`Rule`], [`WHOLE`], [`IDLE_LDS_READS`], and the
//!   lowering lists [`ALIKE`], [`HALF_WAVE_LDS`], [`BATCHED_LANE_READS`], [`COUNTED_VIEWS`],
//!   [`CHOSEN_SAMPLERS`], [`OWN_BARRIERS`], [`ORDERED_VIEWS`], [`EXCHANGED_ADDS`],
//!   [`BOUNDED_SCALAR_READS`], [`ROUNDED_POINT_SAMPLES`], [`STRIPPED_GONE`]): a
//!   form chosen for the program in `emit`, or a lowering detail ([`rule`], [`idle_lds_reads`],
//!   [`lowering`], [`stripped_gone`]: the lists' analyses are general, the lists say for which
//!   programs they are on). The key is the hash a program is known by ([`hash`]): the first 16 hex digits of the BLAKE3 of
//!   its container, which the saved shaders, the logs and the crash reports name it with.
//!
//! Containers that differ only around the code share either of the first two keys, so such a
//! rule holds for each of them; a rule of the third kind is for the one container.

use crate::dxbc::{Container, FourCC};
use crate::ir::Reg;

/// A stretch of one program's code replaced by other code.
pub(crate) struct Code {
    /// The key: the length in bytes and the FNV-1a (64-bit) of the program's GFX10 code as
    /// stored, which is what is replaced. (Containers that differ only around the code share a
    /// rule.)
    pub len: usize,
    pub fnv: u64,
    /// The bytes replaced, `from..to`: `words`, then `s_nop` up to `to`. A stretch that starts at
    /// `len` goes behind the program's end, for code that has no room in it (reached by a jump
    /// another rule of the program puts in its place).
    pub from: usize,
    pub to: usize,
    pub words: &'static [u32],
    /// Whether the rule holds on every host, or only on one of 32-lane waves (code that has
    /// no form there; a host with the console's waves runs the title's code as it is).
    pub every_host: bool,
}

/// The table.
pub(crate) const CODE: &[Code] = include!("by_hash/code.rs");

/// The replacement of CS_DefragHeap_ComputeRelocations' scan (0xcc..0x5dc), for the two builds
/// of the program in [`CODE`]: see the comment of the first.
const DEFRAG_SCAN: &[u32] = include!("by_hash/defrag_scan.rs");

const S_NOP: u32 = 0xBF80_0000;

/// `LARP_GI_ULTRA_REFLECT_FIX` (on unless `=0`): entries of [`CODE`]'s kind for GI Ultra's
/// full-resolution reflections (see the file): the two temporal resolves' cache of reflection
/// texels made to hold what a group reads at the screen's resolution (with [`LDS_BYTES`]), and the
/// two spatial filters' stores and tiles at that resolution. Ported from zeldapkmn/larp-RT
/// (60d5d4a16, GPL-3.0-or-later) through RicerBoy/DropItLikeItsHot (3cce948); every rule's range
/// was compared with the title's code in the shader dump (see CREDITS.md).
///
/// Cache: PARTIAL. The switch is not in `SWITCHES`: [`rules_for`] digests what applies to each
/// program ([`code_rules`], [`lds_rule`]), so only the four programs' keys change with it.
const GI_ULTRA_REFLECT: &[Code] = include!("by_hash/gi_ultra_reflect.rs");

/// Whether [`GI_ULTRA_REFLECT`] and [`LDS_BYTES`] apply: on unless `LARP_GI_ULTRA_REFLECT_FIX` is
/// `0`, `off`, `false` or `no` (read once).
pub fn gi_ultra_reflect_fix() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| gi_ultra_fix_for(std::env::var("LARP_GI_ULTRA_REFLECT_FIX").ok().as_deref()))
}

/// `LARP_GI_ULTRA_PROBE_FIX` (on unless `=0`): entries of [`CODE`]'s kind for GI Ultra's screen
/// probes (see the file): the two programs that read maps made for blocks of 16 x 16 pixels by the
/// number of a probe's cell read them by the block the cell is in, where cells are 8 x 8.
///
/// Cache: PARTIAL, as with [`GI_ULTRA_REFLECT`]: only the two programs' keys change with it.
const GI_ULTRA_PROBES: &[Code] = include!("by_hash/gi_ultra_probes.rs");

/// Whether [`GI_ULTRA_PROBES`] applies: on unless `LARP_GI_ULTRA_PROBE_FIX` is `0`, `off`, `false`
/// or `no` (read once).
pub fn gi_ultra_probe_fix() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| gi_ultra_fix_for(std::env::var("LARP_GI_ULTRA_PROBE_FIX").ok().as_deref()))
}

/// Which of GI Ultra's code rules apply.
#[derive(Clone, Copy)]
struct GiUltra {
    /// [`GI_ULTRA_REFLECT`].
    reflect: bool,
    /// [`GI_ULTRA_PROBES`].
    probes: bool,
}

impl GiUltra {
    /// What the switches say.
    fn asked() -> Self {
        Self { reflect: gi_ultra_reflect_fix(), probes: gi_ultra_probe_fix() }
    }
}

/// A GI Ultra switch for a value of its variable: only an off word (surrounding whitespace
/// and case ignored, as the other switches' words) turns it off.
fn gi_ultra_fix_for(env: Option<&str>) -> bool {
    !env.map(str::trim).is_some_and(|s| {
        s == "0" || s.eq_ignore_ascii_case("off") || s.eq_ignore_ascii_case("false") || s.eq_ignore_ascii_case("no")
    })
}

/// Compute programs that get more LDS than their header allocates
/// (`native::ComputeIo::lds_bytes`), with [`gi_ultra_reflect_fix`]: (the length and the FNV-1a of
/// the program's code as stored, the bytes of thread-group shared memory the program has on the
/// host). For code that [`GI_ULTRA_REFLECT`] changes, on every host, to keep more in LDS than the
/// title's build of the program does, and keyed as those rules are so that the two cannot part:
/// the lowering takes an LDS address to be inside the program's LDS (the shortcut at `lower`'s
/// `ds_*` instructions).
const LDS_BYTES: &[(usize, u64, u32)] = include!("by_hash/lds_bytes.rs");

/// [`LDS_BYTES`]' entry for a program's code as stored, where the switch is on.
fn lds_rule(code: &[u8]) -> Option<u32> {
    lds_rule_in(code, gi_ultra_reflect_fix())
}

fn lds_rule_in(code: &[u8], on: bool) -> Option<u32> {
    let len = code.len();
    if !on || !LDS_BYTES.iter().any(|e| e.0 == len) {
        return None;
    }
    let fnv = code_key(code);
    LDS_BYTES.iter().find(|e| e.0 == len && e.1 == fnv).map(|e| e.2)
}

/// The LDS of a compute program, in bytes: [`LDS_BYTES`]' for its code (as stored), or what its
/// header allocates.
pub(super) fn lds_bytes(code: &[u8], cs: &crate::native::ComputeIo) -> u32 {
    lds_rule(code).unwrap_or_else(|| cs.lds_bytes())
}

/// How the shadow-mask atlas of the ray-traced local shadows above Low is encoded, for the two
/// translated writers of it (`eb9a057a81d18c42`, `e6ac855a4cddb16d`) and, by the same name, for
/// the seven replacements that read and write it ([`SHADOW_ATLAS_REPLACEMENTS`]; the loader
/// builds `shaders/replace/atlas/` and `lamp/` for the other two forms): all nine take one
/// form, or the atlas is a mix of layouts that the tiled lighting reads wrong.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShadowAtlasForm {
    /// The console's: `min(class, 3) << 6 | round(63 sqrt(v))`. The translated writers keep the
    /// title's code.
    Console,
    /// `round(63 sqrt(v)) << 2 | min(class, 3)`: the byte the lighting reads as byte / 255 is
    /// the root's value, class in its two low bits ([`SHADOW_ATLAS_LAYOUT`]).
    Layout,
    /// `round(63 v) << 2 | min(class, 3)`, the value itself, one ballot per reservation in the
    /// replacements, the mean of the nine taps in the denoisers ([`SHADOW_ATLAS_LINEAR`]).
    Lamp,
}

/// The seven replacements (shader hash, as in `shaders/replace/`) that read or write the atlas
/// and have a build per [`ShadowAtlasForm`]: Eighth, Quarter, Half, Full, FullAdaptive and the
/// two denoisers.
pub const SHADOW_ATLAS_REPLACEMENTS: [&str; 7] = [
    "96ccb14ef981fd85",
    "0e64f14fae060d04",
    "002e93a6cc2aa355",
    "07c93bfb77fecebb",
    "dbdbf36298727135",
    "b1eb5db361c10621",
    "c07823591d4c66c0",
];

/// The writers' stretches in [`ShadowAtlasForm::Layout`].
pub(crate) const SHADOW_ATLAS_LAYOUT: &[Code] = include!("by_hash/shadow_atlas.rs");

/// The writers' stretches in [`ShadowAtlasForm::Lamp`].
pub(crate) const SHADOW_ATLAS_LINEAR: &[Code] = include!("by_hash/shadow_atlas_linear.rs");

/// The rules of the form: [`CODE`] holds nothing for the atlas, the console's is the title's.
fn atlas_rules(form: ShadowAtlasForm) -> &'static [Code] {
    match form {
        ShadowAtlasForm::Console => &[],
        ShadowAtlasForm::Layout => SHADOW_ATLAS_LAYOUT,
        ShadowAtlasForm::Lamp => SHADOW_ATLAS_LINEAR,
    }
}

/// The form the environment asks for: `LARP_SHADOW_ATLAS_LAYOUT` (default on; `0`, `off`,
/// `false` or `no` leave the console's encoding) and, on top of it, `LARP_LAMP_SHADOW_FIX`
/// (default on, same spelling; it needs the layout).
pub fn requested_shadow_atlas_form() -> ShadowAtlasForm {
    static FORM: std::sync::OnceLock<ShadowAtlasForm> = std::sync::OnceLock::new();
    *FORM.get_or_init(|| {
        shadow_atlas_form_from(
            std::env::var("LARP_SHADOW_ATLAS_LAYOUT").ok().as_deref(),
            std::env::var("LARP_LAMP_SHADOW_FIX").ok().as_deref(),
        )
    })
}

/// [`requested_shadow_atlas_form`] of the two switches' values.
pub fn shadow_atlas_form_from(layout: Option<&str>, lamp: Option<&str>) -> ShadowAtlasForm {
    let on = |v: Option<&str>| {
        v.is_none_or(|v| !matches!(v.trim().to_ascii_lowercase().as_str(), "0" | "off" | "false" | "no"))
    };
    if !on(layout) {
        ShadowAtlasForm::Console
    } else if on(lamp) {
        ShadowAtlasForm::Lamp
    } else {
        ShadowAtlasForm::Layout
    }
}

/// 0: not said ([`requested_shadow_atlas_form`]), then 1 + the form's index.
static SHADOW_ATLAS_FORM: std::sync::atomic::AtomicU8 = std::sync::atomic::AtomicU8::new(0);

/// The form the translated writers take, as the loader of the replacements settled it
/// ([`set_shadow_atlas_form`]): the form its seven replacements are all present in. A
/// program that translates before the loader said gets the one the environment asks for.
pub fn shadow_atlas_form() -> ShadowAtlasForm {
    match SHADOW_ATLAS_FORM.load(std::sync::atomic::Ordering::Relaxed) {
        1 => ShadowAtlasForm::Console,
        2 => ShadowAtlasForm::Layout,
        3 => ShadowAtlasForm::Lamp,
        _ => requested_shadow_atlas_form(),
    }
}

/// Settles the form of the atlas for the rest of the run: the form the replacements of
/// [`SHADOW_ATLAS_REPLACEMENTS`] are loaded in (the loader falls back to the console's when it
/// cannot load all seven in the requested one). Call before the first translation.
pub fn set_shadow_atlas_form(form: ShadowAtlasForm) {
    let v = match form {
        ShadowAtlasForm::Console => 1,
        ShadowAtlasForm::Layout => 2,
        ShadowAtlasForm::Lamp => 3,
    };
    SHADOW_ATLAS_FORM.store(v, std::sync::atomic::Ordering::Relaxed);
}

/// The rules of [`CODE`] (and, switched on, [`GI_ULTRA_REFLECT`] and [`GI_ULTRA_PROBES`]) for a
/// program's GFX10 code as stored, on this host, in the table's order: a program may have several,
/// each a stretch of its own. The atlas form's follow.
fn code_rules(code: &[u8]) -> impl Iterator<Item = &'static Code> {
    code_rules_in(code, GiUltra::asked(), shadow_atlas_form())
}

fn code_rules_in(code: &[u8], gi_ultra: GiUltra, form: ShadowAtlasForm) -> impl Iterator<Item = &'static Code> {
    code_rules_keyed(code.len(), code_key(code), gi_ultra, form)
}

/// [`code_rules`] by the key ([`Code::len`], [`Code::fnv`]) of the program's code.
fn code_rules_keyed(
    len: usize,
    fnv: u64,
    gi_ultra: GiUltra,
    form: ShadowAtlasForm,
) -> impl Iterator<Item = &'static Code> {
    let opt_in = [(gi_ultra.reflect, GI_ULTRA_REFLECT), (gi_ultra.probes, GI_ULTRA_PROBES)];
    CODE.iter()
        .chain(atlas_rules(form))
        .chain(opt_in.into_iter().filter(|&(on, _)| on).flat_map(|(_, entries)| entries))
        .filter(|r| r.every_host || super::host_uses_wave32())
        .filter(move |r| r.len == len && r.fnv == fnv)
}

/// `code` (a program's GFX10 code as stored) with what [`CODE`] and the atlas form replace in
/// that program on this host.
pub(crate) fn replace_code(code: &mut Vec<u8>) {
    replace_code_in(code, shadow_atlas_form());
}

pub(crate) fn replace_code_in(code: &mut Vec<u8>, form: ShadowAtlasForm) {
    let rules: Vec<&Code> = code_rules_in(code, GiUltra::asked(), form).collect();
    for rule in rules {
        apply(code, rule);
    }
}

/// `code` with one stretch replaced (or, behind its end, added): the rule's words, then `s_nop` up
/// to its end.
fn apply(code: &mut Vec<u8>, rule: &Code) {
    if rule.to > code.len() {
        code.resize(rule.to, 0);
    }
    let words = rule.words.iter().copied().chain(std::iter::repeat(S_NOP));
    for (at, word) in (rule.from..rule.to).step_by(4).zip(words) {
        code[at..at + 4].copy_from_slice(&word.to_le_bytes());
    }
}

/// The FNV-1a (64-bit) of a program's code as stored: with the code's length, the key of a
/// [`Code`] rule.
pub fn code_key(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf2_9ce4_8422_2325, |h, &b| {
        (h ^ u64::from(b)).wrapping_mul(0x0000_0100_0000_01b3)
    })
}

/// What is overridden for one program. The default overrides nothing.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct Rules {
    /// `ds_swizzle_b32` gives 0 for a source lane outside EXEC, as the ISA has it (the
    /// instruction reads `thread_valid[j] ? data[j] : 0`), where every lane of the wave walks
    /// the code and EXEC is each lane's guard. Without the rule a swizzle reads whatever the
    /// source lane's register holds.
    pub swizzle_exec: bool,
    /// Registers whose values coming into a join over one of its edges the console never
    /// reads ([`Unread`]): the lowering takes those edges for dead (`Lower::live_edges`), so a
    /// value without a host form there stops nothing. The entry's comment says why no lane
    /// that comes that way reads them.
    pub unread: &'static [Unread],
}

/// Registers no lane carries to a read over one edge into a join: the join's and the
/// predecessor's block, each by the offset of its first instruction.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct Unread {
    pub join: usize,
    pub from: usize,
    pub regs: &'static [Reg],
}

/// (code hash, the saved container and the program's name, what is overridden).
const TABLE: &[(u64, &str, Rules)] = include!("by_hash/rules.rs");

/// The key of the program in `c`: see the module notes. None without a `DXIL` part.
fn key(c: &Container) -> Option<u64> {
    let code = c.part(FourCC::DXIL)?.data;
    let hash = blake3::hash(code);
    let mut first = [0u8; 8];
    first.copy_from_slice(&hash.as_bytes()[..8]);
    Some(u64::from_be_bytes(first))
}

/// The rules of the program in `c`.
pub(super) fn rules(c: &Container) -> Rules {
    let Some(key) = key(c) else {
        return Rules::default();
    };
    let Some(row) = TABLE.iter().find(|row| row.0 == key) else {
        return Rules::default();
    };
    row.2
}

thread_local! {
    /// The rules of the program being emitted on this thread ([`enter`]).
    static CURRENT: std::cell::Cell<Rules> =
        const { std::cell::Cell::new(Rules { swizzle_exec: false, unread: &[] }) };
}

/// Restores the rules that held before [`enter`] when dropped.
pub(super) struct Entered(Rules);

impl Drop for Entered {
    fn drop(&mut self) {
        CURRENT.set(self.0);
    }
}

/// Makes `rules` the current ones on this thread until the result is dropped: the lowering
/// reads them ([`current`]) for every form of the program it tries.
pub(super) fn enter(rules: Rules) -> Entered {
    Entered(CURRENT.replace(rules))
}

/// The rules of the program being emitted on this thread; none outside [`enter`].
pub(super) fn current() -> Rules {
    CURRENT.get()
}

thread_local! {
    /// The hash of the program being emitted on this thread ([`enter_hash`]).
    static HASH: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
}

/// Restores the hash that held before [`enter_hash`] when dropped.
pub(super) struct EnteredHash(u64);

impl Drop for EnteredHash {
    fn drop(&mut self) {
        HASH.set(self.0);
    }
}

/// Makes `hash` ([`hash`]) the current program's on this thread until the result is dropped.
pub(super) fn enter_hash(hash: u64) -> EnteredHash {
    EnteredHash(HASH.replace(hash))
}

/// The hash of the program being emitted on this thread; 0 outside [`enter_hash`].
pub(super) fn current_hash() -> u64 {
    HASH.get()
}

/// The two screen-probe ray lists share a wire format. Reflection lists do not.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum ProbeList {
    Pack(usize),
    Trace,
    Miss,
    Resolve(usize),
}

const PROBE_RESOLVERS: &[(u64, usize)] = include!("by_hash/probe_resolvers.rs");

pub(super) fn probe_list(h: u64) -> Option<ProbeList> {
    Some(match h {
        0x66d8f8f6a74feddb => ProbeList::Pack(0x274),
        0xffdb43445541c981 => ProbeList::Pack(0x7cc),
        0xf22a76fcb967ee59 | 0x3adb6fc86da11a5b | 0x306e8053bb5c7b83 | 0x9ac4b1d124bf5473 => ProbeList::Trace,
        0xb48d48f8304e5bd3 => ProbeList::Miss,
        0xa9c43aa1a29e7b32 => ProbeList::Resolve(0xe4), // DummyResolve
        _ => {
            let i = PROBE_RESOLVERS.binary_search_by_key(&h, |&(hash, _)| hash).ok()?;
            ProbeList::Resolve(PROBE_RESOLVERS[i].1)
        }
    })
}

/// What is done differently for a program.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Rule {
    /// A console wave64 compute program whose thread group is one console wave, on a host of
    /// 32-lane waves: the program as it is, with the per-lane branches around its cross-lane
    /// code taken by the whole console wave (`widen` in the parent module) and the two host
    /// waves exchanging through group memory – before the forms that leave skips out and
    /// before any approximate form. For a program whose wave is its unit of work (a tile, a probe):
    /// each half-wave on its own would compute half-tile results.
    WaveWide,
    /// A console wave64 compute program on a host of 32-lane waves: before any other form
    /// for such a host, the program as the console runs it with every thread carrying two
    /// console lanes (`lane_pairs` in the parent module). A host wave then is a whole console
    /// wave and gives the wave-wide values itself: no group barrier, no group memory but the
    /// dword the host waves count themselves with. The entry's comment names the wave-wide
    /// values and why each half-wave's own would be wrong.
    LanePairs,
    /// A console wave64 compute program whose thread group is one console wave, on a host of
    /// 32-lane waves: before any approximate form, the program as the console runs it. The
    /// per-lane branches around its wave-wide values are taken by the whole console wave
    /// (`widen` in the parent module, on the program with every skip left in), and the two
    /// host waves exchange those values through group memory. The entry's comment names the
    /// wave-wide values and why each half-wave's own would be wrong.
    ///
    /// Unlike [`Rule::WaveWide`] it is tried after the exact forms, with the resources
    /// (waterfall proofs) tracked on the per-lane form of the program and with the lowering's
    /// rules for console branches (`lower::with_console_branches`: lane loops kept whole in
    /// their regions, values made of scalars read without an exchange).
    ConsoleBranches,
    /// A console wave64 compute program whose thread group is one console wave, on a host of
    /// 32-lane waves: the program as it is, with the per-lane branches around its cross-lane
    /// code taken by the whole console wave (`widen` in the parent module) and the two host
    /// waves exchanging through group memory – before the forms that leave skips out and
    /// before any approximate form – and its first-lane reads of values made of scalars alone
    /// given as what each thread's scalars make (`lower::with_made`, `made`), with no
    /// exchange. For a program whose wave is its unit of work: each half-wave on its own would
    /// compute half-wave results.
    ///
    /// Not `emit`'s own wave-wide form, which starts from the program with its skips left
    /// out: there a wave with no lane in EXEC walks into loops the console never enters with
    /// EXEC empty, and a loop left by a VCC test (`s_cbranch_vccz` back while no lane's compare
    /// holds) never ends, since no lane's compare can hold. It runs to the iteration limit
    /// with every group barrier inside it, which is what stood on the card in four runs
    /// (`ptfx_CS_lightAtlas_Sprite`, 0x3898..0x612c, entered with the skip at 0x377c gone).
    WaveWideMade,
    /// A console wave64 compute program on a host of 32-lane waves whose only wave-wide values
    /// are the allocation idiom's (`lower::wave_local` proves it, or the rule does nothing):
    /// before any other form, each host wave as a wave of its own (`lower::with_local_waves`).
    /// Each host wave counts its own lanes and reserves its own slots with its own atomic add:
    /// no group barrier and no group memory but the dword the host waves count themselves with.
    /// For a program whose first form translates, with the two host waves exchanging lane masks
    /// and the reservation's base through group memory, and loses one host wave's slots on a
    /// host: the entry's comment says what was seen.
    LocalWaves,
}

const WHOLE: &[(u64, Rule)] = include!("by_hash/whole.rs");

/// Programs whose LDS reads stay inside the group's memory in the lanes outside EXEC
/// (`lower::with_idle_lds_reads`). Each of them runs on a host of 32-lane waves in a form that
/// leaves skips or early-outs out, so that every lane walks to the group barriers its LDS
/// accesses need; the lanes the console keeps out of a region then stand at its `ds_read`s
/// with whatever their address registers last held (the places of each program with its
/// entries).
// The same holds for every program that reads LDS under a guard; the rule is by hash only so
// that the other programs' translations stay as they are.
const IDLE_LDS_READS: &[u64] = include!("by_hash/idle_lds_reads.rs");

/// Whether the program in `c` is one of [`IDLE_LDS_READS`].
pub(super) fn idle_lds_reads(c: &Container) -> bool {
    idle_lds_reads_of(hash(c))
}

fn idle_lds_reads_of(h: u64) -> bool {
    IDLE_LDS_READS.contains(&h)
}

/// Programs that are one console wave per group and keep wave-uniform data in VGPRs: the
/// lowering asks [`super::alike`] what every lane of the console wave holds alike and which
/// blocks the wave reaches together, instead of the plainer `lower::lane_uniform` and
/// `lower::all_lane_blocks`. A first-lane read of a value alike in every lane is then the
/// lane's own value (no exchange), and a branch on such values is one the wave takes
/// together (the two host waves can meet behind it).
const ALIKE: &[u64] = include!("by_hash/alike.rs");

/// Programs whose LDS is read and written in one lane-branch region that only lanes of one
/// half of the console wave enter (`lower::lds_meetings` with the lane's number): one host wave
/// holds all of them, and the halves meet before and after the region.
const HALF_WAVE_LDS: &[u64] = include!("by_hash/half_wave_lds.rs");

/// Programs whose lane reads (`v_readlane_b32` at a lane of the other host wave, in a block
/// every lane runs) that stand together in one block share their two group barriers, one LDS
/// dword each (`Lower::lane_reads`).
const BATCHED_LANE_READS: &[u64] = include!("by_hash/batched_lane_reads.rs");

/// Programs that load a 4-dword buffer view from their table only to read its record count
/// (dword 2) as a number, and use the view for nothing else (`Lower::descriptor_data`): the
/// count is the host view's size over the stride of the program's used-resource entry, as for
/// a view an instruction uses.
const COUNTED_VIEWS: &[u64] = include!("by_hash/counted_views.rs");

/// Programs whose immediate sampler is one of two constants by the branch the wave took
/// (`Lower::chosen_samplers`): each constant gets a static sampler of its own, the sample is made
/// with each at the same place and coordinates, and each channel is taken from the sample of the
/// edge the wave came into the join by. The host has no sampler handle that control flow picks
/// (neither a phi nor a select of handles), so the program does not translate otherwise. What
/// the console code does, and the places of each program: with the entries.
const CHOSEN_SAMPLERS: &[u64] = include!("by_hash/chosen_samplers.rs");

/// Programs of several console waves per group, on a host of 32-lane waves, whose LDS needs no
/// barrier beyond the console's own when each host wave runs as a wave of its own (local waves,
/// `lower::with_local_waves`): between two of the console's `s_barrier`s, every LDS dword that
/// one lane writes and another lane reads is touched only by atomics, or by one lane alone. The
/// two host waves of a console wave then keep every order the program relies on without the
/// group barriers a console wave split in two otherwise gets before its LDS accesses
/// (`lower::lds_meetings`), and the wave-wide values are the allocation idiom's, whose
/// reservation may be an atomic add on a counter in LDS (`lower::wave_local`), shared by the
/// whole group as a buffer counter is by every group. These programs' local waves reserve no
/// exchange dwords. (The host waves' own count, `wave_base`, keeps its barrier in the prologue.)
///
/// The number is the LDS the program's own arrays take, in dwords (the console allocates in
/// 512-byte steps): the dword the host waves count themselves with (`wave_base`) goes after it,
/// inside the 32 KiB a host group may have. Every form of the program gets its LDS cut to that
/// number, so the program must not reach past it: say in the entry what bounds its addresses.
const OWN_BARRIERS: &[(u64, u32)] = include!("by_hash/own_barriers.rs");

/// Pixel programs whose unordered views are all rasterizer ordered on the console (its
/// primitive-ordered section, which waits for the earlier overlapping waves before it reads
/// and writes them): every UAV handle of the program is declared rasterizer ordered
/// (`Shader::heap_handle`). What in the console code shows which views the section orders:
/// with the entries.
const ORDERED_VIEWS: &[u64] = include!("by_hash/ordered_views.rs");

/// Compute programs whose LDS atomic adds (`ds_add_u32`, `ds_add_rtn_u32`) are emitted as a
/// compare-exchange loop on the dword (`lower::Lower::lds_exchanged_add`) instead of an
/// `atomicrmw add`: the same value stored, the same old value returned, for a host driver that
/// refuses the pipeline of the program with the atomic add. What the program adds and what
/// the driver refuses: with the entries.
const EXCHANGED_ADDS: &[u64] = include!("by_hash/exchanged_adds.rs");

/// Programs whose scalar buffer reads (`s_buffer_load_dword*`) of a table's SRV at an offset
/// the code computes must stop at the title's view (`Lower::smem`): each such entry is taken
/// as a slot alone (`HostShader::slot_views`), so the host binds a raw view with the title's
/// bounds and D3D12 gives zero past it, as the console's range check does. Elsewhere the
/// entry may be served from the whole-heap view (`BYTES_IN_HEAP`), which keeps the view's
/// start but not its end. What the program reads past its view: with the entries.
const BOUNDED_SCALAR_READS: &[u64] = include!("by_hash/bounded_scalar_reads.rs");

/// Programs whose point samples through an immediate sampler that rounds (truncation bit clear)
/// move their coordinates up by 1/512 of a texel, half the 1/256 grid read back on PC RDNA2 (the
/// console's own is not measured), so the host reads the texel that grid rounds to at an edge
/// (`lower`, `point_rounds`). Each entry's comment says which samples read at texel edges and
/// what reading the texel before them breaks.
const ROUNDED_POINT_SAMPLES: &[u64] = include!("by_hash/rounded_point_samples.rs");

/// The lowering details switched on for one program. The default switches nothing on.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct Lowering {
    /// [`ALIKE`].
    pub alike: bool,
    /// [`HALF_WAVE_LDS`].
    pub halves: bool,
    /// [`BATCHED_LANE_READS`].
    pub batch: bool,
    /// [`COUNTED_VIEWS`].
    pub counted: bool,
    /// [`CHOSEN_SAMPLERS`].
    pub chosen_samplers: bool,
    /// [`OWN_BARRIERS`]: the dwords of LDS the program's own arrays take.
    pub own_barriers: Option<u32>,
    /// [`ORDERED_VIEWS`].
    pub ordered_views: bool,
    /// [`EXCHANGED_ADDS`].
    pub exchanged_adds: bool,
    /// [`BOUNDED_SCALAR_READS`].
    pub bounded_scalar_reads: bool,
    /// [`ROUNDED_POINT_SAMPLES`].
    pub rounded_points: bool,
    /// Table view containing a scalar unsigned UAV: user-data index and table dword.
    pub uint_buffer: Option<(u8, u32)>,
}

/// The lowering details of the program in `c`.
pub(super) fn lowering(c: &Container) -> Lowering {
    #[cfg(test)]
    if let Some(l) = TEST_LOWERING.get() {
        return l;
    }
    lowering_of(hash(c))
}

#[cfg(test)]
thread_local! {
    /// What [`lowering`] gives every program on this thread instead ([`set_test_lowering`]).
    static TEST_LOWERING: std::cell::Cell<Option<Lowering>> = const { std::cell::Cell::new(None) };
}

/// Makes [`lowering`] give `l` for every program on this thread (None: by hash again); returns
/// what held before.
#[cfg(test)]
pub(super) fn set_test_lowering(l: Option<Lowering>) -> Option<Lowering> {
    TEST_LOWERING.replace(l)
}

fn lowering_of(h: u64) -> Lowering {
    Lowering {
        alike: ALIKE.contains(&h),
        halves: HALF_WAVE_LDS.contains(&h),
        batch: BATCHED_LANE_READS.contains(&h),
        counted: COUNTED_VIEWS.contains(&h),
        chosen_samplers: CHOSEN_SAMPLERS.contains(&h),
        own_barriers: OWN_BARRIERS.iter().find(|e| e.0 == h).map(|e| e.1),
        ordered_views: ORDERED_VIEWS.contains(&h),
        exchanged_adds: EXCHANGED_ADDS.contains(&h),
        bounded_scalar_reads: BOUNDED_SCALAR_READS.contains(&h),
        rounded_points: ROUNDED_POINT_SAMPLES.contains(&h),
        // The shadow and raster classifiers access packed tile flags through R32_UINT.
        uint_buffer: matches!(h, 0x9991e29feaa26e3e | 0x67353810417f6c19 | 0x4e9b58cc637d9272)
            .then_some((4, 480)),
    }
}

thread_local! {
    /// The lowering details of the program being emitted on this thread ([`enter_lowering`]).
    static LOWERING: std::cell::Cell<Lowering> =
        const { std::cell::Cell::new(Lowering {
            alike: false,
            halves: false,
            batch: false,
            counted: false,
            chosen_samplers: false,
            own_barriers: None,
            ordered_views: false,
            exchanged_adds: false,
            bounded_scalar_reads: false,
            rounded_points: false,
            uint_buffer: None,
        }) };
}

/// Restores the details that held before [`enter_lowering`] when dropped.
pub(super) struct EnteredLowering(Lowering);

impl Drop for EnteredLowering {
    fn drop(&mut self) {
        LOWERING.set(self.0);
    }
}

/// Makes `l` the current details on this thread until the result is dropped: the lowering
/// reads them ([`current_lowering`]) for every form of the program it tries.
pub(super) fn enter_lowering(l: Lowering) -> EnteredLowering {
    EnteredLowering(LOWERING.replace(l))
}

/// The lowering details of the program being emitted on this thread; none outside
/// [`enter_lowering`].
pub(super) fn current_lowering() -> Lowering {
    LOWERING.get()
}

/// Programs whose stripped forms (`ir::without_early_outs`, `ir::without_skips`, alone or under
/// the wave-wide branches) keep each `s_cbranch_execz` they leave out as a mark, and keep a wave
/// that has no lane left there from what the console does not run behind it (`ir::gone_on`,
/// `lower::Lower::gone`): at an early-out it ends; behind a skip it loads and stores nothing and
/// leaves every loop at its next test. What in the console code asks for it: with the entries.
///
/// Keyed by hash so that no other program reaches the code: CS_ClusterLightsWorldSpace
/// (d3e5b737ea7cc150), whose APPROXIMATE local-waves form also leaves early-outs out, chose
/// another form with it and stays as it was.
pub(super) const STRIPPED_GONE: &[u64] = include!("by_hash/stripped_gone.rs");

/// Whether the program in `c` is one of [`STRIPPED_GONE`].
pub(super) fn stripped_gone(c: &Container) -> bool {
    stripped_gone_of(hash(c))
}

fn stripped_gone_of(h: u64) -> bool {
    STRIPPED_GONE.contains(&h)
}

/// The hash `c` is known by, as a number (its 16 hex digits).
pub(super) fn hash(c: &Container) -> u64 {
    let h = blake3::hash(c.raw);
    u64::from_be_bytes(h.as_bytes()[..8].try_into().expect("8 bytes"))
}

/// The rule for the program in `c`, if it has one.
pub(super) fn rule(c: &Container) -> Option<Rule> {
    rule_of(hash(c))
}

fn rule_of(h: u64) -> Option<Rule> {
    rule_with(h, local_shadow_classifier(), resolve_volumetrics_whole())
}

/// [`rule_of`] with the two switches given.
fn rule_with(h: u64, classifier: bool, volumetrics: bool) -> Option<Rule> {
    if h == LOCAL_SHADOW_CLASSIFIER && classifier {
        return Some(Rule::WaveWide);
    }
    if h == RESOLVE_VOLUMETRICS && volumetrics {
        return Some(Rule::WaveWide);
    }
    WHOLE.iter().find(|e| e.0 == h).map(|e| e.1)
}

/// `shadowmask:CS_RTConstantCostShadowsTileClassificationNormalCones` (`_ade1dbeb`): one console
/// wave a block of 8 x 8 tiles of 16 x 16 pixels. It decides per tile whether a local light's
/// shadow is traced or taken flat, builds the trace passes' tile lists and writes the per-light
/// grid they and the light passes read. The wave-wide values are `s_bcnt1_i32_b64` of lane masks
/// at 0x29a8, 0x2ab0, 0x2b48, 0x2c48, 0x2ce0, 0x2d90 and 0x2e60. As two host waves of 32 lanes
/// each 8 x 4 half decided for itself: flat 16-pixel blocks in horizontal bands in the shadows
/// of lamps and car lights. [`Rule::WaveWide`] unless `LARP_LOCAL_SHADOW_CLASSIFIER=0`; tried
/// first, the translation goes on as before when it does not take. larpcity/larp PR #2941
/// (BenjaminEmag), also in `RicerBoy/DropItLikeItsHot` 3cce948, GPL-3.0-or-later.
const LOCAL_SHADOW_CLASSIFIER: u64 = 0x2620_6188_6907_2a85;

fn local_shadow_classifier() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("LARP_LOCAL_SHADOW_CLASSIFIER").is_none_or(|v| v != "0"))
}

/// `sr_tracing:CS_ResolveVolumetrics` (`_a82a83f4`; 8 x 8 x 1, one console wave a tile): the
/// volumetrics (fog, sky haze) resolved to the screen. 0x2280 to 0x22d0 OR the lanes' fog-volume
/// mask words over the wave (`s_or_saveexec_b64 s[8:9], -1`, a DPP `v_or_b32`,
/// `v_permlanex16_b32`, `v_readlane_b32` of lanes 32 and 0), and 0x2314 on walks the OR's bits
/// (`s_ff1_i32_b32`) blending each volume. On a host of 32-lane waves each 8 x 4 half of a
/// tile ORs its own masks (the program a host of that kind takes only in an approximate form).
/// [`Rule::WaveWide`] with `LARP_RESOLVE_VOLUMETRICS_WHOLE=1`, off with `=0`; unset it follows
/// [`RESOLVE_VOLUMETRICS_DEFAULT`]. `RicerBoy/DropItLikeItsHot` 3cce948 has it as an opt-in
/// ("ours"), GPL-3.0-or-later.
const RESOLVE_VOLUMETRICS: u64 = 0x89ed_0b98_1f99_573c;

/// What `LARP_RESOLVE_VOLUMETRICS_WHOLE` unset means: off until a run compares the sky and the
/// fog with it (the volumetric fog blocks of G07).
const RESOLVE_VOLUMETRICS_DEFAULT: bool = false;

fn resolve_volumetrics_whole() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| resolve_volumetrics_from(std::env::var_os("LARP_RESOLVE_VOLUMETRICS_WHOLE").as_deref()))
}

fn resolve_volumetrics_from(value: Option<&std::ffi::OsStr>) -> bool {
    match value {
        Some(v) if v == "1" => true,
        Some(v) if v == "0" => false,
        _ => RESOLVE_VOLUMETRICS_DEFAULT,
    }
}

/// [`rules_for`] of a program no table names.
pub const NO_RULES: [u8; 32] = [0; 32];

fn scoped_digest(cell: &'static std::sync::OnceLock<[u8; 32]>, text: &'static str) -> &'static [u8; 32] {
    cell.get_or_init(|| *blake3::hash(text.as_bytes()).as_bytes())
}

fn scoped_rayquery_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_RAYQUERY)
}

fn scoped_alike_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_ALIKE)
}

fn scoped_own_bits_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_OWN_BITS)
}

fn scoped_sites_plan_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_SITES_PLAN)
}

fn scoped_pairs_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_PAIRS)
}

fn scoped_intersect_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_INTERSECT)
}

fn scoped_perm_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_PERM)
}

fn scoped_counted_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_COUNTED)
}

fn scoped_uniform_rfl_digest() -> &'static [u8; 32] {
    static DIGEST: std::sync::OnceLock<[u8; 32]> = std::sync::OnceLock::new();
    scoped_digest(&DIGEST, crate::SCOPED_UNIFORM_RFL)
}

pub(super) fn tag13_gate(program: &crate::native::NativeProgram, host_wave32: bool) -> bool {
    host_wave32
        && program.wave64
        && matches!(
            program.io,
            crate::native::StageIo::Cs(cs) if cs.threads.iter().product::<u32>() > 32
        )
}

/// The rules by hash and optional subsystem sources that apply to `container`,
/// as one digest (tags 1–7 for rules/tables, and tags 11–17 for scoped
/// subsystems: `rayquery.rs` + `sites/plan.rs` for `sites`, `alike.rs` for
/// `ALIKE`, `own_bits.rs` for wave64 CS > 32 threads on wave32 hosts,
/// `bitcode/pairs.rs` for `Rule::LanePairs` on wave64 CS targeting wave32,
/// `intersect.rs` for BVH ops, `lower/perm.rs` for `v_perm_b32`/`v_movrel*`,
/// and `counted.rs` for backward branches); [`NO_RULES`] when none applies.
pub fn rules_for(container: &[u8]) -> [u8; 32] {
    let Ok(c) = Container::parse(container) else {
        return NO_RULES;
    };
    let h = hash(&c);
    let program = super::translated_program(&c).ok();
    let r = rules(&c);
    rules_digest(
        h,
        program.as_ref(),
        r,
        super::host_uses_wave32(),
        #[cfg(test)]
        None,
    )
}

/// Whether a rule of this module names the program in `c`: a rule by hash ([`rule`]), table
/// rows ([`rules`]) or lowering details ([`lowering`]). Family-wide lowerings (`LARP_EXEC_LOAD_SKIPS`)
/// leave such programs to their own rules.
pub(super) fn names_program(c: &Container) -> bool {
    rule(c).is_some() || rules(c) != Rules::default() || lowering(c) != Lowering::default()
}

fn rules_digest(
    h: u64,
    program: Option<&crate::native::NativeProgram>,
    r: Rules,
    host_wave32: bool,
    #[cfg(test)] tags: Option<&mut Vec<u64>>,
) -> [u8; 32] {
    rules_digest_with_scoped(
        h,
        program,
        r,
        host_wave32,
        scoped_rayquery_digest(),
        scoped_sites_plan_digest(),
        scoped_alike_digest(),
        scoped_own_bits_digest(),
        scoped_pairs_digest(),
        scoped_intersect_digest(),
        scoped_perm_digest(),
        scoped_counted_digest(),
        scoped_uniform_rfl_digest(),
        #[cfg(test)]
        tags,
    )
}

#[allow(clippy::too_many_arguments)]
fn rules_digest_with_scoped(
    h: u64,
    program: Option<&crate::native::NativeProgram>,
    r: Rules,
    host_wave32: bool,
    scoped_rayquery: &[u8; 32],
    scoped_sites_plan: &[u8; 32],
    scoped_alike: &[u8; 32],
    scoped_own_bits: &[u8; 32],
    scoped_pairs: &[u8; 32],
    scoped_intersect: &[u8; 32],
    scoped_perm: &[u8; 32],
    scoped_counted: &[u8; 32],
    scoped_uniform_rfl: &[u8; 32],
    #[cfg(test)] mut tags: Option<&mut Vec<u64>>,
) -> [u8; 32] {
    let mut f = Feed(blake3::Hasher::new());
    let mut any = false;
    macro_rules! push_tag {
        ($tag:expr) => {{
            f.u64($tag);
            #[cfg(test)]
            if let Some(log) = tags.as_deref_mut() {
                log.push($tag);
            }
        }};
    }
    // [`CODE`], by the code of the program `translate` builds from
    // (`NativeProgram::patched_code`), on this host
    for rule in program.into_iter().flat_map(|p| code_rules(&p.code)) {
        let Code { len, fnv, from, to, words, every_host } = rule;
        push_tag!(1);
        f.usize(*len);
        f.u64(*fnv);
        f.usize(*from);
        f.usize(*to);
        f.list(words, |f, &w| f.u32(w));
        f.bool(*every_host);
        any = true;
    }
    // [`LDS_BYTES`], by the same code (`LARP_GI_ULTRA_REFLECT_FIX`, on unless `=0`)
    if let Some(bytes) = program.and_then(|p| lds_rule(&p.code)) {
        f.u64(0x4c44_535f_4259_5445); // "LDS_BYTE"
        f.u32(bytes);
        any = true;
    }
    // [`TABLE`], by the code's key
    if r != Rules::default() {
        let Rules { swizzle_exec, unread } = r;
        push_tag!(2);
        f.bool(swizzle_exec);
        f.list(unread, |f, u| {
            let Unread { join, from, regs } = u;
            f.usize(*join);
            f.usize(*from);
            f.list(regs, |f, &r| f.reg(r));
        });
        any = true;
    }
    // [`WHOLE`]
    if let Some(rule) = rule_of(h) {
        push_tag!(3);
        f.u64(match rule {
            Rule::WaveWide => 0,
            Rule::LanePairs => 1,
            Rule::ConsoleBranches => 2,
            Rule::WaveWideMade => 3,
            Rule::LocalWaves => 4,
        });
        any = true;
    }
    // the lowering lists
    let l = lowering_of(h);
    if l != Lowering::default() {
        let Lowering {
            alike, halves, batch, counted, chosen_samplers, own_barriers, ordered_views, exchanged_adds,
            bounded_scalar_reads, rounded_points, uint_buffer,
        } = l;
        push_tag!(4);
        for on in [alike, halves, batch, counted, chosen_samplers] {
            f.bool(on);
        }
        match own_barriers {
            None => f.u64(0),
            Some(dwords) => {
                f.u64(1);
                f.u32(dwords);
            }
        }
        f.bool(ordered_views);
        f.bool(exchanged_adds);
        if let Some((user_data, dword)) = uint_buffer {
            f.u64(8);
            f.u64(u64::from(user_data));
            f.u32(dword);
        }
        // Only when on, so that the digest of every program the list does not name stays
        // as it was.
        if bounded_scalar_reads {
            f.u64(9);
        }
        // (likewise only when on; its own marker, so a program on one list never
        // digests as a program on the other)
        if rounded_points {
            f.u64(10);
        }
        any = true;
    }
    if idle_lds_reads_of(h) {
        push_tag!(5);
        any = true;
    }
    if stripped_gone_of(h) {
        push_tag!(6);
        any = true;
    }
    // (tag 7 + tag 11 for scoped `emit/rayquery.rs` and `emit/sites/plan.rs`)
    let has_site = super::sites::feed(h, &mut f);
    if has_site {
        #[cfg(test)]
        if let Some(log) = tags.as_deref_mut() {
            log.push(7);
        }
        push_tag!(11);
        f.bytes(scoped_rayquery);
        f.bytes(scoped_sites_plan);
        any = true;
    }
    if l.alike {
        push_tag!(12);
        f.bytes(scoped_alike);
        any = true;
    }
    if program.is_some_and(|p| tag13_gate(p, host_wave32)) {
        push_tag!(13);
        f.bytes(scoped_own_bits);
        any = true;
    }
    if host_wave32
        && rule_of(h) == Some(Rule::LanePairs)
        && program.is_none_or(|p| p.stage == crate::native::HwStage::Cs && p.wave64)
    {
        push_tag!(14);
        f.bytes(scoped_pairs);
        any = true;
    }
    let features = program.map_or(crate::gfx10::CodeFeatures::ALL, |p| {
        crate::gfx10::scan_features(&p.patched_code())
    });
    if features.bvh {
        push_tag!(15);
        f.bytes(scoped_intersect);
        any = true;
    }
    if features.perm_or_indexed_vgpr {
        push_tag!(16);
        f.bytes(scoped_perm);
        any = true;
    }
    if features.backward_branch || has_site {
        push_tag!(17);
        f.bytes(scoped_counted);
        any = true;
    }
    if features.readfirstlane
        && program.is_none_or(|p| p.stage == crate::native::HwStage::Cs && p.wave64)
    {
        push_tag!(18);
        f.bytes(scoped_uniform_rfl);
        any = true;
    }
    if let Some(list) = probe_list(h) {
        push_tag!(19);
        let (kind, pc) = match list {
            ProbeList::Pack(pc) => (0, pc),
            ProbeList::Trace => (1, 0x84),
            ProbeList::Miss => (2, 0xd8),
            ProbeList::Resolve(pc) => (3, pc),
        };
        f.u64(kind);
        f.usize(pc);
        any = true;
    }
    if any { *f.0.finalize().as_bytes() } else { NO_RULES }
}

/// The encoding [`rules_for`] digests: every number as 8 bytes little-endian, a list with its
/// length first, a choice by a number of its own.
pub(super) struct Feed(blake3::Hasher);

impl Feed {
    pub(super) fn u64(&mut self, v: u64) {
        self.0.update(&v.to_le_bytes());
    }

    pub(super) fn usize(&mut self, v: usize) {
        self.u64(v as u64);
    }

    pub(super) fn u32(&mut self, v: u32) {
        self.u64(u64::from(v));
    }

    pub(super) fn u8(&mut self, v: u8) {
        self.u64(u64::from(v));
    }

    pub(super) fn bool(&mut self, v: bool) {
        self.u64(u64::from(v));
    }

    pub(super) fn reg(&mut self, r: Reg) {
        match r {
            Reg::S(n) => {
                self.u64(0);
                self.u8(n);
            }
            Reg::Scc => self.u64(1),
            Reg::V(n) => {
                self.u64(2);
                self.u8(n);
            }
        }
    }

    pub(super) fn list<T>(&mut self, items: &[T], mut each: impl FnMut(&mut Self, &T)) {
        self.usize(items.len());
        for item in items {
            each(self, item);
        }
    }

    pub(super) fn bytes(&mut self, v: &[u8]) {
        self.usize(v.len());
        self.0.update(v);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ALL: GiUltra = GiUltra { reflect: true, probes: true };
    const NONE: GiUltra = GiUltra { reflect: false, probes: false };

    /// Each program [`ROUNDED_POINT_SAMPLES`] names gets the move in its lowering details, and
    /// a program it does not name does not.
    #[test]
    fn rounded_point_samples_reach_the_lowering() {
        assert!(!ROUNDED_POINT_SAMPLES.is_empty());
        for &h in ROUNDED_POINT_SAMPLES {
            assert!(lowering_of(h).rounded_points, "{h:016x}");
        }
        assert!(!lowering_of(0).rounded_points);
    }

    /// The two programs the wave-wide switches name (G07): each gets [`Rule::WaveWide`] with its
    /// switch on and no rule with it off, no other program changes with either, and neither is
    /// in [`WHOLE`] (a switch off would then not turn the rule off).
    #[test]
    fn wave_wide_switches_apply_to_exactly_their_programs() {
        for h in [LOCAL_SHADOW_CLASSIFIER, RESOLVE_VOLUMETRICS] {
            assert!(!WHOLE.iter().any(|e| e.0 == h), "{h:016x}");
        }
        assert_eq!(LOCAL_SHADOW_CLASSIFIER, 0x2620618869072a85);
        assert_eq!(RESOLVE_VOLUMETRICS, 0x89ed0b981f99573c);
        assert_eq!(rule_with(LOCAL_SHADOW_CLASSIFIER, true, false), Some(Rule::WaveWide));
        assert_eq!(rule_with(LOCAL_SHADOW_CLASSIFIER, false, true), None);
        assert_eq!(rule_with(RESOLVE_VOLUMETRICS, false, true), Some(Rule::WaveWide));
        assert_eq!(rule_with(RESOLVE_VOLUMETRICS, true, false), None);
        for (classifier, volumetrics) in [(false, false), (true, true), (true, false), (false, true)] {
            for &(h, rule) in WHOLE {
                assert_eq!(rule_with(h, classifier, volumetrics), Some(rule), "{h:016x}");
            }
            assert_eq!(rule_with(0x1234, classifier, volumetrics), None);
        }
    }

    #[test]
    fn resolve_volumetrics_switch_follows_its_value_then_the_default() {
        use std::ffi::OsStr;
        assert_eq!(resolve_volumetrics_from(None), RESOLVE_VOLUMETRICS_DEFAULT);
        assert!(resolve_volumetrics_from(Some(OsStr::new("1"))));
        assert!(!resolve_volumetrics_from(Some(OsStr::new("0"))));
        assert_eq!(resolve_volumetrics_from(Some(OsStr::new("yes"))), RESOLVE_VOLUMETRICS_DEFAULT);
    }

    #[test]
    fn screen_probe_resolvers_have_sorted_keys_and_scoped_rules() {
        assert_eq!(PROBE_RESOLVERS.len(), 340);
        assert!(PROBE_RESOLVERS.windows(2).all(|p| p[0].0 < p[1].0));
        for &(hash, pc) in PROBE_RESOLVERS {
            assert_eq!(probe_list(hash), Some(ProbeList::Resolve(pc)));
            let mut tags = vec![];
            let _ = rules_digest(hash, None, Rules::default(), true, Some(&mut tags));
            assert!(tags.contains(&19));
        }
        assert_eq!(probe_list(0x44a9625f01769f33), None);
    }

    /// Each program once per table: of a hash [`TABLE`], [`WHOLE`] or [`OWN_BARRIERS`] names
    /// twice only the first entry would be read, and a list that names one twice holds a copy
    /// meant for another program. ([`CODE`] may hold several stretches of one program's code.)
    /// Only PROBE_RESOLVERS relies on sorted keys (checked separately).
    #[test]
    fn tables_name_each_program_once() {
        let tables: [(&str, Vec<u64>); 15] = [
            ("PROBE_RESOLVERS", PROBE_RESOLVERS.iter().map(|e| e.0).collect()),
            ("TABLE", TABLE.iter().map(|e| e.0).collect()),
            ("WHOLE", WHOLE.iter().map(|e| e.0).collect()),
            ("OWN_BARRIERS", OWN_BARRIERS.iter().map(|e| e.0).collect()),
            ("IDLE_LDS_READS", IDLE_LDS_READS.to_vec()),
            ("ALIKE", ALIKE.to_vec()),
            ("HALF_WAVE_LDS", HALF_WAVE_LDS.to_vec()),
            ("BATCHED_LANE_READS", BATCHED_LANE_READS.to_vec()),
            ("COUNTED_VIEWS", COUNTED_VIEWS.to_vec()),
            ("CHOSEN_SAMPLERS", CHOSEN_SAMPLERS.to_vec()),
            ("ORDERED_VIEWS", ORDERED_VIEWS.to_vec()),
            ("EXCHANGED_ADDS", EXCHANGED_ADDS.to_vec()),
            ("BOUNDED_SCALAR_READS", BOUNDED_SCALAR_READS.to_vec()),
            ("ROUNDED_POINT_SAMPLES", ROUNDED_POINT_SAMPLES.to_vec()),
            ("STRIPPED_GONE", STRIPPED_GONE.to_vec()),
        ];
        for (name, table) in tables {
            let mut seen = std::collections::HashSet::new();
            let twice: Vec<String> = table
                .iter()
                .filter(|&&h| !seen.insert(h))
                .map(|h| format!("{h:016x}"))
                .collect();
            assert!(twice.is_empty(), "{name} names {twice:?} more than once");
        }
    }

    /// An entry of [`LDS_BYTES`] goes with code [`GI_ULTRA_REFLECT`] replaces on every host (the
    /// header's LDS is right for the title's own code), in a header's 512-byte steps and inside the
    /// 32 KiB a host group may have; no other table replaces code in those programs, and the
    /// rules' stretches lie inside their program and apart from each other.
    #[test]
    fn gi_ultra_lds_bytes_go_with_its_replaced_code() {
        for &(len, fnv, bytes) in LDS_BYTES {
            assert!(
                GI_ULTRA_REFLECT.iter().any(|r| r.len == len && r.fnv == fnv && r.every_host),
                "{len} bytes, {fnv:#018x}: LDS for code no rule of GI_ULTRA_REFLECT replaces on every host"
            );
            assert!(bytes.is_multiple_of(512) && bytes <= 32 * 1024, "{fnv:#018x}: {bytes} bytes of LDS");
            assert_eq!(LDS_BYTES.iter().filter(|e| e.0 == len && e.1 == fnv).count(), 1);
        }
        for r in CODE {
            assert!(
                !GI_ULTRA_REFLECT.iter().any(|g| g.len == r.len && g.fnv == r.fnv),
                "{:#018x}: another table replaces code in a GI Ultra program",
                r.fnv
            );
        }
        for (i, a) in GI_ULTRA_REFLECT.iter().enumerate() {
            assert!(a.every_host, "{:#x}", a.from);
            assert!(a.from < a.to && a.to <= a.len && a.from % 4 == 0 && a.to % 4 == 0, "{:#x}", a.from);
            assert!(a.words.len() * 4 <= a.to - a.from, "{:#018x} at {:#x}: too many words", a.fnv, a.from);
            for b in &GI_ULTRA_REFLECT[i + 1..] {
                assert!(
                    a.fnv != b.fnv || a.to <= b.from || b.to <= a.from,
                    "{:#018x}: {:#x} and {:#x} overlap",
                    a.fnv,
                    a.from,
                    b.from
                );
            }
        }
        let code = vec![0u8; 8512];
        assert_eq!(lds_rule_in(&code, true), None, "an unlisted program of a listed length");
        assert_eq!(lds_rule_in(&code, false), None);
    }

    /// [`GI_ULTRA_PROBES`] has rules for exactly its two programs, under its own switch alone, and
    /// no other table replaces code in them. A stretch lies inside the code or starts right behind
    /// it, its words fit, and no two of a program overlap.
    #[test]
    fn gi_ultra_probe_rules_are_for_their_two_programs() {
        let programs = [(488960, 0xcd23_0f7c_c5d9_725e, 6), (333760, 0x8631_d364_a1b0_2e46, 2)];
        assert_eq!(GI_ULTRA_PROBES.len(), 8);
        for (len, fnv, n) in programs {
            let rules = |on| code_rules_keyed(len, fnv, on, ShadowAtlasForm::Console).count();
            assert_eq!(rules(ALL), n);
            assert_eq!(rules(GiUltra { reflect: false, probes: true }), n);
            assert_eq!(rules(GiUltra { reflect: true, probes: false }), 0, "{fnv:#018x}: rules of another table");
            assert_eq!(rules(NONE), 0);
            assert_eq!(code_rules_keyed(len, fnv ^ 1, ALL, ShadowAtlasForm::Console).count(), 0);
        }
        for (i, r) in GI_ULTRA_PROBES.iter().enumerate() {
            let at = format!("{:#018x} at {:#x}", r.fnv, r.from);
            assert!(r.every_host, "{at}");
            assert!(r.from < r.to && r.from % 4 == 0 && r.to % 4 == 0, "{at}");
            assert!(r.to <= r.len || r.from == r.len, "{at}: neither in the code nor right behind it");
            assert!(r.words.len() * 4 <= r.to - r.from, "{at}: too many words");
            for b in &GI_ULTRA_PROBES[i + 1..] {
                assert!(r.fnv != b.fnv || r.to <= b.from || b.to <= r.from, "{at}: overlaps {:#x}", b.from);
            }
        }
    }

    /// The stretch behind a program's end is reached from the place it stands in for and leads back
    /// to the instruction after it: in a program of the same length that does nothing else, the
    /// decoder walks the jump, the stretch and the way back, and from there to the end.
    #[test]
    fn gi_ultra_probe_stretches_behind_the_end_lead_back() {
        use crate::gfx10::{Flow, control, decode};
        for (len, fnv, from, back) in
            [(488960, 0xcd23_0f7c_c5d9_725e, 0x2f8, 0x34c), (333760, 0x8631_d364_a1b0_2e46, 0xc50, 0xc68)]
        {
            let mut code: Vec<u8> = S_NOP.to_le_bytes().repeat(len / 4);
            code[len - 4..].copy_from_slice(&0xBF81_0000u32.to_le_bytes()); // s_endpgm
            for rule in code_rules_keyed(len, fnv, ALL, ShadowAtlasForm::Console) {
                apply(&mut code, rule);
            }
            let list = decode(&code).unwrap();
            let jumps: Vec<(usize, usize)> = list
                .iter()
                .enumerate()
                .filter(|(_, i)| i.name() == Some("s_setpc_b64"))
                .map(|(n, i)| match control(i, code.len(), |at| list[..n].iter().rfind(|b| b.offset < at)).unwrap() {
                    Flow::Jump(to) => (i.offset, to),
                    flow => panic!("{:#x}: {flow:?}", i.offset),
                })
                .collect();
            assert_eq!(jumps, [(from + 16, len), (code.len() - 4, back)], "{fnv:#018x}");
            // nothing of what the jump goes over is left to run, and the rest of the program is
            assert!(!list.iter().any(|i| (from + 20..back).contains(&i.offset)));
            assert!(list.iter().any(|i| i.offset == back) && list.iter().any(|i| i.offset == len - 4));
            let last = list.last().unwrap();
            assert_eq!(last.offset + 4, code.len());
        }
    }

    #[test]
    fn gi_ultra_switch_words() {
        assert!(gi_ultra_fix_for(None), "on by default");
        for on in ["1", "on", "true", "yes", "", "garbage", " 1 "] {
            assert!(gi_ultra_fix_for(Some(on)), "{on:?}");
        }
        for off in ["0", "off", "OFF", "false", "No", " 0", "0 ", "0\r"] {
            assert!(!gi_ultra_fix_for(Some(off)), "{off:?}");
        }
    }

    /// With the switch off nothing of [`GI_ULTRA_REFLECT`] applies and, with it on, rules exist for
    /// exactly the four programs of the table (by length and FNV-1a of the code as stored): any other
    /// program, whatever its code, gets the same rules (none) either way, which is what keeps GI
    /// Low, Medium and High and every other program of the title as they are.
    #[test]
    fn gi_ultra_switch_touches_only_its_four_programs() {
        let mut keys: Vec<(usize, u64)> = GI_ULTRA_REFLECT.iter().map(|r| (r.len, r.fnv)).collect();
        keys.dedup();
        keys.sort_unstable();
        keys.dedup();
        assert_eq!(keys.len(), 4, "the four programs of GI Ultra's reflections");
        assert_eq!(LDS_BYTES.len(), 2);
        assert_eq!(
            keys,
            [
                (5504, 0x5760_82ff_a6c8_171c),
                (8512, 0x425f_4f8e_ab8c_7578),
                (9728, 0x4a91_3b36_d8c4_f41d),
                (14336, 0x0af3_8db4_05c5_9ec3)
            ]
        );
        for (len, fnv) in &keys {
            // A program of the key's length with other code is none of them.
            let other = vec![0xA5u8; *len];
            assert_ne!(code_key(&other), *fnv);
            assert_eq!(code_rules_in(&other, ALL, ShadowAtlasForm::Console).count(), 0, "{len}: rules for code that is not the program's");
            assert_eq!(code_rules_in(&other, NONE, ShadowAtlasForm::Console).count(), 0);
            // The program's own key: its rules with the switch on, none with it off.
            let on = code_rules_keyed(*len, *fnv, ALL, ShadowAtlasForm::Console).count();
            let n = GI_ULTRA_REFLECT.iter().filter(|r| r.len == *len && r.fnv == *fnv).count();
            assert!(n >= 8, "{len}: {n} rules");
            assert_eq!(on, n);
            assert_eq!(code_rules_keyed(*len, *fnv, GiUltra { reflect: false, probes: true }, ShadowAtlasForm::Console).count(), 0);
            assert!(!CODE.iter().any(|r| r.len == *len && r.fnv == *fnv));
        }
        // A replaced stretch stays inside the code and leaves the words of every other offset alone.
        let mut code = vec![0x11u8; 8512];
        let before = code.clone();
        // rules of the opaque resolve applied to a buffer of its length: only `from..to` ranges change
        for rule in GI_ULTRA_REFLECT.iter().filter(|r| r.len == 8512) {
            apply(&mut code, rule);
        }
        let changed: Vec<usize> = (0..code.len()).filter(|&i| code[i] != before[i]).collect();
        assert!(!changed.is_empty());
        for i in changed {
            assert!(
                GI_ULTRA_REFLECT.iter().any(|r| r.len == 8512 && (r.from..r.to).contains(&i)),
                "byte {i:#x} changed outside the rules' stretches"
            );
        }
    }

    /// The two switches of the atlas: on by default, off by `0`/`off`/`false`/`no`, and the lamp
    /// fix needs the layout.
    #[test]
    fn atlas_form_follows_the_two_switches() {
        use ShadowAtlasForm::{Console, Lamp, Layout};
        assert_eq!(shadow_atlas_form_from(None, None), Lamp);
        assert_eq!(shadow_atlas_form_from(Some("1"), Some("1")), Lamp);
        assert_eq!(shadow_atlas_form_from(None, Some("0")), Layout);
        assert_eq!(shadow_atlas_form_from(Some("on"), Some(" Off ")), Layout);
        for off in ["0", "off", "OFF", "false", "no", " 0 "] {
            assert_eq!(shadow_atlas_form_from(Some(off), None), Console, "{off:?}");
            assert_eq!(shadow_atlas_form_from(Some(off), Some("1")), Console, "{off:?}");
            assert_eq!(shadow_atlas_form_from(None, Some(off)), Layout, "{off:?}");
        }
        assert_eq!(shadow_atlas_form_from(Some(""), None), Lamp, "an empty value is not an off");
    }

    /// The writers' stretches of the atlas: of the same two programs in both forms, each stretch
    /// inside the code, the words fitting the bytes they replace, no two of a program overlapping,
    /// and the console's form replaces nothing.
    #[test]
    fn atlas_rules_are_well_formed_in_both_forms() {
        assert!(atlas_rules(ShadowAtlasForm::Console).is_empty());
        let keys = |set: &[Code]| {
            let mut k: Vec<(usize, u64)> = set.iter().map(|r| (r.len, r.fnv)).collect();
            k.sort_unstable();
            k.dedup();
            k
        };
        assert_eq!(keys(SHADOW_ATLAS_LAYOUT), keys(SHADOW_ATLAS_LINEAR));
        assert_eq!(keys(SHADOW_ATLAS_LAYOUT).len(), 2);
        for (name, set) in [("layout", SHADOW_ATLAS_LAYOUT), ("linear", SHADOW_ATLAS_LINEAR)] {
            for (i, r) in set.iter().enumerate() {
                let at = format!("{name} entry {i} ({:#x}..{:#x})", r.from, r.to);
                assert!(r.every_host, "{at}: the atlas must hold on every host");
                assert!(!r.words.is_empty() && r.from % 4 == 0 && r.to % 4 == 0 && r.from < r.to, "{at}");
                assert!(r.to <= r.len, "{at}: past the code ({})", r.len);
                assert!(r.words.len() * 4 <= r.to - r.from, "{at}: {} words do not fit", r.words.len());
                for o in &set[..i] {
                    assert!(
                        (o.len, o.fnv) != (r.len, r.fnv) || o.to <= r.from || r.to <= o.from,
                        "{at} overlaps {:#x}..{:#x}",
                        o.from,
                        o.to
                    );
                }
                // CODE holds nothing for the same programs
                assert!(!CODE.iter().any(|c| (c.len, c.fnv) == (r.len, r.fnv)), "{at}: CODE names it too");
            }
        }
    }

    /// The form a program's rules are taken in is the form's: the layout and linear sets
    /// differ in the stretches they replace, and the console's takes none.
    #[test]
    fn atlas_form_chooses_the_rules_of_a_program() {
        use ShadowAtlasForm::{Console, Lamp, Layout};
        let first = &SHADOW_ATLAS_LAYOUT[0];
        // a program of the key without the code itself cannot be built; the filter is the key
        let of = |form| {
            atlas_rules(form)
                .iter()
                .filter(|r| (r.len, r.fnv) == (first.len, first.fnv))
                .map(|r| (r.from, r.to, r.words.to_vec()))
                .collect::<Vec<_>>()
        };
        assert!(of(Console).is_empty());
        assert_ne!(of(Layout), of(Lamp));
        assert_eq!(of(Layout).len(), 2);
        assert_eq!(of(Lamp).len(), 1);
    }

    #[test]
    fn scoped_and_core_sources_are_disjoint_and_unparsed_rules_stay_empty() {
        let core = crate::sources();
        let scoped = crate::scoped_sources();
        let aux = crate::aux_sources();
        assert!(!core.is_empty());
        assert_eq!(scoped.len(), 9);
        assert_eq!(aux.len(), 6);
        assert!(aux.contains(&include_str!("bitcode/mesh_compute/gpu_tests.rs")));
        assert!(core.contains(&include_str!("bitcode/mesh_compute.rs")));
        for s in scoped {
            assert!(!core.contains(s), "scoped source leaked into core sources");
            assert!(!aux.contains(s), "scoped source overlapped aux sources");
        }
        for s in aux {
            assert!(!core.contains(s), "aux source leaked into core sources");
        }
        assert_eq!(rules_for(b"not-a-dxbc"), NO_RULES);
    }

    fn cs_program(wave64: bool, threads: [u32; 3]) -> crate::native::NativeProgram {
        crate::native::NativeProgram {
            stage: crate::native::HwStage::Cs,
            wave64,
            vgprs: 0,
            layout: Vec::new(),
            used: Vec::new(),
            io: crate::native::StageIo::Cs(crate::native::ComputeIo { rsrc2: 0, threads }),
            code: 0xBF81_0000u32.to_le_bytes().to_vec(),
        }
    }

    #[test]
    fn tag13_gate_respects_wave64_cs_threads_and_host() {
        const UNLISTED: u64 = 0xDEAD_BEEF_CAFE_0001;
        assert_eq!(rule_of(UNLISTED), None);
        for threads in [[64, 1, 1], [8, 8, 1], [128, 1, 1]] {
            let p = cs_program(true, threads);
            let mut tags = Vec::new();
            let d = rules_digest(UNLISTED, Some(&p), Rules::default(), true, Some(&mut tags));
            assert!(tags.contains(&13), "threads {threads:?} on wave32 host must emit tag 13");
            assert_ne!(d, NO_RULES);

            tags.clear();
            let d_off = rules_digest(UNLISTED, Some(&p), Rules::default(), false, Some(&mut tags));
            assert!(!tags.contains(&13), "wave64 host must not emit tag 13");
            assert_eq!(d_off, NO_RULES);
        }

        let small = cs_program(true, [32, 1, 1]);
        let mut tags = Vec::new();
        let d_small = rules_digest(UNLISTED, Some(&small), Rules::default(), true, Some(&mut tags));
        assert!(!tags.contains(&13));
        assert_eq!(d_small, NO_RULES);

        let w32 = cs_program(false, [64, 1, 1]);
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&w32), Rules::default(), true, Some(&mut tags));
        assert!(!tags.contains(&13));

        for stage in [crate::native::HwStage::Ps, crate::native::HwStage::Vs] {
            let mut gfx = cs_program(true, [64, 1, 1]);
            gfx.stage = stage;
            gfx.io = crate::native::StageIo::None;
            tags.clear();
            let _ = rules_digest(UNLISTED, Some(&gfx), Rules::default(), true, Some(&mut tags));
            assert!(!tags.contains(&13), "{stage:?} must not emit tag 13");
        }
    }

    #[test]
    fn tag13_includes_local_waves() {
        // `0x1aa247ed3653b616` has `Rule::LocalWaves` which falls back to `own_bits::find`.
        const H: u64 = 0x1aa247ed3653b616;
        assert_eq!(rule_of(H), Some(Rule::LocalWaves));
        let p = cs_program(true, [128, 1, 1]);
        let mut tags = Vec::new();
        let _ = rules_digest(H, Some(&p), Rules::default(), true, Some(&mut tags));
        assert!(tags.contains(&3));
        assert!(tags.contains(&13), "LocalWaves fallback must keep tag 13");
    }

    #[test]
    fn tag12_iff_alike() {
        let p = cs_program(true, [32, 1, 1]);
        let mut tags = Vec::new();
        let _ = rules_digest(ALIKE[0], Some(&p), Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&4));
        assert!(tags.contains(&12), "ALIKE entry must emit tag 12: {tags:?}");

        tags.clear();
        let _ = rules_digest(0xDEAD_BEEF_CAFE_0002, Some(&p), Rules::default(), false, Some(&mut tags));
        assert!(!tags.contains(&12));
    }

    #[test]
    fn tag11_iff_sites() {
        let h_site = super::super::sites::first_table_hash();
        let p = cs_program(false, [64, 1, 1]);
        let mut tags = Vec::new();
        let _ = rules_digest(h_site, Some(&p), Rules::default(), false, Some(&mut tags));
        assert!(
            tags.contains(&7) && tags.contains(&11) && tags.contains(&17),
            "sites entry must emit tags 7, 11, and 17: {tags:?}"
        );

        tags.clear();
        let _ = rules_digest(0xDEAD_BEEF_CAFE_0003, Some(&p), Rules::default(), false, Some(&mut tags));
        assert!(!tags.contains(&7) && !tags.contains(&11) && !tags.contains(&17));
    }

    #[test]
    fn tags_14_to_17_gate_by_rule_and_code_features() {
        let to_bytes = |words: &[u32]| -> Vec<u8> { words.iter().flat_map(|w| w.to_le_bytes()).collect() };
        const UNLISTED: u64 = 0xDEAD_BEEF_CAFE_0004;

        // Tag 14: Rule::LanePairs only on wave64 CS targeting wave32 host.
        let h_pairs = WHOLE
            .iter()
            .find(|(_, r)| *r == Rule::LanePairs)
            .expect("LanePairs rule entry")
            .0;
        let cs64 = cs_program(true, [64, 1, 1]);
        let mut tags = Vec::new();
        let _ = rules_digest(h_pairs, Some(&cs64), Rules::default(), true, Some(&mut tags));
        assert!(tags.contains(&14), "LanePairs wave64 CS on wave32 must emit tag 14: {tags:?}");
        tags.clear();
        let _ = rules_digest(h_pairs, Some(&cs64), Rules::default(), false, Some(&mut tags));
        assert!(!tags.contains(&14), "wave64 host must not emit tag 14: {tags:?}");

        // #132 also pairs the particle visibility loop. The scoped
        // source must follow it on Wave32, and stay out on Wave64.
        for host32 in [false, true] {
            tags.clear();
            let _ = rules_digest(0x369cbe906ea72764, Some(&cs64), Rules::default(), host32, Some(&mut tags));
            assert_eq!(tags.contains(&14), host32);
        }

        // Tag 15: BVH opcode (`image_bvh64_intersect_ray`: MIMG op 0xE7 => bit 7 in bit 0).
        let mut p_bvh = cs_program(false, [64, 1, 1]);
        p_bvh.code = to_bytes(&[0xF000_0000 | (0x67u32 << 18) | 1, 0x0000_0000, 0xBF81_0000]);
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&p_bvh), Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&15) && !tags.contains(&16) && !tags.contains(&17), "{tags:?}");

        // Tag 16: v_perm_b32 / v_movrel*.
        let mut p_perm = cs_program(false, [64, 1, 1]);
        p_perm.code = to_bytes(&[0xD400_0000 | (0x344 << 16), 0x0402_0000, 0xBF81_0000]);
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&p_perm), Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&16) && !tags.contains(&15) && !tags.contains(&17), "{tags:?}");

        // Tag 17: backward branch.
        let mut p_loop = cs_program(false, [64, 1, 1]);
        p_loop.code = to_bytes(&[0x0600_0200, 0xBF82_FFFE, 0xBF81_0000]);
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&p_loop), Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&17) && !tags.contains(&15) && !tags.contains(&16), "{tags:?}");

        // Tag 18: v_readfirstlane_b32 only on wave64 CS (both wave32 and wave64 hosts).
        let mut p_rfl64 = cs_program(true, [64, 1, 1]);
        p_rfl64.code = to_bytes(&[0x7E00_0000 | (4 << 17) | (0x02 << 9) | 256, 0xBF81_0000]);
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&p_rfl64), Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&18) && !tags.contains(&15) && !tags.contains(&16) && !tags.contains(&17), "{tags:?}");
        let mut p_rfl32 = cs_program(false, [64, 1, 1]);
        p_rfl32.code = p_rfl64.code.clone();
        tags.clear();
        let _ = rules_digest(UNLISTED, Some(&p_rfl32), Rules::default(), false, Some(&mut tags));
        assert!(!tags.contains(&18), "wave32 CS must not emit tag 18: {tags:?}");

        // None program fails closed on code feature tags (15..=18).
        tags.clear();
        let _ = rules_digest(UNLISTED, None, Rules::default(), false, Some(&mut tags));
        assert!(tags.contains(&15) && tags.contains(&16) && tags.contains(&17) && tags.contains(&18), "{tags:?}");
    }

    #[test]
    fn flipping_each_scoped_digest_changes_only_matching_programs() {
        let to_bytes = |words: &[u32]| -> Vec<u8> { words.iter().flat_map(|w| w.to_le_bytes()).collect() };
        const UNLISTED: u64 = 0xDEAD_BEEF_CAFE_0011;
        let h_site = super::super::sites::first_table_hash();
        let h_alike = ALIKE[0];
        let h_pairs = WHOLE.iter().find(|(_, r)| *r == Rule::LanePairs).unwrap().0;

        let p_plain = cs_program(false, [64, 1, 1]);
        let p_own_off = cs_program(true, [32, 1, 1]);
        let p_own_on = cs_program(true, [64, 1, 1]);
        let p_pairs = {
            let mut p = cs_program(true, [32, 1, 1]);
            p.code = vec![0x00, 0x00, 0x81, 0xBF]; // s_endpgm
            p
        };
        let mut p_bvh = cs_program(false, [64, 1, 1]);
        p_bvh.code = to_bytes(&[0xF000_0000 | (0x67u32 << 18) | 1, 0x0000_0000, 0xBF81_0000]);
        let mut p_perm = cs_program(false, [64, 1, 1]);
        p_perm.code = to_bytes(&[0xD400_0000 | (0x344 << 16), 0x0402_0000, 0xBF81_0000]);
        let mut p_loop = cs_program(false, [64, 1, 1]);
        p_loop.code = to_bytes(&[0x0600_0200, 0xBF82_FFFE, 0xBF81_0000]);
        let mut p_rfl = cs_program(true, [32, 1, 1]);
        p_rfl.code = to_bytes(&[0x7E00_0000 | (4 << 17) | (0x02 << 9) | 256, 0xBF81_0000]);

        let base: [[u8; 32]; 9] = std::array::from_fn(|i| [0x10 + i as u8; 32]);
        let eval = |d: &[[u8; 32]; 9]| -> Vec<[u8; 32]> {
            vec![
                rules_digest_with_scoped(h_site, Some(&p_plain), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(h_alike, Some(&p_own_off), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_own_on), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(h_pairs, Some(&p_pairs), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_bvh), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_perm), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_loop), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_rfl), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
                rules_digest_with_scoped(UNLISTED, Some(&p_plain), Rules::default(), true, &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7], &d[8], None),
            ]
        };

        let ref_out = eval(&base);
        // Expected changed indices when each scoped module digest flips:
        // 0:rayquery -> [0], 1:sites/plan -> [0], 2:alike -> [1], 3:own_bits -> [2],
        // 4:pairs -> [3], 5:intersect -> [4], 6:perm -> [5], 7:counted -> [0, 6],
        // 8:uniform_rfl -> [7]
        let expected: [&[usize]; 9] = [&[0], &[0], &[1], &[2], &[3], &[4], &[5], &[0, 6], &[7]];
        for (slot, want_changed) in expected.iter().enumerate() {
            let mut mutated = base;
            mutated[slot][0] ^= 1;
            let got = eval(&mutated);
            for (idx, (g, r)) in got.iter().zip(ref_out.iter()).enumerate() {
                assert_eq!(
                    g != r,
                    want_changed.contains(&idx),
                    "slot {slot} flip mismatched at program index {idx}"
                );
            }
        }
    }

    /// #3683's three-bucket flip test, kept beside #3875's eight-bucket one (merge of
    /// both): the other five scoped digests are held fixed.
    #[test]
    fn flipping_rayquery_alike_own_bits_changes_only_matching_programs() {
        const UNLISTED: u64 = 0xDEAD_BEEF_CAFE_0010;
        let h_site = super::super::sites::first_table_hash();
        let h_alike = ALIKE[0];
        let p_w32 = cs_program(false, [64, 1, 1]);
        let p_own_off = cs_program(true, [32, 1, 1]);
        let p_own_on = cs_program(true, [64, 1, 1]);

        let d_rq0 = [0x11u8; 32];
        let d_al0 = [0x22u8; 32];
        let d_ob0 = [0x33u8; 32];
        let flip = |mut d: [u8; 32]| {
            d[0] ^= 1;
            d
        };
        let compute = |h, p: &crate::native::NativeProgram, hw32, rq: &[u8; 32], al: &[u8; 32], ob: &[u8; 32]| {
            let k = [0x44u8; 32];
            rules_digest_with_scoped(h, Some(p), Rules::default(), hw32, rq, &k, al, ob, &k, &k, &k, &k, &k, None)
        };
        let baseline = [
            compute(h_site, &p_w32, true, &d_rq0, &d_al0, &d_ob0),
            compute(h_alike, &p_own_off, true, &d_rq0, &d_al0, &d_ob0),
            compute(UNLISTED, &p_own_on, true, &d_rq0, &d_al0, &d_ob0),
            compute(UNLISTED, &p_w32, true, &d_rq0, &d_al0, &d_ob0),
        ];

        let after_rq = [
            compute(h_site, &p_w32, true, &flip(d_rq0), &d_al0, &d_ob0),
            compute(h_alike, &p_own_off, true, &flip(d_rq0), &d_al0, &d_ob0),
            compute(UNLISTED, &p_own_on, true, &flip(d_rq0), &d_al0, &d_ob0),
            compute(UNLISTED, &p_w32, true, &flip(d_rq0), &d_al0, &d_ob0),
        ];
        assert_ne!(after_rq[0], baseline[0]);
        assert_eq!(after_rq[1..], baseline[1..]);

        let after_al = [
            compute(h_site, &p_w32, true, &d_rq0, &flip(d_al0), &d_ob0),
            compute(h_alike, &p_own_off, true, &d_rq0, &flip(d_al0), &d_ob0),
            compute(UNLISTED, &p_own_on, true, &d_rq0, &flip(d_al0), &d_ob0),
            compute(UNLISTED, &p_w32, true, &d_rq0, &flip(d_al0), &d_ob0),
        ];
        assert_ne!(after_al[1], baseline[1]);
        assert_eq!(after_al[0], baseline[0]);
        assert_eq!(after_al[2..], baseline[2..]);

        let after_ob = [
            compute(h_site, &p_w32, true, &d_rq0, &d_al0, &flip(d_ob0)),
            compute(h_alike, &p_own_off, true, &d_rq0, &d_al0, &flip(d_ob0)),
            compute(UNLISTED, &p_own_on, true, &d_rq0, &d_al0, &flip(d_ob0)),
            compute(UNLISTED, &p_w32, true, &d_rq0, &d_al0, &flip(d_ob0)),
        ];
        assert_ne!(after_ob[2], baseline[2]);
        assert_eq!(after_ob[..2], baseline[..2]);
        assert_eq!(after_ob[3], baseline[3]);

        let w64_base = compute(UNLISTED, &p_own_on, false, &d_rq0, &d_al0, &d_ob0);
        let w64_flip = compute(UNLISTED, &p_own_on, false, &d_rq0, &d_al0, &flip(d_ob0));
        assert_eq!(w64_flip, w64_base);
    }

    #[test]
    fn digest_injective_over_tables() {
        let mut all_hashes: Vec<u64> = WHOLE
            .iter()
            .map(|e| e.0)
            .chain(OWN_BARRIERS.iter().map(|e| e.0))
            .chain(IDLE_LDS_READS.iter().copied())
            .chain(ALIKE.iter().copied())
            .chain(HALF_WAVE_LDS.iter().copied())
            .chain(BATCHED_LANE_READS.iter().copied())
            .chain(COUNTED_VIEWS.iter().copied())
            .chain(CHOSEN_SAMPLERS.iter().copied())
            .chain(ORDERED_VIEWS.iter().copied())
            .chain(EXCHANGED_ADDS.iter().copied())
            .chain(ROUNDED_POINT_SAMPLES.iter().copied())
            .chain(STRIPPED_GONE.iter().copied())
            .chain([0x9991e29feaa26e3e, 0x67353810417f6c19, 0x4e9b58cc637d9272])
            .chain(super::super::sites::table_hashes())
            .collect();
        all_hashes.sort_unstable();
        all_hashes.dedup();

        let site_digest = |h: u64| -> Option<[u8; 32]> {
            let mut f = Feed(blake3::Hasher::new());
            super::super::sites::feed(h, &mut f).then(|| *f.0.finalize().as_bytes())
        };
        let mut rows: Vec<(u64, [u8; 32])> = all_hashes
            .into_iter()
            .map(|h| (h, rules_digest(h, None, Rules::default(), false, None)))
            .collect();
        for i in 0..rows.len() {
            for j in (i + 1)..rows.len() {
                let (h1, d1) = rows[i];
                let (h2, d2) = rows[j];
                let eq_vals = rule_of(h1) == rule_of(h2)
                    && lowering_of(h1) == lowering_of(h2)
                    && idle_lds_reads_of(h1) == idle_lds_reads_of(h2)
                    && stripped_gone_of(h1) == stripped_gone_of(h2)
                    && site_digest(h1) == site_digest(h2);
                assert_eq!(d1 == d2, eq_vals, "digest equality mismatch for {h1:#018x} vs {h2:#018x}");
            }
        }
        rows.clear();
    }

    /// The decoration blur's two programs, and no other, read their table's SRV with bounds.
    #[test]
    fn bounded_scalar_reads_name_the_decoration_blur_only() {
        for h in [0xfd67_a8f1_ed9d_bd52, 0x99c7_7b68_6a2d_332c] {
            let on = Lowering { bounded_scalar_reads: true, ..Lowering::default() };
            assert_eq!(lowering_of(h), on, "{h:016x}");
        }
        assert!(!lowering_of(0xfd67_a8f1_ed9d_bd53).bounded_scalar_reads);
        assert_eq!(BOUNDED_SCALAR_READS.len(), 2);
    }
}

#[cfg(test)]
mod tiled_shadow_tests {
    use super::stripped_gone_of;

    /// The nine tiled shadow programs this test names: a stripped form of any of them keeps its
    /// marks. On a 32-lane host three (`d7db57731ada919b`, `b4b0427232707598`,
    /// `abd7a22106898c66`) take lane pairs first (`Rule::LanePairs` in `WHOLE`), so for them a
    /// stripped form, and the whole stall guard in it, runs only if lane pairs refuse the
    /// program.
    const SHADOWS: [u64; 9] = [
        0xd7db57731ada919b,
        0xb4b0427232707598,
        0xabd7a22106898c66,
        0xf133e35efed2a48a,
        0x20b78ee12ecdb57d,
        0xce79e9eba7ae0348,
        0xfa0bd10a35bfef3c,
        0x922e1d0ee1e19a85,
        0xbe6ce5d849d51127,
    ];

    #[test]
    fn every_shadow_program_is_stripped_gone() {
        for h in SHADOWS {
            assert!(stripped_gone_of(h), "{h:#018x}");
        }
    }
}
