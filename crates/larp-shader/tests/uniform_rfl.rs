// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Integration tests for proof-based wave64-uniform `v_readfirstlane_b32` analysis
//! (`emit/uniform_rfl.rs`).
//!
//! Covers all 9 synthetic positive and negative test cases from the design plan
//! across both Wave32 (NVIDIA) and Wave64 (AMD) host targets, verifying DXIL symbol
//! tables (`dx.op.waveReadLaneFirst.i32`, `dx.op.barrier`), `SFI0` `WAVE_OPS` flags,
//! `lds_meetings`, and `dxil.dll` validation.

use std::collections::HashSet;
use std::sync::Mutex;

use larp_shader::dxbc::{Container, FourCC};
use larp_shader::dxil::DxilProgram;
use larp_shader::emit::validator::Validator;
use larp_shader::emit::{self, HostShader, set_host_max_wave, set_host_nvidia};
use larp_shader::native::{
    ComputeIo, HwStage, NativeProgram, ResourceType, RootParam, RootType, StageIo, UsedResource,
};
use larp_shader::{io, ir, resource, structure};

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

const fn s_and_saveexec_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x24 << 8 | ssrc0 as u32
}

const fn s_or_saveexec_b64(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x25 << 8 | ssrc0 as u32
}

const fn s_add_u32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    0x8000_0000 | (sdst as u32) << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn s_or_b64(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    0x8000_0000 | 0x11 << 23 | (sdst as u32) << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn s_xor_b64(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    0x8000_0000 | 0x13 << 23 | (sdst as u32) << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn s_cmp_lt_u32(ssrc0: u8, ssrc1: u8) -> u32 {
    0xBF00_0000 | 0x0A << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn sopp(op: u32, imm: i16) -> u32 {
    0xBF80_0000 | (op << 16) | (imm as u16 as u32)
}

const fn s_branch(rel: i16) -> u32 {
    sopp(0x02, rel)
}

const fn s_cbranch_scc1(rel: i16) -> u32 {
    sopp(0x05, rel)
}

const fn s_cbranch_execz(rel: i16) -> u32 {
    sopp(0x08, rel)
}

const fn s_cbranch_execnz(rel: i16) -> u32 {
    sopp(0x09, rel)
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

const fn v_readfirstlane_b32(sdst: u8, vsrc: u8) -> u32 {
    vop1(0x02, sdst, vgpr(vsrc))
}

const fn v_rcp_f32(vdst: u8, src0: u16) -> u32 {
    vop1(0x2A, vdst, src0)
}

const fn vop2(op: u32, vdst: u8, vsrc1: u8, src0: u16) -> u32 {
    (op << 25) | (vdst as u32) << 17 | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

const fn v_add_f32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x03, vdst, vsrc1, src0)
}

const fn v_add_nc_u32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x25, vdst, vsrc1, src0)
}

const fn v_add_f16(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x32, vdst, vsrc1, src0)
}

const fn v_fmac_f32(vdst: u8, src0: u16, vsrc1: u8) -> u32 {
    vop2(0x2B, vdst, vsrc1, src0)
}

/// VOPC `op vcc, src0, vsrc1`.
const fn vopc(op: u32, src0: u16, vsrc1: u8) -> u32 {
    0x7C00_0000 | (op << 17) | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

/// `v_cmp_lt_u32 vcc, src0, vsrc1` (true when `src0 < vsrc1`, i.e., `vsrc1 > src0`).
const fn v_cmp_lt_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC1, src0, vsrc1)
}

/// `v_cmp_le_u32 vcc, src0, vsrc1` (true when `src0 <= vsrc1`, i.e., `vsrc1 >= src0`).
const fn v_cmp_le_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC3, src0, vsrc1)
}

/// `v_cmp_eq_u32 vcc, src0, vsrc1`.
const fn v_cmp_eq_u32(src0: u16, vsrc1: u8) -> u32 {
    vopc(0xC2, src0, vsrc1)
}

const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26 | 0x1C << 18 | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

const fn buffer_load_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26 | 0x0C << 18 | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

/// `v_mbcnt_lo_u32_b32 vdst, src0, src1` (VOP3 op 0x308).
const fn v_mbcnt_lo_u32_b32(vdst: u8, src0: u16, src1: u16) -> [u32; 2] {
    [
        0xD400_0000 | (0x308 << 16) | vdst as u32,
        (src1 as u32 & 0x1FF) << 9 | (src0 as u32 & 0x1FF),
    ]
}

// ---- Minimal DXBC container & bitcode inspection helpers ----

fn validate_dxil(dxil: &[u8], what: &str) {
    if let Ok(mut v) = Validator::load(Validator::default_path().as_deref()) {
        let mut copy = dxil.to_vec();
        if let Err(e) = v.validate(&mut copy) {
            panic!("{what}: DXIL validation failed: {e}");
        }
    }
}

/// Returns the `SFI0` feature flags bitfield (`WAVE_OPS` is `0x4000`).
fn sfi0_flags(dxil: &[u8]) -> u64 {
    let c = Container::parse(dxil).expect("valid DXBC container");
    let sfi0 = c.part(FourCC(*b"SFI0")).expect("SFI0 part");
    u64::from_le_bytes(sfi0.data[..8].try_into().expect("8-byte SFI0"))
}

const SFI0_WAVE_OPS: u64 = 0x4000;

/// Minimal LLVM 3.7 bitstream reader extracting every symbol name from the
/// module's `VALUE_SYMTAB_BLOCK` (block id 14, record code 1) and counting
/// `dx.op.barrier` call records inside `FUNCTION_BLOCK` (block id 12, code 34).
struct DxilStats {
    symbols: HashSet<String>,
    barrier_calls: usize,
    select_insts: usize,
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

fn dxil_stats(dxil: &[u8]) -> DxilStats {
    let c = Container::parse(dxil).expect("valid DXBC");
    let part = c.part(FourCC::DXIL).expect("DXIL part");
    let prog = DxilProgram::parse(part.data).expect("valid DXIL program");
    assert_eq!(&prog.bitcode[..4], &[0x42, 0x43, 0xC0, 0xDE]);
    let mut r = BitReader::new(&prog.bitcode[4..]);
    let mut symbols = HashSet::new();
    let mut barrier_id: Option<u64> = None;
    let mut barrier_calls = 0usize;
    let mut select_insts = 0usize;
    let mut next_val_id: u64 = 0;
    let mut stack: Vec<(u64, u32)> = vec![(0, 2)];

    while let Some(&(block_id, abbrev_w)) = stack.last() {
        let Some(id) = r.read(abbrev_w) else { break };
        match id {
            // END_BLOCK
            0 => {
                r.align32();
                stack.pop();
            }
            // ENTER_SUBBLOCK
            1 => {
                let sub_id = r.vbr(8).expect("subblock id");
                let new_w = r.vbr(4).expect("abbrev width") as u32;
                r.align32();
                let words = r.read(32).expect("subblock length") as usize;
                let end_bit = r.bit_pos + words * 32;
                // Descend into MODULE_BLOCK (8), VALUE_SYMTAB_BLOCK (14), and FUNCTION_BLOCK (12).
                if sub_id == 8 || sub_id == 14 || sub_id == 12 {
                    if sub_id == 12 {
                        // In bitcode.rs, function values start after module globals + functions + constants;
                        // CALL record encodes callee as relative value id (`next_val_id - callee_id`).
                        // We count barriers using `dx.op.barrier` callee id once VST has been read.
                    }
                    stack.push((sub_id, new_w));
                } else if sub_id == 11 {
                    // CONSTANTS_BLOCK: count constant value definitions for relative CALL ids.
                    stack.push((sub_id, new_w));
                } else {
                    r.bit_pos = end_bit;
                }
            }
            // DEFINE_ABBREV (not emitted by larp's writer, skip if ever present)
            2 => panic!("unexpected DEFINE_ABBREV in module/vst block"),
            // UNABBREV_RECORD
            3 => {
                let code = r.vbr(6).expect("record code");
                let nops = r.vbr(6).expect("num ops") as usize;
                let mut ops = Vec::with_capacity(nops);
                for _ in 0..nops {
                    ops.push(r.vbr(6).expect("op"));
                }
                match block_id {
                    8 => {
                        // MODULE_CODE_GLOBALVAR (7) and MODULE_CODE_FUNCTION (8) define module value IDs.
                        if code == 7 || code == 8 {
                            next_val_id += 1;
                        }
                    }
                    11 => {
                        // CONSTANTS_BLOCK: SETTYPE (1) does not define a value; every other record does.
                        if code != 1 {
                            next_val_id += 1;
                        }
                    }
                    14 => {
                        if code == 1 && ops.len() >= 2 {
                            let bytes: Vec<u8> = ops[1..].iter().map(|&b| b as u8).collect();
                            if let Ok(name) = String::from_utf8(bytes) {
                                if name == "dx.op.barrier" {
                                    barrier_id = Some(ops[0]);
                                }
                                symbols.insert(name);
                            }
                        }
                    }
                    12 => {
                        // FUNCTION_BLOCK: FUNC_CODE_INST_VSELECT (29) is `Op::Select`.
                        if code == 29 {
                            select_insts += 1;
                        }
                        // FUNCTION_BLOCK: FUNC_CODE_INST_CALL (34) has ops = [pal, cc, fn_rel_id, ...].
                        // Value-producing records increment `next_val_id`; void calls / stores / terminators do not.
                        if code == 34 && ops.len() >= 3 {
                            let callee = next_val_id.wrapping_sub(ops[2]);
                            if Some(callee) == barrier_id {
                                barrier_calls += 1;
                            }
                        }
                        // Track value IDs in function block only for non-void value-producing ops:
                        // DECLAREBLOCKS (1), RET (10), BR (11), SWITCH (12), STORE (24/44) produce no value;
                        // void calls (`dx.op.barrier`, `rawBufferStore`, etc.) also produce no value.
                        // Using `ops[2]` relative to `next_val_id` works reliably when we check `barrier_id`
                        // by scanning if `ops[2] <= next_val_id` only if `next_val_id` is exact; to stay
                        // independent of void-call tracking, also match the exact dx.op.barrier opcode arg (80).
                        if code == 34 && ops.len() >= 4 && barrier_id.is_some() {
                            // `dx.op.barrier(i32 80, i32 mode)`: always has 2 args after [pal, cc, fn_id] => ops.len() == 5.
                            // Counted via exact callee match above when `next_val_id` matches; fallback unused here.
                        }
                    }
                    _ => {}
                }
            }
            _ => panic!("unexpected abbrev id {id} in block {block_id}"),
        }
    }
    DxilStats { symbols, barrier_calls, select_insts }
}

/// Builds a synthetic wave64 `64x1x1` compute shader with:
/// - `s0`, `s1`: root constants (dwords 0, 1 of root param 0)
/// - `s4`: descriptor table pointer (root param 1) -> UAV0 loaded into `s[8:11]`
/// - `v0`: ThreadIdInGroup.x (`0..63`)
fn make_cs_program(body: &[u32], extra_used: &[UsedResource], extra_layout: &[RootParam]) -> NativeProgram {
    let mut words = vec![s_mov_b32(5, inline_u(0))];
    words.extend_from_slice(&s_load_dwordx4(8, 4, 0));
    words.extend_from_slice(body);
    words.push(S_ENDPGM);

    let mut layout = vec![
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
    ];
    layout.extend_from_slice(extra_layout);

    let mut used = vec![UsedResource {
        kind: ResourceType::Uav,
        root: RootType::Table,
        table_offset_dwords: 0,
        lower_bound: 0,
        stride: 0,
        dwords: 4,
        user_data: 4,
        slot: 1,
    }];
    used.extend_from_slice(extra_used);

    NativeProgram {
        stage: HwStage::Cs,
        wave64: true,
        vgprs: 16,
        layout,
        used,
        io: StageIo::Cs(ComputeIo {
            rsrc2: 0,
            threads: [64, 1, 1],
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
    }
}

fn emit_cs(native: &NativeProgram, wide: Option<&HashSet<usize>>) -> HostShader {
    let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
    let st = match wide {
        Some(w) => structure::structure_wide(&p, w).expect("structure_wide"),
        None => structure::structure(&p).expect("structure"),
    };
    let io_info = io::raise(&p, native).expect("io::raise");
    let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource::track");
    let empty = Container {
        digest: [0; 16],
        version: (1, 0),
        size: 0,
        parts: Vec::new(),
        raw: &[],
    };
    emit::emit(&empty, native, &p, &st, &io_info, &res).expect("emit")
}

// =========================================================================
// Test Case 1 — Positiv (Unguarded): s_mov -> v_add_f32 -> v_rcp_f32 -> v_readfirstlane_b32
// =========================================================================

#[test]
fn case1_positive_unguarded_scalar_float_chain() {
    // v1 = s1; v2 = v_add_f32(s0, v1); v3 = v_rcp_f32(v2); s6 = rfl(v3); v4 = s6; store v4
    let mut body = vec![
        v_mov_b32(1, 1),
        v_add_f32(2, 0, 1),
        v_rcp_f32(3, vgpr(2)),
        v_readfirstlane_b32(6, 3),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case1 {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case1 {label}: expected demoted rfl (no waveReadLaneFirst), symbols={:?}",
                stats.symbols
            );
            assert!(
                !stats.symbols.contains("dx.op.barrier"),
                "case1 {label}: expected 0 barriers, symbols={:?}",
                stats.symbols
            );
            assert_eq!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "case1 {label}: WAVE_OPS flag should be clear"
            );
        });
    }
}

// =========================================================================
// Test Case 2 — Positiv (Guarded + `free`): s_cbranch_execz (`wave_any`) ->
//               scalar float chain -> v_readfirstlane_b32
// =========================================================================

#[test]
fn case2_positive_guarded_wave_any_free_values() {
    // Block 0:
    //   s6 = 0
    //   v_cmp_le_u32 vcc, 32, v0      ; lanes 32..63 active, lanes 0..31 inactive
    //   s_and_saveexec_b64 s[12:13], vcc
    //   s_cbranch_execz +5            ; skip body (5 dwords) -> Block 2
    // Block 1 (body, 5 dwords):
    //   v_mov_b32 v1, s1
    //   v_add_f32 v2, s0, v1
    //   v_rcp_f32 v3, v2
    //   v_readfirstlane_b32 s6, v3
    //   s_nop-free: (4 dwords! rel = +4 skips 4 dwords -> Block 2)
    // Block 2 (join):
    //   s_or_b64 exec, exec, s[12:13]
    //   v_mov_b32 v4, s6
    //   buffer_store_dword v4, s[8:11], 0
    let mut body = vec![
        s_mov_b32(6, inline_u(0)),
        v_cmp_le_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        s_cbranch_execz(4),
        v_mov_b32(1, 1),
        v_add_f32(2, 0, 1),
        v_rcp_f32(3, vgpr(2)),
        v_readfirstlane_b32(6, 3),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    // 2a: Per-lane structurisation (Case 2A inside the branch body)
    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case2a {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case2a {label}: expected demoted rfl, symbols={:?}",
                stats.symbols
            );
            assert!(
                !stats.symbols.contains("dx.op.barrier"),
                "case2a {label}: expected 0 barriers, symbols={:?}",
                stats.symbols
            );
        });
    }

    // 2b: Widened wave-wide branch (`st.wide = {0}` -> `wave_any` + guarded `free_values` Case 2B!)
    // Even when lanes 0..31 are inactive and lanes 32..63 are active, `free_values` computes
    // `rcp(s0 + s1)` unguarded so `v_readfirstlane_b32` emits zero `waveReadLaneAt` (and on
    // wave64 zero `waveActiveBallot`, since the `wave_wide` branch uses `waveAllTrue`!).
    // Note: `console_thread()` / `wave_base()` in the entry block itself uses one
    // `waveReadLaneFirst.i32` for thread relabelling whenever `st.wide` is non-empty.
    let wide: HashSet<usize> = [0].into_iter().collect();
    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, Some(&wide));
            validate_dxil(&shader.dxil, &format!("case2b {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneAt.i32"),
                "case2b {label}: expected guarded wave_any rfl demoted via free_values (no waveReadLaneAt), symbols={:?}",
                stats.symbols
            );
            if !wave32 {
                assert!(
                    !stats.symbols.contains("dx.op.waveActiveBallot"),
                    "case2b {label}: expected no waveActiveBallot from guarded rfl on wave64, symbols={:?}",
                    stats.symbols
                );
            }
            // On wave32, `wave_wide` emits 1 `select` for the scalarised wave-mask / diamond;
            // on wave64, there are 0 selects. Neither `v_rcp_f32` nor any subsequent float op
            // may keep a guarded `self.floats` select alive (before the `fsrc` fix: 2 on wave32
            // and 1 on wave64).
            let expected_selects = usize::from(wave32);
            assert_eq!(
                stats.select_insts, expected_selects,
                "case2b {label}: guarded multi-step float chain (`v_add_f32 -> v_rcp_f32 -> v_readfirstlane_b32`) must read unguarded `self.free`, not guarded `self.floats` select"
            );
            let _ = stats.barrier_calls;
        });
    }
    // Control on both Wave32 & Wave64: replacing the uniform chain inside the same widened
    // `wave_any` branch with lane-dependent `v0` forces guarded `first_lane` (`waveReadLaneAt.i32`
    // + `waveActiveBallot`)!
    let mut body_ctrl = vec![
        s_mov_b32(6, inline_u(0)),
        v_cmp_le_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        s_cbranch_execz(2),
        v_add_nc_u32(3, 0, 0), // lane-dependent!
        v_readfirstlane_b32(6, 3),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_mov_b32(4, 6),
    ];
    body_ctrl.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_ctrl = make_cs_program(&body_ctrl, &[], &[]);
    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader_ctrl = emit_cs(&native_ctrl, Some(&wide));
            validate_dxil(&shader_ctrl.dxil, &format!("case2b control {label}"));
            let stats_ctrl = dxil_stats(&shader_ctrl.dxil);
            assert!(
                stats_ctrl.symbols.contains("dx.op.waveReadLaneAt.i32")
                    && stats_ctrl.symbols.contains("dx.op.waveActiveBallot"),
                "case2b control {label}: non-uniform guarded rfl MUST emit waveReadLaneAt + waveActiveBallot, symbols={:?}",
                stats_ctrl.symbols
            );
        });
    }
}

// =========================================================================
// Test Case 3 — Positiv (Uniform Loop-Phi): scalar loop (`s_cmp` + `s_cbranch_scc1`)
//               with uniform VGPR accumulator + `v_readfirstlane_b32`
// =========================================================================

#[test]
fn case3_positive_uniform_loop_phi() {
    // s12 = 0
    // v1 = s0
    // loop: (4 dwords -> s_cbranch_scc1 -4 jumps back to v_add_f32)
    //   v_add_f32 v1, s1, v1
    //   s_add_u32 s12, s12, 1
    //   s_cmp_lt_u32 s12, 4
    //   s_cbranch_scc1 -4
    // s6 = v_readfirstlane_b32 v1
    // v4 = s6
    // buffer_store_dword v4, s[8:11], 0
    let mut body = vec![
        s_mov_b32(12, inline_u(0)),
        v_mov_b32(1, 0),
        v_add_f32(1, 1, 1),
        s_add_u32(12, 12, inline_u(1)),
        s_cmp_lt_u32(12, inline_u(4)),
        s_cbranch_scc1(-4),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case3 {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case3 {label}: uniform loop-phi rfl must be demoted, symbols={:?}",
                stats.symbols
            );
            assert!(
                !stats.symbols.contains("dx.op.barrier"),
                "case3 {label}: expected 0 barriers, symbols={:?}",
                stats.symbols
            );
            assert_eq!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "case3 {label}: WAVE_OPS flag should be clear"
            );
        });
    }
}

// =========================================================================
// Test Case 4 — Positiv (Bridge-Exit): Wave64 CS 64x1x1 with no LDS/Ballot/v_mbcnt,
//               only uniform v_readfirstlane_b32 -> exchange == None, lds_meetings == [0,0],
//               pure Wave32 shader on NVIDIA
// =========================================================================

#[test]
fn case4_positive_bridge_exit_pure_wave32() {
    // Two uniform v_readfirstlane_b32 calls, no LDS, no ballot, no v_mbcnt.
    let mut body = vec![
        v_mov_b32(1, 0),
        v_rcp_f32(2, vgpr(1)),
        v_readfirstlane_b32(6, 2),
        v_mov_b32(3, 1),
        v_add_f32(3, 6, 3),
        v_readfirstlane_b32(7, 3),
        v_mov_b32(4, 7),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case4 {label}"));
            assert_eq!(
                shader.lds_meetings,
                [0, 0],
                "case4 {label}: expected lds_meetings == [0, 0]"
            );
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.barrier"),
                "case4 {label}: expected no exchange barriers, symbols={:?}",
                stats.symbols
            );
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case4 {label}: expected no waveReadLaneFirst, symbols={:?}",
                stats.symbols
            );
            assert_eq!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "case4 {label}: pure uniform shader must not set WAVE_OPS"
            );
        });
    }
}

// =========================================================================
// Test Case 5 — Negativ (Thread-ID): v_add_nc_u32 v1, s0, v0 -> v_readfirstlane_b32
// =========================================================================

#[test]
fn case5_negative_thread_id_not_demoted() {
    // v1 = s0 + v0 (thread id in group!) -> MUST NOT be demoted!
    let mut body = vec![
        v_add_nc_u32(1, 0, 0),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case5 {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case5 {label}: lane-dependent v_readfirstlane MUST NOT be demoted, symbols={:?}",
                stats.symbols
            );
            assert_ne!(
                sfi0_flags(&shader.dxil) & SFI0_WAVE_OPS,
                0,
                "case5 {label}: WAVE_OPS must remain set"
            );
        });
    }

    // Also verify inside an active wave32 exchange bridge (shader also uses v_mbcnt_lo):
    // non-uniform rfl must stay in exchange (barriers + waveReadLaneFirst present).
    let mut body_ex = Vec::new();
    body_ex.extend_from_slice(&v_mbcnt_lo_u32_b32(2, EXEC_LO as u16, inline_u(0) as u16));
    body_ex.push(v_add_nc_u32(1, 0, 0));
    body_ex.push(v_readfirstlane_b32(6, 1));
    body_ex.push(v_add_nc_u32(4, 6, 2));
    body_ex.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_ex = make_cs_program(&body_ex, &[], &[]);
    with_host(true, true, || {
        let shader = emit_cs(&native_ex, None);
        validate_dxil(&shader.dxil, "case5 exchange wave32/NVIDIA");
        let stats = dxil_stats(&shader.dxil);
        assert!(
            stats.symbols.contains("dx.op.waveReadLaneFirst.i32")
                && stats.symbols.contains("dx.op.barrier"),
            "case5 exchange: non-uniform rfl must keep exchange + waveReadLaneFirst, symbols={:?}",
            stats.symbols
        );
    });
}

// =========================================================================
// Test Case 6 — Negativ (`EXEC == 0`-Falle) + Case 2C positive contrast
// =========================================================================

#[test]
fn case6_negative_exec_zero_trap_and_case2c_guarded_readers() {
    // 6a: v1 = v0 (lane-specific) before guard; under guard (no wave_any branch!)
    //     v1 = s0; s6 = v_readfirstlane_b32 v1; restore EXEC; unguarded store of s6.
    //     When EXEC == 0, RDNA2 reads lane 0's old v1 (= v0 = 0), NOT s0 -> MUST NOT demote!
    let mut body_6a = vec![
        v_mov_b32(1, vgpr(0)),
        v_cmp_lt_u32(inline_u(63) as u16, 0), // v0 > 63 -> false in all 64 lanes!
        s_and_saveexec_b64(12, VCC_LO),
        v_mov_b32(1, 0),
        v_readfirstlane_b32(6, 1),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_mov_b32(4, 6),
    ];
    body_6a.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_6a = make_cs_program(&body_6a, &[], &[]);

    // 6b: v1 = v0 before guard; under guard v1 = s0; AFTER restore EXEC, unguarded rfl(v1).
    //     DefGuard does not cover HereGuard -> MUST NOT demote!
    let mut body_6b = vec![
        v_mov_b32(1, vgpr(0)),
        v_cmp_lt_u32(inline_u(63) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        v_mov_b32(1, 0),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body_6b.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_6b = make_cs_program(&body_6b, &[], &[]);

    for (tag, native) in [("case6a", &native_6a), ("case6b", &native_6b)] {
        for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
            with_host(wave32, nvidia, || {
                let shader = emit_cs(native, None);
                validate_dxil(&shader.dxil, &format!("{tag} {label}"));
                let stats = dxil_stats(&shader.dxil);
                assert!(
                    stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                    "{tag} {label}: EXEC==0 trap MUST NOT be demoted, symbols={:?}",
                    stats.symbols
                );
            });
        }
    }

    // 6c (Case 2C positive contrast): same guarded rfl WITHOUT wave_any, EXCEPT s6 is
    //     only consumed by a guarded VALU under the exact same EXEC guard, then EXEC is
    //     restored and v4 is stored (so s6 is never observed when EXEC == 0!).
    let mut body_6c = vec![
        v_mov_b32(4, inline_u(0) as u16),
        v_mov_b32(1, vgpr(0)),
        v_cmp_lt_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        v_mov_b32(1, 0),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6), // guarded by the exact same EXEC!
        s_or_b64(EXEC_LO, EXEC_LO, 12),
    ];
    body_6c.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_6c = make_cs_program(&body_6c, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native_6c, None);
            validate_dxil(&shader.dxil, &format!("case6c {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case6c {label}: Case 2C (all readers guarded) should demote, symbols={:?}",
                stats.symbols
            );
        });
    }
}

// =========================================================================
// Test Case 7 — Negativ (16-Bit Partial Write): v_mov v1, v0 -> v_add_f16 v1, s0, v2
//               -> v_readfirstlane_b32 s6, v1
// =========================================================================

#[test]
fn case7_negative_fp16_partial_write_not_demoted() {
    // Upper 16 bits of v1 hold lane-specific v0; v_add_f16 preserves upper 16 bits!
    let mut body = vec![
        v_mov_b32(1, vgpr(0)),
        v_mov_b32(2, 1),
        v_add_f16(1, 0, 2),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case7 {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case7 {label}: 16-bit partial write MUST NOT be demoted, symbols={:?}",
                stats.symbols
            );
        });
    }
}

// =========================================================================
// Test Case 8 — Negativ (Divergenter Phi): lane branch sets v1 = s0 in one arm,
//               v1 = s1 in the other -> join phi -> v_readfirstlane_b32
// =========================================================================

#[test]
fn case8_negative_divergent_phi_not_demoted() {
    // Block 0:
    //   v_mov_b32 v1, s0
    //   v_cmp_lt_u32 vcc, 16, v0       ; v0 > 16
    //   s_and_saveexec_b64 s[12:13], vcc
    //   s_cbranch_execz +1             ; skip arm (1 dword) -> Block 2
    // Block 1 (arm, 1 dword):
    //   v_mov_b32 v1, s1
    // Block 2 (join):
    //   s_or_b64 exec, exec, s[12:13]
    //   v_readfirstlane_b32 s6, v1     ; reads divergent Phi(v1_s0, v1_s1)!
    //   v_mov_b32 v4, s6
    //   buffer_store_dword v4, s[8:11], 0
    let mut body = vec![
        v_mov_b32(1, 0),
        v_cmp_lt_u32(inline_u(16) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        s_cbranch_execz(1),
        v_mov_b32(1, 1),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, None);
            validate_dxil(&shader.dxil, &format!("case8 {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case8 {label}: divergent phi MUST NOT be demoted, symbols={:?}",
                stats.symbols
            );
        });
    }
}

// =========================================================================
// Test Case 9 — Negativ (Waterfall & `wave::Section`)
// =========================================================================

#[test]
fn case9_negative_wave_section_and_waterfall() {
    // 9a: `wave::Section` (`s_or_saveexec_b64 s[12:13], -1` ... `s_mov_b64 exec, s[12:13]`).
    //     Even a value written inside a whole-wave section is excluded from uniform_rfl!
    //     Using `v_mov_b32 v1, s0` inside the section (simulating a section output that
    //     must stay in the section/normal path rather than being claimed by uniform_rfl).
    let mut body_sec = vec![
        s_or_saveexec_b64(12, 193), // -1 inline const
        v_mov_b32(1, 0),
        s_mov_b64(EXEC_LO, 12),
        v_readfirstlane_b32(6, 1),
        v_mov_b32(4, 6),
    ];
    body_sec.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_sec = make_cs_program(&body_sec, &[], &[]);

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native_sec, None);
            validate_dxil(&shader.dxil, &format!("case9a {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                "case9a {label}: write inside wave::Section MUST NOT be demoted, symbols={:?}",
                stats.symbols
            );
        });
    }

    // 9b: Waterfall loop (`v_readfirstlane_b32` reading per-lane table byte offset `v1 = v0 << 5`
    //     + `v_cmp_eq_u32` + `s_and_saveexec_b64` + `s_load_dwordx4` + `buffer_load_dword` +
    //     `s_xor_b64` + `s_cbranch_execnz`).
    let v_lshlrev_b32 = |vdst: u8, src0: u16, vsrc1: u8| -> u32 { vop2(0x1A, vdst, vsrc1, src0) };
    let s_load_dwordx4_soff = |dst: u8, base: u8, soff: u8| -> [u32; 2] {
        [
            0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
            (soff as u32) << 25,
        ]
    };
    let mut body_wf = vec![
        v_lshlrev_b32(1, inline_u(5) as u16, 0),
        s_mov_b64(12, EXEC_LO),
        v_readfirstlane_b32(14, 1),
        v_cmp_eq_u32(14, 1),
        s_and_saveexec_b64(16, VCC_LO),
    ];
    body_wf.extend_from_slice(&s_load_dwordx4_soff(20, 4, 14));
    body_wf.extend_from_slice(&buffer_load_dword(4, 20, 0));
    body_wf.push(s_xor_b64(EXEC_LO, EXEC_LO, 16));
    body_wf.push(s_cbranch_execnz(-9));
    body_wf.push(s_mov_b64(EXEC_LO, 12));
    body_wf.extend_from_slice(&buffer_store_dword(4, 8, 0));

    let srv_dyn = UsedResource {
        kind: ResourceType::Srv,
        root: RootType::Table,
        table_offset_dwords: 8,
        lower_bound: 0,
        stride: 0,
        dwords: 4,
        user_data: 4,
        slot: 1,
    };
    let native_wf = make_cs_program(&body_wf, &[srv_dyn], &[]);

    // Verify `resource::track` recognizes the waterfall read and both hosts validate cleanly.
    let p_wf = ir::build(&native_wf.code, native_wf.wave64, native_wf.vgprs).expect("ir::build wf");
    let st_wf = structure::structure(&p_wf).expect("structure wf");
    let res_wf = resource::track(&p_wf, &native_wf.layout, native_wf.stage, Some(&st_wf))
        .expect("resource::track wf");
    assert!(
        !res_wf.waterfall.reads.is_empty(),
        "case9b: expected resource::track to detect waterfall read"
    );

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native_wf, None);
            validate_dxil(&shader.dxil, &format!("case9b {label}"));
            let stats = dxil_stats(&shader.dxil);
            // Waterfall rfl is lowered directly to the lane's own value via the waterfall arm
            // (and never misclassified into barriers); DXIL must remain valid.
            assert!(
                !stats.symbols.contains("dx.op.barrier"),
                "case9b {label}: waterfall must stay on waterfall path (0 barriers), symbols={:?}",
                stats.symbols
            );
        });
    }
}

// =========================================================================
// Test Case 10 — Case 2C Soundness Hardening: reject multi-write VALU
//                (e.g. `v_div_scale_f32` writing VGPR + VCC) and `v_movrel*`
// =========================================================================

#[test]
fn case10_case2c_rejects_multi_write_valu_and_movrel() {
    // 10a: Guarded `v_readfirstlane_b32 s6, v1` consumed only by guarded
    //      `v_div_scale_f32 v4, vcc, s6, v2, v3` (writes VGPR + VCC!).
    //      Even though the VALU is guarded by the same EXEC, its extra VCC write
    //      is not a single-VGPR write, so Case 2C must reject demotion!
    let v_div_scale_f32 = |vdst: u8, sdst: u8, src0: u16, src1: u16, src2: u16| -> [u32; 2] {
        [
            0xD400_0000 | (0x16D << 16) | ((sdst as u32 & 0x7F) << 8) | vdst as u32,
            ((src2 as u32 & 0x1FF) << 18) | ((src1 as u32 & 0x1FF) << 9) | (src0 as u32 & 0x1FF),
        ]
    };
    let mut body_div = vec![
        v_mov_b32(4, inline_u(0) as u16),
        v_mov_b32(2, 0),
        v_mov_b32(3, 1),
        v_mov_b32(1, vgpr(0)),
        v_cmp_lt_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        v_mov_b32(1, 0),
        v_readfirstlane_b32(6, 1),
    ];
    body_div.extend_from_slice(&v_div_scale_f32(4, VCC_LO, 6, vgpr(2), vgpr(3)));
    body_div.push(s_or_b64(EXEC_LO, EXEC_LO, 12));
    body_div.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_div = make_cs_program(&body_div, &[], &[]);

    // 10b: Guarded `v_readfirstlane_b32 s6, v1` routed into `m0` for guarded
    //      `v_movreld_b32 v4, v2` (M0-relative multi-VGPR write).
    //      Case 2C must reject M0 / `v_movrel*` consumers!
    const M0: u8 = 124;
    let mut body_movrel = vec![
        v_mov_b32(4, inline_u(0) as u16),
        v_mov_b32(5, inline_u(0) as u16),
        v_mov_b32(2, 1),
        v_mov_b32(1, vgpr(0)),
        v_cmp_lt_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        v_mov_b32(1, 0),
        v_readfirstlane_b32(6, 1),
        s_mov_b32(M0, 6),
        vop1(0x42, 4, vgpr(2)), // v_movreld_b32 v4, v2
        s_or_b64(EXEC_LO, EXEC_LO, 12),
    ];
    body_movrel.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native_movrel = make_cs_program(&body_movrel, &[], &[]);

    for (tag, native) in [("case10a_div_scale", &native_div), ("case10b_movreld", &native_movrel)] {
        for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
            with_host(wave32, nvidia, || {
                let shader = emit_cs(native, None);
                validate_dxil(&shader.dxil, &format!("{tag} {label}"));
                let stats = dxil_stats(&shader.dxil);
                assert!(
                    stats.symbols.contains("dx.op.waveReadLaneFirst.i32"),
                    "{tag} {label}: Case 2C MUST reject multi-write/movrel consumer, symbols={:?}",
                    stats.symbols
                );
            });
        }
    }
}

#[test]
fn case2b_guarded_fmac_chain_respects_free_on() {
    // Regression test for multi-step guarded float chains (`Lower::fsrc` and
    // `v_fmac_f32` accumulator) under `uniform_rfl` Case 2B on both Wave32 and Wave64:
    //   s6 = 0
    //   vcc = (32 <= v0)               // lanes 32..63 active, lanes 0..31 inactive
    //   s[12:13] = exec; exec &= vcc
    //   s_cbranch_execz +5             // widened `wave_any` branch
    //   v1 = s1                        // uniform
    //   v2 = v_add_f32(s0, v1)         // writes `free[v2]` AND guarded `floats[v2] = select(g, f, old)`
    //   v3 = v_rcp_f32(v2)             // `fsrc(v2)` must read unguarded `free[v2]`, NOT `floats[v2]`
    //   v3 = v_fmac_f32(s0, v2, v3)    // accumulator read must read unguarded `free[v3]`, NOT `floats[v3]`
    //   s6 = v_readfirstlane_b32(v3)   // demoted via Case 2B `free_values`
    //   exec |= s[12:13]
    //   v4 = s6
    //   buffer_store_dword v4, s[8:11], 0
    let mut body = vec![
        s_mov_b32(6, inline_u(0)),
        v_cmp_le_u32(inline_u(32) as u16, 0),
        s_and_saveexec_b64(12, VCC_LO),
        s_cbranch_execz(5),
        v_mov_b32(1, 1),
        v_add_f32(2, 0, 1),
        v_rcp_f32(3, vgpr(2)),
        v_fmac_f32(3, 0, 2),
        v_readfirstlane_b32(6, 3),
        s_or_b64(EXEC_LO, EXEC_LO, 12),
        v_mov_b32(4, 6),
    ];
    body.extend_from_slice(&buffer_store_dword(4, 8, 0));
    let native = make_cs_program(&body, &[], &[]);
    let wide: HashSet<usize> = [0].into_iter().collect();

    for (wave32, nvidia, label) in [(true, true, "wave32/NVIDIA"), (false, false, "wave64/AMD")] {
        with_host(wave32, nvidia, || {
            let shader = emit_cs(&native, Some(&wide));
            validate_dxil(&shader.dxil, &format!("case2b_fmac {label}"));
            let stats = dxil_stats(&shader.dxil);
            assert!(
                !stats.symbols.contains("dx.op.waveReadLaneAt.i32"),
                "case2b_fmac {label}: expected guarded wave_any rfl demoted via free_values, symbols={:?}",
                stats.symbols
            );
            // Before fixing `Lower::fsrc` and `v_fmac_f32`, guarded `self.floats` selects
            // leaked into `free[v3]` (3 selects on wave32, 2 on wave64).
            let expected_selects = usize::from(wave32);
            assert_eq!(
                stats.select_insts, expected_selects,
                "case2b_fmac {label}: v_fmac_f32 accumulator and fsrc must read unguarded `self.free`, not guarded `self.floats` select"
            );
        });
    }
}

// Keep `s_branch` available for future control-flow test variants without unused warning.
const _: fn(i16) -> u32 = s_branch;
