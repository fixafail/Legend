//! `LARP_SHADOW_ATLAS_LAYOUT=1`: the ray-traced local shadows' atlas written and read as
//! `round(63 sqrt(v)) << 2 | min(class, 3)` by every program of it: the two translated writers
//! (`emit/by_hash/shadow_atlas.rs`, and `shadow_atlas_linear.rs` for the lamp fix on top) and the
//! seven replacements (`shaders/replace/shadow_atlas_layout.hlsli`, compiled in the layout form).
//!
//! After larpcity/larp PR #3096's test (eipastel) and RicerBoy/DropItLikeItsHot 3cce948's
//! `crates/larp-shader/tests/shadow_atlas.rs` (both GPL-3.0-or-later), made to read this tree: the
//! forms of the replacements are one source each here (macros), read as the compiler's preprocessor
//! leaves them (`tests/atlas_sources`), and the translated writers have a second set (the lamp
//! form's, which this tree's data file `shadow_atlas_linear.rs` holds).
//!
//! Here, not in `src/`: `emit/by_hash.rs` is among `larp_shader::sources`, and a test there would
//! change the key of every kept translation. The rules are read from the text of the data files:
//! each rule starts at `Code {`, has its `fnv: 0x..,`, `from:`, `to:` on one line each and its
//! `words: &[` list closed by `]` outside comments; a reflow that breaks this fails the test
//! without a regression.

mod atlas_sources;

use atlas_sources::{ACCESSES, Form, PROGRAMS, code, expanded, need_dxc, source};
use std::path::Path;

/// One `Code` rule of a data file.
struct Rule {
    from: usize,
    to: usize,
    words: Vec<u32>,
}

fn number(text: &str) -> usize {
    usize::from_str_radix(
        text.trim()
            .trim_start_matches("0x")
            .replace('_', "")
            .as_str(),
        16,
    )
    .unwrap()
}

/// The field `name: <value>,` of a rule's text.
fn field<'a>(rule: &'a str, name: &str) -> &'a str {
    let start = rule
        .find(&format!("{name}: "))
        .unwrap_or_else(|| panic!("no `{name}:` in a rule"))
        + name.len()
        + 2;
    rule[start..].split(',').next().unwrap()
}

/// The rules of the data file `file` (under `src/emit/by_hash/`) whose `fnv` is `fnv`, in table order.
fn rules(file: &str, fnv: &str) -> Vec<Rule> {
    let path = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("src/emit/by_hash")
        .join(file);
    let text = std::fs::read_to_string(path).unwrap();
    let mut found = Vec::new();
    for rule in text.split("Code {").skip(1) {
        if field(rule, "fnv") != fnv {
            continue;
        }
        let list = rule.split("words: &[").nth(1).unwrap();
        let mut words = Vec::new();
        // Up to the list's `]`, past the comments (which name registers as `s[36:37]`).
        for line in list.lines().map(|l| l.split("//").next().unwrap().trim()) {
            let (line, end) = match line.split_once(']') {
                Some((line, _)) => (line, true),
                None => (line, false),
            };
            for word in line.split(',').map(str::trim).filter(|w| !w.is_empty()) {
                words.push(u32::try_from(number(word)).unwrap());
            }
            if end {
                break;
            }
        }
        assert!(!words.is_empty(), "a rule of {fnv} without words");
        found.push(Rule {
            from: number(field(rule, "from")),
            to: number(field(rule, "to")),
            words,
        });
    }
    assert!(!found.is_empty(), "no rule with fnv {fnv} in {file}");
    found
}

/// The words of all rules with `fnv`, in table order.
fn rule_words(file: &str, fnv: &str) -> Vec<u32> {
    rules(file, fnv).into_iter().flat_map(|r| r.words).collect()
}

/// `words` in SP3 syntax.
fn text(words: &[u32]) -> Vec<String> {
    let mut bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    bytes.extend(0xBF81_0000u32.to_le_bytes()); // s_endpgm, so the decoder ends there
    let insts = larp_shader::gfx10::decode(&bytes).unwrap();
    insts[..insts.len() - 1]
        .iter()
        .map(|i| i.text(false))
        .collect()
}

const CHECKERBOARD: &str = "0x342a_9848_c7dc_1377";
const FULLRES: &str = "0x40c3_10aa_bce1_82f4";

#[test]
fn translated_writers_keep_the_visibility_in_the_high_bits() {
    // e6ac855a4cddb16d (ScreenSpaceOnlyCheckerboard): the value it stores with class 0 shifted, and
    // the value above the class in the one it encodes.
    assert_eq!(
        text(&rule_words("shadow_atlas.rs", CHECKERBOARD)),
        [
            "s_and_b32 s39, s80, exec_lo",
            "s_mov_b32 s36, exec_lo",
            "v_fma_f32 v9, lit(0x427c0000), v9, 0.5",
            "v_cvt_u32_f32 v5, v9",
            "v_lshlrev_b32 v5, 2, v5",
            "v_lshl_or_b32 v6, v6, 2, v7",
        ]
    );
    // The two `s_and_b32` it merges: s0 = s80 & exec_lo, then s39 = exec_lo & s0 = s80 & exec_lo.
    assert_eq!(
        text(&[0x8700_7E50, 0xBEA4_037E, 0x8727_007E]),
        [
            "s_and_b32 s0, s80, exec_lo",
            "s_mov_b32 s36, exec_lo",
            "s_and_b32 s39, exec_lo, s0"
        ]
    );
    // eb9a057a81d18c42 (ScreenSpaceOnlyFullRes): the value it stores with class 0 shifted, the exec
    // save it drops read from the one it keeps.
    assert_eq!(
        text(&rule_words("shadow_atlas.rs", FULLRES)),
        [
            "s_mov_b64 s[36:37], exec",
            "v_fma_f32 v5, lit(0x427c0000), v5, 0.5",
            "v_cvt_u32_f32 v5, v5",
            "v_lshlrev_b32 v5, 2, v5",
            "s_mov_b64 exec, s[36:37]",
        ]
    );
}

/// The lamp form's stretches (`shadow_atlas_linear.rs`): the title's code of the same stretches
/// without the square root of each store, which this tree's disassembly of both programs shows at
/// 0x60d0 (`v_sqrt_f32 v5, v5`), 0x6ccc (`v_sqrt_f32 v9, v9`) and 0x6f50 (`v_sqrt_f32 v6, v7`).
#[test]
fn translated_writers_in_the_lamp_form_store_the_value_itself() {
    let linear = |fnv| rule_words("shadow_atlas_linear.rs", fnv);
    // eb9a: no square root, the shift after the conversion; both exec saves kept (the other
    // form's merge is not needed, the root's dword is the shift's), and 0x6318 untouched.
    assert_eq!(
        text(&linear(FULLRES)),
        [
            "v_sub_nc_u32 v6, 0, v4",
            "s_mov_b64 s[36:37], exec",
            "s_mov_b64 s[6:7], exec",
            "v_fma_f32 v5, lit(0x427c0000), v5, 0.5",
            "v_cvt_u32_f32 v5, v5",
            "v_lshlrev_b32 v5, 2, v5",
        ]
    );
    // e6ac: the lane's own value shifted, the other pixel's value moved (not rooted) and put above
    // the class.
    assert_eq!(
        text(&linear(CHECKERBOARD)),
        [
            "v_sub_nc_u32 v11, 0, v5",
            "s_and_b32 s0, s80, exec_lo",
            "s_mov_b32 s36, exec_lo",
            "s_and_b32 s39, exec_lo, s0",
            "v_fma_f32 v9, lit(0x427c0000), v9, 0.5",
            "v_cvt_u32_f32 v5, v9",
            "v_lshlrev_b32 v5, 2, v5",
            "v_mov_b32 v6, v7",
            "v_lshl_or_b32 v6, v6, 2, v7",
        ]
    );
    for file in ["shadow_atlas.rs", "shadow_atlas_linear.rs"] {
        for fnv in [FULLRES, CHECKERBOARD] {
            // No sqrt is left in a stretch: the root is the one instruction the lamp form drops
            // and the layout form keeps, outside the stretches it replaces.
            for line in text(&rule_words(file, fnv)) {
                assert!(!line.contains("v_sqrt"), "{file} {fnv}: {line}");
            }
        }
    }
}

#[test]
fn the_stretches_fit_what_they_replace_to_the_dword() {
    for file in ["shadow_atlas.rs", "shadow_atlas_linear.rs"] {
        for fnv in [FULLRES, CHECKERBOARD] {
            let rules = rules(file, fnv);
            assert!(!rules.is_empty(), "{file} {fnv}");
            for r in &rules {
                assert!(
                    r.from % 4 == 0 && r.to % 4 == 0 && r.from < r.to,
                    "{file} {fnv}: {:#x}..{:#x}",
                    r.from,
                    r.to
                );
                // no `s_nop` padding: the words are the stretch
                assert_eq!(
                    r.words.len() * 4,
                    r.to - r.from,
                    "{file} {fnv}: {:#x}..{:#x}",
                    r.from,
                    r.to
                );
                // and they decode to whole instructions
                let mut bytes: Vec<u8> = r.words.iter().flat_map(|w| w.to_le_bytes()).collect();
                bytes.extend(0xBF81_0000u32.to_le_bytes());
                let insts = larp_shader::gfx10::decode(&bytes).unwrap();
                let size: usize = insts[..insts.len() - 1]
                    .iter()
                    .map(|i| i.words.len() * 4)
                    .sum();
                assert_eq!(
                    size,
                    r.words.len() * 4,
                    "{file} {fnv}: {:#x}..{:#x} ends inside an instruction",
                    r.from,
                    r.to
                );
            }
        }
    }
}

/// The replacements' forms: every store of the atlas takes `<< 2u) |`, the class is read at the
/// low bits, and the console's form (the folder's own build) still has the title's layout.
#[test]
fn replacements_keep_the_visibility_in_the_high_bits() {
    // The sources: every store, value read and class read goes through the header's macros, so
    // there is one place that says the layout.
    for (hash, reads, stores) in ACCESSES {
        let raw = source(hash);
        let lines = code_of(&raw);
        let stored: Vec<&str> = lines
            .iter()
            .copied()
            .filter(|l| l.contains("mad(63.0f"))
            .collect();
        assert_eq!(stored.len(), stores, "{hash}: stores");
        for line in &stored {
            assert!(
                line.contains("ATLAS_PACK("),
                "{hash}: a store outside the macro: {line}"
            );
        }
        let value_reads = lines
            .iter()
            .filter(|l| l.contains("ATLAS_VALUE_BITS("))
            .count();
        assert_eq!(value_reads, reads, "{hash}: value reads");
        assert!(
            raw.contains("#include \"shadow_atlas_layout.hlsli\""),
            "{hash}"
        );
        for bad in [">> 6u) & 3u", "<< 6u) |"] {
            assert!(
                !lines.iter().any(|l| l.contains(bad)),
                "{hash}: `{bad}` in the source, outside the header's macros"
            );
        }
    }
    let Some(dxc) = need_dxc() else { return };
    for hash in PROGRAMS {
        // the layout form and the lamp fix over it: the value above the class
        for form in [Form::Layout, Form::Lamp] {
            let text = expanded(&dxc, hash, form);
            let code = code(&text);
            let stores = code.iter().filter(|l| l.contains("mad(63.0f")).count();
            let ours = code
                .iter()
                .filter(|l| l.contains("mad(63.0f") && l.contains("<< 2u) |"))
                .count();
            assert!(
                stores > 0 && stores == ours,
                "{hash} {form:?}: {ours} of {stores} stores in the new layout"
            );
            assert!(
                !code.iter().any(|l| l.contains(">> 6u) & 3u")),
                "{hash} {form:?} reads the class at bit 6"
            );
            assert!(
                !code.iter().any(|l| l.contains("<< 6u")),
                "{hash} {form:?} stores the class at bit 6"
            );
            assert!(
                !code.iter().any(|l| l.contains("mad(255.0f")),
                "{hash} {form:?} still stores plain visibility"
            );
            assert!(
                code.iter().any(|l| l.contains("& 3u")),
                "{hash} {form:?} reads no class"
            );
        }
        // the console's: the title's layout, class above the value
        let text = expanded(&dxc, hash, Form::Console);
        let code = code(&text);
        let stores = code.iter().filter(|l| l.contains("mad(63.0f")).count();
        let title = code
            .iter()
            .filter(|l| l.contains("mad(63.0f") && l.contains("<< 6u) |"))
            .count();
        assert!(
            stores > 0 && stores == title,
            "{hash} console: {title} of {stores} stores in the title's layout"
        );
        assert!(
            !code
                .iter()
                .any(|l| l.contains("<< 2u) |") && l.contains("mad(63.0f")),
            "{hash} console"
        );
    }
}

/// The layout form keeps the square root (the lighting then shows sqrt(v) to within 3/255); only
/// the lamp fix drops it (`tests/lamp_shadow_fix.rs`).
#[test]
fn the_layout_form_keeps_the_square_root_and_the_square() {
    let Some(dxc) = need_dxc() else { return };
    for (hash, reads, stores) in ACCESSES {
        let text = expanded(&dxc, hash, Form::Layout);
        let code = code(&text);
        let stored: Vec<&&str> = code.iter().filter(|l| l.contains("mad(63.0f")).collect();
        assert_eq!(stored.len(), stores, "{hash}: stores");
        for line in stored {
            assert!(
                line.contains("sqrt("),
                "{hash} stores without a square root: {line}"
            );
        }
        let read: Vec<usize> = (0..code.len())
            .filter(|&i| code[i].contains("0.01587301678955554962158203125f * "))
            .collect();
        assert_eq!(read.len(), reads, "{hash}: reads");
        for i in read {
            assert!(
                atlas_sources::squares(code[i + 2]),
                "{hash} does not square a read: {}",
                code[i + 2]
            );
        }
    }
}

/// The macros of the header, as the three forms need them.
#[test]
fn the_header_says_the_layout_in_one_place() {
    let header =
        std::fs::read_to_string(atlas_sources::replace_dir().join("shadow_atlas_layout.hlsli"))
            .unwrap();
    let defines: Vec<&str> = header
        .lines()
        .map(str::trim)
        .filter(|l| {
            l.starts_with("#define ")
                || l.starts_with("#if")
                || l.starts_with("#else")
                || l.starts_with("#endif")
                || l.starts_with("#error")
        })
        .collect();
    let at = |needle: &str| {
        defines
            .iter()
            .position(|l| l.contains(needle))
            .unwrap_or_else(|| panic!("the header lacks `{needle}`"))
    };
    // the layout: value << 2 | class, class in the low two bits
    let layout = at("#ifdef LARP_SHADOW_ATLAS_LAYOUT");
    let console = defines[layout..]
        .iter()
        .position(|l| l.starts_with("#else"))
        .unwrap()
        + layout;
    let end = defines[console..]
        .iter()
        .position(|l| l.starts_with("#endif"))
        .unwrap()
        + console;
    assert_eq!(
        defines[layout + 1..console],
        [
            "#define ATLAS_PACK(CLASS, VALUE) (((VALUE) << 2u) | (CLASS))",
            "#define ATLAS_VALUE_BITS(BYTE) ((((BYTE) >> 2u) & 63u))",
            "#define ATLAS_CLASS_BITS(BYTE) (((BYTE) & 3u))",
        ]
    );
    assert_eq!(
        defines[console + 1..end],
        [
            "#define ATLAS_PACK(CLASS, VALUE) (((CLASS) << 6u) | (VALUE))",
            "#define ATLAS_VALUE_BITS(BYTE) ((63u & (BYTE)))",
            "#define ATLAS_CLASS_BITS(BYTE) ((((BYTE) >> 6u) & 3u))",
        ]
    );
    // the lamp fix needs the layout
    assert!(defines.iter().any(|l| {
        l.starts_with("#if defined(LARP_LAMP_SHADOW_FIX) && !defined(LARP_SHADOW_ATLAS_LAYOUT)")
    }));
    assert!(defines.iter().any(|l| l.starts_with("#error")));
}

/// The lines of a source that are code (a `//` line is a comment; no block comments are used).
fn code_of(source: &str) -> Vec<&str> {
    source
        .lines()
        .map(str::trim)
        .filter(|l| !l.is_empty() && !l.starts_with("//"))
        .collect()
}
