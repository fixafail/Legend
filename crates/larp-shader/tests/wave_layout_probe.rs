// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Every thread of a console compute group keeps its own place in the group,
//! and its console lane, on the host GPU.
//!
//! A program that reads other lanes takes its thread ids from the host wave
//! (`Lower::thread_id`), so it depends on how the driver forms the waves of
//! a group. On an RTX 4080 (driver 621.47) the waves of a 32x2 group are
//! 16x2 tiles: declared that way, both waves took the first row's places and
//! nothing ran in the second (horizontal stripes in the sky, CS_SkyView).
//! `Shader::host_threads` declares such groups as one row instead. The unit
//! test beside it pins that rule; this one runs translated programs, so it
//! also notices a driver whose waves the rule does not cover.
//!
//! Offline only (`Cache: NONE`). WARP without the required wave size runs
//! the translation and the DXIL validation, not the dispatch.

#![cfg(windows)]

#[path = "rdna2_oracle/mod.rs"]
mod rdna2_oracle;

use larp_shader::native::{ComputeIo, NativeProgram, StageIo};
use rdna2_oracle::asm::{
    OUTPUT_BASE_BYTES, RAW_BUFFER_BYTES, S_ENDPGM, S_WAITCNT_0, assemble_compute_program,
    buffer_store_dword_offen, imm_neg, imm_u, s_load_dwordx4, s_mov_b32, sgpr, v_add_nc_u32,
    v_lshlrev_b32, v_mbcnt_hi_u32_b32, v_mbcnt_lo_u32_b32, v_mov_b32, v_readfirstlane_b32, vgpr,
};
use rdna2_oracle::gpu::run_on_gpu;

/// Dwords each thread stores at its place: its packed thread id, its wave's
/// first lane's, and its lane index.
const DWORDS: usize = 3;

fn packed(place: u32, [nx, ny, _]: [u32; 3]) -> u32 {
    (place % nx) | ((place / nx % ny) << 8) | ((place / (nx * ny)) << 16)
}

/// `v[dst] = v[src] * by`, by shifts and additions (`dst` is not `src`).
fn times(dst: u8, src: u8, by: u32) -> Vec<u32> {
    let top = by.ilog2();
    let mut words = vec![v_mov_b32(dst, vgpr(src))];
    for bit in (0..top).rev() {
        words.push(v_lshlrev_b32(dst, imm_u(1), dst));
        if by >> bit & 1 != 0 {
            words.push(v_add_nc_u32(dst, vgpr(dst), src));
        }
    }
    words
}

/// A program that stores at the thread's place in the group, as the console
/// numbers it: x first, then y, then z.
fn layout_program(threads: [u32; 3], wave64: bool) -> NativeProgram {
    // v0..v2 = thread id, s4 = table of the raw buffer's descriptor
    let mut words = vec![s_mov_b32(5, 0x80)];
    words.extend(s_load_dwordx4(8, 4));
    words.push(S_WAITCNT_0);
    // v3 = (z * NY + y) * NX + x
    words.extend(times(4, 2, threads[1]));
    words.push(v_add_nc_u32(4, vgpr(4), 1));
    words.extend(times(3, 4, threads[0]));
    words.extend([
        v_add_nc_u32(3, vgpr(3), 0),
        // v8 = z << 16 | y << 8 | x
        v_lshlrev_b32(8, imm_u(8), 2),
        v_add_nc_u32(8, vgpr(8), 1),
        v_lshlrev_b32(8, imm_u(8), 8),
        v_add_nc_u32(8, vgpr(8), 0),
        // v9 = the same of the wave's first lane
        v_readfirstlane_b32(12, 8),
        v_mov_b32(9, sgpr(12)),
    ]);
    // v10 = lane index
    words.extend(v_mbcnt_lo_u32_b32(10, imm_neg(-1), imm_u(0)));
    if wave64 {
        words.extend(v_mbcnt_hi_u32_b32(10, imm_neg(-1), vgpr(10)));
    }
    words.push(v_lshlrev_b32(22, imm_u(4), 3));
    for k in 0..DWORDS as u8 {
        let at = OUTPUT_BASE_BYTES + 4 * u16::from(k);
        words.extend(buffer_store_dword_offen(8 + k, 22, 8, at));
    }
    words.push(S_ENDPGM);
    NativeProgram {
        io: StageIo::Cs(ComputeIo {
            rsrc2: (5 << 1) | (2 << 11), // s0..s4, thread ids in v0..v2
            threads,
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        ..assemble_compute_program(&[], wave64, 32, DWORDS as u8)
    }
}

#[test]
fn every_thread_keeps_its_place_and_lane_in_the_group() {
    let mut failed = Vec::new();
    for threads in [
        [32, 1, 1],
        [64, 1, 1],
        [8, 4, 1],
        [8, 8, 1],
        [16, 4, 1],
        [16, 8, 1],
        [32, 2, 1], // CS_SkyView
        [32, 4, 1],
        [64, 2, 1],
        [4, 4, 4],
        [1, 1, 64],
        // Groups that are not whole waves, in one row and (the title's own) in several.
        [8, 1, 1],
        [16, 1, 1],
        [25, 1, 1],
        [36, 1, 1],
        [48, 1, 1],
        [80, 1, 1],
        [81, 1, 1],
        [252, 1, 1],
        [1008, 1, 1],
        [4, 4, 1],   // CS_SSSTileClassification
        [6, 6, 1],   // CS_ComputeTerrainVisibility
        [8, 6, 1],   // CS_ShadowTileClassify
        [9, 9, 1],   // CS_SurfacePrimitivesOptimized
        [28, 9, 1],  // CS_CalcPatchErrorHints2x2
        [28, 36, 1], // CS_CalcPatchErrorHints5x5
    ] {
        for wave64 in [false, true] {
            let wave = if wave64 { 64 } else { 32 };
            let places = threads.iter().product::<u32>();
            assert!(usize::from(OUTPUT_BASE_BYTES) + places as usize * 16 <= RAW_BUFFER_BYTES);
            let name = format!("{threads:?} wave{wave}");
            let program = layout_program(threads, wave64);
            let run = run_on_gpu(&program, places as usize, DWORDS, [0; 4], &[])
                .unwrap_or_else(|e| panic!("{name}: {e}"));
            let Some(out) = run.outputs else {
                assert!(run.is_warp, "{name}: only WARP may go without a dispatch");
                eprintln!(
                    "{name}: {} lacks the wave size, not dispatched",
                    run.adapter_name
                );
                continue;
            };
            // As many threads as places: one that is written twice leaves
            // another with the sentinel of the harness.
            let wrong: Vec<u32> = (0..places)
                .filter(|&p| {
                    let first = packed(p - p % wave, threads);
                    out[p as usize][..DWORDS] != [packed(p, threads), first, p % wave]
                })
                .collect();
            eprintln!(
                "{name}: host WaveSize {:?}, {} of {places} places wrong ({})",
                run.emitted_wave_size,
                wrong.len(),
                run.adapter_name
            );
            if let Some(&p) = wrong.first() {
                failed.push(format!(
                    "{name}: {} of {places} places, first {p}: {:x?}",
                    wrong.len(),
                    &out[p as usize][..DWORDS]
                ));
            }
        }
    }
    assert!(failed.is_empty(), "{}", failed.join("\n"));
}
