// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Reusable RDNA 2 CPU-vs-GPU differential oracle harness for `larp-shader`.
//!
//! Offline-only (`crates/larp-shader/tests/`, **0% runtime cost**, **Cache: NONE**).
//! Given any synthetic RDNA 2 compute microprogram (Wave32 or Wave64), this
//! harness executes the exact same GFX10 bytecode on:
//!
//! 1. An independent RDNA 2 CPU reference interpreter ([`cpu`]), and
//! 2. `larp-shader` → DXIL (validated via `dxil.dll` when present) → host SM 6.6
//!    D3D12 GPU ([`gpu`]).
//!
//! Every lane's output dwords are compared bit-for-bit.

#![allow(dead_code)]

pub mod agility;
pub mod asm;
pub mod cpu;
pub mod gpu;

use std::fmt;

/// A single differential test case for a synthetic RDNA 2 compute microprogram.
#[derive(Debug, Clone)]
pub struct OracleCase {
    pub name: &'static str,
    pub wave64: bool,
    pub lanes: u32,
    pub output_dwords: u8,
    pub uniforms: [u32; 4],
    pub lane_inputs: Vec<[u32; 4]>,
    pub body: Vec<u32>,
}

/// Bit-exact mismatch on one lane and one output dword.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct LaneMismatch {
    pub lane: usize,
    pub dword: usize,
    pub expected: u32,
    pub actual: u32,
}

impl LaneMismatch {
    pub fn xor_diff(self) -> u32 {
        self.expected ^ self.actual
    }
}

impl fmt::Display for LaneMismatch {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "lane {:02} out[{}]: expected {:#010x} ({:e}), got {:#010x} ({:e}), xor {:#010x}",
            self.lane,
            self.dword,
            self.expected,
            f32::from_bits(self.expected),
            self.actual,
            f32::from_bits(self.actual),
            self.xor_diff(),
        )
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MismatchReport {
    pub case_name: String,
    pub wave64: bool,
    pub lanes: usize,
    pub output_dwords: usize,
    pub mismatches: Vec<LaneMismatch>,
}

impl fmt::Display for MismatchReport {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        writeln!(
            f,
            "RDNA2 differential oracle mismatch in `{}` (wave{}, {} lanes, {} dwords/lane): {} mismatch(es):",
            self.case_name,
            if self.wave64 { 64 } else { 32 },
            self.lanes,
            self.output_dwords,
            self.mismatches.len()
        )?;
        for m in self.mismatches.iter().take(16) {
            writeln!(f, "  - {m}")?;
        }
        if self.mismatches.len() > 16 {
            writeln!(f, "  ... and {} more", self.mismatches.len() - 16)?;
        }
        Ok(())
    }
}

#[derive(Debug, Clone)]
pub struct OracleReport {
    pub case_name: String,
    pub adapter_name: String,
    pub is_warp: bool,
    pub wave_lane_count_min: u32,
    pub wave_lane_count_max: u32,
    pub emitted_wave_size: Option<u32>,
    /// `true` when executed and bit-compared on the GPU; `false` strictly when
    /// running on WARP with an emitted `WaveSize` outside
    /// `[wave_lane_count_min..=wave_lane_count_max]` (CPU oracle + translation
    /// + DXIL validation still ran and succeeded).
    pub gpu_executed: bool,
    pub dxil_bytes: usize,
    pub cpu_steps: usize,
    pub outputs: Vec<[u32; 4]>,
}

#[derive(Debug)]
pub enum OracleError {
    Cpu(cpu::CpuError),
    Gpu(String),
    Mismatch(MismatchReport),
}

impl fmt::Display for OracleError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            OracleError::Cpu(e) => write!(f, "CPU oracle error: {e}"),
            OracleError::Gpu(e) => write!(f, "GPU runner error: {e}"),
            OracleError::Mismatch(r) => write!(f, "{r}"),
        }
    }
}

impl std::error::Error for OracleError {}

/// Compares `expected` (CPU oracle) against `actual` (GPU readback) bit-for-bit
/// across all `lanes` and `output_dwords`.
pub fn compare_outputs(
    case_name: &str,
    wave64: bool,
    lanes: usize,
    output_dwords: usize,
    expected: &[[u32; 4]],
    actual: &[[u32; 4]],
) -> Result<(), MismatchReport> {
    assert_eq!(expected.len(), lanes);
    assert_eq!(actual.len(), lanes);
    let mut mismatches = Vec::new();
    for lane in 0..lanes {
        for dword in 0..output_dwords {
            let e = expected[lane][dword];
            let a = actual[lane][dword];
            if e != a {
                mismatches.push(LaneMismatch {
                    lane,
                    dword,
                    expected: e,
                    actual: a,
                });
            }
        }
    }
    if mismatches.is_empty() {
        Ok(())
    } else {
        Err(MismatchReport {
            case_name: case_name.to_owned(),
            wave64,
            lanes,
            output_dwords,
            mismatches,
        })
    }
}

/// Runs `case` on both the CPU reference oracle and the host SM 6.6 GPU via
/// `larp-shader`, asserting bit-exact equality across all lanes and outputs.
#[cfg(windows)]
pub fn run_differential(case: &OracleCase) -> Result<OracleReport, OracleError> {
    diff_programs(case, &case.body)
}

/// Runs `case` on the CPU reference oracle and `gpu_body` on the host SM 6.6
/// GPU via `larp-shader`, comparing their outputs bit-for-bit.
///
/// Passing `gpu_body == &case.body` tests translator equivalence; passing a
/// deliberately perturbed `gpu_body` allows end-to-end negative testing of the
/// oracle harness itself.
#[cfg(windows)]
pub fn diff_programs(case: &OracleCase, gpu_body: &[u32]) -> Result<OracleReport, OracleError> {
    let lanes = case.lanes as usize;
    let output_dwords = usize::from(case.output_dwords);
    assert_eq!(
        case.lane_inputs.len(),
        lanes,
        "lane_inputs.len() must match lanes"
    );

    let cpu_native = asm::assemble_compute_program(&case.body, case.wave64, case.lanes, case.output_dwords);
    let cpu_out = cpu::execute(&cpu::CpuRunInput {
        code: &cpu_native.code,
        wave64: case.wave64,
        lanes,
        output_dwords,
        uniforms: case.uniforms,
        lane_inputs: &case.lane_inputs,
    })
    .map_err(OracleError::Cpu)?;

    let gpu_native = if gpu_body == case.body.as_slice() {
        cpu_native
    } else {
        asm::assemble_compute_program(gpu_body, case.wave64, case.lanes, case.output_dwords)
    };
    let gpu_out = gpu::run_on_gpu(
        &gpu_native,
        lanes,
        output_dwords,
        case.uniforms,
        &case.lane_inputs,
    )
    .map_err(OracleError::Gpu)?;

    let (gpu_executed, outputs) = match gpu_out.outputs {
        Some(gpu_outputs) => {
            compare_outputs(
                case.name,
                case.wave64,
                lanes,
                output_dwords,
                &cpu_out.outputs,
                &gpu_outputs,
            )
            .map_err(OracleError::Mismatch)?;
            (true, gpu_outputs)
        }
        None => (false, cpu_out.outputs),
    };

    Ok(OracleReport {
        case_name: case.name.to_owned(),
        adapter_name: gpu_out.adapter_name,
        is_warp: gpu_out.is_warp,
        wave_lane_count_min: gpu_out.wave_lane_count_min,
        wave_lane_count_max: gpu_out.wave_lane_count_max,
        emitted_wave_size: gpu_out.emitted_wave_size,
        gpu_executed,
        dxil_bytes: gpu_out.dxil_bytes,
        cpu_steps: cpu_out.steps,
        outputs,
    })
}
