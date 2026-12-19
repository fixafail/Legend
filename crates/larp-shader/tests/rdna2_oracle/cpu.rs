// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Independent RDNA 2 / GFX10 CPU reference interpreter for differential testing.
//!
//! Executes the exact same GFX10 bytecode passed to `larp-shader` (decoded via
//! [`larp_shader::gfx10::decode`] + [`Instruction::fields`]) across 1..=64 lanes
//! using AMD RDNA 2 ISA semantics. Any unsupported opcode returns an explicit
//! error rather than silently continuing.

#![allow(dead_code)]

use std::cmp::Ordering;
use std::collections::HashMap;

use larp_shader::gfx10::{self, Encoding, Fields, Instruction, Operand, Valu};

use super::asm::{OUTPUT_BASE_BYTES, RAW_BUFFER_BYTES, SHARED_VIEW};

/// Upper bound on dynamic instruction steps per dispatch to prevent infinite
/// loops in synthetic test programs from hanging the test runner.
const MAX_STEPS: usize = 100_000;

/// Sentinel dword tag placed into `s[8:11]` when the prologue loads the
/// harness's raw UAV buffer descriptor.
const HARNESS_BUFFER_TAG: u32 = 0x4C45_4744; // "LEGD"
/// The same for the constant buffer of `LOAD_SHARED`.
const SHARED_TAG: u32 = 0x5EA2_ED00;

#[derive(Debug, Clone)]
pub struct CpuRunInput<'a> {
    pub code: &'a [u8],
    pub wave64: bool,
    pub lanes: usize,
    pub output_dwords: usize,
    pub uniforms: [u32; 4],
    pub lane_inputs: &'a [[u32; 4]],
}

#[derive(Debug, Clone)]
pub struct CpuRunOutput {
    pub outputs: Vec<[u32; 4]>,
    pub steps: usize,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum CpuError {
    Decode(String),
    UnsupportedOpcode { offset: usize, encoding: Encoding, name: String },
    UnsupportedFeature { offset: usize, detail: String },
    BadBranchTarget { offset: usize, target: usize },
    StepLimitExceeded { steps: usize },
}

impl std::fmt::Display for CpuError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            CpuError::Decode(e) => write!(f, "decode error: {e}"),
            CpuError::UnsupportedOpcode { offset, encoding, name } => {
                write!(f, "unsupported CPU oracle opcode at {offset:#x}: {encoding:?} `{name}`")
            }
            CpuError::UnsupportedFeature { offset, detail } => {
                write!(f, "unsupported CPU oracle feature at {offset:#x}: {detail}")
            }
            CpuError::BadBranchTarget { offset, target } => {
                write!(f, "branch at {offset:#x} targets unmapped offset {target:#x}")
            }
            CpuError::StepLimitExceeded { steps } => {
                write!(f, "CPU oracle exceeded step limit ({steps} steps)")
            }
        }
    }
}

impl std::error::Error for CpuError {}

struct Machine {
    wave64: bool,
    lanes: usize,
    wave_mask: u64,
    sgpr: [u32; 106],
    vgpr: Vec<[u32; 64]>,
    exec: u64,
    vcc: u64,
    scc: bool,
    m0: u32,
    raw_buf: Vec<u8>,
    uniforms: [u32; 4],
}

impl Machine {
    fn new(input: &CpuRunInput<'_>) -> Self {
        let wave_mask = if input.lanes >= 64 {
            u64::MAX
        } else {
            (1u64 << input.lanes) - 1
        };
        let mut sgpr = [0u32; 106];
        sgpr[0..4].copy_from_slice(&input.uniforms);
        // s4 = descriptor table base (0)
        sgpr[4] = 0;

        let mut vgpr = vec![[0u32; 64]; 256];
        for lane in 0..input.lanes {
            vgpr[0][lane] = lane as u32;
        }

        let mut raw_buf = vec![0u8; RAW_BUFFER_BYTES];
        for (lane, words) in input.lane_inputs.iter().enumerate() {
            let base = lane * 16;
            for (k, &w) in words.iter().enumerate() {
                raw_buf[base + 4 * k..base + 4 * (k + 1)].copy_from_slice(&w.to_le_bytes());
            }
        }
        // Pre-fill output region with a deterministic sentinel so unwritten lanes are obvious.
        let out_base = usize::from(OUTPUT_BASE_BYTES);
        for off in (out_base..out_base + input.lanes * 16).step_by(4) {
            raw_buf[off..off + 4].copy_from_slice(&0xCDCD_CDCD_u32.to_le_bytes());
        }

        Self {
            wave64: input.wave64,
            lanes: input.lanes,
            wave_mask,
            sgpr,
            vgpr,
            exec: wave_mask,
            vcc: 0,
            scc: false,
            m0: 0,
            raw_buf,
            uniforms: input.uniforms,
        }
    }

    fn lane_width(&self) -> usize {
        if self.wave64 { 64 } else { 32 }
    }

    fn exec_active(&self) -> u64 {
        let mask = if self.wave64 { u64::MAX } else { u32::MAX as u64 };
        self.exec & mask & self.wave_mask
    }

    fn read_scalar32(&self, code: u8) -> u32 {
        match code {
            0..=105 => self.sgpr[code as usize],
            106 => self.vcc as u32,
            107 => (self.vcc >> 32) as u32,
            124 => self.m0,
            125 => 0, // null
            126 => self.exec as u32,
            127 => (self.exec >> 32) as u32,
            _ => 0,
        }
    }

    fn write_scalar32(&mut self, code: u8, val: u32) {
        match code {
            0..=105 => self.sgpr[code as usize] = val,
            106 => self.vcc = (self.vcc & 0xFFFF_FFFF_0000_0000) | u64::from(val),
            107 => self.vcc = (self.vcc & 0x0000_0000_FFFF_FFFF) | (u64::from(val) << 32),
            124 => self.m0 = val,
            125 => {} // null
            126 => self.exec = (self.exec & 0xFFFF_FFFF_0000_0000) | u64::from(val),
            127 => self.exec = (self.exec & 0x0000_0000_FFFF_FFFF) | (u64::from(val) << 32),
            _ => {}
        }
    }

    fn read_scalar64(&self, code: u8) -> u64 {
        let lo = self.read_scalar32(code);
        let hi = self.read_scalar32(code.wrapping_add(1));
        u64::from(lo) | (u64::from(hi) << 32)
    }

    fn write_scalar64(&mut self, code: u8, val: u64) {
        self.write_scalar32(code, val as u32);
        self.write_scalar32(code.wrapping_add(1), (val >> 32) as u32);
    }

    fn read_inline_const(&self, code: u8) -> u32 {
        match code {
            128..=192 => u32::from(code - 128),
            193..=208 => (-(i32::from(code - 192))) as u32,
            240 => 0.5f32.to_bits(),
            241 => (-0.5f32).to_bits(),
            242 => 1.0f32.to_bits(),
            243 => (-1.0f32).to_bits(),
            244 => 2.0f32.to_bits(),
            245 => (-2.0f32).to_bits(),
            246 => 4.0f32.to_bits(),
            247 => (-4.0f32).to_bits(),
            248 => (1.0f32 / (2.0 * std::f32::consts::PI)).to_bits(),
            251 => u32::from((self.vcc & self.mask_for_wave()) == 0),
            252 => u32::from((self.exec & self.mask_for_wave()) == 0),
            253 => u32::from(self.scc),
            _ => 0,
        }
    }

    fn mask_for_wave(&self) -> u64 {
        if self.wave64 { u64::MAX } else { u32::MAX as u64 }
    }

    fn read_op_u32(&self, op: Operand, lane: usize) -> u32 {
        match op {
            Operand::Scalar { code, .. } => self.read_scalar32(code),
            Operand::Vector { reg, .. } => self.vgpr[reg as usize][lane],
            Operand::Const(c) => self.read_inline_const(c),
            Operand::Literal(v) => v,
            Operand::Attr { .. } => 0,
        }
    }

    fn read_op_mask(&self, op: Operand) -> u64 {
        let raw = match op {
            Operand::Scalar { code, dwords } => {
                if dwords >= 2 {
                    self.read_scalar64(code)
                } else {
                    u64::from(self.read_scalar32(code))
                }
            }
            Operand::Const(c) => self.read_inline_const(c) as i32 as i64 as u64,
            Operand::Literal(v) => u64::from(v),
            Operand::Vector { .. } | Operand::Attr { .. } => 0,
        };
        raw & self.mask_for_wave()
    }

    fn write_op_mask(&mut self, op: Operand, mask: u64) {
        if let Operand::Scalar { code, dwords } = op {
            if dwords >= 2 {
                self.write_scalar64(code, mask);
            } else {
                self.write_scalar32(code, mask as u32);
            }
        }
    }

    fn read_op_f32(&self, v: &Valu, idx: usize, lane: usize) -> f32 {
        let mut bits = self.read_op_u32(v.src[idx], lane);
        if (v.abs >> idx) & 1 != 0 {
            bits &= 0x7FFF_FFFF;
        }
        if (v.neg >> idx) & 1 != 0 {
            bits ^= 0x8000_0000;
        }
        f32::from_bits(bits)
    }

    fn apply_f32_out_mods(v: &Valu, mut val: f32) -> u32 {
        val = match v.omod {
            1 => val * 2.0,
            2 => val * 4.0,
            3 => val * 0.5,
            _ => val,
        };
        if v.clamp {
            // RDNA 2 clamp: NaN -> +0.0, < 0.0 -> +0.0, > 1.0 -> 1.0.
            if val.is_nan() || val <= 0.0 {
                return 0.0f32.to_bits();
            }
            if val >= 1.0 {
                return 1.0f32.to_bits();
            }
        }
        val.to_bits()
    }

    fn write_vgpr_active(&mut self, reg: u8, lane: usize, val: u32) {
        if (self.exec_active() >> lane) & 1 != 0 {
            self.vgpr[reg as usize][lane] = val;
        }
    }

    fn write_vgpr_f16_active(&mut self, reg: u8, lane: usize, low16: u16, high_half: bool) {
        if (self.exec_active() >> lane) & 1 != 0 {
            let cur = self.vgpr[reg as usize][lane];
            self.vgpr[reg as usize][lane] = if high_half {
                (cur & 0x0000_FFFF) | (u32::from(low16) << 16)
            } else {
                (cur & 0xFFFF_0000) | u32::from(low16)
            };
        }
    }

    fn read_buf_u32(&self, byte_offset: usize) -> u32 {
        if byte_offset + 4 <= self.raw_buf.len() {
            u32::from_le_bytes(self.raw_buf[byte_offset..byte_offset + 4].try_into().unwrap())
        } else {
            0
        }
    }

    fn write_buf_u32(&mut self, byte_offset: usize, val: u32) {
        if byte_offset + 4 <= self.raw_buf.len() {
            self.raw_buf[byte_offset..byte_offset + 4].copy_from_slice(&val.to_le_bytes());
        }
    }
}

/// RDNA 2 `v_min_f32` (IEEE-754-2008 minNum): if one input is NaN, returns the
/// non-NaN operand; if both are NaN, returns canonical qNaN.
fn rdna2_min_f32(a: f32, b: f32) -> f32 {
    if a.is_nan() && b.is_nan() {
        f32::from_bits(0x7FC0_0000)
    } else if a.is_nan() {
        b
    } else if b.is_nan() || a < b || (a == b && a.to_bits() == 0x8000_0000) {
        a
    } else {
        b
    }
}

/// RDNA 2 `v_max_f32` (IEEE-754-2008 maxNum): if one input is NaN, returns the
/// non-NaN operand; if both are NaN, returns canonical qNaN.
fn rdna2_max_f32(a: f32, b: f32) -> f32 {
    if a.is_nan() && b.is_nan() {
        f32::from_bits(0x7FC0_0000)
    } else if a.is_nan() {
        b
    } else if b.is_nan() || a > b || (a == b && a.to_bits() == 0x0000_0000) {
        a
    } else {
        b
    }
}

/// RDNA 2 `v_med3_f32`: if any operand is NaN, returns `v_min3_f32(a, b, c)`
/// (the minimum of the non-NaN operands, or qNaN if all are NaN).
fn rdna2_med3_f32(a: f32, b: f32, c: f32) -> f32 {
    if a.is_nan() || b.is_nan() || c.is_nan() {
        return rdna2_min_f32(rdna2_min_f32(a, b), c);
    }
    let lo = rdna2_min_f32(a, b);
    let hi = rdna2_max_f32(a, b);
    rdna2_max_f32(lo, rdna2_min_f32(hi, c))
}

/// RDNA 2 `v_mul_legacy_f32`: DX9 legacy multiply (`0.0 * anything == +0.0`,
/// even for NaN or Inf).
fn rdna2_mul_legacy_f32(a: f32, b: f32) -> f32 {
    if a == 0.0 || b == 0.0 {
        0.0
    } else {
        a * b
    }
}

/// Independent finite binary16 FMA, round to nearest, ties to even. Every
/// half is an integer multiple of 2^-24, so the exact sum fits in 81 bits
/// in units of 2^-48. No intermediate host floating-point operation.
fn half_fma_rne(a: u16, b: u16, c: u16) -> Option<u16> {
    let units = |h: u16| {
        let exponent = (h >> 10) & 31;
        let fraction = i128::from(h & 1023);
        let n = match exponent {
            31 => return None,
            0 => fraction,
            e => (1024 + fraction) << (e - 1),
        };
        Some(if h >> 15 == 0 { n } else { -n })
    };
    let product = units(a)? * units(b)?;
    let sum = product + (units(c)? << 24);
    if sum == 0 {
        return Some(if product == 0 { (a ^ b) & c & 0x8000 } else { 0 });
    }
    let sign = if sum < 0 { 0x8000 } else { 0 };
    let n = sum.unsigned_abs();
    let shift = n.ilog2().max(34) - 10;
    let q = n >> shift;
    let half = 1u128 << (shift - 1);
    let tail = n - (q << shift);
    let inc = tail > half || (tail == half && q & 1 != 0);
    // A significand carry advances the exponent, including at the
    // subnormal/normal boundary. Overflow rounds to infinity.
    let magnitude = ((shift - 24) << 10) + q as u32 + u32::from(inc);
    Some(sign | magnitude.min(0x7c00) as u16)
}

/// Executes a decoded RDNA 2 compute program on the CPU reference oracle.
pub fn execute(input: &CpuRunInput<'_>) -> Result<CpuRunOutput, CpuError> {
    let insts = gfx10::decode(input.code).map_err(|e| CpuError::Decode(e.to_string()))?;
    let mut by_offset: HashMap<usize, usize> = HashMap::with_capacity(insts.len());
    for (idx, inst) in insts.iter().enumerate() {
        by_offset.insert(inst.offset, idx);
    }

    let mut m = Machine::new(input);
    let mut pc_idx: usize = *by_offset
        .get(&0)
        .ok_or_else(|| CpuError::Decode("no instruction at offset 0".to_owned()))?;
    let mut steps = 0usize;

    loop {
        if steps >= MAX_STEPS {
            return Err(CpuError::StepLimitExceeded { steps });
        }
        steps += 1;

        let inst = &insts[pc_idx];
        let name = inst.name().unwrap_or("<unknown>");
        let fields = inst.fields(m.wave64);
        let next_offset = inst.offset + 4 * inst.words.len();

        let branch_target: Option<usize> = match fields {
            Fields::Sopp { imm } => match name {
                "s_endpgm" => break,
                "s_nop"
                | "s_waitcnt"
                | "s_waitcnt_depctr"
                | "s_waitcnt_vscnt"
                | "s_barrier"
                | "s_clause" => None,
                "s_branch" => Some(rel_branch_target(next_offset, imm)),
                "s_cbranch_scc0" => (!m.scc).then(|| rel_branch_target(next_offset, imm)),
                "s_cbranch_scc1" => m.scc.then(|| rel_branch_target(next_offset, imm)),
                "s_cbranch_vccz" => {
                    ((m.vcc & m.mask_for_wave()) == 0).then(|| rel_branch_target(next_offset, imm))
                }
                "s_cbranch_vccnz" => {
                    ((m.vcc & m.mask_for_wave()) != 0).then(|| rel_branch_target(next_offset, imm))
                }
                "s_cbranch_execz" => {
                    (m.exec_active() == 0).then(|| rel_branch_target(next_offset, imm))
                }
                "s_cbranch_execnz" => {
                    (m.exec_active() != 0).then(|| rel_branch_target(next_offset, imm))
                }
                _ => {
                    return Err(CpuError::UnsupportedOpcode {
                        offset: inst.offset,
                        encoding: inst.encoding,
                        name: name.to_owned(),
                    });
                }
            },
            Fields::Sop { dst, src, imm } => {
                exec_sop(&mut m, inst, name, dst, &src, imm)?;
                None
            }
            Fields::Smem { data, base, offset, .. } => {
                let shared = matches!(base, Operand::Scalar { code, .. }
                    if m.read_scalar32(code) == SHARED_TAG);
                if name == "s_buffer_load_dword" && shared && matches!(offset, 0 | 4 | 8 | 12) {
                    if let Some(Operand::Scalar { code, .. }) = data {
                        let value = m.uniforms[offset as usize / 4];
                        m.write_scalar32(code, value);
                    }
                    None
                } else if name == "s_load_dwordx4" {
                    if let Some(Operand::Scalar { code, .. }) = data {
                        let tag = if offset == SHARED_VIEW { SHARED_TAG } else { HARNESS_BUFFER_TAG };
                        m.write_scalar32(code, tag);
                        m.write_scalar32(code + 1, 0);
                        m.write_scalar32(code + 2, RAW_BUFFER_BYTES as u32);
                        m.write_scalar32(code + 3, 0);
                    }
                    None
                } else {
                    return Err(CpuError::UnsupportedOpcode {
                        offset: inst.offset,
                        encoding: inst.encoding,
                        name: name.to_owned(),
                    });
                }
            }
            Fields::Buffer {
                data,
                addr,
                soffset,
                offset,
                offen,
                idxen,
                format,
                ..
            } => {
                if idxen || format.is_some() {
                    return Err(CpuError::UnsupportedFeature {
                        offset: inst.offset,
                        detail: format!("buffer idxen={idxen} format={format:?} for `{name}`"),
                    });
                }
                exec_mubuf(&mut m, inst, name, data, addr, soffset, offset, offen)?;
                None
            }
            Fields::Ds {
                dst: Some(Operand::Vector { reg: dst, .. }),
                addr: Some(Operand::Vector { reg: src, .. }),
                offset0: 0x1f, offset1: 4, gds: false, ..
            } if name == "ds_swizzle_b32" && m.lanes == m.lane_width() => {
                // AND=31, OR=0, XOR=1. Read the pre-instruction wave even on alias.
                let input = m.vgpr[src as usize];
                let mask = m.exec_active();
                for lane in 0..m.lanes {
                    let j = lane ^ 1;
                    let data = if mask >> j & 1 == 0 { 0 } else { input[j] };
                    m.write_vgpr_active(dst, lane, data);
                }
                None
            }
            Fields::Valu(v) => {
                // DPP8 or a row mirror, both with an unmodified source.
                let supported_dpp = name == "v_mov_b32" && v.abs == 0 && v.neg == 0
                    && !v.clamp && v.omod == 0
                    && m.lanes == m.lane_width()
                    && matches!(v.dpp, Some(gfx10::Dpp::Row {
                        ctrl: 0x140, ..
                    } | gfx10::Dpp::Lanes { .. }));
                if v.sdwa.is_some() || (v.dpp.is_some() && !supported_dpp) {
                    return Err(CpuError::UnsupportedFeature {
                        offset: inst.offset,
                        detail: format!("SDWA/DPP modifier on `{name}`"),
                    });
                }
                exec_valu(&mut m, inst, name, &v)?;
                None
            }
            _ => {
                return Err(CpuError::UnsupportedOpcode {
                    offset: inst.offset,
                    encoding: inst.encoding,
                    name: name.to_owned(),
                });
            }
        };

        let target = branch_target.unwrap_or(next_offset);
        pc_idx = *by_offset
            .get(&target)
            .ok_or(CpuError::BadBranchTarget { offset: inst.offset, target })?;
    }

    let out_base = usize::from(OUTPUT_BASE_BYTES);
    let mut outputs = vec![[0u32; 4]; input.lanes];
    for (lane, slot) in outputs.iter_mut().enumerate() {
        for k in 0..input.output_dwords {
            slot[k] = m.read_buf_u32(out_base + lane * 16 + 4 * k);
        }
    }

    Ok(CpuRunOutput { outputs, steps })
}

fn rel_branch_target(next_offset: usize, imm: u16) -> usize {
    let delta_bytes = (imm as i16 as isize) * 4;
    next_offset.wrapping_add_signed(delta_bytes)
}

fn exec_sop(
    m: &mut Machine,
    inst: &Instruction,
    name: &str,
    dst: Option<Operand>,
    src: &[Operand],
    imm: Option<u16>,
) -> Result<(), CpuError> {
    let s32 = |i: usize| m.read_op_u32(src[i], 0);
    // A scalar pair is not a lane mask: the high dword of a wide
    // inline constant survives even on a wave of 32 lanes.
    let s64 = |i: usize| match src[i] {
        Operand::Const(c @ 240..=247) => {
            let magnitude = [0.5f64, 1., 2., 4.][usize::from((c - 240) / 2)];
            (if c & 1 == 0 { magnitude } else { -magnitude }).to_bits()
        }
        Operand::Const(248) => 0x3fc4_5f30_6dc9_c882,
        Operand::Const(c @ 128..=208) => m.read_inline_const(c) as i32 as i64 as u64,
        Operand::Scalar { code, dwords: 2 } if code != 125 => m.read_scalar64(code),
        _ => m.read_op_mask(src[i]),
    };
    let write32 = |m: &mut Machine, val: u32| {
        if let Some(Operand::Scalar { code, .. }) = dst {
            m.write_scalar32(code, val);
        }
    };
    let write64 = |m: &mut Machine, val: u64| {
        if let Some(Operand::Scalar { code, .. }) = dst {
            m.write_scalar64(code, val);
        }
    };

    match name {
        "s_mov_b32" => write32(m, s32(0)),
        "s_mov_b64" => write64(m, s64(0)),
        "s_movk_i32" => write32(m, imm.unwrap_or(0) as i16 as i32 as u32),
        "s_not_b32" => {
            let r = !s32(0);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_not_b64" => {
            let r = !s64(0);
            write64(m, r);
            m.scc = r != 0;
        }
        "s_and_b32" => {
            let r = s32(0) & s32(1);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_and_b64" => {
            let r = s64(0) & s64(1);
            write64(m, r);
            m.scc = r != 0;
        }
        "s_or_b32" => {
            let r = s32(0) | s32(1);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_or_b64" => {
            let r = s64(0) | s64(1);
            write64(m, r);
            m.scc = r != 0;
        }
        "s_xor_b32" => {
            let r = s32(0) ^ s32(1);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_xor_b64" => {
            let r = s64(0) ^ s64(1);
            write64(m, r);
            m.scc = r != 0;
        }
        "s_andn2_b32" => {
            let r = s32(0) & !s32(1);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_andn2_b64" => {
            let r = s64(0) & !s64(1);
            write64(m, r);
            m.scc = r != 0;
        }
        "s_or_saveexec_b32" => {
            let old = m.exec as u32;
            let new_exec = s32(0) | old;
            write32(m, old);
            m.write_scalar32(126, new_exec);
            m.scc = new_exec != 0;
        }
        "s_or_saveexec_b64" => {
            let old = m.exec;
            let new_exec = s64(0) | old;
            write64(m, old);
            m.exec = new_exec;
            m.scc = new_exec != 0;
        }
        "s_and_saveexec_b32" => {
            let old = m.exec as u32;
            let new_exec = s32(0) & old;
            write32(m, old);
            m.write_scalar32(126, new_exec);
            m.scc = new_exec != 0;
        }
        "s_and_saveexec_b64" => {
            let old = m.exec;
            let new_exec = s64(0) & old;
            write64(m, old);
            m.exec = new_exec;
            m.scc = new_exec != 0;
        }
        "s_add_u32" => {
            let (r, carry) = s32(0).overflowing_add(s32(1));
            write32(m, r);
            m.scc = carry;
        }
        "s_sub_u32" => {
            let (r, borrow) = s32(0).overflowing_sub(s32(1));
            write32(m, r);
            m.scc = borrow;
        }
        "s_add_i32" => {
            let (r, ov) = (s32(0) as i32).overflowing_add(s32(1) as i32);
            write32(m, r as u32);
            m.scc = ov;
        }
        "s_sub_i32" => {
            let (r, ov) = (s32(0) as i32).overflowing_sub(s32(1) as i32);
            write32(m, r as u32);
            m.scc = ov;
        }
        "s_mul_i32" => write32(m, (s32(0) as i32).wrapping_mul(s32(1) as i32) as u32),
        "s_mul_hi_u32" => write32(m, (u64::from(s32(0)) * u64::from(s32(1)) >> 32) as u32),
        "s_mul_hi_i32" => {
            write32(m, (i64::from(s32(0) as i32) * i64::from(s32(1) as i32) >> 32) as u32);
        }
        "s_lshl_b32" => {
            let r = s32(0).wrapping_shl(s32(1) & 31);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_lshr_b32" => {
            let r = s32(0).wrapping_shr(s32(1) & 31);
            write32(m, r);
            m.scc = r != 0;
        }
        "s_ashr_i32" => {
            let r = (s32(0) as i32).wrapping_shr(s32(1) & 31) as u32;
            write32(m, r);
            m.scc = r != 0;
        }
        "s_cselect_b32" => write32(m, if m.scc { s32(0) } else { s32(1) }),
        "s_cselect_b64" => write64(m, if m.scc { s64(0) } else { s64(1) }),
        "s_bcnt1_i32_b32" => {
            let r = s32(0).count_ones();
            write32(m, r);
            m.scc = r != 0;
        }
        "s_bcnt1_i32_b64" => {
            let r = s64(0).count_ones();
            write32(m, r);
            m.scc = r != 0;
        }
        "s_cmp_eq_u64" => m.scc = s64(0) == s64(1),
        "s_cmp_lg_u64" => m.scc = s64(0) != s64(1),
        "s_cmp_eq_u32" | "s_cmp_eq_i32" => m.scc = s32(0) == s32(1),
        "s_cmp_lg_u32" | "s_cmp_lg_i32" => m.scc = s32(0) != s32(1),
        "s_cmp_gt_u32" => m.scc = s32(0) > s32(1),
        "s_cmp_ge_u32" => m.scc = s32(0) >= s32(1),
        "s_cmp_lt_u32" => m.scc = s32(0) < s32(1),
        "s_cmp_le_u32" => m.scc = s32(0) <= s32(1),
        "s_cmp_gt_i32" => m.scc = (s32(0) as i32) > (s32(1) as i32),
        "s_cmp_ge_i32" => m.scc = (s32(0) as i32) >= (s32(1) as i32),
        "s_cmp_lt_i32" => m.scc = (s32(0) as i32) < (s32(1) as i32),
        "s_cmp_le_i32" => m.scc = (s32(0) as i32) <= (s32(1) as i32),
        _ => {
            return Err(CpuError::UnsupportedOpcode {
                offset: inst.offset,
                encoding: inst.encoding,
                name: name.to_owned(),
            });
        }
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn exec_mubuf(
    m: &mut Machine,
    inst: &Instruction,
    name: &str,
    data: Option<Operand>,
    addr: Operand,
    soffset: Operand,
    offset: u16,
    offen: bool,
) -> Result<(), CpuError> {
    let Some(Operand::Vector { reg: data_reg, .. }) = data else {
        return Err(CpuError::UnsupportedFeature {
            offset: inst.offset,
            detail: format!("MUBUF without VGPR data operand: `{name}`"),
        });
    };
    let soff = m.read_op_u32(soffset, 0) as usize;
    let imm_off = usize::from(offset);

    let (is_store, dwords) = match name {
        "buffer_load_dword" => (false, 1usize),
        "buffer_load_dwordx2" => (false, 2),
        "buffer_load_dwordx3" => (false, 3),
        "buffer_load_dwordx4" => (false, 4),
        "buffer_store_dword" => (true, 1),
        "buffer_store_dwordx2" => (true, 2),
        "buffer_store_dwordx3" => (true, 3),
        "buffer_store_dwordx4" => (true, 4),
        _ => {
            return Err(CpuError::UnsupportedOpcode {
                offset: inst.offset,
                encoding: inst.encoding,
                name: name.to_owned(),
            });
        }
    };

    let active = m.exec_active();
    for lane in 0..m.lanes {
        if (active >> lane) & 1 == 0 {
            continue;
        }
        let voff = if offen {
            m.read_op_u32(addr, lane) as usize
        } else {
            0
        };
        let byte_addr = soff.wrapping_add(voff).wrapping_add(imm_off);
        for k in 0..dwords {
            let reg = data_reg.wrapping_add(k as u8);
            let off = byte_addr.wrapping_add(4 * k);
            if is_store {
                let val = m.vgpr[reg as usize][lane];
                m.write_buf_u32(off, val);
            } else {
                let val = m.read_buf_u32(off);
                m.vgpr[reg as usize][lane] = val;
            }
        }
    }
    Ok(())
}

fn exec_valu(
    m: &mut Machine,
    inst: &Instruction,
    name: &str,
    v: &Valu,
) -> Result<(), CpuError> {
    // Compare instructions write a lane mask (VCC / EXEC / arbitrary SGPR).
    if name.starts_with("v_cmp_") || name.starts_with("v_cmpx_") {
        return exec_vcmp(m, inst, name, v);
    }

    // Cross-lane scalar-destination instructions.
    match name {
        "v_readfirstlane_b32" => {
            let active = m.exec_active();
            let lane = if active == 0 { 0 } else { active.trailing_zeros() as usize };
            let val = m.read_op_u32(v.src[0], lane);
            if let Some(Operand::Scalar { code, .. }) = v.dst {
                m.write_scalar32(code, val);
            }
            return Ok(());
        }
        "v_readlane_b32" => {
            let sel = (m.read_op_u32(v.src[1], 0) as usize) & (m.lane_width() - 1);
            let val = m.read_op_u32(v.src[0], sel);
            if let Some(Operand::Scalar { code, .. }) = v.dst {
                m.write_scalar32(code, val);
            }
            return Ok(());
        }
        "v_writelane_b32" => {
            let val = m.read_op_u32(v.src[0], 0);
            let sel = (m.read_op_u32(v.src[1], 0) as usize) & (m.lane_width() - 1);
            if let Some(Operand::Vector { reg, .. }) = v.dst {
                m.vgpr[reg as usize][sel] = val;
            }
            return Ok(());
        }
        _ => {}
    }

    let Some(Operand::Vector { reg: vdst, .. }) = v.dst else {
        return Err(CpuError::UnsupportedFeature {
            offset: inst.offset,
            detail: format!("VALU without VGPR destination: `{name}`"),
        });
    };

    let active = m.exec_active();
    let mut results = [0u32; 64];
    let mut carry_out = 0u64;

    for lane in 0..m.lanes {
        if (active >> lane) & 1 == 0 {
            continue;
        }
        let u = |i: usize| m.read_op_u32(v.src[i], lane);
        let f = |i: usize| m.read_op_f32(v, i, lane);

        results[lane] = match name {
            "v_mov_b32" if v.dpp.is_some() => {
                let old = m.vgpr[vdst as usize][lane];
                let (j, fi, zero, enabled) = match v.dpp.unwrap() {
                    gfx10::Dpp::Row { row_mask, bank_mask, fi, bound_ctrl, .. } => {
                        let enabled = row_mask & (1 << (lane / 16)) != 0
                            && bank_mask & (1 << (lane % 16 / 4)) != 0;
                        (lane ^ 15, fi, bound_ctrl, enabled)
                    }
                    gfx10::Dpp::Lanes { sel, fi } => {
                        let j = (lane & !7) | ((sel as usize >> ((lane & 7) * 3)) & 7);
                        (j, fi, true, true)
                    }
                };
                if !enabled {
                    old
                } else if fi || active >> j & 1 != 0 {
                    m.read_op_u32(v.src[0], j)
                } else if zero {
                    0
                } else {
                    old
                }
            }
            "v_permlane16_b32" | "v_permlanex16_b32"
                if v.opsel < 4 && v.abs == 0 && v.neg == 0 && !v.clamp && v.omod == 0
                    && m.lanes == m.lane_width() =>
            {
                let sel = u(1) as u64 | (u(2) as u64) << 32;
                let row = (lane & !15) ^ if name == "v_permlanex16_b32" { 16 } else { 0 };
                let j = row | ((sel >> ((lane & 15) * 4)) & 15) as usize;
                if v.opsel & 1 != 0 || active >> j & 1 != 0 {
                    m.read_op_u32(v.src[0], j)
                } else if v.opsel & 2 != 0 {
                    0
                } else {
                    m.vgpr[vdst as usize][lane]
                }
            }
            "v_mov_b32" => u(0),
            "v_not_b32" => !u(0),
            "v_and_b32" => u(0) & u(1),
            "v_or_b32" => u(0) | u(1),
            "v_xor_b32" => u(0) ^ u(1),
            "v_lshlrev_b32" => u(1).wrapping_shl(u(0) & 31),
            "v_lshrrev_b32" => u(1).wrapping_shr(u(0) & 31),
            "v_ashrrev_i32" => (u(1) as i32).wrapping_shr(u(0) & 31) as u32,
            "v_add_nc_u32" => u(0).wrapping_add(u(1)),
            "v_sub_nc_u32" => u(0).wrapping_sub(u(1)),
            "v_subrev_nc_u32" => u(1).wrapping_sub(u(0)),
            "v_add_co_u32" => {
                let (r, c) = u(0).overflowing_add(u(1));
                if c {
                    carry_out |= 1u64 << lane;
                }
                r
            }
            "v_sub_co_u32" => {
                let (r, b) = u(0).overflowing_sub(u(1));
                if b {
                    carry_out |= 1u64 << lane;
                }
                r
            }
            "v_mul_lo_u32" => u(0).wrapping_mul(u(1)),
            "v_mul_hi_u32" => (u64::from(u(0)) * u64::from(u(1)) >> 32) as u32,
            "v_mul_hi_i32" => (i64::from(u(0) as i32) * i64::from(u(1) as i32) >> 32) as u32,
            "v_mul_u32_u24" => (u(0) & 0x00FF_FFFF).wrapping_mul(u(1) & 0x00FF_FFFF),
            "v_mul_i32_i24" => {
                let sext24 = |x: u32| ((x << 8) as i32) >> 8;
                sext24(u(0)).wrapping_mul(sext24(u(1))) as u32
            }
            "v_mad_u32_u24" => (u(0) & 0x00FF_FFFF)
                .wrapping_mul(u(1) & 0x00FF_FFFF)
                .wrapping_add(u(2)),
            "v_min_u32" => u(0).min(u(1)),
            "v_max_u32" => u(0).max(u(1)),
            "v_min_i32" => (u(0) as i32).min(u(1) as i32) as u32,
            "v_max_i32" => (u(0) as i32).max(u(1) as i32) as u32,
            "v_med3_u32" => {
                let (a, b, c) = (u(0), u(1), u(2));
                a.min(b).max(a.max(b).min(c))
            }
            "v_med3_i32" => {
                let (a, b, c) = (u(0) as i32, u(1) as i32, u(2) as i32);
                a.min(b).max(a.max(b).min(c)) as u32
            }
            "v_bfi_b32" => (u(0) & u(1)) | (!u(0) & u(2)),
            "v_bfe_u32" => {
                let offset = u(1) & 31;
                let width = u(2) & 31;
                if width == 0 {
                    0
                } else {
                    (u(0) >> offset) & ((1u32 << width) - 1)
                }
            }
            "v_alignbit_b32" => {
                let hi = u64::from(u(0));
                let lo = u64::from(u(1));
                let shift = u(2) & 31;
                (((hi << 32) | lo) >> shift) as u32
            }
            "v_cndmask_b32" => {
                let mask = m.read_op_mask(v.src[2]);
                if (mask >> lane) & 1 != 0 {
                    u(1)
                } else {
                    u(0)
                }
            }
            "v_mbcnt_lo_u32_b32" => {
                let mask = u(0);
                let acc = u(1);
                let below = if lane >= 32 {
                    u32::MAX
                } else {
                    (1u32 << lane) - 1
                };
                acc.wrapping_add((mask & below).count_ones())
            }
            "v_mbcnt_hi_u32_b32" => {
                let mask = u(0);
                let acc = u(1);
                let below = if lane <= 32 {
                    0u32
                } else {
                    (1u32 << (lane - 32)) - 1
                };
                acc.wrapping_add((mask & below).count_ones())
            }
            "v_add_f32" => Machine::apply_f32_out_mods(v, f(0) + f(1)),
            "v_sub_f32" => Machine::apply_f32_out_mods(v, f(0) - f(1)),
            "v_subrev_f32" => Machine::apply_f32_out_mods(v, f(1) - f(0)),
            "v_mul_f32" => Machine::apply_f32_out_mods(v, f(0) * f(1)),
            "v_mul_legacy_f32" => Machine::apply_f32_out_mods(v, rdna2_mul_legacy_f32(f(0), f(1))),
            "v_fma_f16" | "v_fmac_f16" | "v_pk_fma_f16"
                if v.abs == 0 && v.neg == 0 && v.neg_hi == 0 && !v.clamp
                    && v.omod == 0 && v.sdwa.is_none() && v.dpp.is_none()
                    && v.src.iter().all(|s| matches!(s, Operand::Vector { .. })) =>
            {
                let old = m.vgpr[vdst as usize][lane];
                let high = v.opsel & 8 != 0;
                let eval = |sel: u8| {
                    let part = |k: usize| (u(k) >> (16 * ((sel >> k) & 1))) as u16;
                    let addend = if name == "v_fmac_f16" {
                        (old >> (16 * u32::from(high))) as u16
                    } else {
                        part(2)
                    };
                    half_fma_rne(part(0), part(1), addend)
                        .map(u32::from)
                        .ok_or_else(|| CpuError::UnsupportedFeature {
                            offset: inst.offset,
                            detail: "nonfinite binary16 oracle input".into(),
                        })
                };
                let result = eval(v.opsel)?;
                if name == "v_pk_fma_f16" {
                    result | (eval(v.opsel_hi)? << 16)
                } else if high {
                    (old & 0xffff) | (result << 16)
                } else {
                    (old & 0xffff_0000) | result
                }
            }
            "v_fma_legacy_f32" | "v_fmac_legacy_f32" => {
                let addend = if v.src.len() == 2 {
                    f32::from_bits(m.vgpr[vdst as usize][lane])
                } else {
                    f(2)
                };
                let (a, b) = (f(0), f(1));
                let sum = if a == 0.0 || b == 0.0 {
                    0.0 + addend
                } else {
                    a.mul_add(b, addend)
                };
                Machine::apply_f32_out_mods(v, sum)
            }
            "v_fma_f32" => Machine::apply_f32_out_mods(v, f(0).mul_add(f(1), f(2))),
            "v_fmac_f32" => {
                let dst_f = f32::from_bits(m.vgpr[vdst as usize][lane]);
                Machine::apply_f32_out_mods(v, f(0).mul_add(f(1), dst_f))
            }
            "v_min_f32" => Machine::apply_f32_out_mods(v, rdna2_min_f32(f(0), f(1))),
            "v_max_f32" => Machine::apply_f32_out_mods(v, rdna2_max_f32(f(0), f(1))),
            "v_med3_f32" => Machine::apply_f32_out_mods(v, rdna2_med3_f32(f(0), f(1), f(2))),
            "v_cvt_f32_u32" => Machine::apply_f32_out_mods(v, u(0) as f32),
            "v_cvt_f32_i32" => Machine::apply_f32_out_mods(v, u(0) as i32 as f32),
            "v_cvt_u32_f32" => {
                let x = f(0);
                if x.is_nan() || x <= 0.0 {
                    0
                } else if x >= (u32::MAX as f32) {
                    u32::MAX
                } else {
                    x as u32
                }
            }
            "v_cvt_i32_f32" => {
                let x = f(0);
                if x.is_nan() {
                    0
                } else if x <= (i32::MIN as f32) {
                    i32::MIN as u32
                } else if x >= (i32::MAX as f32) {
                    i32::MAX as u32
                } else {
                    x as i32 as u32
                }
            }
            "v_floor_f32" => Machine::apply_f32_out_mods(v, f(0).floor()),
            "v_ceil_f32" => Machine::apply_f32_out_mods(v, f(0).ceil()),
            "v_trunc_f32" => Machine::apply_f32_out_mods(v, f(0).trunc()),
            "v_rndne_f32" => Machine::apply_f32_out_mods(v, f(0).round_ties_even()),
            "v_fract_f32" => Machine::apply_f32_out_mods(v, f(0) - f(0).floor()),
            _ => {
                return Err(CpuError::UnsupportedOpcode {
                    offset: inst.offset,
                    encoding: inst.encoding,
                    name: name.to_owned(),
                });
            }
        };
    }

    // Commit per-lane writes after reading all sources (safe when vdst == vsrc).
    for lane in 0..m.lanes {
        m.write_vgpr_active(vdst, lane, results[lane]);
    }
    if let Some(carry_op) = v.carry {
        m.write_op_mask(carry_op, carry_out);
    }
    Ok(())
}

fn exec_vcmp(
    m: &mut Machine,
    inst: &Instruction,
    name: &str,
    v: &Valu,
) -> Result<(), CpuError> {
    let active = m.exec_active();
    let mut mask = 0u64;
    let body = name
        .strip_prefix("v_cmpx_")
        .or_else(|| name.strip_prefix("v_cmp_"))
        .unwrap_or("");

    for lane in 0..m.lanes {
        if (active >> lane) & 1 == 0 {
            continue;
        }
        let a_u = m.read_op_u32(v.src[0], lane);
        let b_u = m.read_op_u32(v.src[1], lane);
        let a_i = a_u as i32;
        let b_i = b_u as i32;
        let a_f = m.read_op_f32(v, 0, lane);
        let b_f = m.read_op_f32(v, 1, lane);

        let pred = match body {
            "f_u32" | "f_i32" | "f_f32" => false,
            "t_u32" | "t_i32" | "t_f32" => true,
            "lt_u32" => a_u < b_u,
            "eq_u32" => a_u == b_u,
            "le_u32" => a_u <= b_u,
            "gt_u32" => a_u > b_u,
            "lg_u32" | "ne_u32" => a_u != b_u,
            "ge_u32" => a_u >= b_u,
            "lt_i32" => a_i < b_i,
            "eq_i32" => a_i == b_i,
            "le_i32" => a_i <= b_i,
            "gt_i32" => a_i > b_i,
            "lg_i32" | "ne_i32" => a_i != b_i,
            "ge_i32" => a_i >= b_i,
            "lt_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less)),
            "eq_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Equal)),
            "le_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less | Ordering::Equal)),
            "gt_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Greater)),
            "lg_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less | Ordering::Greater)),
            "ge_f32" => matches!(a_f.partial_cmp(&b_f), Some(Ordering::Greater | Ordering::Equal)),
            "o_f32" => a_f.partial_cmp(&b_f).is_some(),
            "u_f32" => a_f.partial_cmp(&b_f).is_none(),
            "nge_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Greater | Ordering::Equal)),
            "nlg_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less | Ordering::Greater)),
            "ngt_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Greater)),
            "nle_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less | Ordering::Equal)),
            "neq_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Equal)),
            "nlt_f32" => !matches!(a_f.partial_cmp(&b_f), Some(Ordering::Less)),
            _ => {
                return Err(CpuError::UnsupportedOpcode {
                    offset: inst.offset,
                    encoding: inst.encoding,
                    name: name.to_owned(),
                });
            }
        };
        if pred {
            mask |= 1u64 << lane;
        }
    }

    if let Some(dst) = v.dst {
        m.write_op_mask(dst, mask);
    }
    Ok(())
}
