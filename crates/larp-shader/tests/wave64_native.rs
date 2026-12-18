// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Integration tests for native Wave64 (AMD RDNA / Intel Xe) compute lowering
//! of 16-bit wave sums (`half_sum`) and non-active lane masks (`MASK_ELSEWHERE`)
//! inside per-lane branches and after per-lane early-outs.
//!
//! Verifies that native Wave64 hosts recover via branch widening / early-out
//! removal with zero group barriers (`dx.op.barrier`), emit valid DXIL verified
//! by `dxil.dll`, preserve Wave32 (NVIDIA) parity, and keep partial-wave
//! (`threads % 64 != 0`) programs cleanly refused.

use std::collections::HashSet;
use std::sync::Mutex;

use larp_shader::dxbc::{Container, FourCC};
use larp_shader::dxil::DxilProgram;
use larp_shader::emit::validator::Validator;
use larp_shader::emit::{self, HostShader, set_host_max_wave, set_host_nvidia};
use larp_shader::native::{
    ComputeIo, HwStage, NativeProgram, ResourceType, RootParam, RootType, StageIo, UsedResource,
};
use larp_shader::{ShaderError, io, ir, resource, structure};

static HOST_LOCK: Mutex<()> = Mutex::new(());

struct HostGuard {
    prev_wave32: bool,
    prev_nvidia: bool,
}

impl Drop for HostGuard {
    fn drop(&mut self) {
        set_host_max_wave(if self.prev_wave32 { 32 } else { 64 });
        set_host_nvidia(self.prev_nvidia);
    }
}

fn with_host<R>(wave32: bool, nvidia: bool, f: impl FnOnce() -> R) -> R {
    let _lock = HOST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let _guard = HostGuard {
        prev_wave32: emit::host_uses_wave32(),
        prev_nvidia: emit::host_nvidia(),
    };
    set_host_max_wave(if wave32 { 32 } else { 64 });
    set_host_nvidia(nvidia);
    f()
}

// ---- GFX10 instruction encoders ----

const S_ENDPGM: u32 = 0xBF81_0000;
const EXEC_LO: u8 = 126;
const VCC_LO: u8 = 106;
const INLINE_NEG_1: u8 = 193;

const fn vgpr(n: u8) -> u16 {
    256 + n as u16
}

const fn inline_u(n: u8) -> u8 {
    128 + n
}

const fn s_mov_b32(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x03 << 8 | ssrc0 as u32
}

const fn s_mov_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x04 << 8 | ssrc0 as u32
}

const fn s_not_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x08 << 8 | ssrc0 as u32
}

const fn s_and_saveexec_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x24 << 8 | ssrc0 as u32
}

const fn s_or_saveexec_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x25 << 8 | ssrc0 as u32
}

const fn s_cbranch_execz(rel: i16) -> u32 {
    0xBF80_0000 | (0x08 << 16) | (rel as u16 as u32)
}

const fn s_load_dwordx4(dst: u8, base: u8, byte_off: u32) -> [u32; 2] {
    [
        0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
        125 << 25 | byte_off,
    ]
}

const fn vop1(op: u32, vdst: u8, src0: u16) -> u32 {
    0x7E00_0000 | (vdst as u32) << 17 | (op << 9) | (src0 as u32 & 0x1FF)
}

const fn v_mov_b32(vdst: u8, src0: u16) -> u32 {
    vop1(0x01, vdst, src0)
}

const fn vop2(op: u32, vdst: u8, vsrc1: u8, src0: u16) -> u32 {
    (op << 25) | (vdst as u32) << 17 | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

const fn v_add_nc_u32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x25, vdst, vsrc1, src0)
}

const fn v_add_f16(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x32, vdst, vsrc1, src0)
}

/// `v_add_f16_dpp vdst, vsrc0, vsrc1 dpp_ctrl row_mask:0xf bank_mask:0xf`.
const fn v_add_f16_dpp(vdst: u8, vsrc0: u8, vsrc1: u8, ctrl: u16) -> [u32; 2] {
    [
        vop2(0x32, vdst, vsrc1, 0xFA),
        (0xF << 28) | (0xF << 24) | ((ctrl as u32 & 0x1FF) << 8) | vsrc0 as u32,
    ]
}

/// `v_cndmask_b32_e64 vdst, src0, src1, ssrc2` (VOP3 op 0x101).
const fn v_cndmask_b32_e64(vdst: u8, src0: u16, src1: u16, ssrc2: u8) -> [u32; 2] {
    [
        0xD400_0000 | (0x101 << 16) | vdst as u32,
        ((ssrc2 as u32 & 0x1FF) << 18) | ((src1 as u32 & 0x1FF) << 9) | (src0 as u32 & 0x1FF),
    ]
}

/// `v_permlanex16_b32 vdst, vsrc0, src1, src2` (VOP3 op 0x378).
const fn v_permlanex16_b32(vdst: u8, vsrc0: u8, src1: u16, src2: u16) -> [u32; 2] {
    [
        0xD400_0000 | (0x378 << 16) | vdst as u32,
        ((src2 as u32 & 0x1FF) << 18) | ((src1 as u32 & 0x1FF) << 9) | (vgpr(vsrc0) as u32 & 0x1FF),
    ]
}

/// `v_readlane_b32 sdst, vsrc0, lane` (VOP3 op 0x360).
const fn v_readlane_b32(sdst: u8, vsrc0: u8, lane: u8) -> [u32; 2] {
    [
        0xD400_0000 | (0x360 << 16) | sdst as u32,
        ((lane as u32 & 0x1FF) << 9) | (vgpr(vsrc0) as u32 & 0x1FF),
    ]
}

/// `v_cmp_lt_u32 vcc, src0, vsrc1` (true when `vsrc1 > src0`).
const fn v_cmp_lt_u32(src0: u16, vsrc1: u8) -> u32 {
    0x7C00_0000 | (0xC1 << 17) | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

const fn buffer_load_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26 | 0x0C << 18 | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26 | 0x1C << 18 | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

// ---- Minimal DXBC container & bitcode inspection helpers ----

const SFI0_WAVE_OPS: u64 = 0x4000;

fn validate_dxil(dxil: &[u8], what: &str) {
    if let Ok(mut v) = Validator::load(Validator::default_path().as_deref()) {
        let mut copy = dxil.to_vec();
        if let Err(e) = v.validate(&mut copy) {
            panic!("{what}: DXIL validation failed: {e}");
        }
    }
}

fn sfi0_flags(dxil: &[u8]) -> u64 {
    let c = Container::parse(dxil).expect("valid DXBC container");
    let sfi0 = c.part(FourCC(*b"SFI0")).expect("SFI0 part");
    u64::from_le_bytes(sfi0.data[..8].try_into().expect("8-byte SFI0"))
}

struct BitReader<'a> {
    data: &'a [u8],
    bit_pos: usize,
}

impl<'a> BitReader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self { data, bit_pos: 0 }
    }

    fn read(&mut self, bits: u32) -> Option<u64> {
        let mut out = 0u64;
        for i in 0..bits {
            let byte = *self.data.get(self.bit_pos / 8)?;
            let bit = (byte >> (self.bit_pos % 8)) & 1;
            out |= u64::from(bit) << i;
            self.bit_pos += 1;
        }
        Some(out)
    }

    fn vbr(&mut self, width: u32) -> Option<u64> {
        let mut out = 0u64;
        let mut shift = 0u32;
        let mask = (1u64 << (width - 1)) - 1;
        loop {
            let piece = self.read(width)?;
            out |= (piece & mask) << shift;
            if piece & (1u64 << (width - 1)) == 0 {
                return Some(out);
            }
            shift += width - 1;
        }
    }

    fn align32(&mut self) {
        let rem = self.bit_pos % 32;
        if rem != 0 {
            self.bit_pos += 32 - rem;
        }
    }
}

/// Extracts every symbol name from the DXIL module's `VALUE_SYMTAB_BLOCK` (id 14).
fn dxil_symbols(dxil: &[u8]) -> HashSet<String> {
    let c = Container::parse(dxil).expect("valid DXBC");
    let part = c.part(FourCC::DXIL).expect("DXIL part");
    let prog = DxilProgram::parse(part.data).expect("valid DXIL program");
    assert_eq!(&prog.bitcode[..4], &[0x42, 0x43, 0xC0, 0xDE]);
    let mut r = BitReader::new(&prog.bitcode[4..]);
    let mut symbols = HashSet::new();
    let mut stack: Vec<(u64, u32)> = vec![(0, 2)];

    while let Some(&(block_id, abbrev_w)) = stack.last() {
        let Some(id) = r.read(abbrev_w) else { break };
        match id {
            0 => {
                r.align32();
                stack.pop();
            }
            1 => {
                let sub_id = r.vbr(8).expect("subblock id");
                let new_w = r.vbr(4).expect("abbrev width") as u32;
                r.align32();
                let words = r.read(32).expect("subblock length") as usize;
                let end_bit = r.bit_pos + words * 32;
                if sub_id == 8 || sub_id == 14 {
                    stack.push((sub_id, new_w));
                } else {
                    r.bit_pos = end_bit;
                }
            }
            2 => panic!("unexpected DEFINE_ABBREV in module/vst block"),
            3 => {
                let code = r.vbr(6).expect("record code");
                let nops = r.vbr(6).expect("num ops") as usize;
                let mut ops = Vec::with_capacity(nops);
                for _ in 0..nops {
                    ops.push(r.vbr(6).expect("op"));
                }
                if block_id == 14 && code == 1 && ops.len() >= 2 {
                    let bytes: Vec<u8> = ops[1..].iter().map(|&b| b as u8).collect();
                    if let Ok(name) = String::from_utf8(bytes) {
                        symbols.insert(name);
                    }
                }
            }
            _ => panic!("unexpected abbrev id {id} in block {block_id}"),
        }
    }
    symbols
}

fn try_emit_wave64_cs(body: &[u32], threads: [u32; 3]) -> Result<HostShader, ShaderError> {
    let mut words = vec![s_mov_b32(5, inline_u(0))];
    words.extend_from_slice(&s_load_dwordx4(8, 4, 0));
    words.extend_from_slice(body);
    words.push(S_ENDPGM);

    let native = NativeProgram {
        stage: HwStage::Cs,
        wave64: true,
        vgprs: 12,
        layout: vec![
            RootParam {
                root: RootType::Constants,
                table_offset_dwords: 0,
                sgprs: 2,
                base_register: 0,
                user_data: 0,
                slot: 0,
            },
            RootParam {
                root: RootType::Table,
                table_offset_dwords: 0,
                sgprs: 1,
                base_register: 0,
                user_data: 4,
                slot: 1,
            },
        ],
        used: vec![UsedResource {
            kind: ResourceType::Uav,
            root: RootType::Table,
            table_offset_dwords: 0,
            lower_bound: 0,
            stride: 0,
            dwords: 4,
            user_data: 4,
            slot: 1,
        }],
        io: StageIo::Cs(ComputeIo {
            rsrc2: 5 << 1,
            threads,
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
    };
    let p = ir::build(&native.code, native.wave64, native.vgprs)?;
    let st = structure::structure(&p)?;
    let res = resource::track(&p, &native.layout, native.stage, Some(&st))?;
    let io = io::raise(&p, &native)?;
    let c = Container {
        digest: [0; 16],
        version: (0, 0),
        size: 0,
        parts: Vec::new(),
        raw: &[],
    };
    emit::emit(&c, &native, &p, &st, &io, &res)
}

/// Builds a wave64 compute body that reads `~EXEC` (`s_not_b64`, holding lanes
/// outside EXEC) as data inside a per-lane `s_and_saveexec_b64` + `s_cbranch_execz`
/// branch.
fn mask_elsewhere_in_branch_body() -> Vec<u32> {
    let mut inner = Vec::new();
    inner.push(s_not_b64(14, EXEC_LO));
    inner.push(v_mov_b32(2, 14));
    inner.push(v_add_nc_u32(2, 15, 2));
    inner.extend_from_slice(&buffer_store_dword(2, 8, 0));

    let mut body = Vec::new();
    body.push(v_cmp_lt_u32(0, 0)); // vcc = (s0 < v0)
    body.push(s_and_saveexec_b64(12, VCC_LO));
    body.push(s_cbranch_execz(inner.len() as i16));
    body.extend_from_slice(&inner);
    body.push(s_mov_b64(EXEC_LO, 12));
    body
}

/// Appends a console-style whole-wave 64-lane balanced-tree `v_add_f16` sum of
/// `v3` into `v4` (`s_or_saveexec_b64 s[16:17], -1` ... `s_mov_b64 exec, s[16:17]`).
fn append_half_sum_section(out: &mut Vec<u32>) {
    out.push(s_or_saveexec_b64(16, INLINE_NEG_1));
    out.extend_from_slice(&v_cndmask_b32_e64(4, inline_u(0) as u16, vgpr(3), 16));
    out.extend_from_slice(&v_add_f16_dpp(4, 4, 4, 0x161)); // xor 1
    out.extend_from_slice(&v_add_f16_dpp(4, 4, 4, 0x162)); // xor 2
    out.extend_from_slice(&v_add_f16_dpp(4, 4, 4, 0x164)); // xor 4
    out.extend_from_slice(&v_add_f16_dpp(4, 4, 4, 0x168)); // xor 8
    out.extend_from_slice(&v_permlanex16_b32(5, 4, inline_u(0) as u16, inline_u(0) as u16)); // xor 16
    out.push(v_add_f16(4, vgpr(4), 5));
    out.extend_from_slice(&v_readlane_b32(18, 4, inline_u(0)));
    out.extend_from_slice(&v_readlane_b32(19, 4, inline_u(32)));
    out.push(v_mov_b32(5, 18));
    out.push(v_add_f16(4, 19, 5)); // xor 32
    out.push(s_mov_b64(EXEC_LO, 16));
}

/// Builds a wave64 compute body performing a 16-bit float `WaveActiveSum` inside
/// a per-lane branch.
fn half_sum_in_branch_body() -> Vec<u32> {
    let mut inner = Vec::new();
    append_half_sum_section(&mut inner);
    inner.extend_from_slice(&buffer_store_dword(4, 8, 0));

    let mut body = Vec::new();
    body.extend_from_slice(&buffer_load_dword(3, 8, 0));
    body.push(v_cmp_lt_u32(0, 0)); // vcc = (s0 < v0)
    body.push(s_and_saveexec_b64(12, VCC_LO));
    body.push(s_cbranch_execz(inner.len() as i16));
    body.extend_from_slice(&inner);
    body.push(s_mov_b64(EXEC_LO, 12));
    body
}

/// Builds a wave64 compute body performing a 16-bit float `WaveActiveSum` after a
/// per-lane early-out (`s_and_saveexec_b64` + `s_cbranch_execz -> s_endpgm`).
fn half_sum_after_early_out_body() -> Vec<u32> {
    let mut tail = Vec::new();
    append_half_sum_section(&mut tail);
    tail.extend_from_slice(&buffer_store_dword(4, 8, 0));

    let mut body = Vec::new();
    body.extend_from_slice(&buffer_load_dword(3, 8, 0));
    body.push(v_cmp_lt_u32(0, 0)); // vcc = (s0 < v0)
    body.push(s_and_saveexec_b64(12, VCC_LO));
    // Jump directly to the trailing `S_ENDPGM` appended by `try_emit_wave64_cs`.
    body.push(s_cbranch_execz(tail.len() as i16));
    body.extend_from_slice(&tail);
    body
}

#[test]
fn wave64_mask_elsewhere_in_per_lane_branch_succeeds_with_zero_barriers() {
    let body = mask_elsewhere_in_branch_body();

    // Native Wave64 (AMD RDNA / Intel Xe): both single-wave (64) and multi-wave (128)
    // thread groups must succeed via branch widening with ZERO group barriers.
    with_host(false, false, || {
        for threads in [[64, 1, 1], [128, 1, 1]] {
            let shader = try_emit_wave64_cs(&body, threads)
                .unwrap_or_else(|e| panic!("wave64 mask_elsewhere {threads:?} failed: {e}"));
            validate_dxil(&shader.dxil, &format!("wave64_mask_elsewhere_{threads:?}"));
            let syms = dxil_symbols(&shader.dxil);
            assert!(
                syms.contains("dx.op.waveActiveBallot"),
                "wave64 {threads:?}: expected dx.op.waveActiveBallot, got {syms:?}"
            );
            assert!(
                !syms.contains("dx.op.barrier"),
                "wave64 {threads:?}: native wave64 widening must emit zero group barriers, got {syms:?}"
            );
            assert_ne!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "wave64 {threads:?}: SFI0 WAVE_OPS must be set"
            );
        }
    });

    // Wave32 (NVIDIA) parity: single console wave (64 threads) still translates & validates.
    with_host(true, true, || {
        let shader = try_emit_wave64_cs(&body, [64, 1, 1])
            .unwrap_or_else(|e| panic!("wave32 mask_elsewhere [64,1,1] failed: {e}"));
        validate_dxil(&shader.dxil, "wave32_mask_elsewhere_64");
    });
}

#[test]
fn wave64_mask_elsewhere_in_partial_wave_remains_refused() {
    let body = mask_elsewhere_in_branch_body();

    // Partial wave (32 threads, not divisible by 64): `waveActiveBallot` over a
    // complemented EXEC mask would omit lanes 32..63, so native Wave64 must refuse it.
    with_host(false, false, || {
        let err = try_emit_wave64_cs(&body, [32, 1, 1])
            .expect_err("partial-wave MASK_ELSEWHERE must remain refused on native wave64");
        assert!(
            matches!(
                err,
                ShaderError::Unsupported {
                    what: "a lane mask holding lanes elsewhere read as data",
                    ..
                }
            ),
            "unexpected error for partial-wave MASK_ELSEWHERE: {err}"
        );
    });
}

#[test]
fn wave64_half_sum_in_per_lane_branch_succeeds_with_zero_barriers() {
    let body = half_sum_in_branch_body();

    // Native Wave64: both 64-thread and 128-thread groups recover with zero group barriers.
    with_host(false, false, || {
        for threads in [[64, 1, 1], [128, 1, 1]] {
            let shader = try_emit_wave64_cs(&body, threads)
                .unwrap_or_else(|e| panic!("wave64 half_sum {threads:?} failed: {e}"));
            validate_dxil(&shader.dxil, &format!("wave64_half_sum_{threads:?}"));
            let syms = dxil_symbols(&shader.dxil);
            assert!(
                syms.contains("dx.op.waveGetLaneIndex"),
                "wave64 {threads:?}: expected dx.op.waveGetLaneIndex, got {syms:?}"
            );
            assert!(
                syms.contains("dx.op.waveReadLaneAt.i32"),
                "wave64 {threads:?}: expected dx.op.waveReadLaneAt.i32, got {syms:?}"
            );
            assert!(
                !syms.contains("dx.op.barrier"),
                "wave64 {threads:?}: native wave64 half_sum must emit zero group barriers, got {syms:?}"
            );
            assert_ne!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "wave64 {threads:?}: SFI0 WAVE_OPS must be set"
            );
        }
    });

    // Wave32 (NVIDIA) parity: 64-thread group still translates & validates.
    with_host(true, true, || {
        let shader = try_emit_wave64_cs(&body, [64, 1, 1])
            .unwrap_or_else(|e| panic!("wave32 half_sum [64,1,1] failed: {e}"));
        validate_dxil(&shader.dxil, "wave32_half_sum_64");
    });
}

#[test]
fn wave64_half_sum_in_partial_wave_remains_refused() {
    let body = half_sum_in_branch_body();

    with_host(false, false, || {
        let err = try_emit_wave64_cs(&body, [32, 1, 1])
            .expect_err("partial-wave half_sum must remain refused on native wave64");
        assert!(
            matches!(
                err,
                ShaderError::Unsupported {
                    what: "a wave sum of 16-bit floats in a wave that is not full",
                    ..
                }
            ),
            "unexpected error for partial-wave half_sum: {err}"
        );
    });
}

#[test]
fn wave64_half_sum_after_per_lane_early_out_recovers_with_zero_barriers() {
    let body = half_sum_after_early_out_body();

    with_host(false, false, || {
        for threads in [[64, 1, 1], [128, 1, 1]] {
            let shader = try_emit_wave64_cs(&body, threads)
                .unwrap_or_else(|e| panic!("wave64 early-out half_sum {threads:?} failed: {e}"));
            validate_dxil(&shader.dxil, &format!("wave64_early_out_half_sum_{threads:?}"));
            let syms = dxil_symbols(&shader.dxil);
            assert!(
                syms.contains("dx.op.waveReadLaneAt.i32"),
                "wave64 {threads:?}: expected dx.op.waveReadLaneAt.i32, got {syms:?}"
            );
            assert!(
                !syms.contains("dx.op.barrier"),
                "wave64 {threads:?}: early-out recovery on native wave64 must emit zero group barriers, got {syms:?}"
            );
            assert_ne!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "wave64 {threads:?}: SFI0 WAVE_OPS must be set"
            );
        }
    });

    // Wave32 parity.
    with_host(true, true, || {
        let shader = try_emit_wave64_cs(&body, [64, 1, 1])
            .unwrap_or_else(|e| panic!("wave32 early-out half_sum [64,1,1] failed: {e}"));
        validate_dxil(&shader.dxil, "wave32_early_out_half_sum_64");
    });
}
