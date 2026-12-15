// The entries of `by_hash::SHADOW_ATLAS_LAYOUT` (`LARP_SHADOW_ATLAS_LAYOUT` on, `LARP_LAMP_SHADOW_FIX=0`):
// data only, read by the code there (which says when they apply); not part of the translator's
// identity (`crate::sources`): each program's cache key takes what applies to it
// (`crate::emit::rules_for`), and only in this form of the atlas.
//
// The shadow-mask atlas of the ray-traced local shadows above Low is a texture of bytes that the tiled
// lighting (TL_PS_*) reads as a plain visibility, byte / 255 (checked in the title's code,
// TL_PS_PBR_MATERIAL_STANDARD_GLOBAL_GLINTS 0x4d30-0x4d50: `image_load`, `v_cvt_f32_u32`,
// `v_mul_legacy_f32 1/255`), and that the passes of that path write as
// `min(class, 3) << 6 | round(63 sqrt(v))` (class: the pixel's history length, 0..3) and read back the
// same way. A fully shadowed pixel with a settled history (0xC0) is then lit at 192/255, and a pixel
// whose history restarted (class 0) reads at most 63/255. In this form every writer and reader of the
// atlas takes `round(63 sqrt(v)) << 2 | min(class, 3)`, which the lighting reads to within 3/255 of
// sqrt(v): the seven replacements of the path (their `atlas/` builds, `shaders/replace/
// shadow_atlas_layout.hlsli`) and the two translated writers below, which store `round(63 sqrt(v))`
// alone, class 0. With `LARP_LAMP_SHADOW_FIX` (the default) the writers take `shadow_atlas_linear.rs`
// instead, which stores the value itself.
//
// The words are RicerBoy/DropItLikeItsHot's (3cce948, `crates/larp-shader/src/emit/by_hash/shadow_atlas.rs`,
// GPL-3.0-or-later), after larpcity/larp PR #3096 (eipastel, GPL-3.0-or-later); checked here against
// the title's code of both programs (length and FNV-1a as below, the stretches as the disassembler
// prints them) and decoded again by `tests/shadow_atlas.rs`.
//
// eb9a057a81d18c42, CS_TraceShadowRays_ScreenSpaceOnlyFullRes: it stores into the atlas and its twin
// at 0x6404 and 0x6410, `image_store v[5:8]`: v5 = `v_cvt_u32_f32` of `v_fma_f32 v5, 63.0, sqrt, 0.5`
// (0x60d0-0x60ec), copied to v6..v8 and not written in between; class 0, which in the new layout is
// that value << 2. The stretch 0x60d8..0x60f0 makes room for the shift: of its two `s_mov_b64 .., exec`
// (0x60d8 into s[36:37], 0x60dc into s[6:7]), which save the same exec, the second goes, and its one
// read, `s_mov_b64 exec, s[6:7]` at 0x6318, reads s[36:37] (which nothing writes after 0x60d8; the
// next write of s[6:7] is the `s_load_dwordx8 s[0:7]` at 0x6344).
//
// e6ac855a4cddb16d, CS_TraceShadowRays_ScreenSpaceOnlyCheckerboard: it stores two values into the
// atlas, one for each pixel of a checkerboard pair: the lane's own, v5 = `v_cvt_u32_f32` of
// `v_fma_f32 v9, 63.0, sqrt, 0.5` (0x6cd0-0x6cec), class 0; and the other pixel's, made at 0x6f94:
// `min(class, 3) << 6 | value`. v5 is shifted where it is made, so its copies are too, and 0x6f94 puts
// the value above the class. Room for the shift: `s_and_b32 s0, s80, exec_lo` (0x6cd4), `s_mov_b32 s36,
// exec_lo` (0x6cd8) and `s_and_b32 s39, exec_lo, s0` (0x6cdc) make s39 = s80 & exec_lo, so the two
// `s_and_b32` become one (s0 is written again before it is read: 0x6d00 / 0x6d4c).
&[
    Code {
        len: 29632,
        fnv: 0x40c3_10aa_bce1_82f4,
        from: 0x60d8,
        to: 0x60f0,
        every_host: true,
        words: &[
            0xBEA4_047E, // 60d8 s_mov_b64 s[36:37], exec (the title's)
            0xD54B_0005, // 60dc v_fma_f32 v5, 63.0, v5, 0.5 (3 dwords, the title's at 0x60e0)
            0x03C2_0AFF,
            0x427C_0000,
            0x7E0A_0F05, // 60e8 v_cvt_u32_f32 v5, v5 (the title's at 0x60ec)
            0x340A_0A82, // 60ec v_lshlrev_b32 v5, 2, v5: the new layout, class 0
        ],
    },
    Code {
        len: 29632,
        fnv: 0x40c3_10aa_bce1_82f4,
        from: 0x6318,
        to: 0x631c,
        every_host: true,
        words: &[
            0xBEFE_0424, // 6318 s_mov_b64 exec, s[36:37] (s[6:7] in the title's code)
        ],
    },
    Code {
        len: 32896,
        fnv: 0x342a_9848_c7dc_1377,
        from: 0x6cd4,
        to: 0x6cf0,
        every_host: true,
        words: &[
            0x8727_7E50, // 6cd4 s_and_b32 s39, s80, exec_lo (the title's 0x6cd4 and 0x6cdc in one)
            0xBEA4_037E, // 6cd8 s_mov_b32 s36, exec_lo (the title's)
            0xD54B_0009, // 6cdc v_fma_f32 v9, 63.0, v9, 0.5 (3 dwords, the title's at 0x6ce0)
            0x03C2_12FF,
            0x427C_0000,
            0x7E0A_0F09, // 6ce8 v_cvt_u32_f32 v5, v9 (the title's at 0x6cec)
            0x340A_0A82, // 6cec v_lshlrev_b32 v5, 2, v5: the new layout, class 0
        ],
    },
    Code {
        len: 32896,
        fnv: 0x342a_9848_c7dc_1377,
        from: 0x6f94,
        to: 0x6f9c,
        every_host: true,
        words: &[
            0xD76F_0006, // 6f94 v_lshl_or_b32 v6, v6, 2, v7 (v7, 6, v6 in the title's code)
            0x041D_0506,
        ],
    },
]
