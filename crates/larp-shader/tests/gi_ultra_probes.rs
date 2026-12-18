// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! GI Ultra's screen probes (`gi_ultra_probes.rs`, `LARP_GI_ULTRA_PROBE_FIX`): the words that
//! stand in for the title's, read back as text, and the ones that choose a probe's places run on
//! the host GPU against the same choice written out here.
//!
//! The words are read from the text of the data file, as `reflection_cache.rs` does and for the
//! reason it gives. Offline only (`Cache: NONE`). WARP without the required wave size runs the
//! translation and the DXIL validation, not the dispatch.

#![cfg(windows)]

#[path = "rdna2_oracle/mod.rs"]
mod rdna2_oracle;

use std::path::Path;

use larp_shader::native::NativeProgram;
use rdna2_oracle::asm::{assemble_compute_program, imm_u, s_mov_b32, v_mov_b32, vgpr, vop3a};
use rdna2_oracle::gpu::run_on_gpu;

const ACTIVATE_PROBES: &str = "0xcd23_0f7c_c5d9_725e"; // b538852f58c99307
const ACTIVATE_RAYS: &str = "0x8631_d364_a1b0_2e46"; // 39f0e9aeb156a61c

/// The words of each rule of `gi_ultra_probes.rs` whose `fnv` is `fnv`, in table order.
fn rules(fnv: &str) -> Vec<Vec<u32>> {
    let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("src/emit/by_hash/gi_ultra_probes.rs");
    let text = std::fs::read_to_string(path).unwrap();
    let words = |rule: &str| -> Vec<u32> {
        let list = rule.split("words: &[").nth(1).unwrap();
        list.lines()
            .map(|l| l.split("//").next().unwrap().trim())
            .take_while(|l| !l.starts_with(']'))
            .flat_map(|l| l.split(',').map(str::trim).filter(|w| !w.is_empty()))
            .map(|w| u32::from_str_radix(&w.trim_start_matches("0x").replace('_', ""), 16).unwrap())
            .collect()
    };
    let of_program: Vec<_> =
        text.split("Code {").skip(1).filter(|r| r.contains(&format!("fnv: {fnv},"))).map(words).collect();
    assert!(!of_program.is_empty(), "no rule with fnv {fnv}");
    of_program
}

/// `words` in SP3 syntax.
fn text(words: &[u32], wave64: bool) -> Vec<String> {
    let mut bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    bytes.extend(0xBF81_0000u32.to_le_bytes()); // s_endpgm, so the decoder ends there
    let insts = larp_shader::gfx10::decode(&bytes).unwrap();
    insts[..insts.len() - 1].iter().map(|i| i.text(wave64)).collect()
}

/// The words without the four instructions (five words) of a jump at their end.
fn without_jump(words: &[u32]) -> &[u32] {
    let (body, jump) = words.split_at(words.len() - 5);
    assert_eq!(jump[0] & 0xff80_ffff, 0xBE80_1F00, "s_getpc_b64");
    assert_eq!(jump[4] & 0xffff_ff80, 0xBE80_2000, "s_setpc_b64");
    body
}

#[test]
fn both_programs_read_the_maps_by_the_block_at_8_pixels() {
    let probes = rules(ACTIVATE_PROBES);
    assert_eq!(probes.len(), 6);
    assert!(without_jump(&probes[0]).is_empty());
    assert_eq!(text(&probes[1], true), ["image_load v10, v[26:27], s[24:31] dim:SQ_RSRC_IMG_2D unorm"]);
    assert_eq!(text(&probes[2], true), ["image_load v11, v[26:27], s[32:39] dim:SQ_RSRC_IMG_2D unorm"]);
    assert_eq!(text(&probes[3], true), ["v_cndmask_b32 v13, 0, v28, vcc"]);
    assert_eq!(text(&probes[4], true), ["v_cndmask_b32 v14, 0, v29, vcc"]);
    assert_eq!(
        text(without_jump(&probes[5]), true),
        [
            "s_cmp_eq_u32 s74, 8",
            "s_cselect_b32 s46, 1, 0",
            "v_lshrrev_b32 v26, s46, v0",
            "v_lshrrev_b32 v27, s46, v1",
            "image_load v10, v[26:27], s[8:15] dim:SQ_RSRC_IMG_2D unorm",
            "s_load_dwordx8 s[24:31], s[92:93], 0x000060",
            "v_nop",
            "s_load_dwordx8 s[8:15], s[4:5], 0x000700",
            "s_waitcnt vmcnt(1)",
            "v_sub_f32 v6, v24, v9",
            "v_cmp_neq_f32 vcc, 0, v9",
            "s_waitcnt vmcnt(0)",
            "v_mov_b32 v28, 1",
            "v_mov_b32 v29, 1",
            "s_cbranch_scc0 label_0098",
            "v_and_b32 v30, lit(0xf8f8f8f8), v10",
            "v_and_b32 v31, 1, v0",
            "v_and_b32 v32, 1, v1",
            "v_lshl_or_b32 v31, v31, 8, v32",
            "v_lshlrev_b32 v31, 3, v31",
            "v_and_b32 v32, lit(0x0000ffff), v30",
            "v_cmp_eq_u32 s[48:49], v32, v31",
            "v_cndmask_b32 v29, 0, 1, s[48:49]",
            "v_lshrrev_b32 v32, 16, v30",
            "v_cmp_eq_u32 s[48:49], v32, v31",
            "v_cndmask_b32 v28, 0, 1, s[48:49]",
            "v_and_b32 v10, lit(0x07070707), v10",
            "v_add_nc_u32 v7, v11, v10 src1_sel:BYTE_2",
            "v_add_nc_u32 v9, v11, v10 src1_sel:BYTE_0",
            "v_rcp_f32 v6, v6",
            "v_mul_f32 v12, s32, v6",
            "v_add_nc_u32 v6, v8, v10 src1_sel:BYTE_3",
            "v_add_nc_u32 v8, v8, v10 src1_sel:BYTE_1",
        ]
    );

    let rays = rules(ACTIVATE_RAYS);
    assert_eq!(rays.len(), 2);
    assert!(without_jump(&rays[0]).is_empty());
    assert_eq!(
        text(without_jump(&rays[1]), false),
        [
            "s_load_dwordx8 s[16:23], s[48:49], 0x0000c0",
            "s_load_dwordx8 s[8:15], s[48:49], 0x000100",
            "s_cmp_eq_u32 s30, 8",
            "s_cselect_b32 s54, 1, 0",
            "v_mov_b32 v7, s59",
            "v_mov_b32 v6, s58",
            "v_lshrrev_b32 v7, s54, v7",
            "v_lshrrev_b32 v6, s54, v6",
        ]
    );
}

/// What a cell makes of a block's word: the pixels it may put its probe on (nearest, farthest),
/// whether each is the place the map names, and the block it reads.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
struct Choice {
    nearest: [u32; 2],
    farthest: [u32; 2],
    own: [bool; 2],
    block: [u32; 2],
}

/// The choice written out: bytes y, x of the farthest pixel and y, x of the nearest.
fn choice(size: u32, cell: [u32; 2], word: u32) -> Choice {
    let byte = |n: u32| word >> (8 * n) & 0xff;
    let place = |x: u32, y: u32| {
        let at = [x, y];
        if size != 8 {
            return ([0, 1].map(|i| size * cell[i] + at[i]), true);
        }
        let own = (0..2).all(|i| at[i] < 16 && at[i] / 8 == cell[i] % 2);
        ([0, 1].map(|i| 8 * cell[i] + at[i] % 8), own)
    };
    let (nearest, own_nearest) = place(byte(3), byte(2));
    let (farthest, own_farthest) = place(byte(1), byte(0));
    let block = cell.map(|c| if size == 8 { c / 2 } else { c });
    Choice { nearest, farthest, own: [own_nearest, own_farthest], block }
}

/// The stretch's own words, without the reads of textures and tables, on the inputs a lane gets:
/// the cell in `v1, v2` and the block's word in `v3`, the cells' size in `s0`.
fn program() -> NativeProgram {
    let tail = rules(ACTIVATE_PROBES).pop().unwrap();
    let tail = without_jump(&tail);
    let at = |word: u32| tail.iter().position(|&w| w == word).unwrap();
    let mut body = vec![v_mov_b32(0, vgpr(1)), v_mov_b32(1, vgpr(2)), v_mov_b32(10, vgpr(3)), s_mov_b32(74, 0)];
    body.extend(vop3a(0x169, 8, 74, vgpr(0), 0)); // v_mul_lo_u32 v8, s74, v0 (0x2d8)
    body.extend(vop3a(0x169, 11, 74, vgpr(1), 0)); // v_mul_lo_u32 v11, s74, v1 (0x25c)
    body.extend(&tail[..at(0xF000_1108)]); // up to the map's read
    body.extend(&tail[at(0x7E38_0281)..at(0x7E0C_5506)]); // from `v28` to `v_rcp_f32`
    body.extend(&tail[at(0x1018_0C20) + 1..]); // the last two sums
    let pack = |dst: u8, low: u8, high: u8| vop3a(0x36F, dst, vgpr(high), imm_u(16), vgpr(low)); // v_lshl_or_b32
    body.extend(pack(12, 6, 7));
    body.extend(pack(13, 8, 9));
    body.extend(pack(14, 28, 29));
    body.extend(pack(15, 26, 27));
    body.extend((0..4).map(|k| v_mov_b32(8 + k, vgpr(12 + k))));
    NativeProgram { vgprs: 40, ..assemble_compute_program(&body, true, 64, 4) }
}

/// Cells with every parity, at the origin and far from it, and places in every quarter of a block;
/// a block that is all sky has 0xff everywhere.
fn lane_inputs(round: u32) -> Vec<[u32; 4]> {
    (0..64u32)
        .map(|lane| {
            let n = lane.wrapping_mul(0x9E37_79B1).wrapping_add(round.wrapping_mul(0x85EB_CA77));
            let n = (n ^ n >> 15).wrapping_mul(0x2C1B_3C6D);
            let n = n ^ n >> 12;
            let cell = [(lane & 1) + 2 * (n % 240), (lane >> 1 & 1) + 2 * (n >> 8 & 127)];
            let word = match lane % 8 {
                7 => u32::MAX,
                6 => n & 0x1f1f_1f1f,
                _ => n & 0x0f0f_0f0f,
            };
            [cell[0], cell[1], word, 0]
        })
        .collect()
}

/// Cells of 8 pixels read the block they are in, keep every place inside the cell and take it for
/// the map's only where it is; cells of 16 and 32 pixels get what the title's words give.
#[test]
fn a_probe_stays_in_its_cell_at_8_pixels_and_others_keep_the_titles_places() {
    let program = program();
    let mut seen = [[0u32; 2]; 2];
    for size in [8, 16, 32] {
        for round in 0..8 {
            let inputs = lane_inputs(round);
            let run = run_on_gpu(&program, 64, 4, [size, 0, 0, 0], &inputs).unwrap_or_else(|e| panic!("{e}"));
            let Some(out) = run.outputs else {
                assert!(run.is_warp, "only WARP may go without a dispatch");
                eprintln!("{} lacks the wave size, not dispatched", run.adapter_name);
                return;
            };
            for (lane, (input, out)) in inputs.iter().zip(&out).enumerate() {
                let half = |w: u32| [w & 0xffff, w >> 16];
                let got = Choice {
                    nearest: half(out[0]),
                    farthest: half(out[1]),
                    own: half(out[2]).map(|v| v != 0),
                    block: half(out[3]),
                };
                let cell = [input[0], input[1]];
                assert_eq!(got, choice(size, cell, input[2]), "cells of {size}, round {round}, lane {lane}: {input:x?}");
                if size == 8 {
                    for place in [got.nearest, got.farthest] {
                        assert_eq!(place.map(|p| p / 8), cell, "outside of the cell");
                    }
                    for (of, own) in seen.iter_mut().zip(got.own) {
                        of[usize::from(own)] += 1;
                    }
                }
            }
        }
    }
    assert!(seen.iter().flatten().all(|&n| n > 40), "both cases must occur for both places: {seen:?}");
}
