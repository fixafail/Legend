//! `LARP_LAMP_SHADOW_FIX` (on unless `=0`): the ray-traced local (lamp) shadows' replacements in
//! their lamp form (`shaders/replace/<hash>.compute.hlsl` compiled with `LARP_SHADOW_ATLAS_LAYOUT` and
//! `LARP_LAMP_SHADOW_FIX`, folder `lamp/`; `shadow_atlas_layout.hlsli` says what each form is).
//! From zeldapkmn/larp-RT (60d5d4a16, GPL-3.0-or-later): its `apps/larp/tests/local_shadow_records.rs`
//! and the replacement tests of its `tests/shadow_atlas.rs`, through RicerBoy/DropItLikeItsHot 3cce948's
//! `crates/larp-shader/tests/lamp_shadow_fix.rs` (GPL-3.0-or-later), made to read the macro forms of
//! this tree through the compiler's preprocessor (`tests/atlas_sources`).
//!
//! - The atlas byte is `round(63 v) << 2 | min(class, 3)`: the value itself above the class, no
//!   square root in a store and no square after a read (the layout form keeps the square root: the
//!   lighting then shows sqrt(v), a pixel 5% lit as 22%).
//! - The two denoise programs store the mean of the nine values (the console stores their sum).
//! - The four trace programs that append to shared lists count a reservation's slots on one ballot:
//!   with a second ballot of the same predicate after the branch that holds the add, dxc at `-O3`
//!   copies that ballot into both arms, the arm without the first lane counts one lane too few, two
//!   lanes store one slot, and the last slot the wave reserved keeps an older frame's entry
//!   (larpcity/larp #3958: every second 8-pixel column of a soft lamp shadow stays as the rays made it).
//! - `07c93bfb77fecebb` (the Full trace) keeps what the Wave64 fix 10700f1 gave it in every form.

mod atlas_sources;

use atlas_sources::{ACCESSES, Form, balloted, code, expanded, need_dxc, source, squares};

#[test]
fn replacements_store_the_value_itself() {
    let Some(dxc) = need_dxc() else { return };
    // Each program's reads and stores of the atlas.
    for (hash, reads, stores) in ACCESSES {
        let text = expanded(&dxc, hash, Form::Lamp);
        let code = code(&text);
        // A store rounds 63 times the value: no square root of it.
        let stored: Vec<&&str> = code.iter().filter(|l| l.contains("mad(63.0f")).collect();
        assert_eq!(stored.len(), stores, "{hash}: stores");
        for line in stored {
            assert!(
                !line.contains("sqrt("),
                "{hash} stores a square root: {}",
                line.trim()
            );
        }
        // A read takes the 6 bits times 1/63, 0 kept as 0, and that is the value: the statement
        // after those two does not square it.
        let read: Vec<usize> = (0..code.len())
            .filter(|&i| code[i].contains("0.01587301678955554962158203125f * "))
            .collect();
        assert_eq!(read.len(), reads, "{hash}: reads");
        for i in read {
            assert!(
                code[i + 1].contains("== 0.0f) ? 0.0f : "),
                "{hash}: {}",
                code[i + 1].trim()
            );
            assert!(
                !squares(code[i + 2]),
                "{hash} squares a read: {}",
                code[i + 2].trim()
            );
        }
        // No other root is left of the 6 bits, and the console's square root of a store is gone
        // from the source's use of it: the macro, not a literal call, is what the stores take.
        assert!(
            !code
                .iter()
                .any(|l| l.contains("sqrt(") && l.contains("63.0f")),
            "{hash}"
        );
    }
    assert!(squares("    precise float _15974 = _15970 * _15970;"));
    assert!(squares(
        "    precise float _15974 = _15970 * _15970; // squared"
    ));
    assert!(squares("    precise float _15974 = ((_15970) * (_15970));"));
    assert!(!squares("    precise float _15974 = _15970; // no square"));
    assert!(!squares("    precise float _15974 = (_15970);"));
    assert!(!squares("    precise float _15967 = 0.5f * _15966;"));
}

/// The names in `precise float _m = _s / 9.0f;`: (`_m`, `_s`).
fn mean_of(line: &str) -> Option<(&str, &str)> {
    let rest = line.trim().strip_prefix("precise float ")?;
    let (mean, quotient) = rest.split_once(" = ")?;
    let sum = quotient.strip_suffix(" / 9.0f;")?;
    (mean.starts_with('_') && sum.starts_with('_') && !sum.contains(' ')).then_some((mean, sum))
}

#[test]
fn denoise_stores_the_mean_of_the_nine_lanes() {
    let Some(dxc) = need_dxc() else { return };
    // The two denoise programs.
    for hash in ["b1eb5db361c10621", "c07823591d4c66c0"] {
        let lamp_text = expanded(&dxc, hash, Form::Lamp);
        let lamp_sum = code(&lamp_text)
            .into_iter()
            .find_map(mean_of)
            .expect("the lamp form's mean")
            .1;
        for form in [Form::Console, Form::Layout, Form::Lamp] {
            let text = expanded(&dxc, hash, form);
            let code = code(&text);
            // Eight reads of other lanes' values.
            let reads = code.iter().filter(|l| l.contains("= xch[")).count();
            assert_eq!(reads, 8, "{hash} {form:?}: reads");
            // Their sum with the lane's own, divided by 9, once, in the lamp form only; the lanes
            // of the reads take that mean, and nothing takes the sum.
            let means: Vec<(&str, &str)> = code.iter().filter_map(|l| mean_of(l)).collect();
            let sums = code.iter().filter(|l| l.contains(" / 9.0f")).count();
            let takes = |name: &str| {
                let select = format!(" ? asuint({name}) : ");
                code.iter()
                    .filter(|l| l.starts_with("uint ") && l.contains(&select))
                    .count()
            };
            if form == Form::Lamp {
                assert_eq!(means.len(), 1, "{hash}: the mean");
                assert_eq!(sums, 1, "{hash}: one division");
                let (mean, sum) = means[0];
                let last_add = format!("precise float {sum} = asfloat(");
                assert!(
                    code.iter().any(|l| l.starts_with(&last_add)),
                    "{hash}: {sum} is not the reads' sum"
                );
                assert_eq!(takes(mean), 1, "{hash}: the mean is not what is stored");
                assert_eq!(takes(sum), 0, "{hash}: the sum is stored");
            } else {
                // the console's sum is stored, in the layout form too (the byte is the root of it)
                assert!(
                    means.is_empty() && sums == 0,
                    "{hash} {form:?}: a mean in a form that stores the sum"
                );
                // the sum is the same statement in every form: the one the lamp form divides
                let sum = lamp_sum;
                assert_eq!(
                    takes(sum),
                    1,
                    "{hash} {form:?}: the sum of the nine is not what is stored"
                );
            }
        }
    }
    assert_eq!(
        mean_of("    precise float _5348 = _5347 / 9.0f;"),
        Some(("_5348", "_5347"))
    );
    assert_eq!(
        mean_of("    precise float _5347 = asfloat(_5309) + asfloat(_5303);"),
        None
    );
    assert_eq!(mean_of("    precise float _5348 = 0.5f * _5347;"), None);
}

/// `CS_TraceShadowRays_Half`, `_Quarter`, `_Eighth` and `TraceShadowRays_FullAdaptive`.
const PROGRAMS: [&str; 4] = [
    "002e93a6cc2aa355",
    "0e64f14fae060d04",
    "96ccb14ef981fd85",
    "dbdbf36298727135",
];

#[test]
fn each_reservation_is_counted_on_one_ballot() {
    let Some(dxc) = need_dxc() else { return };
    for hash in PROGRAMS {
        let lamp = expanded(&dxc, hash, Form::Lamp);
        let predicates = balloted(&lamp);
        // Two reservations a program: its space in the atlas, then its entry for the denoiser.
        assert_eq!(predicates.len(), 2, "{hash}: {predicates:?}");
        assert_ne!(
            predicates[0], predicates[1],
            "{hash}: one predicate is balloted twice"
        );
        // The other forms keep the console's ballots (the A/B switch is the whole difference).
        for form in [Form::Console, Form::Layout] {
            let other = expanded(&dxc, hash, form);
            let console = balloted(&other);
            assert!(
                console.len() > predicates.len(),
                "{hash} {form:?}: {console:?}"
            );
            let mut once = console.clone();
            once.sort_unstable();
            once.dedup();
            assert!(
                once.len() < console.len(),
                "{hash} {form:?}: no predicate balloted twice: {console:?}"
            );
        }
    }
}

#[test]
fn the_reader_sees_a_second_ballot() {
    // The shape the programs had. Were it not read, the test above would pass on it.
    let was = concat!(
        "    uint4 _10 = WaveActiveBallot(_9);\n",
        "    if (_11)\n    {\n    }\n",
        "    uint4 _12 = WaveActiveBallot(_9);\r\n",
        "    uint4 _13 = _10;\n",
        "    uint4 _14 = WaveActiveBallot(4294967295u == _8);\n",
    );
    assert_eq!(balloted(was), ["_9", "_9"]);
}

/// The Wave64 fix of the Full trace (`10700f1`, F04a): the 64 threads share the saved flags,
/// the ballot and the ordered tile reduction through LDS, one lane writes the tile. The atlas
/// forms touch its one read and one store of the atlas and nothing else.
#[test]
fn the_full_trace_keeps_its_wave64_tile_reduction_in_every_form() {
    let raw = source("07c93bfb77fecebb");
    for marker in [
        "uint tile_lane(uint group_index)",
        "groupshared uint saved_tile_flags;",
        "groupshared uint tile_ballot[2];",
        "uint2 tile_mask(uint lane, bool set)",
        "groupshared TileReduction tile_halves[2];",
        "TileReduction reduce_tile(uint lane, uint shade, uint samples, float value, float radius)",
        "float3 combine_moments(float3 a, float3 b)",
    ] {
        assert!(raw.contains(marker), "07c93bfb77fecebb lost `{marker}`");
    }
    let Some(dxc) = need_dxc() else { return };
    // Every form compiles to the same text but for the atlas' tokens: take those statements out and
    // what is left is one program.
    let strip = |form| {
        let text = expanded(&dxc, "07c93bfb77fecebb", form);
        code(&text)
            .into_iter()
            .filter(|l| !l.contains("mad(63.0f") && !l.contains("0.01587301678955554962158203125f"))
            .map(str::to_owned)
            .collect::<Vec<_>>()
    };
    let console = strip(Form::Console);
    let layout = strip(Form::Layout);
    let lamp = strip(Form::Lamp);
    // The statements that differ are the ones that read the atlas' value or class bits and the
    // square after the read; each of the three forms has the same count of statements.
    assert_eq!(console.len(), layout.len());
    assert_eq!(console.len(), lamp.len());
    let differ = |a: &[String], b: &[String]| a.iter().zip(b).filter(|(x, y)| x != y).count();
    assert!(
        differ(&console, &layout) <= 4,
        "{} statements differ between the console's and the layout form",
        differ(&console, &layout)
    );
    assert!(
        differ(&layout, &lamp) <= 2,
        "{} statements differ between the layout and the lamp form",
        differ(&layout, &lamp)
    );
    // The ballots of the program stay: only `WaveActiveBallot(true)` and the tile's, as in F04a.
    let ballots = |form| {
        expanded(&dxc, "07c93bfb77fecebb", form)
            .matches("WaveActiveBallot(")
            .count()
    };
    assert_eq!(ballots(Form::Console), ballots(Form::Lamp));
    assert_eq!(ballots(Form::Console), ballots(Form::Layout));
}
