// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Smoke & negative tests for the reusable RDNA 2 CPU-vs-GPU differential oracle
//! harness (`tests/rdna2_oracle/`).
//!
//! Offline-only (`Cache: NONE`, 0% runtime cost). Broad Audit-B2/B3 ISA edge
//! matrices are intentionally kept separate so parallel work can reuse the
//! `tests/rdna2_oracle` harness without merge conflicts.

#![cfg(windows)]

#[path = "rdna2_oracle/mod.rs"]
mod rdna2_oracle;

use rdna2_oracle::asm::{
    LOAD_SHARED, S_WAITCNT_0, SRC_VCC_HI, SRC_VCC_LO, imm_u, s_add_u32, s_buffer_load_shared,
    s_cmp_le_u32, s_cselect_b32, s_mul_hi_i32, s_mul_hi_u32, sgpr, v_add_f32, v_add_nc_u32,
    v_cmp_eq_u32, v_cmp_gt_u32, v_cmp_lt_u32, v_cndmask_b32, v_lshlrev_b32, v_mbcnt_hi_u32_b32,
    v_mbcnt_lo_u32_b32, v_mov_b32, v_mul_f32, v_mul_hi_i32, v_mul_hi_u32, v_readfirstlane_b32,
    v_xor_b32, vgpr,
};
use rdna2_oracle::{OracleCase, OracleError, compare_outputs, diff_programs, run_differential};

/// Smoke test 1 (Wave32): integer ALU, float ALU, uniform root constants,
/// per-lane inputs, compare, and conditional select match bit-for-bit across
/// all 32 lanes.
#[test]
fn smoke_wave32_alu_select_matches_gpu_bit_exact() {
    let lanes = 32usize;
    let lane_inputs: Vec<[u32; 4]> = (0..lanes as u32)
        .map(|l| {
            let f_a = (l as f32) * 0.25 - 3.5;
            let f_b = ((l ^ 0x15) as f32) * 0.5 + 1.0;
            [
                l.wrapping_mul(0x0101_0003).wrapping_add(7),
                0xA5A5_0000 ^ (l << 8) ^ l,
                f_a.to_bits(),
                f_b.to_bits(),
            ]
        })
        .collect();

    // Body (v0 = lane, v1..v4 = lane_inputs, s0..s3 = uniforms, outputs = v8..v9):
    //   v5 = (v1 + s0) ^ (v2 << 1)
    //   v6 = v1 ^ s1
    //   vcc = (v0 > 15)  [v_cmp_gt_u32 v0, 15  --> note: vopc checks src0 > vsrc1, so 15 < v0 is v_cmp_lt_u32(15, v0)]
    //   v8 = vcc ? v5 : v6
    //   v7 = (v3 * v4) + s2(f32)
    //   v9 = vcc ? v7 : v3
    let body = vec![
        v_add_nc_u32(5, sgpr(0), 1),
        v_lshlrev_b32(6, imm_u(1), 2),
        v_xor_b32(5, vgpr(5), 6),
        v_xor_b32(6, sgpr(1), 1),
        v_cmp_gt_u32(imm_u(15), 0), // 15 > lane  (true for lanes 0..15)
        v_cndmask_b32(8, vgpr(6), 5),
        v_mul_f32(7, vgpr(3), 4),
        v_add_f32(7, sgpr(2), 7),
        v_cndmask_b32(9, vgpr(3), 7),
    ];

    let case = OracleCase {
        name: "smoke_wave32_alu_select",
        wave64: false,
        lanes: lanes as u32,
        output_dwords: 2,
        uniforms: [0x1234_5678, 0x00FF_00FF, 2.5f32.to_bits(), 0],
        lane_inputs,
        body,
    };

    let report = run_differential(&case).unwrap_or_else(|e| panic!("{e}"));
    assert!(
        report.gpu_executed,
        "Wave32 non-cross-lane smoke test must always execute on GPU/WARP"
    );
    assert_eq!(report.emitted_wave_size, None);
    eprintln!(
        "[oracle PASS] {} on {} (waves {}..={}, {} B DXIL, {} CPU steps)",
        report.case_name,
        report.adapter_name,
        report.wave_lane_count_min,
        report.wave_lane_count_max,
        report.dxil_bytes,
        report.cpu_steps
    );
    // Sanity check: outputs vary across lanes (not degenerate zeros).
    assert_ne!(report.outputs[0][0], report.outputs[31][0]);
    assert_ne!(report.outputs[0][1], report.outputs[31][1]);
}

/// Smoke test 2 (Wave64): 64-lane compare (`vcc` 64-bit), conditional select,
/// `v_mbcnt_lo/hi` prefix count across the 32-lane wave boundary, and
/// `v_readfirstlane_b32` match bit-for-bit across all 64 lanes (including via
/// Wave64-on-Wave32 lowering on NVIDIA GPUs).
#[test]
fn smoke_wave64_cross_lane_and_select_matches_gpu_bit_exact() {
    let lanes = 64usize;
    let lane_inputs: Vec<[u32; 4]> = (0..lanes as u32)
        .map(|l| [l * 3 + 1, if l % 3 == 0 { 1 } else { 0 }, 100 + l, 0])
        .collect();

    // Body:
    //   vcc = (0 < v2) -> active mask of lanes where lane % 3 == 0 (spans 0..63)
    //   v5  = mbcnt_lo(vcc_lo, 0)
    //   v8  = mbcnt_hi(vcc_hi, v5)    -> exact 64-lane prefix count of (lane % 3 == 0)
    //   s12 = readfirstlane(v1)       -> lane 0's v1 (= 1)
    //   v6  = v3 + s12
    //   v9  = vcc ? v6 : v1
    let mut body = vec![v_cmp_lt_u32(imm_u(0), 2)];
    body.extend_from_slice(&v_mbcnt_lo_u32_b32(5, SRC_VCC_LO, imm_u(0)));
    body.extend_from_slice(&v_mbcnt_hi_u32_b32(8, SRC_VCC_HI, vgpr(5)));
    body.push(v_readfirstlane_b32(12, 1));
    body.push(v_add_nc_u32(6, sgpr(12), 3));
    body.push(v_cndmask_b32(9, vgpr(1), 6));

    let case = OracleCase {
        name: "smoke_wave64_cross_lane_select",
        wave64: true,
        lanes: lanes as u32,
        output_dwords: 2,
        uniforms: [0; 4],
        lane_inputs,
        body,
    };

    let report = run_differential(&case).unwrap_or_else(|e| panic!("{e}"));
    assert!(
        report.emitted_wave_size.is_some(),
        "cross-lane Wave64 test should emit an explicit DXIL WaveSize"
    );
    if report.gpu_executed {
        eprintln!(
            "[oracle PASS] {} on {} (waves {}..={}, emitted WaveSize {:?}, {} B DXIL, {} CPU steps)",
            report.case_name,
            report.adapter_name,
            report.wave_lane_count_min,
            report.wave_lane_count_max,
            report.emitted_wave_size,
            report.dxil_bytes,
            report.cpu_steps
        );
    } else {
        assert!(
            report.is_warp,
            "GPU dispatch skip is only permitted on WARP software adapter, got {}",
            report.adapter_name
        );
        let req = report.emitted_wave_size.expect("emitted_wave_size");
        assert!(
            req < report.wave_lane_count_min || req > report.wave_lane_count_max,
            "WARP skip requires emitted WaveSize({req}) outside {}..={}",
            report.wave_lane_count_min,
            report.wave_lane_count_max
        );
        eprintln!(
            "[oracle WARP-SKIP GPU] {} on {} (WARP waves {}..={} cannot run emitted WaveSize({}); CPU oracle + DXIL validated: {} B, {} CPU steps)",
            report.case_name,
            report.adapter_name,
            report.wave_lane_count_min,
            report.wave_lane_count_max,
            req,
            report.dxil_bytes,
            report.cpu_steps
        );
    }
    // Lane 63 sits strictly after 21 multiples of 3 (0, 3, 6, ..., 60).
    assert_eq!(report.outputs[63][0], 21);
    assert_eq!(report.outputs[0][0], 0);
}

/// Smoke test 3 (Negative): proves that both the comparator and the end-to-end
/// CPU-vs-GPU differential pipeline reliably catch a single-bit divergence on a
/// single lane and report the exact lane, dword, and XOR diff.
#[test]
fn smoke_negative_detects_single_bit_divergence() {
    let lanes = 32usize;
    let lane_inputs: Vec<[u32; 4]> = (0..lanes as u32)
        .map(|l| [0xCAFE_0000 | l, l.wrapping_mul(17), 0, 0])
        .collect();

    // Baseline program: v8 = v1 ^ v2
    let base_body = vec![v_xor_b32(8, vgpr(1), 2)];

    // Perturbed GPU program: identical except lane 17 flips bit 0 of v8.
    let mut perturbed_gpu_body = base_body.clone();
    perturbed_gpu_body.extend([
        v_xor_b32(5, imm_u(1), 8),   // v5 = v8 ^ 1
        v_cmp_eq_u32(imm_u(17), 0),  // vcc = (lane == 17)
        v_cndmask_b32(8, vgpr(8), 5),
        v_mov_b32(9, vgpr(0)),
    ]);

    let case = OracleCase {
        name: "smoke_negative_single_bit",
        wave64: false,
        lanes: lanes as u32,
        output_dwords: 1,
        uniforms: [0; 4],
        lane_inputs,
        body: base_body,
    };

    // 1. Control check: identical program passes cleanly.
    let pass_report = run_differential(&case).unwrap_or_else(|e| panic!("control run failed: {e}"));
    assert!(
        pass_report.gpu_executed,
        "control negative test must execute on GPU/WARP"
    );

    // 2. Unit-level comparator check: flipping bit 0 of lane 13 is caught.
    let mut corrupted = pass_report.outputs.clone();
    corrupted[13][0] ^= 1;
    let cmp_err = compare_outputs(
        "unit_corrupted",
        false,
        lanes,
        1,
        &pass_report.outputs,
        &corrupted,
    )
    .expect_err("comparator must reject single-bit corruption");
    assert_eq!(cmp_err.mismatches.len(), 1);
    assert_eq!(cmp_err.mismatches[0].lane, 13);
    assert_eq!(cmp_err.mismatches[0].dword, 0);
    assert_eq!(cmp_err.mismatches[0].xor_diff(), 1);

    // 3. End-to-end CPU-vs-GPU check: GPU executes `perturbed_gpu_body` (lane 17
    //    flips bit 0), CPU executes `case.body` -> oracle must pinpoint lane 17.
    let err = diff_programs(&case, &perturbed_gpu_body)
        .expect_err("end-to-end oracle must catch GPU single-bit divergence on lane 17");
    match err {
        OracleError::Mismatch(report) => {
            eprintln!("[oracle NEGATIVE PASS] caught expected mismatch:\n{report}");
            assert_eq!(report.mismatches.len(), 1);
            assert_eq!(report.mismatches[0].lane, 17);
            assert_eq!(report.mismatches[0].dword, 0);
            assert_eq!(report.mismatches[0].xor_diff(), 1);
        }
        other => panic!("expected OracleError::Mismatch, got {other}"),
    }
}

/// No mbcnt, lane shuffle or mask-as-data op to request WaveSize for us.
#[test]
fn first_active_lane_without_another_wave_instruction() {
    let case = OracleCase {
        name: "standalone_first_lane",
        wave64: true,
        lanes: 64,
        output_dwords: 1,
        uniforms: [0; 4],
        lane_inputs: (0..64).map(|i| [3 + 17 * i, 0, 0, 0]).collect(),
        body: vec![v_readfirstlane_b32(12, 1), v_mov_b32(8, sgpr(12))],
    };
    let report = run_differential(&case).unwrap_or_else(|e| panic!("{e}"));
    assert!(report.emitted_wave_size.is_some());
    assert!(report.gpu_executed || report.is_warp);
}

/// A wave vote does not narrow EXEC. The marker must reach the entire
/// wave or none of it, including lanes whose own compare was false.
#[test]
fn wave_mask_branches_keep_the_full_exec() {
    for lanes in [32, 64] {
        let eq = if lanes == 64 { 0xbf12_806a } else { 0xbf06_806a };
        let ne = if lanes == 64 { 0xbf13_806a } else { 0xbf07_806a };
        for (branch, compare, write_if_any) in [
            (0xbf86_0001, None, true),      // branch on VCC zero
            (0xbf87_0001, None, false),     // branch on VCC nonzero
            (0xbf84_0001, Some(ne), true),  // branch on !(VCC != 0)
            (0xbf85_0001, Some(eq), true),  // branch on VCC == 0
            (0xbf84_0001, Some(eq), false), // branch on !(VCC == 0)
        ] {
            for mask in [0u64, 1, 1 << (lanes - 1), 0x5555_5555_5555_5555, u64::MAX] {
                let mut body = vec![v_cmp_eq_u32(imm_u(1), 1)];
                body.extend(compare);
                body.extend([branch, v_mov_b32(8, imm_u(47))]);
                let case = OracleCase {
                    name: "wave_mask_branch", wave64: lanes == 64, lanes,
                    output_dwords: 1, uniforms: [0; 4],
                    lane_inputs: (0..lanes).map(|i| [((mask >> i) & 1) as u32, 0, 0, 0]).collect(),
                    body,
                };
                let report = run_differential(&case)
                    .unwrap_or_else(|e| panic!("lanes {lanes} branch {branch:x} mask {mask:x}: {e}"));
                assert!(report.gpu_executed || report.is_warp);
                let expected = if (mask != 0) == write_if_any { 47 } else { 0 };
                assert!(report.outputs.iter().all(|lane| lane[0] == expected));
                if mask == 1 && compare.is_none() {
                    eprintln!("wave{lanes} {branch:x} on {} GPU={}", report.adapter_name, report.gpu_executed);
                }
            }
        }
    }
}

/// Raw lane values that leave an all-lanes section must retain their
/// source lane. Exercise the other half of a split wave as well.
#[test]
fn raw_lane_moves_in_whole_wave_sections() {
    for (lanes, save, restore) in [
        (32, 0xbe82_3dc1, 0xbefe_0302),
        (64, 0xbe82_25c1, 0xbefe_0402),
    ] {
        for pick in [Some(1u32), Some(lanes - 1), None] {
            let mut body = vec![save]; // s_or_saveexec s2, -1
            if let Some(lane) = pick {
                // readlane s6, v1, lane
                body.extend([0xd760_0006, ((128 + lane) << 9) | 0x101, restore, v_mov_b32(8, sgpr(6))]);
            } else {
                // v_mov_b32 v8, v1 row_mirror
                body.extend([0x7e10_02fa, 0xff09_4001, restore]);
            }
            let case = OracleCase {
                name: "whole_wave_raw", wave64: lanes == 64, lanes,
                output_dwords: 1, uniforms: [0; 4],
                lane_inputs: (0..lanes).map(|i| [i, 0, 0, 0]).collect(),
                body,
            };
            let report = run_differential(&case)
                .unwrap_or_else(|e| panic!("lanes {lanes} pick {pick:?}: {e}"));
            assert!(report.gpu_executed || report.is_warp);
            for (i, out) in report.outputs.iter().enumerate() {
                assert_eq!(out[0], pick.unwrap_or(i as u32 ^ 15));
            }
        }
    }
}

/// The thread id addresses both the input and the result, so missing
/// threads leave holes. Each lane writes a nonzero, distinct value.
#[test]
fn partial_wave_threads_cover_the_output() {
    for lanes in [33, 36, 48, 63, 64] {
        let case = OracleCase {
            name: "partial_group", wave64: true, lanes,
            output_dwords: 2, uniforms: [0; 4],
            lane_inputs: (0..lanes).map(|i| [3 + 17 * i, 0, 0, 0]).collect(),
            body: vec![v_readfirstlane_b32(6, 1), v_mov_b32(8, vgpr(1)), v_mov_b32(9, sgpr(6))],
        };
        let report = run_differential(&case).unwrap_or_else(|e| panic!("lanes {lanes}: {e}"));
        assert!(report.gpu_executed || report.is_warp);
        for (i, out) in report.outputs.iter().enumerate() {
            assert_eq!(out[..2], [3 + 17 * i as u32, 3]);
        }
    }
}

#[test]
fn dpp_destination_rows_use_the_console_lane() {
    for lanes in [32, 64] {
        for (rows, banks) in [(12, 15), (3, 15), (6, 5), (15, 10)] {
            let case = OracleCase {
                name: "dpp_rows", wave64: lanes == 64, lanes,
                output_dwords: 1, uniforms: [0; 4],
                lane_inputs: (0..lanes).map(|i| [100 + i, 0, 0, 0]).collect(),
                body: vec![v_mov_b32(8, imm_u(47)), 0x7e10_02fa,
                    (rows << 28) | (banks << 24) | 0x0009_4001],
            };
            let report = run_differential(&case)
                .unwrap_or_else(|e| panic!("lanes {lanes} mask {rows:x}/{banks:x}: {e}"));
            assert!(report.gpu_executed || report.is_warp);
            for (i, out) in report.outputs.iter().enumerate() {
                let enabled = rows >> (i >> 4) & banks >> ((i >> 2) & 3) & 1 != 0;
                let expected = if enabled { 100 + (i as u32 ^ 15) } else { 47 };
                assert_eq!(out[0], expected, "lane {i}");
            }
        }
    }
}

#[test]
fn masked_fetch_obeys_exec_fi_and_bound_control() {
    for (lanes, save, restore) in [
        (32, 0xbe82_3c6a, 0xbefe_0302),
        (64, 0xbe82_246a, 0xbefe_0402),
    ] {
        for flags in 0..4 {
            let fi = flags & 1;
            let bc = flags & 2;
            for (op, words) in [
                ("mirror", [0x7e10_02fa, 0xff01_4001 | (flags << 18)]),
                ("perm", [0xd777_0008 | (flags << 11), 0x0201_0101]),
                ("cross", [0xd778_0008 | (flags << 11), 0x0201_0101]),
                ("dpp8", [0x7e10_02e9 + fi, 1]),
                ("swizzle", [0xd8d4_041f, 0x0800_0001]),
            ] {
                if (op == "dpp8" && bc != 0) || (op == "swizzle" && flags != 0) {
                    continue;
                }
                let case = OracleCase {
                    name: "masked_fetch", wave64: lanes == 64, lanes,
                    output_dwords: 1, uniforms: [0; 4],
                    lane_inputs: (0..lanes).map(|i| [100 + i, u32::from(i % 4 != 0), 0, 0]).collect(),
                    body: vec![
                        v_mov_b32(8, imm_u(47)), v_cmp_eq_u32(imm_u(1), 2), save,
                        words[0], words[1], 0xbf8c_0000, restore,
                    ],
                };
                let report = run_differential(&case)
                    .unwrap_or_else(|e| panic!("{op} width {lanes} flags {flags}: {e}"));
                assert!(report.gpu_executed || report.is_warp);
                for (i, out) in report.outputs.iter().enumerate() {
                    let j = match op {
                        "mirror" => i ^ 15,
                        "perm" => i & !15,
                        "cross" => (i & !15) ^ 16,
                        "dpp8" => i & !7,
                        _ => i ^ 1,
                    };
                    let expected = if i % 4 == 0 {
                        47
                    } else if j % 4 != 0 || fi != 0 {
                        100 + j as u32
                    } else if bc != 0 || matches!(op, "dpp8" | "swizzle") {
                        0
                    } else {
                        47
                    };
                    assert_eq!(out[0], expected, "{op} width {lanes} flags {flags} lane {i}");
                }
            }
        }
    }
}

#[test]
fn compute_lane_select_wraps_and_ignores_exec() {
    for (lanes, save, restore) in [
        (32, 0xbe82_3c6a, 0xbefe_0302),
        (64, 0xbe82_246a, 0xbefe_0402),
    ] {
        for selector in [lanes, lanes + 1, u32::MAX, lanes - 1] {
            let selected = selector % lanes;
            let immediate = (selector <= 64).then(|| (u32::from(imm_u(selector as u8)), false));
            for (operand, masked) in [(0, false), (0, true)].into_iter().chain(immediate) {
                let mut body = vec![v_mov_b32(9, imm_u(47))];
                if masked {
                    // Disable the selected lane. Both transfers ignore EXEC.
                    body.extend([v_cmp_eq_u32(imm_u(1), 2), save]);
                }
                body.extend([
                    0xd760_0006, 0x101 | (operand << 9), // v_readlane_b32 s6, v1, selector
                    0xd761_0009, 0x087 | (operand << 9), // v_writelane_b32 v9, 7, selector
                ]);
                if masked {
                    body.push(restore);
                }
                body.push(v_mov_b32(8, sgpr(6)));
                let case = OracleCase {
                    name: "compute_lane_select", wave64: lanes == 64, lanes,
                    output_dwords: 2, uniforms: [selector, 0, 0, 0],
                    lane_inputs: (0..lanes)
                        .map(|i| [100 + i, u32::from(i != selected), 0, 0]).collect(),
                    body,
                };
                let report = run_differential(&case)
                    .unwrap_or_else(|e| panic!("width {lanes} selector {selector} op {operand} mask {masked}: {e}"));
                assert!(report.gpu_executed || report.is_warp);
                for (i, out) in report.outputs.iter().enumerate() {
                    assert_eq!(out[0], 100 + selected);
                    assert_eq!(out[1], if i as u32 == selected { 7 } else { 47 });
                }
            }
        }
    }
}

#[test]
fn gfx103_legacy_multiply_adds_are_fused() {
    use rdna2_oracle::asm::{vop2, vop3a};

    // (1 + 2^-12)^2 - (1 + 2^-11) retains exactly 2^-24 in one rounding.
    // The following products must instead be +0 even for infinity and NaN.
    let values = [
        [0x3f80_0800, 0x3f80_0800, 0xbf80_1000, 0],
        [0, f32::INFINITY.to_bits(), 1f32.to_bits(), 0],
        [f32::NEG_INFINITY.to_bits(), (-0.0f32).to_bits(), (-2f32).to_bits(), 0],
        [f32::NAN.to_bits(), 0, 3f32.to_bits(), 0],
        [(-0.0f32).to_bits(), f32::NAN.to_bits(), (-0.0f32).to_bits(), 0],
    ];
    let mut body = vop3a(0x140, 8, vgpr(1), vgpr(2), vgpr(3)).to_vec();
    body.extend([v_mov_b32(9, vgpr(3)), vop2(6, 9, vgpr(1), 2)]);
    for lanes in [32, 64] {
        let case = OracleCase {
            name: "gfx103_legacy_fma", wave64: lanes == 64, lanes,
            output_dwords: 2, uniforms: [0; 4],
            lane_inputs: values.into_iter().cycle().take(lanes as usize).collect(),
            body: body.clone(),
        };
        let report = run_differential(&case).unwrap_or_else(|e| panic!("wave{lanes}: {e}"));
        assert!(report.gpu_executed || report.is_warp);
        eprintln!("wave{lanes} {} GPU={}", report.adapter_name, report.gpu_executed);
        for (i, out) in report.outputs.iter().enumerate() {
            let expected = [0x3380_0000, 0x3f80_0000, 0xc000_0000, 0x4040_0000, 0];
            assert_eq!(out[..2], [expected[i % values.len()]; 2], "lane {i}");
        }
    }
}

#[test]
fn single_rounding_for_scalar_and_packed_half_fma() {
    use rdna2_oracle::asm::{vop2, vop3a};

    let mut body = vec![v_mov_b32(8, vgpr(4)), v_mov_b32(9, vgpr(4)), v_mov_b32(10, vgpr(3))];
    body.extend(vop3a(0x34b, 8, vgpr(1), vgpr(2), vgpr(3)));
    let mut high = vop3a(0x34b, 9, vgpr(1), vgpr(2), vgpr(3));
    high[0] |= 15 << 11;
    body.extend(high);
    body.push(vop2(0x36, 10, vgpr(1), 2));
    // v_pk_fma_f16 v11, v1, v2, v3 with op_sel_hi = [1,1,1].
    body.extend([0xcc0e_400b, (3 << 27) | (259 << 18) | (258 << 9) | 257]);

    let inputs: [[u32; 3]; 16] = [
        [0x6a00, 0x3c03, 0x0400], [0x6a00, 0x3c03, 0x8400],
        [0x6a00, 0x3c02, 0x0400], [0x6a00, 0x3c04, 0x0400],
        [0x6a00, 0x3c03, 0], [0x6a00, 0x3c01, 0x8400],
        [0xea00, 0x3c03, 0x8400], [0xea00, 0x3c03, 0x0400],
        [1, 0x3800, 0], [3, 0x3800, 0], [0x3c00, 0x3c00, 0xbc00],
        [0x7bff, 0x4000, 0], [0x7bff, 0x3c00, 0x4c00],
        [0x8000, 0x3c00, 0x8000], [0x0400, 0x3800, 0x01ff],
        [0x6a00, 0x3c03, 1],
    ];
    for lanes in [32, 64] {
        let mut seed = 0xc07e_c71fu32;
        let mut random = || {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            // Replace infinities and NaNs, preserving finite bit patterns.
            let mut value = seed;
            for mask in [0x7c00, 0x7c00_0000] {
                if value & mask == mask {
                    value ^= mask;
                }
            }
            value
        };
        let case = OracleCase {
            name: "half_fma_rne", wave64: lanes == 64, lanes,
            output_dwords: 4, uniforms: [0; 4],
            lane_inputs: (0..lanes as usize).map(|i| {
                if i >= inputs.len() {
                    return [random(), random(), random(), random()];
                }
                let lo = inputs[i];
                let hi = inputs[(i + 1) % inputs.len()];
                let pair = |j: usize| lo[j] | (hi[j] << 16);
                [pair(0), pair(1), pair(2), 0x1234_5678]
            }).collect(),
            body: body.clone(),
        };
        let report = run_differential(&case).unwrap_or_else(|e| panic!("wave{lanes}: {e}"));
        assert!(report.gpu_executed || report.is_warp);
        eprintln!("wave{lanes} {} GPU={}", report.adapter_name, report.gpu_executed);
        // 3081 + 2^-14 rounds up, 3081 - 2^-14 rounds down.
        assert_eq!(report.outputs[0], [0x1234_6a05, 0x6a04_5678, 0x8400_6a05, 0x6a04_6a05]);
    }
}

#[test]
fn division_extreme_exponents() {
    use rdna2_oracle::asm::{assemble_compute_program, vop1, vop3a, vop3a_mod};
    use rdna2_oracle::{compare_outputs, gpu};

    // Test the whole reciprocal refinement against CPU division. This oracle
    // must not share the translator's exponent thresholds or scaling logic.
    let pow = |n: i32| f32::from_bits(((127 + n) as u32) << 23);
    let inputs = [
        (pow(105), pow(104)), (1., pow(-110)), (pow(-110), pow(-50)),
        (f32::MAX, 2.), (f32::MIN_POSITIVE, 2.), (-pow(95), 1.),
        (pow(96), -1.), (1., f32::MAX), (pow(-126), pow(-126)),
        (pow(104), pow(105)), (pow(126), pow(127)), (pow(-110), pow(20)),
        (pow(95), pow(-32)), (pow(96), pow(-31)), (pow(-123), pow(3)),
        (pow(-122), pow(5)), (f32::from_bits(1), f32::from_bits(1)),
        (f32::from_bits(1), 1.), (1., f32::from_bits(1)),
        (f32::from_bits(3), 2.), (f32::from_bits(1), f32::MAX),
        (f32::MIN_POSITIVE, 1.5), (f32::MIN_POSITIVE, -1.5),
        (1., pow(127)), (pow(-126), pow(24)), (-pow(-126), pow(23)),
        (0., 1.), (-1., 0.), (f32::INFINITY, 2.), (-2., f32::INFINITY),
        (f32::from_bits(0x007f_ffff), 1.), (pow(105), -pow(104)),
    ];
    for numerator_last in [true, false] {
        let scale = |v, src| {
            let mut op = vop3a(0x16d, v, vgpr(src), vgpr(2), vgpr(1));
            op[0] |= 106 << 8;
            op
        };
        let mut scales = [scale(5, 2), scale(6, 1)];
        if !numerator_last {
            scales.reverse();
        }
        let mut body = scales.concat();
        body.push(vop1(0x2a, 7, vgpr(5)));
        let neg_mul_add = |dst, x, y, z| vop3a_mod(0x14b, dst, vgpr(x), vgpr(y), z, 0, 1, 0, false, 0);
        body.extend(neg_mul_add(12, 5, 7, 242)); // 1 - d * r
        body.extend(vop3a(0x14b, 7, vgpr(12), vgpr(7), vgpr(7)));
        body.push(v_mul_f32(13, vgpr(6), 7));
        body.extend(neg_mul_add(14, 5, 13, vgpr(6)));
        body.extend(vop3a(0x14b, 13, vgpr(14), vgpr(7), vgpr(13)));
        body.extend(neg_mul_add(14, 5, 13, vgpr(6)));
        body.extend(vop3a(0x16f, 15, vgpr(14), vgpr(7), vgpr(13)));
        body.extend(vop3a(0x15f, 8, vgpr(15), vgpr(2), vgpr(1)));
        for lanes in [32, 64] {
            let code = assemble_compute_program(&body, lanes == 64, lanes, 1);
            let mut rows = Vec::new();
            let mut want = Vec::new();
            for (n, d) in inputs.into_iter().cycle().take(lanes as usize) {
                rows.push([n.to_bits(), d.to_bits(), 0, 0]);
                want.push([(n / d).to_bits(), 0, 0, 0]);
            }
            let run = gpu::run_on_gpu(&code, rows.len(), 1, [0; 4], &rows).unwrap();
            if let Some(got) = run.outputs {
                compare_outputs("division", lanes == 64, rows.len(), 1, &want, &got)
                    .unwrap_or_else(|e| panic!("numerator_last={numerator_last} {e}"));
                eprintln!("{} Wave{lanes} numerator_last={numerator_last}", run.adapter_name);
            } else {
                assert!(run.is_warp);
            }
        }
    }
}

#[test]
fn inline_binary64_constants_keep_both_words() {
    use rdna2_oracle::asm::{assemble_compute_program, vop3a};
    use rdna2_oracle::{compare_outputs, gpu};

    let patterns = [
        0x3fe0_0000_0000_0000u64, 0xbfe0_0000_0000_0000,
        0x3ff0_0000_0000_0000, 0xbff0_0000_0000_0000,
        0x4000_0000_0000_0000, 0xc000_0000_0000_0000,
        0x4010_0000_0000_0000, 0xc010_0000_0000_0000,
        0x3fc4_5f30_6dc9_c882,
    ];
    for (code, bits) in (240u16..=248).zip(patterns) {
        let mut body = vec![
            0xbe8c_0400 | u32::from(code), // s_mov_b64 s[12:13], inline
            v_mov_b32(8, sgpr(12)), v_mov_b32(9, sgpr(13)),
        ];
        // v_lshlrev_b64 v[10:11], v1, inline (shift by zero).
        body.extend(vop3a(0x2ff, 10, vgpr(1), code, 0));
        let lo = bits as u32;
        let hi = (bits >> 32) as u32;
        for lanes in [32, 64] {
            let program = assemble_compute_program(&body, lanes == 64, lanes, 4);
            let rows = vec![[0; 4]; lanes as usize];
            let want = vec![[lo, hi, lo, hi]; rows.len()];
            let scalar = assemble_compute_program(&body[..3], lanes == 64, lanes, 2);
            let cpu = rdna2_oracle::cpu::execute(&rdna2_oracle::cpu::CpuRunInput {
                code: &scalar.code, wave64: lanes == 64, lanes: rows.len(),
                output_dwords: 2, uniforms: [0; 4], lane_inputs: &rows,
            }).unwrap();
            compare_outputs("scalar64", lanes == 64, rows.len(), 2, &want, &cpu.outputs).unwrap();
            let run = gpu::run_on_gpu(&program, rows.len(), 4, [0; 4], &rows).unwrap();
            if let Some(got) = run.outputs {
                compare_outputs("inline64", lanes == 64, rows.len(), 4, &want, &got)
                    .unwrap_or_else(|e| panic!("code={code} {e}"));
            } else {
                assert!(run.is_warp);
            }
        }
    }
}

#[test]
fn legacy_products_and_proven_median_operands_keep_their_bits() {
    use rdna2_oracle::asm::{SRC_LITERAL, vop1, vop2, vop3a};

    // v5 and v6 are finite unsigned conversions. v7 is also finite and
    // cannot be -0. v2 has no such guarantee.
    let mut body = vec![
        vop1(0x06, 5, vgpr(1)),
        vop1(0x06, 6, vgpr(4)),
        v_mul_f32(7, vgpr(5), 6),
        vop2(0x07, 8, vgpr(5), 7),
    ];
    body.extend(vop3a(0x157, 9, vgpr(2), vgpr(5), vgpr(6)));
    body.extend(vop3a(0x157, 10, vgpr(5), vgpr(6), vgpr(7)));
    body.extend([v_mul_f32(12, SRC_LITERAL, 5), (1.0f32 / 1024.0).to_bits(), vop1(0x20, 11, vgpr(12))]);
    let cases = [
        [0, 0x7fc0_0001, 0, 1],
        [3, 0xff80_0000, 0, 0],
        [7, 0x7f80_0000, 0, 3],
        [9, 0x8000_0000, 0, 23],
        [65, 0x0000_0001, 0, 64],
        [1025, 0x8000_0001, 0, 123],
        [u32::MAX, 0x7f80_0001, 0, 32767],
        [12345, 0x4000_0000, 0, 1],
    ];
    for lanes in [32, 64] {
        let case = OracleCase {
            name: "finite_legacy_med3_fract", wave64: lanes == 64, lanes,
            output_dwords: 4, uniforms: [0; 4],
            lane_inputs: cases.into_iter().cycle().take(lanes as usize).collect(),
            body: body.clone(),
        };
        let report = run_differential(&case).unwrap_or_else(|e| panic!("wave{lanes}: {e}"));
        assert!(report.gpu_executed || report.is_warp);
        eprintln!("wave{lanes} {} GPU={}", report.adapter_name, report.gpu_executed);
    }
}

#[test]
fn bounded_vector_loop_keeps_the_last_iteration() {
    use rdna2_oracle::asm::{s_mov_b32, s_mov_b64};
    for lanes in [32, 64] {
        let mov = if lanes == 32 { s_mov_b32 } else { s_mov_b64 };
        let body = vec![
            mov(20, 126), // save EXEC
            v_mov_b32(8, imm_u(0)),
            v_mov_b32(9, vgpr(1)),
            v_mov_b32(6, imm_u(8)),
            v_add_nc_u32(8, imm_u(1), 8),
            v_xor_b32(9, vgpr(8), 9),
            v_cmp_lt_u32(vgpr(8), 6),
            mov(126, 106), // EXEC = VCC
            0xbf89_fffb, // s_cbranch_execnz back to the add
            mov(126, 20),
        ];
        let case = OracleCase {
            name: "bounded_vector_loop", wave64: lanes == 64, lanes,
            output_dwords: 2, uniforms: [0; 4],
            lane_inputs: (0..lanes).map(|i| [0x8000_ffff ^ i, 0, 0, 0]).collect(),
            body,
        };
        let report = run_differential(&case).unwrap_or_else(|e| panic!("wave{lanes}: {e}"));
        assert!(report.gpu_executed || report.is_warp);
        eprintln!("wave{lanes} {} GPU={}", report.adapter_name, report.gpu_executed);
    }
}

/// The last step of the console's division, `high + 1` where the remainder still holds the
/// divisor, over a product's upper half: the factors read from a constant buffer (one value for
/// the whole group) and, for the last word, per thread. NVIDIA's compiler (driver 610.88 on
/// an RTX 3060 Ti) took the lower half there while the translation multiplied in 64 bits.
#[test]
fn the_upper_half_of_a_shared_product_survives_a_choice() {
    let sets = [
        [1u32, 1, 1],
        [1, 1, 0],
        [8, 0x1fff_ffff, 0x1fff_ffff],
        [54, 0x0888_8888, 30],
        [0x1234_5678, 0x9abc_def0, u32::MAX],
        [u32::MAX, u32::MAX, u32::MAX],
        [0x8000_0000, 0x8000_0000, 7],
        [0x8000_0001, 3, 4],
    ];
    for lanes in [32u32, 64] {
        for set @ [a, b, c] in sets {
            let mut body = LOAD_SHARED.to_vec();
            for k in 0..3 {
                body.extend_from_slice(&s_buffer_load_shared(12 + k, 4 * k));
            }
            body.push(S_WAITCNT_0);
            // v8, v9: the scalar forms, chosen by b <= c.
            for (out, high) in [(8u8, s_mul_hi_u32(15, 12, 13)), (9, s_mul_hi_i32(15, 12, 13))] {
                body.extend_from_slice(&[
                    high,
                    s_add_u32(16, 15, imm_u(1) as u8),
                    s_cmp_le_u32(13, 14),
                    s_cselect_b32(17, 16, 15),
                    v_mov_b32(out, sgpr(17)),
                ]);
            }
            // v10: the vector form of the shared factors, chosen by b < c.
            body.extend_from_slice(&v_mul_hi_u32(5, sgpr(12), sgpr(13)));
            body.push(v_add_nc_u32(6, imm_u(1), 5));
            body.push(v_mov_b32(7, sgpr(14)));
            body.push(v_cmp_lt_u32(sgpr(13), 7));
            body.push(v_cndmask_b32(10, vgpr(5), 6));
            // v11: the vector form of each thread's own factors.
            body.extend_from_slice(&v_mul_hi_i32(11, vgpr(1), vgpr(2)));
            let inputs: Vec<[u32; 4]> = (0..lanes)
                .map(|i| [a.wrapping_mul(2 * i + 1), b.rotate_left(i), 0, 0])
                .collect();
            let case = OracleCase {
                name: "upper_half_of_a_shared_product",
                wave64: lanes == 64,
                lanes,
                output_dwords: 4,
                uniforms: [a, b, c, 0],
                lane_inputs: inputs.clone(),
                body,
            };
            let report = run_differential(&case)
                .unwrap_or_else(|e| panic!("lanes {lanes} factors {set:x?}: {e}"));
            assert!(report.gpu_executed || report.is_warp);
            // Once more without the reference interpreter's own arithmetic.
            let high = (u128::from(a) * u128::from(b) >> 32) as u32;
            let signed = |a: u32, b: u32| (i128::from(a as i32) * i128::from(b as i32) >> 32) as u32;
            let one = |on: bool, x: u32| if on { x.wrapping_add(1) } else { x };
            for (i, out) in report.outputs.iter().enumerate() {
                let [x, y, ..] = inputs[i];
                let expected =
                    [one(b <= c, high), one(b <= c, signed(a, b)), one(b < c, high), signed(x, y)];
                assert_eq!(*out, expected, "thread {i}, factors {set:x?}");
            }
        }
    }
}

// Legend[FAC] (FiXaFAiL): compare with host arithmetic independently of the interpreter.
fn check_arithmetic(body: &[u32], uniforms: [u32; 4], inputs: &[[u32; 4]], expected: &[[u32; 4]]) {
    let n = inputs.len();
    let code = rdna2_oracle::asm::assemble_compute_program(body, n == 64, n as u32, 4);
    let result = rdna2_oracle::gpu::run_on_gpu(&code, n, 4, uniforms, inputs).unwrap();
    if let Some(rows) = result.outputs {
        assert_eq!(rows, expected, "lanes {n}, uniforms {uniforms:x?}");
    } else {
        assert!(result.is_warp, "hardware must return all lanes");
    }
}

#[test]
fn signed_scc_is_overflow_for_add_sub_and_addk() {
    use rdna2_oracle::asm::{s_mov_b32, sop2, sopk};
    let body = [
        sop2(2, 12, 0, 1),
        s_cselect_b32(13, 129, 128),
        v_mov_b32(8, 13),
        sop2(3, 14, 0, 1),
        s_cselect_b32(15, 129, 128),
        v_mov_b32(9, 15),
        s_mov_b32(16, 0),
        sopk(15, 16, 1),
        s_cselect_b32(17, 129, 128),
        v_mov_b32(10, 17),
        s_mov_b32(18, 0),
        sopk(15, 18, -1),
        s_cselect_b32(19, 129, 128),
        v_mov_b32(11, 19),
    ];
    for (x, y) in [
        (i32::MIN, -1),
        (i32::MAX, 1),
        (i32::MIN, 1),
        (i32::MAX, -1),
        (9, -3),
    ] {
        let row = [
            x.overflowing_add(y).1,
            x.overflowing_sub(y).1,
            x.overflowing_add(1).1,
            x.overflowing_add(-1).1,
        ]
        .map(u32::from);
        for n in [32, 64] {
            check_arithmetic(
                &body,
                [x as u32, y as u32, 0, 0],
                &vec![[0; 4]; n],
                &vec![row; n],
            );
        }
    }
}

#[test]
fn rpi_half_neighbors_and_cndmask_output_modifiers() {
    use rdna2_oracle::asm::{vop1, vop3a_mod};
    let mut body = vec![vop1(12, 8, vgpr(1)), v_cmp_lt_u32(imm_u(0), 3)];
    body.extend(vop3a_mod(
        0x101,
        9,
        vgpr(2),
        vgpr(4),
        SRC_VCC_LO,
        0,
        0,
        0,
        true,
        0,
    ));
    body.extend(vop3a_mod(
        0x101,
        10,
        vgpr(2),
        vgpr(4),
        SRC_VCC_LO,
        0,
        0,
        0,
        false,
        1,
    ));
    body.push(v_mov_b32(11, vgpr(1)));
    for n in [32, 64] {
        let mut input = Vec::new();
        let mut expected = Vec::new();
        for i in 0..n {
            let raw = [0x3effffff, 0x3f000000, 0x3f000001, 0x4b000001][i % 4];
            let x = raw | (((i as u32 >> 2) & 1) << 31);
            let y = [0.25f32, 2.0][(i >> 3) & 1];
            let flag = (i as u32 >> 4) & 1;
            input.push([x, y.to_bits(), flag, (-y).to_bits()]);
            let selected = if flag == 0 { y } else { -y };
            let rounded = (f64::from(f32::from_bits(x)) + 0.5).floor() as i32;
            expected.push([
                rounded as u32,
                selected.clamp(0.0, 1.0).to_bits(),
                (2.0 * selected).to_bits(),
                x,
            ]);
        }
        check_arithmetic(&body, [0; 4], &input, &expected);
    }
}
