// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Minimal GFX10 / RDNA 2 instruction encoders and compute microprogram ABI
//! for the Legend differential oracle.
//!
//! # Harness ABI
//! - `s0..s3`: 4 uniform root-constant dwords (`OracleCase::uniforms`)
//! - `s4`: descriptor table pointer; slot 0 is a 4 KiB read/write raw buffer
//!   loaded into `s[8:11]`; the constant buffer of [`LOAD_SHARED`] holds
//!   `OracleCase::uniforms` again, for a program that reads what the group shares
//! - `v0`: lane index in group (`0..lanes`); saved in `v23` by the prologue
//! - `v1..v4`: per-lane input dwords (`OracleCase::lane_inputs[lane]`), loaded
//!   from bytes `lane * 16 .. lane * 16 + 16`
//! - `v8..v11`: per-lane output dwords (initialized to 0 by the prologue;
//!   `output_dwords` in `1..=4` are stored to bytes `1024 + lane * 16 + 4*k`)
//! - `v5..v7`, `v12..v21`: scratch VGPRs (avoid `v22` and `v23` which the
//!   epilogue uses for output addressing)
//! - `s6..s7`, `s12..s31`: scratch SGPRs (do not overwrite `s[8:11]`)

#![allow(dead_code)]

use larp_shader::native::{
    ComputeIo, HwStage, NativeProgram, ResourceType, RootParam, RootType, StageIo, UsedResource,
};

/// Byte offset inside the raw buffer where per-lane outputs start (`64 * 16`).
pub const OUTPUT_BASE_BYTES: u16 = 1024;
/// Total size of the shared raw input/output buffer in bytes (32 KiB: a place
/// for each thread of the largest group, 1,024).
pub const RAW_BUFFER_BYTES: usize = 32_768;
/// Number of VGPRs declared by the synthetic harness compute program.
pub const HARNESS_VGPRS: u16 = 24;

// --- Operand helpers (9-bit VALU source codes, 8-bit SALU source codes) ---

pub const fn sgpr(n: u8) -> u16 {
    n as u16
}

pub const fn vgpr(n: u8) -> u16 {
    256 + n as u16
}

/// Inline integer constant `0..=64` (operand codes `128..=192`).
pub const fn imm_u(n: u8) -> u16 {
    assert!(n <= 64, "inline unsigned integer constant must be 0..=64");
    128 + n as u16
}

/// Inline negative integer constant `-1..=-16` (operand codes `193..=208`).
pub const fn imm_neg(n: i8) -> u16 {
    assert!(n >= -16 && n <= -1, "inline negative constant must be -16..=-1");
    192 + (-n) as u16
}

pub const SRC_LITERAL: u16 = 255;
pub const SRC_VCC_LO: u16 = 106;
pub const SRC_VCC_HI: u16 = 107;
pub const SRC_M0: u16 = 124;
pub const SRC_NULL: u16 = 125;
pub const SRC_EXEC_LO: u16 = 126;
pub const SRC_EXEC_HI: u16 = 127;

// --- Scalar encodings ---

pub const fn sop1(op: u8, sdst: u8, ssrc0: u8) -> u32 {
    (0x17D << 23) | ((sdst as u32 & 0x7F) << 16) | ((op as u32) << 8) | (ssrc0 as u32)
}

pub const fn sop2(op: u8, sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    (0x2 << 30)
        | ((op as u32 & 0x7F) << 23)
        | ((sdst as u32 & 0x7F) << 16)
        | ((ssrc1 as u32) << 8)
        | (ssrc0 as u32)
}

pub const fn sopc(op: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    (0x17E << 23) | ((op as u32 & 0x7F) << 16) | ((ssrc1 as u32) << 8) | (ssrc0 as u32)
}

pub const fn sopk(op: u8, sdst: u8, simm16: i16) -> u32 {
    (0xB << 28) | ((op as u32 & 0x1F) << 23) | ((sdst as u32 & 0x7F) << 16) | (simm16 as u16 as u32)
}

pub const fn sopp(op: u8, simm16: i16) -> u32 {
    (0x17F << 23) | ((op as u32 & 0x7F) << 16) | (simm16 as u16 as u32)
}

pub const S_ENDPGM: u32 = sopp(0x01, 0);
pub const S_WAITCNT_0: u32 = sopp(0x0C, 0);

pub const fn s_mov_b32(sdst: u8, ssrc0: u8) -> u32 {
    sop1(0x03, sdst, ssrc0)
}

pub const fn s_mov_b64(sdst: u8, ssrc0: u8) -> u32 {
    sop1(0x04, sdst, ssrc0)
}

/// SMEM `s_load_dwordx4 s[dst:dst+3], s[base:base+1], null` (offset 0).
pub const fn s_load_dwordx4(dst: u8, base: u8) -> [u32; 2] {
    [
        (0x3D << 26) | (0x02 << 18) | ((dst as u32 & 0x7F) << 6) | ((base as u32 >> 1) & 0x3F),
        125 << 25,
    ]
}

/// Byte offset in the table of `s4` of the constant buffer that repeats the uniforms.
pub const SHARED_VIEW: i32 = 0x20;

/// Loads that constant buffer's descriptor into `s[20:23]`. A body that holds these words
/// gets the view listed among the program's resources.
pub const LOAD_SHARED: [u32; 2] = [s_load_dwordx4(20, 4)[0], 125 << 25 | SHARED_VIEW as u32];

/// SMEM `s_buffer_load_dword s[dst], s[20:23], offset`.
pub const fn s_buffer_load_shared(dst: u8, offset: u8) -> [u32; 2] {
    [
        (0x3D << 26) | (0x08 << 18) | ((dst as u32 & 0x7F) << 6) | 20 >> 1,
        125 << 25 | offset as u32,
    ]
}

pub const fn s_add_u32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    sop2(0x00, sdst, ssrc0, ssrc1)
}

pub const fn s_cselect_b32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    sop2(0x0A, sdst, ssrc0, ssrc1)
}

pub const fn s_mul_hi_u32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    sop2(0x35, sdst, ssrc0, ssrc1)
}

pub const fn s_mul_hi_i32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    sop2(0x36, sdst, ssrc0, ssrc1)
}

pub const fn s_cmp_le_u32(ssrc0: u8, ssrc1: u8) -> u32 {
    sopc(0x0B, ssrc0, ssrc1)
}

// --- Vector encodings ---

pub const fn vop1(op: u8, vdst: u8, src0: u16) -> u32 {
    (0x3F << 25) | ((vdst as u32) << 17) | ((op as u32) << 9) | (src0 as u32 & 0x1FF)
}

pub const fn vop2(op: u8, vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    ((op as u32 & 0x3F) << 25)
        | ((vdst as u32) << 17)
        | ((vsrc1 as u32) << 9)
        | (src0 as u32 & 0x1FF)
}

pub const fn vopc(op: u8, src0: u16, vsrc1: u8) -> u32 {
    (0x3E << 25) | ((op as u32) << 17) | ((vsrc1 as u32) << 9) | (src0 as u32 & 0x1FF)
}

/// VOP3A 64-bit encoding (without modifiers; see [`vop3a_mod`] for `abs`/`neg`/`clamp`/`opsel`/`omod`).
pub const fn vop3a(op: u16, vdst: u8, src0: u16, src1: u16, src2: u16) -> [u32; 2] {
    vop3a_mod(op, vdst, src0, src1, src2, 0, 0, 0, false, 0)
}

#[allow(clippy::too_many_arguments)]
pub const fn vop3a_mod(
    op: u16,
    vdst: u8,
    src0: u16,
    src1: u16,
    src2: u16,
    abs: u8,
    neg: u8,
    opsel: u8,
    clamp: bool,
    omod: u8,
) -> [u32; 2] {
    [
        (0x35 << 26)
            | ((op as u32 & 0x3FF) << 16)
            | ((clamp as u32) << 15)
            | ((opsel as u32 & 0xF) << 11)
            | ((abs as u32 & 0x7) << 8)
            | (vdst as u32),
        ((neg as u32 & 0x7) << 29)
            | ((omod as u32 & 0x3) << 27)
            | ((src2 as u32 & 0x1FF) << 18)
            | ((src1 as u32 & 0x1FF) << 9)
            | (src0 as u32 & 0x1FF),
    ]
}

// --- Named VALU convenience builders ---

pub const fn v_mov_b32(vdst: u8, src0: u16) -> u32 {
    vop1(0x01, vdst, src0)
}

pub const fn v_readfirstlane_b32(sdst: u8, vsrc: u8) -> u32 {
    vop1(0x02, sdst, vgpr(vsrc))
}

pub const fn v_cndmask_b32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x01, vdst, src0, vsrc1)
}

pub const fn v_add_f32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x03, vdst, src0, vsrc1)
}

pub const fn v_mul_f32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x08, vdst, src0, vsrc1)
}

pub const fn v_lshlrev_b32(vdst: u8, shift: u16, vsrc1: u8) -> u32 {
    vop2(0x1A, vdst, shift, vsrc1)
}

pub const fn v_xor_b32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x1D, vdst, src0, vsrc1)
}

pub const fn v_add_nc_u32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x25, vdst, src0, vsrc1)
}

pub const fn v_cmp_lt_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC1, src0, vsrc1)
}

pub const fn v_cmp_eq_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC2, src0, vsrc1)
}

pub const fn v_cmp_gt_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC4, src0, vsrc1)
}

pub const fn v_mul_hi_u32(vdst: u8, src0: u16, src1: u16) -> [u32; 2] {
    vop3a(0x16A, vdst, src0, src1, 0)
}

pub const fn v_mul_hi_i32(vdst: u8, src0: u16, src1: u16) -> [u32; 2] {
    vop3a(0x16C, vdst, src0, src1, 0)
}

pub const fn v_mbcnt_lo_u32_b32(vdst: u8, src0: u16, src1: u16) -> [u32; 2] {
    vop3a(0x365, vdst, src0, src1, 0)
}

pub const fn v_mbcnt_hi_u32_b32(vdst: u8, src0: u16, src1: u16) -> [u32; 2] {
    vop3a(0x366, vdst, src0, src1, 0)
}

// --- MUBUF encodings ---

/// MUBUF `op vdata, vaddr, s[srsrc:srsrc+3], 0 [offen] [idxen] offset:byte_off`.
pub const fn mubuf(
    op: u8,
    vdata: u8,
    vaddr: u8,
    srsrc: u8,
    offen: bool,
    idxen: bool,
    byte_off: u16,
) -> [u32; 2] {
    [
        (0x38 << 26)
            | (((op as u32 >> 7) & 1) << 25)
            | ((op as u32 & 0x7F) << 18)
            | ((idxen as u32) << 13)
            | ((offen as u32) << 12)
            | (byte_off as u32 & 0xFFF),
        (0x80 << 24)
            | (((srsrc as u32 >> 2) & 0x1F) << 16)
            | ((vdata as u32) << 8)
            | (vaddr as u32),
    ]
}

pub const fn buffer_load_dwordx4_offen(vdata: u8, vaddr: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    mubuf(0x0E, vdata, vaddr, srsrc, true, false, byte_off)
}

pub const fn buffer_store_dword_offen(vdata: u8, vaddr: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    mubuf(0x1C, vdata, vaddr, srsrc, true, false, byte_off)
}

/// Wraps a microprogram `body` with the standard differential-oracle prologue
/// and epilogue, producing both the raw GFX10 bytecode and a [`NativeProgram`].
pub fn assemble_compute_program(
    body: &[u32],
    wave64: bool,
    lanes: u32,
    output_dwords: u8,
) -> NativeProgram {
    assert!(
        (1..=64).contains(&lanes),
        "lanes must be 1..=64, got {lanes}"
    );
    assert!(
        wave64 || lanes <= 32,
        "wave32 program supports at most 32 lanes, got {lanes}"
    );
    assert!(
        (1..=4).contains(&output_dwords),
        "output_dwords must be 1..=4, got {output_dwords}"
    );

    let mut words = Vec::with_capacity(body.len() + 24);
    // Prologue: load raw UAV descriptor into s[8:11], save lane id (v0 -> v23),
    // compute per-lane byte offset (v22 = lane * 16), load v[1:4], zero v[8:11].
    words.push(s_mov_b32(5, 0x80)); // s5 = 0
    words.extend_from_slice(&s_load_dwordx4(8, 4));
    words.push(S_WAITCNT_0);
    words.push(v_mov_b32(23, vgpr(0)));
    words.push(v_lshlrev_b32(22, imm_u(4), 0));
    words.extend_from_slice(&buffer_load_dwordx4_offen(1, 22, 8, 0));
    words.push(S_WAITCNT_0);
    for out_reg in 8..12u8 {
        words.push(v_mov_b32(out_reg, imm_u(0)));
    }

    // Microprogram body.
    words.extend_from_slice(body);

    // Epilogue: store v[8 .. 8 + output_dwords] at OUTPUT_BASE_BYTES + lane * 16 + 4*k.
    words.push(v_lshlrev_b32(22, imm_u(4), 23));
    for k in 0..output_dwords {
        words.extend_from_slice(&buffer_store_dword_offen(
            8 + k,
            22,
            8,
            OUTPUT_BASE_BYTES + 4 * u16::from(k),
        ));
    }
    words.push(S_ENDPGM);

    let buffer = UsedResource {
        kind: ResourceType::Uav,
        root: RootType::Table,
        table_offset_dwords: 0,
        lower_bound: 0,
        stride: 0,
        dwords: 4,
        user_data: 4,
        slot: 1,
    };
    let mut used = vec![buffer];
    if body.windows(2).any(|w| w == LOAD_SHARED) {
        used.push(UsedResource {
            kind: ResourceType::Cbv,
            table_offset_dwords: SHARED_VIEW as u32 / 4,
            ..buffer
        });
    }

    NativeProgram {
        stage: HwStage::Cs,
        wave64,
        vgprs: HARNESS_VGPRS,
        layout: vec![
            RootParam {
                root: RootType::Constants,
                table_offset_dwords: 0,
                sgprs: 4,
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
        used,
        io: StageIo::Cs(ComputeIo {
            rsrc2: 5 << 1, // 5 user SGPRs (s0..s4), thread_id_vgprs = 1 (v0)
            threads: [lanes, 1, 1],
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
    }
}
