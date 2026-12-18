// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! A lane reads what another lane of its wave stored in the group's shared
//! memory one instruction before, with no barrier between, on the host GPU.
//!
//! The console runs an instruction for all lanes of a wave before the next,
//! so a program may do that. The host runs the lanes of its wave in step too,
//! but its driver orders a thread's accesses only as far as that thread can
//! tell; the translation puts a fence between them (`lower::lds_fences`) and,
//! between the two host waves of a console wave, group barriers
//! (`lower::lds_meetings`). This runs both cases on the device.
//!
//! Offline only (`Cache: NONE`). WARP without the required wave size runs
//! the translation and the DXIL validation, not the dispatch.

#![cfg(windows)]

#[path = "rdna2_oracle/mod.rs"]
mod rdna2_oracle;

use larp_shader::native::{ComputeIo, NativeProgram, StageIo};
use rdna2_oracle::asm::{
    S_ENDPGM, S_WAITCNT_0, OUTPUT_BASE_BYTES, assemble_compute_program, buffer_store_dword_offen, imm_u,
    s_load_dwordx4, s_mov_b32, s_mov_b64, v_add_nc_u32, v_lshlrev_b32, v_mov_b32, v_xor_b32, vgpr,
};
use rdna2_oracle::gpu::run_on_gpu;

const fn ds_write_b32(addr: u8, data: u8) -> [u32; 2] {
    [0xd834_0000, addr as u32 | (data as u32) << 8]
}

const fn ds_read_b32(vdst: u8, addr: u8) -> [u32; 2] {
    [0xd8d8_0000, addr as u32 | (vdst as u32) << 24]
}

/// Which lane's slot each lane reads, by the bits flipped in its own number.
const FLIPS: [u8; 4] = [1, 8, 16, 31];
/// Times each lane stores a new value and reads the others', in the program.
const ROUNDS: u8 = 8;

/// Every round stores `round * 64 + lane` in the lane's slot and adds up, per flip, what the
/// other lane's slot holds right after.
fn program(lanes: u32, wave64: bool) -> NativeProgram {
    let mut words = vec![s_mov_b32(5, 0x80)];
    words.extend(s_load_dwordx4(8, 4));
    words.push(S_WAITCNT_0);
    words.push(v_lshlrev_b32(2, imm_u(2), 0));
    for (k, flip) in FLIPS.into_iter().enumerate() {
        words.push(v_xor_b32(4 + k as u8, imm_u(flip), 0));
        words.push(v_lshlrev_b32(4 + k as u8, imm_u(2), 4 + k as u8));
        words.push(v_mov_b32(8 + k as u8, imm_u(0)));
    }
    words.push(v_mov_b32(3, vgpr(0)));
    for _ in 0..ROUNDS {
        words.push(v_add_nc_u32(3, imm_u(64), 3));
        words.extend(ds_write_b32(2, 3));
        for k in 0..FLIPS.len() as u8 {
            words.extend(ds_read_b32(12 + k, 4 + k));
        }
        words.push(S_WAITCNT_0);
        for k in 0..FLIPS.len() as u8 {
            words.push(v_add_nc_u32(8 + k, vgpr(8 + k), 12 + k));
        }
    }
    words.push(v_lshlrev_b32(22, imm_u(4), 0));
    for k in 0..FLIPS.len() as u8 {
        words.extend(buffer_store_dword_offen(8 + k, 22, 8, OUTPUT_BASE_BYTES + 4 * u16::from(k)));
    }
    words.push(S_ENDPGM);
    NativeProgram {
        io: StageIo::Cs(ComputeIo {
            rsrc2: (5 << 1) | (2 << 11) | (1 << 15), // s0..s4, thread ids, 512 bytes of LDS
            threads: [lanes, 1, 1],
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        ..assemble_compute_program(&[], wave64, 32, FLIPS.len() as u8)
    }
}

/// The lane whose slot another lane stores into, and the lane that does.
const TAKEN: u8 = 5;
const LEADER: u8 = 0;

/// Every round each lane stores `round * 64 + lane` in its own slot, then one lane stores
/// `round` in another's, in a branch the others jump over, and reads its own back there; after it
/// all read their own slot. What a lane reads adds up in the outputs.
fn leader_program(lanes: u32, wave64: bool) -> NativeProgram {
    let mut words = vec![s_mov_b32(5, 0x80)];
    words.extend(s_load_dwordx4(8, 4));
    words.push(S_WAITCNT_0);
    words.push(v_lshlrev_b32(2, imm_u(2), 0));
    words.extend([4, 5, 8, 9].map(|r| v_mov_b32(r, imm_u(0))));
    words.push(v_mov_b32(6, imm_u(4 * TAKEN)));
    words.push(v_mov_b32(3, vgpr(0)));
    for _ in 0..ROUNDS {
        words.push(v_add_nc_u32(3, imm_u(64), 3));
        words.push(v_add_nc_u32(4, imm_u(1), 4));
        words.extend(ds_write_b32(2, 3));
        words.push(if wave64 { s_mov_b64(12, 126) } else { s_mov_b32(12, 126) }); // EXEC kept
        words.push(0x7da4_0000 | u32::from(imm_u(LEADER))); // v_cmpx_eq_u32 exec, LEADER, v0
        words.push(0xbf88_0000 | 6); // s_cbranch_execz past the six words
        words.extend(ds_write_b32(6, 4));
        words.extend(ds_read_b32(13, 2));
        words.push(S_WAITCNT_0);
        words.push(v_add_nc_u32(9, vgpr(9), 13));
        words.push(if wave64 { s_mov_b64(126, 12) } else { s_mov_b32(126, 12) });
        words.extend(ds_read_b32(12, 2));
        words.push(S_WAITCNT_0);
        words.push(v_add_nc_u32(8, vgpr(8), 12));
    }
    words.push(v_lshlrev_b32(22, imm_u(4), 0));
    for k in 0..2 {
        words.extend(buffer_store_dword_offen(8 + k, 22, 8, OUTPUT_BASE_BYTES + 4 * u16::from(k)));
    }
    words.push(S_ENDPGM);
    NativeProgram {
        io: StageIo::Cs(ComputeIo {
            rsrc2: (5 << 1) | (2 << 11) | (1 << 15), // s0..s4, thread ids, 512 bytes of LDS
            threads: [lanes, 1, 1],
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        ..assemble_compute_program(&[], wave64, 32, 2)
    }
}

#[test]
fn every_lane_reads_what_one_lane_stored_in_its_slot_in_a_branch() {
    for (lanes, wave64) in [(32, false), (32, true)] {
        let name = format!("{lanes} lanes, wave{}", if wave64 { 64 } else { 32 });
        let run = run_on_gpu(&leader_program(lanes, wave64), lanes as usize, 2, [0; 4], &[])
            .unwrap_or_else(|e| panic!("{name}: {e}"));
        let Some(out) = run.outputs else {
            assert!(run.is_warp, "{name}: only WARP may go without a dispatch");
            eprintln!("{name}: {} lacks the wave size, not dispatched", run.adapter_name);
            continue;
        };
        let rounds = u32::from(ROUNDS);
        let sum = rounds * (rounds + 1) / 2;
        for lane in 0..lanes {
            let own = rounds * lane + 64 * sum;
            let after = if lane == u32::from(TAKEN) { sum } else { own };
            let inside = if lane == u32::from(LEADER) { own } else { 0 };
            assert_eq!(out[lane as usize][..2], [after, inside], "{name}, lane {lane} ({})", run.adapter_name);
        }
    }
}

#[test]
fn a_lane_reads_what_another_lane_stored_just_before() {
    let mut failed = Vec::new();
    for (lanes, wave64) in [(32, false), (64, true)] {
        let name = format!("{lanes} lanes, wave{}", if wave64 { 64 } else { 32 });
        let run = run_on_gpu(&program(lanes, wave64), lanes as usize, FLIPS.len(), [0; 4], &[])
            .unwrap_or_else(|e| panic!("{name}: {e}"));
        let Some(out) = run.outputs else {
            assert!(run.is_warp, "{name}: only WARP may go without a dispatch");
            eprintln!("{name}: {} lacks the wave size, not dispatched", run.adapter_name);
            continue;
        };
        let rounds = u32::from(ROUNDS);
        let sum = |lane: u32| rounds * lane + 64 * (rounds * (rounds + 1) / 2);
        let wrong: Vec<_> = (0..lanes)
            .flat_map(|l| FLIPS.into_iter().enumerate().map(move |(k, f)| (l, k, f)))
            .filter(|&(l, k, f)| out[l as usize][k] != sum(l ^ u32::from(f)))
            .collect();
        eprintln!("{name}: {} of {} reads wrong ({})", wrong.len(), lanes as usize * FLIPS.len(), run.adapter_name);
        if let Some(&(l, k, f)) = wrong.first() {
            failed.push(format!(
                "{name}: {} wrong, first lane {l} reading lane {}: {} for {}",
                wrong.len(), l ^ u32::from(f), out[l as usize][k], sum(l ^ u32::from(f))
            ));
        }
    }
    assert!(failed.is_empty(), "{}", failed.join("\n"));
}
