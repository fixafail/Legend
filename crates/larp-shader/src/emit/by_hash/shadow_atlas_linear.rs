// The entries of `by_hash::SHADOW_ATLAS_LINEAR` (`LARP_SHADOW_ATLAS_LAYOUT` and `LARP_LAMP_SHADOW_FIX`,
// both on by default): data only, read by the code there (which says when they apply); not part of the
// translator's identity (`crate::sources`): each program's cache key takes what applies to it
// (`crate::emit::rules_for`), and only in this form of the atlas.
//
// The same two programs and the same atlas as `shadow_atlas.rs` (read its comment first), in the form
// of the lamp shadow fix: the byte is `round(63 v) << 2 | min(class, 3)`, the value itself above the
// class and no square root in a store, which is what the lighting (byte / 255) shows as the visibility
// and what the seven replacements store in their `lamp/` builds (`shaders/replace/
// shadow_atlas_layout.hlsli`). Written for this translator after the stretches of `shadow_atlas.rs`
// (RicerBoy/DropItLikeItsHot, 3cce948, GPL-3.0-or-later, after larpcity/larp PR #3096) and the
// title's code of both programs: the `v_sqrt_f32` of each store is the one instruction that goes, and
// its slot is the slot the shift needs, so that no `s_mov_b64` or `s_and_b32` has to be merged away
// as in the other form, and 0x6318 of the first program keeps reading s[6:7].
//
// eb9a057a81d18c42, CS_TraceShadowRays_ScreenSpaceOnlyFullRes: 0x60d0 `v_sqrt_f32 v5, v5` takes the
// saturated visibility v5 to its root; v5 is read afterwards only by the `v_fma_f32 v5, 63.0, v5, 0.5`
// of 0x60e0 and the `v_cvt_u32_f32 v5, v5` of 0x60ec. The eight dwords 0x60d0..0x60f0 (the root,
// `v_sub_nc_u32 v6, 0, v4`, the two saves of exec, the three-dword fma, the conversion) become the
// seven without the root and the shift `v_lshlrev_b32 v5, 2, v5` after the conversion: class 0,
// which in the new layout is the value << 2.
//
// e6ac855a4cddb16d, CS_TraceShadowRays_ScreenSpaceOnlyCheckerboard: the lane's own value is made the
// same way at 0x6ccc-0x6cec (`v_sqrt_f32 v9, v9`, `v_sub_nc_u32 v11, 0, v5`, `s_and_b32 s0, s80,
// exec_lo`, `s_mov_b32 s36, exec_lo`, `s_and_b32 s39, exec_lo, s0`, the three-dword fma, the
// conversion into v5): the root goes and the shift takes its dword (nine dwords, nine dwords). The
// other pixel's value is made at 0x6f50-0x6f94: `v_sqrt_f32 v6, v7` (v7 the pixel's visibility; the
// `v_add_f32 v7, 0.5, v7` after it starts its class) becomes `v_mov_b32 v6, v7`, and 0x6f94 puts the
// value above the class as in the other form.
&[
    Code {
        len: 29632,
        fnv: 0x40c3_10aa_bce1_82f4,
        from: 0x60d0,
        to: 0x60f0,
        every_host: true,
        words: &[
            0x4C0C_0880, // 60d0 v_sub_nc_u32 v6, 0, v4 (the title's at 0x60d4; its v_sqrt_f32 v5, v5 is gone)
            0xBEA4_047E, // 60d4 s_mov_b64 s[36:37], exec (the title's)
            0xBE86_047E, // 60d8 s_mov_b64 s[6:7], exec (the title's)
            0xD54B_0005, // 60dc v_fma_f32 v5, 63.0, v5, 0.5 (3 dwords, the title's at 0x60e0)
            0x03C2_0AFF,
            0x427C_0000,
            0x7E0A_0F05, // 60e8 v_cvt_u32_f32 v5, v5 (the title's at 0x60ec)
            0x340A_0A82, // 60ec v_lshlrev_b32 v5, 2, v5: the new layout, class 0
        ],
    },
    Code {
        len: 32896,
        fnv: 0x342a_9848_c7dc_1377,
        from: 0x6ccc,
        to: 0x6cf0,
        every_host: true,
        words: &[
            0x4C16_0A80, // 6ccc v_sub_nc_u32 v11, 0, v5 (the title's at 0x6cd0; its v_sqrt_f32 v9, v9 is gone)
            0x8700_7E50, // 6cd0 s_and_b32 s0, s80, exec_lo (the title's)
            0xBEA4_037E, // 6cd4 s_mov_b32 s36, exec_lo (the title's)
            0x8727_007E, // 6cd8 s_and_b32 s39, exec_lo, s0 (the title's)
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
        from: 0x6f50,
        to: 0x6f54,
        every_host: true,
        words: &[
            0x7E0C_0307, // 6f50 v_mov_b32 v6, v7 (v_sqrt_f32 v6, v7 in the title's code)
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
