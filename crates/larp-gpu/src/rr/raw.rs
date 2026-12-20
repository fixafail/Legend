//! The title's own reflection denoising while Ray Reconstruction takes the
//! frames.
//!
//! The title denoises its ray-traced reflections before the lighting reads
//! them, in two steps: a spatial filter (`SpatialFilter_Std` or
//! `SpatialFilter`) that gives each pixel a weighted mean of its own ray and
//! of 2 to N rays of its neighbours, and a temporal resolve
//! (`CS_TemporalResolve2_Opaque_FrameStatistics`) that mixes the result with
//! the earlier frames', never by less than a quarter. Ray Reconstruction is a
//! denoiser of its own and is given the finished frame, so it gets
//! reflections another denoiser has already been over: what that one blurred
//! is gone, and what it left boiling Ray Reconstruction cannot tell from the
//! scene.
//!
//! So while Ray Reconstruction takes the frames the two filters are told so
//! by a word in their user data ([`DWORDS`]), which the draw state writes
//! where it fills a program's user data (`crate::draw`, `State::bind`):
//! [`ON`] while the last upscaler dispatch was Ray Reconstruction's, 0 while
//! it was Super Resolution's or Ray Reconstruction is not asked for
//! ([`word`]). What the programs do with it is in their rules
//! (`crates/larp-shader/src/emit/by_hash/code.rs`, "Raw reflections"): a
//! pixel that has a ray of its own this frame keeps that ray's colour and hit
//! distance with no neighbour's mixed in. With the word 0 they compute what
//! they did before.
//!
//! The resolve has a rule of its own: given [`ON`], it mixes no earlier frame
//! in, and a pixel's reflection is its one ray of the frame. It is given
//! [`ON`] only where each pixel's reflection reaches the lighting as a texel
//! of its own ([`super::reflections_per_pixel`]): the active tier traces the
//! reflections at the screen's resolution (GI Ultra) and the title resolves
//! them directly, not through its 2x upscaler of half-resolution reflections
//! (`larp_hle::q3_guard` makes it so at Ultra, and at every tier with the full
//! grid, [`super::full_grid_wanted`]). Elsewhere it is
//! given 0 ([`runs_raw`]) and mixes each pixel's ray with the earlier frames
//! as the title mixes its filtered colour.
//!
//! Resolved directly, though, the reflections go through neither filter nor
//! that resolve: the title runs a resolve of its own for them,
//! `CS_TemporalResolveOpaque_FrameStatistics`, then `BilateralBlur`, which
//! stores a weighted mean of each pixel's neighbours where the pixel passes
//! three tests of the title's, and the pixel's colour as it read it
//! elsewhere (the log of a run of December 19 at GI Ultra names the two, the
//! resolve first). Both keep what the title does: they are always given 0.
//! Their rules stay in the translator, so each reads its word, and the word
//! must be written: 0 is the title's code. That resolve reads dword 6 itself
//! (the title's argument), so its word is at dword 7 ([`DWORDS`]).
//!
//! Why these two keep it (Legend's own choice, not Fidelity's). Both were
//! given [`ON`] in the runs of December 20, and bright reflections came out
//! 1.5 to 3 times as bright as the title's own at GI Ultra, standing still,
//! while a surface that reflects nothing stayed the same. The title divides
//! each colour by `1 + k * luminance` before it averages over frames (the
//! resolve: 0x250 to 0x274 and 0x1610 to 0x1640) and undoes it after (0x1efc
//! to 0x1f34), so rare, very bright hits (a lamp, a neon sign) count for less
//! than their share. Without that average Ray Reconstruction shows them in
//! full: right for the rays, but not the console's picture. With the two as
//! the title has them the brightness is the title's again to within about a
//! fifth, the metal stays clean, and manhole covers in the rain, gone before,
//! are back; a mirror in motion is as soft as at GI Ultra without Ray
//! Reconstruction.
//!
//! From the rays on. At GI Ultra the word goes to six programs more, before and
//! beside that resolve, where Foxhound's beer 0.13.0 changes them for its raw
//! reflections (their rules: `code.rs`, "Raw reflections at GI Ultra, from the
//! rays on"). Given [`ON`], the ray budget's cull
//! (`CS_RayBudgeting_Cull_RayBinning`) gives every pixel with a reflection a ray,
//! not the title's pick of each 2x2 block; the material mask marks no pixel for
//! no ray by a dither; the two opaque ray pre-passes (`CS_RayPrePass_Opaque_SSR`
//! and the one without screen-space steps) move the texel of their sample table
//! every 8 frames, so a pixel's rays do not come round in a pattern fixed to the
//! screen; and the water's and the glass's resolves (`CS_TemporalResolveWater`,
//! `CS_TemporalResolveAlpha`) store each pixel's own ray, where the title mixes
//! earlier frames in or stores the mean of the texels around it. Each reads its
//! word at dword 7 ([`DWORDS`]) and is given [`ON`] only where each pixel's
//! reflection is its own. Below GI Ultra, where the cull and the SSR pre-pass
//! run too (a log of December 19), each is given 0.
//!
//! Why the half-resolution resolve keeps its blend. The first version of this
//! module gave the resolve [`ON`] at every tier. In a run of December 15, at
//! GI Ultra but before the direct
//! resolve was in that build, puddles held still only while the view did and
//! shimmered as it moved. The clip of that run shows what shimmered: blocks
//! of 2x2 pixels, each lit or dark as a whole (the edges of the pattern
//! repeat every 2.6 pixels of the 3440-wide output, 2 of the 2656-wide
//! render), that is one ray standing for four pixels, the way the upscaler
//! reads a full-resolution result by half-resolution tiles. Blocks fixed to
//! the screen's pixel grid are no noise Ray Reconstruction can average over
//! its jitter: it takes them for detail of the scene, and they slide over the
//! surface as the view moves. The second version gave the resolve 0
//! everywhere, which hid the blocks under the title's blend (up to 94% of a
//! pixel from the earlier frames at 16 frames kept) and softened every
//! reflection with it. Where a pixel's reflection is its own, nothing stands
//! for four pixels, and the one ray a pixel is the input Ray Reconstruction
//! is made for; at half resolution a texel always stands for four pixels,
//! and the blend stays.
//!
//! What stays the title's:
//! - the opaque resolve at GI Ultra and the blur after it, at every tier (see
//!   above);
//! - a pixel the title traced no ray for this frame (the filter's packed
//!   word, bit 29) is still filled from its neighbours' rays: it has nothing
//!   else;
//! - where the resolve is given 0, its blend with the earlier frames;
//! - a pixel the resolve has no earlier frame for still stores the mean of
//!   the texels around it for that frame;
//! - at GI Ultra, a pixel with no ray this frame keeps what the resolve
//!   mixes for it, the earlier frames' colour: it has nothing else;
//! - below GI Ultra, the glass and water reflections' resolve
//!   (`TemporalResolve1_Alpha`), and all the six programs above do: the title's
//!   pick of pixels to trace, its dither and its sample table.
//!
//! The word follows the last upscaler dispatch recorded, so a frame Super
//! Resolution takes back has its reflections unfiltered once.

use std::sync::atomic::{AtomicBool, AtomicU64, Ordering::Relaxed};

use larp_shader::emit::UserData;

/// The programs, sorted: the ray budget's cull, the glass's resolve at GI
/// Ultra, the opaque resolve at GI Ultra ([`super::hit::ULTRA_RESOLVE`]), the
/// water's resolve at GI Ultra, `SpatialFilter_Std`, the SSR pre-pass, the
/// opaque temporal resolve ([`super::hit::RESOLVE`]), `BilateralBlur` (after
/// the resolve at GI Ultra), the material mask, the opaque pre-pass and
/// `SpatialFilter`.
pub(crate) const PROGRAMS: [&str; 11] = [
    "03e3e26783a5799b",
    "1069ceb574bc92ca",
    "4031c6c05fa7ec48",
    "441c0b3940ddfa2d",
    "63381c3250b287fa",
    "7168dd781ca7efb9",
    "71883e40620a567a",
    "dce085c07b9414b6",
    "f0c91b4d2578f5bf",
    "fd8393c7f4e0e3da",
    "ff6fdf23ce0b9048",
];
/// What the log calls them; the two it does not watch, by what they do.
const NAMES: [&str; 11] = [
    "RayBudgeting_Cull_RayBinning",
    "TemporalResolveAlpha",
    "TemporalResolveOpaque_FrameStatistics",
    "TemporalResolveWater",
    "SpatialFilter_Std",
    "RayPrePass_Opaque_SSR",
    "TemporalResolve2_Opaque_FrameStatistics",
    "BilateralBlur",
    "the material mask",
    "the opaque ray pre-pass",
    "SpatialFilter",
];
/// Whether each of [`PROGRAMS`] runs raw while Ray Reconstruction takes the
/// frames, where each pixel's reflection is a texel of its own
/// ([`super::reflections_per_pixel`]): all of them but the opaque resolve at
/// GI Ultra and the blur after it, which keep the title's brightness (the
/// module's notes).
const RUNS_RAW_PER_PIXEL: [bool; 11] = [true, true, false, true, true, true, true, false, true, true, true];
/// The same where a texel stands for a block of pixels (half resolution, or
/// the title's 2x upscaler): the two filters. The resolves are given 0 and
/// keep the title's blend with the earlier frames (the module's notes), and
/// the six of GI Ultra's rays are given 0 as well; their rules read the dword,
/// which then holds 0 and not the title's argument.
const RUNS_RAW_SHARED: [bool; 11] = [false, false, false, false, true, false, false, false, false, false, true];

/// Whether program `program` of [`PROGRAMS`] runs raw while Ray
/// Reconstruction takes the frames, with each pixel's reflection its own
/// (`per_pixel`) or not.
fn runs_raw(program: usize, per_pixel: bool) -> bool {
    if per_pixel { RUNS_RAW_PER_PIXEL[program] } else { RUNS_RAW_SHARED[program] }
}

/// The user-data dword the word is written at, for each of [`PROGRAMS`].
/// Their root signature has four root constants there (root parameter 2,
/// dwords 6 to 9). The two filters, the opaque resolve and the blur read none
/// of the four, and their rules read the first, from the register the console
/// has it in as a program is entered (`s6`); the resolve at GI Ultra reads the
/// first itself (`s6` at its 0x1080, the title's argument), and its rule reads
/// the second (`s7`), which it does not. So do the six of GI Ultra's rays: the
/// cull, the material mask and the two pre-passes read the first themselves,
/// and the two resolves read none of the four.
pub(crate) const DWORDS: [u32; 11] = [7, 7, 7, 7, 6, 7, 6, 6, 7, 7, 6];

/// The word while Ray Reconstruction takes the frames. The rules shift by it:
/// a sample count or a weight shifted right by 31 is 0, and by 0 is itself.
pub(crate) const ON: u32 = 31;

/// The last upscaler dispatch was Ray Reconstruction's.
static TAKES: AtomicBool = AtomicBool::new(false);
/// Executions of the programs given [`ON`], and given 0 while Ray
/// Reconstruction was watched for.
pub(crate) static RAW: AtomicU64 = AtomicU64::new(0);
pub(crate) static FILTERED: AtomicU64 = AtomicU64::new(0);
/// Executions, while Ray Reconstruction was watched for, of a translation of
/// one of them that does not read the word.
pub(crate) static UNREAD: AtomicU64 = AtomicU64::new(0);

/// Whether the last upscaler dispatch was Ray Reconstruction's.
pub(super) fn takes() -> bool {
    TAKES.load(Relaxed)
}

/// An upscaler dispatch was recorded: by Ray Reconstruction, or by Super
/// Resolution in its place.
pub(crate) fn upscaled(by_ray_reconstruction: bool) {
    TAKES.store(by_ray_reconstruction, Relaxed);
}

/// The word: [`ON`] where Ray Reconstruction is watched for and took the
/// last upscaler dispatch.
fn value(watching: bool, takes: bool) -> u32 {
    if watching && takes { ON } else { 0 }
}

/// The word program `program` of [`PROGRAMS`] is given: [`value`] where it
/// runs raw ([`runs_raw`]), else 0, by which its rule shifts nothing.
fn given(program: usize, watching: bool, takes: bool, per_pixel: bool) -> u32 {
    if runs_raw(program, per_pixel) { value(watching, takes) } else { 0 }
}

/// Whether a translation reads the word at `dword`: its rules are in it.
fn reads(user_data: &[UserData], dword: u32) -> bool {
    user_data.iter().any(|u| u.index == dword)
}

/// What [`word`] gives program `program` of [`PROGRAMS`], whose translation
/// reads the word or not (`reads`): nothing where it does not, else
/// [`given`].
fn word_at(program: usize, reads: bool, watching: bool, takes: bool, per_pixel: bool) -> Option<u32> {
    reads.then(|| given(program, watching, takes, per_pixel))
}

/// For an execution of the compute program `hash`, whose translation reads
/// the user data `user_data`: the dword to write the word at ([`DWORDS`])
/// and the word, if it is one of them and reads it. Always one for them,
/// 0 too: their rules read the dword, and what the title's root argument
/// holds there is not theirs to shift by.
pub(crate) fn word(hash: &str, user_data: &[UserData]) -> Option<(u32, u32)> {
    let program = PROGRAMS.binary_search(&hash).ok()?;
    let dword = DWORDS[program];
    let watching = super::watching();
    let takes = TAKES.load(Relaxed);
    // Read only while it can matter: it reads the title's tables.
    let per_pixel = watching && takes && super::reflections_per_pixel();
    let Some(word) = word_at(program, reads(user_data, dword), watching, takes, per_pixel) else {
        // A translation made without the rules: another build's code (the rules go by the
        // code's length and FNV), or a translation cache that was not made again. The resolve
        // then keeps the title's blend, as it does where a texel stands for a block of pixels.
        if watching && runs_raw(program, per_pixel) {
            UNREAD.fetch_add(1, Relaxed);
            static SAID: [AtomicBool; PROGRAMS.len()] = [const { AtomicBool::new(false) }; PROGRAMS.len()];
            if !SAID[program].swap(true, Relaxed) {
                tracing::warn!(
                    "Ray Reconstruction: raw reflections: {} ({hash}) is translated without its rule, so its \
                     part of the title's denoising stays",
                    NAMES[program]
                );
            }
        }
        return None;
    };
    if word == ON {
        RAW.fetch_add(1, Relaxed);
        static SAID: [AtomicBool; PROGRAMS.len()] = [const { AtomicBool::new(false) }; PROGRAMS.len()];
        if !SAID[program].swap(true, Relaxed) {
            tracing::info!(
                "Ray Reconstruction: raw reflections: {} ({hash}) runs raw while Ray Reconstruction takes the frames",
                NAMES[program]
            );
        }
    } else if watching {
        FILTERED.fetch_add(1, Relaxed);
        if takes && !runs_raw(program, per_pixel) {
            static SAID: [AtomicBool; PROGRAMS.len()] = [const { AtomicBool::new(false) }; PROGRAMS.len()];
            if !SAID[program].swap(true, Relaxed) {
                tracing::info!(
                    "Ray Reconstruction: raw reflections: {} ({hash}) runs as the title has it while Ray \
                     Reconstruction takes the frames: {}",
                    NAMES[program],
                    if RUNS_RAW_PER_PIXEL[program] {
                        "a reflection texel stands for a block of pixels (half resolution, or the title's 2x upscaler)"
                    } else {
                        "its average gives the reflections the title's brightness"
                    }
                );
            }
        }
    }
    Some((dword, word))
}

#[cfg(test)]
mod tests {
    use super::*;
    use larp_shader::RootType;

    /// The user data a translation of program `program` reads, as the translator lists it with its rules:
    /// two tables, the word, the dword the title's argument is in where it reads one (the resolve at GI Ultra
    /// reads dword 6), and the first group's number.
    fn with_the_rules(program: usize) -> Vec<UserData> {
        let mut read = vec![
            UserData { index: 4, slot: 0, root: RootType::Table, dword: 0 },
            UserData { index: 5, slot: 1, root: RootType::Table, dword: 0 },
            UserData { index: 6, slot: 2, root: RootType::Constants, dword: 0 },
            UserData { index: 10, slot: 0, root: RootType::Other(larp_shader::emit::USER_GROUP_BASE), dword: 0 },
        ];
        if DWORDS[program] != 6 {
            read.insert(3, UserData { index: DWORDS[program], slot: 2, root: RootType::Constants, dword: 1 });
        }
        read
    }

    fn at(hash: &str) -> usize {
        PROGRAMS.binary_search(&hash).unwrap()
    }

    #[test]
    fn the_programs_are_sorted_and_each_is_there_once() {
        // `word` finds a program by binary search.
        assert!(PROGRAMS.windows(2).all(|w| w[0] < w[1]));
        assert!(
            PROGRAMS
                .iter()
                .all(|p| p.len() == 16 && p.bytes().all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b)))
        );
        // The two resolves are the ones the hit distance is taken at.
        for resolve in [crate::rr::hit::RESOLVE, crate::rr::hit::ULTRA_RESOLVE] {
            assert!(PROGRAMS.contains(&resolve), "{resolve}");
        }
        assert_eq!(NAMES.len(), PROGRAMS.len());
    }

    #[test]
    fn only_the_programs_are_given_a_word_at_their_dword() {
        for (program, p) in PROGRAMS.iter().enumerate() {
            assert_eq!(word(p, &with_the_rules(program)).map(|(dword, _)| dword), Some(DWORDS[program]), "{p}");
        }
        // The glass and water reflections' resolve, a hash between two of the list's, one before and one after
        // them all.
        let user_data = with_the_rules(1);
        for other in ["34992f2b65a789a5", "63381c3250b287fb", "0000000000000000", "ffffffffffffffff", ""] {
            assert_eq!(word(other, &user_data), None, "{other}");
        }
    }

    #[test]
    fn the_word_is_always_given_and_is_0_while_ray_reconstruction_is_not_watched_for() {
        // No test asks for Ray Reconstruction (`super::super::prepared` is not called): the programs find 0 and
        // compute what they did before, whatever the last dispatch was.
        assert!(!crate::rr::watching());
        for takes in [false, true] {
            upscaled(takes);
            for (program, p) in PROGRAMS.iter().enumerate() {
                assert_eq!(word(p, &with_the_rules(program)), Some((DWORDS[program], 0)), "{p}");
            }
        }
        upscaled(false);
        // Nothing was counted: the counts are of the frames Ray Reconstruction was watched for.
        assert_eq!(RAW.load(Relaxed), 0);
        assert_eq!(FILTERED.load(Relaxed), 0);
        assert_eq!(UNREAD.load(Relaxed), 0);
    }

    #[test]
    fn a_translation_without_the_rules_is_given_none() {
        // It reads no word's dword, so nothing is written there for it (the title's root constants are as they
        // were), and with Ray Reconstruction watched for the log says so.
        for (program, p) in PROGRAMS.iter().enumerate() {
            let mut user_data = with_the_rules(program);
            assert!(reads(&user_data, DWORDS[program]));
            user_data.retain(|u| u.index != DWORDS[program]);
            assert!(!reads(&user_data, DWORDS[program]));
            assert_eq!(word(p, &user_data), None, "{p}");
            assert_eq!(word(p, &[]), None, "{p}");
        }
        // The resolve at GI Ultra reads dword 6 itself, the title's argument, which is not the word's.
        let ultra = at(crate::rr::hit::ULTRA_RESOLVE);
        let titles = with_the_rules(at(crate::rr::hit::RESOLVE));
        assert!(reads(&titles, 6));
        assert_eq!(word(PROGRAMS[ultra], &titles), None);
    }

    #[test]
    fn the_word_is_on_only_where_ray_reconstruction_is_watched_for_and_took_the_last_frame() {
        assert_eq!(value(true, true), ON);
        assert_eq!(value(true, false), 0);
        assert_eq!(value(false, true), 0);
        assert_eq!(value(false, false), 0);
    }

    /// The programs that run raw where a texel stands for a block of pixels too: the two filters.
    const SHARED: [&str; 2] = ["63381c3250b287fa", "ff6fdf23ce0b9048"];
    /// The programs that never run raw: the opaque resolve at GI Ultra and the blur after it.
    const TITLES: [&str; 2] = [crate::rr::hit::ULTRA_RESOLVE, "dce085c07b9414b6"];

    /// [`given`] for each of [`PROGRAMS`] while Ray Reconstruction takes the frames.
    fn given_while_it_takes(per_pixel: bool) -> [u32; PROGRAMS.len()] {
        PROGRAMS.map(|p| given(at(p), true, true, per_pixel))
    }

    #[test]
    fn the_opaque_resolve_and_the_blur_keep_the_titles_brightness() {
        // Given ON, bright reflections were 1.5 to 3 times as bright as the title's own (runs of December 20):
        // the title averages them divided by `1 + k * luminance`. So both are given 0 whoever takes the frames
        // and at every resolution, and 0 is written, not left out: their rules read the dword.
        assert_eq!(TITLES.map(|p| NAMES[at(p)]), ["TemporalResolveOpaque_FrameStatistics", "BilateralBlur"]);
        for hash in TITLES {
            let program = at(hash);
            for per_pixel in [false, true] {
                assert!(!runs_raw(program, per_pixel), "{hash}");
                for (watching, takes) in [(false, false), (false, true), (true, false), (true, true)] {
                    assert_eq!(given(program, watching, takes, per_pixel), 0, "{hash}");
                    assert_eq!(word_at(program, true, watching, takes, per_pixel), Some(0), "{hash}");
                }
            }
        }
        // They are the only two held back where each pixel has a ray of its own.
        let held: Vec<&str> = PROGRAMS.into_iter().filter(|p| !runs_raw(at(p), true)).collect();
        assert_eq!(held, TITLES);
    }

    #[test]
    fn the_filters_run_raw_and_the_rays_programs_only_where_each_pixel_has_a_reflection_of_its_own() {
        // Where a texel stands for a block of pixels (half resolution, or the title's 2x upscaler), a resolve
        // keeps the title's blend: given ON there, puddles shimmered in 2x2-pixel blocks as the view moved (a run
        // of December 15). The six of GI Ultra's rays are for a pixel's own ray too.
        for (program, hash) in PROGRAMS.iter().enumerate() {
            let (shared, titles) = (SHARED.contains(hash), TITLES.contains(hash));
            assert_eq!(runs_raw(program, true), !titles, "{hash}");
            assert_eq!(runs_raw(program, false), shared, "{hash}");
            for per_pixel in [false, true] {
                for (watching, takes) in [(false, false), (false, true), (true, false), (true, true)] {
                    let raw = if per_pixel { !titles } else { shared };
                    let want = if raw { value(watching, takes) } else { 0 };
                    assert_eq!(given(program, watching, takes, per_pixel), want, "{hash} {watching} {takes} {per_pixel}");
                }
            }
        }
        // While Ray Reconstruction takes the frames: the filters ON, the rest but the two ON only per pixel.
        assert_eq!(given_while_it_takes(false), PROGRAMS.map(|p| if SHARED.contains(&p) { ON } else { 0 }));
        assert_eq!(given_while_it_takes(true), PROGRAMS.map(|p| if TITLES.contains(&p) { 0 } else { ON }));
        // Both resolves keep the title's blend where a texel stands for a block.
        for resolve in [crate::rr::hit::RESOLVE, crate::rr::hit::ULTRA_RESOLVE] {
            assert!(!SHARED.contains(&resolve), "{resolve}");
        }
        // Without Ray Reconstruction taking the frames nothing changes, per pixel or not.
        for per_pixel in [false, true] {
            for (watching, takes) in [(false, false), (false, true), (true, false)] {
                assert_eq!(PROGRAMS.map(|p| given(at(p), watching, takes, per_pixel)), [0; PROGRAMS.len()]);
            }
        }
    }

    #[test]
    fn a_translation_that_reads_the_word_is_given_what_its_program_is_given() {
        for program in 0..PROGRAMS.len() {
            for per_pixel in [false, true] {
                for (watching, takes) in [(false, false), (false, true), (true, false), (true, true)] {
                    assert_eq!(
                        word_at(program, true, watching, takes, per_pixel),
                        Some(given(program, watching, takes, per_pixel))
                    );
                    assert_eq!(word_at(program, false, watching, takes, per_pixel), None);
                }
            }
        }
        let each: [usize; PROGRAMS.len()] = std::array::from_fn(|program| program);
        assert_eq!(each.map(|program| word_at(program, true, true, true, false)), given_while_it_takes(false).map(Some));
        assert_eq!(each.map(|program| word_at(program, true, true, true, true)), given_while_it_takes(true).map(Some));
    }

    #[test]
    fn the_resolves_weight_is_the_titles_and_only_the_filters_lose_their_samples() {
        // Each resolve's rule shifts its weight `w` (0.25 to 0.98, or `1 - 1 / n` at GI Ultra: a float) right by
        // the word, and it stores `current + (history - current) * w`. At GI Ultra's direct resolve `w` is
        // unchanged whoever takes the frames; in the other it is 0.0 only where each pixel has a reflection of
        // its own and Ray Reconstruction takes them (this frame's ray alone).
        for resolve in [crate::rr::hit::RESOLVE, crate::rr::hit::ULTRA_RESOLVE] {
            for per_pixel in [false, true] {
                for (watching, takes) in [(false, false), (false, true), (true, false), (true, true)] {
                    let word = given(at(resolve), watching, takes, per_pixel);
                    let raw = resolve == crate::rr::hit::RESOLVE && per_pixel && watching && takes;
                    for weight in [0.25f32, 0.5, 0.75, 0.9375, 0.98] {
                        let want = if raw { 0.0 } else { weight };
                        assert_eq!(
                            f32::from_bits(weight.to_bits() >> (word & 31)),
                            want,
                            "{resolve} {watching} {takes} {per_pixel}"
                        );
                    }
                }
            }
        }
        // The filters' sample count is emptied while Ray Reconstruction takes the frames, either way; the blur's
        // bit 2 of a pixel's packed word, `or`ed with the word, is always the title's, so it takes its mean.
        for per_pixel in [false, true] {
            for filter in SHARED.map(at) {
                assert_eq!(16u32 >> (given(filter, true, true, per_pixel) & 31), 0);
                assert_eq!(16u32 >> (given(filter, true, false, per_pixel) & 31), 16);
            }
            let blur = at("dce085c07b9414b6");
            for packed in [0u32, 3, 4, 0x8000_0001] {
                for takes in [false, true] {
                    assert_eq!((packed & 4) | given(blur, true, takes, per_pixel), packed & 4);
                }
            }
        }
    }

    #[test]
    fn the_rules_read_the_dword_the_word_is_written_at() {
        // `s_mov_b32 s97, s<n>` is 0xBEE1_03<n>, and `s<n>` is user-data dword n as a program is entered:
        // each program's rules take the word from the dword it is written at, once.
        // (The filters' and the opaque resolve's rules are in the second file.)
        let rules = concat!(
            include_str!("../../../larp-shader/src/emit/by_hash/code.rs"),
            include_str!("../../../larp-shader/src/emit/by_hash/gi_ultra_reflect.rs")
        );
        for dword in [6, 7] {
            let read = format!("0xBEE1_03{dword:02X}, //");
            assert_eq!(rules.matches(&read).count(), DWORDS.iter().filter(|&&d| d == dword).count(), "{dword}");
        }
        assert_eq!(rules.matches("0xBEE1_03").count(), PROGRAMS.len());
    }

    #[test]
    fn without_a_source_no_reflection_is_taken_as_per_pixel() {
        // No test sets the title's tables or the resolve's byte: the resolve keeps the title's blend.
        assert!(!crate::rr::reflections_per_pixel());
    }

    #[test]
    fn a_shift_by_the_word_empties_a_count_and_a_weight() {
        // What the rules do with it (`v_lshrrev_b32 v, s, v`: `v >> (s & 31)`). A sample count is far below
        // 2^31, and the resolve's weight is a float of 0.25 to 1, whose sign bit is clear: both become 0, and
        // 0 as a float is 0.0.
        let shifted = |v: u32, word: u32| v >> (word & 31);
        for count in [0u32, 1, 2, 16, 64, 4096] {
            assert_eq!(shifted(count, ON), 0);
            assert_eq!(shifted(count, 0), count);
        }
        for weight in [0.25f32, 0.5, 0.9375, 0.98, 1.0] {
            assert_eq!(f32::from_bits(shifted(weight.to_bits(), ON)), 0.0);
            assert_eq!(f32::from_bits(shifted(weight.to_bits(), 0)), weight);
        }
    }
}
