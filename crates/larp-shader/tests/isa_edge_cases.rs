//! RDNA-2 ISA edge-case verification matrix for `larp-shader`.
//!
//! Covers five hard ISA areas on CPU (decode + SSA IR + DXIL emission + DXIL
//! validation via `dxil.dll` when present), across both wave32 (NVIDIA) and
//! wave64 (AMD) host configurations, without requiring an SM 6.6 GPU device:
//!
//! 1. `v_med3_f32` / `v_med3_f16` with NaN operands (`host_float_bits` bit 2 vs baseline).
//! 2. FP16 destination halfword preservation (all 9 core ops + `v_fma_f16` OPSEL + SDWA).
//! 3. Wave64 small-group (`<= 32`) & Mesh `v_mbcnt` / `s_cmp_eq_u64` / `s_bcnt1_i32_b64`.
//! 4. `d16` packing/unpacking & `tbuffer_load_format` formats (including the documented
//!    `tbuffer_load_format_d16_*` lowering gap).
//! 5. `v_mul_legacy_f32` (`0.0 * ±Inf/NaN == +0.0`, `same_fsrc` with neg) & `v_rcp_f32`
//!    quantized rounding.

use std::sync::Mutex;

use larp_shader::dxbc::Container;
use larp_shader::emit::validator::Validator;
use larp_shader::emit::{self, HostShader, set_host_max_wave, set_host_nvidia};
use larp_shader::gfx10::{self, Fields, Operand};
use larp_shader::ir::{self, Reg};
use larp_shader::native::{
    ComputeIo, HwStage, MeshIo, NativeProgram, ResourceType, RootParam, RootType, StageIo,
    UsedResource,
};
use larp_shader::{ShaderError, io, resource, structure};

/// Serializes tests that toggle process-global host capability flags
/// (`set_host_max_wave`, `set_host_nvidia`).
static HOST_LOCK: Mutex<()> = Mutex::new(());

struct HostGuard {
    prev_wave32: bool,
    prev_nvidia: bool,
}

impl HostGuard {
    fn set(wave32: bool, nvidia: bool) -> Self {
        let prev_wave32 = emit::host_uses_wave32();
        let prev_nvidia = emit::host_nvidia();
        set_host_max_wave(if wave32 { 32 } else { 64 });
        set_host_nvidia(nvidia);
        Self {
            prev_wave32,
            prev_nvidia,
        }
    }
}

impl Drop for HostGuard {
    fn drop(&mut self) {
        set_host_max_wave(if self.prev_wave32 { 32 } else { 64 });
        set_host_nvidia(self.prev_nvidia);
    }
}

fn with_host<R>(wave32: bool, nvidia: bool, f: impl FnOnce() -> R) -> R {
    let _lock = HOST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let _guard = HostGuard::set(wave32, nvidia);
    f()
}

// ---- Minimal GFX10 encoders ----

const S_ENDPGM: u32 = 0xBF81_0000;
const INLINE_ZERO: u16 = 128;
const INLINE_ONE_INT: u16 = 129;
const INLINE_NEG_ONE_INT: u16 = 193;
const INLINE_ONE_F32: u16 = 242; // 1.0
const INLINE_TWO_F32: u16 = 244; // 2.0
const VCC_LO: u8 = 106;
const EXEC_LO: u8 = 126;

const fn sgpr(n: u8) -> u16 {
    n as u16
}

const fn vgpr(n: u8) -> u16 {
    256 + n as u16
}

/// SOP1 `op sdst, ssrc0`.
const fn sop1(op: u8, sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | (op as u32) << 8 | ssrc0 as u32
}

const fn s_mov_b32(sdst: u8, ssrc0: u8) -> u32 {
    sop1(0x03, sdst, ssrc0)
}

const fn s_bcnt1_i32_b64(sdst: u8, ssrc0: u8) -> u32 {
    sop1(0x10, sdst, ssrc0)
}

/// SOP2 `op sdst, ssrc0, ssrc1`.
const fn sop2(op: u8, sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    0x8000_0000 | (op as u32) << 23 | (sdst as u32) << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn s_cselect_b32(sdst: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    sop2(0x0A, sdst, ssrc0, ssrc1)
}

/// SOPC `op ssrc0, ssrc1`.
const fn sopc(op: u8, ssrc0: u8, ssrc1: u8) -> u32 {
    0xBF00_0000 | (op as u32) << 16 | (ssrc1 as u32) << 8 | ssrc0 as u32
}

const fn s_cmp_eq_u64(ssrc0: u8, ssrc1: u8) -> u32 {
    sopc(0x12, ssrc0, ssrc1)
}

/// SMEM `s_load_dwordx4 s[dst:dst+3], s[base:base+1], null`.
const fn s_load_dwordx4(dst: u8, base: u8) -> [u32; 2] {
    [
        0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
        125 << 25,
    ]
}

/// VOP1 `op vdst, src0`.
const fn vop1(op: u16, vdst: u8, src0: u16) -> u32 {
    0x7E00_0000 | (vdst as u32) << 17 | (op as u32) << 9 | (src0 as u32 & 0x1FF)
}

/// VOP1 `v_mov_b32 vdst, literal`.
const fn v_mov_lit(vdst: u8, lit: u32) -> [u32; 2] {
    [vop1(0x01, vdst, 0xFF), lit]
}

/// VOP2 `op vdst, src0, vsrc1`.
const fn vop2(op: u32, vdst: u8, vsrc1: u8, src0: u16) -> u32 {
    (op << 25) | (vdst as u32) << 17 | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

/// VOP2 with SDWA extension word (`src0 = 0xF9`).
const fn vop2_sdwa(
    op: u32,
    vdst: u8,
    vsrc1: u8,
    src0_vgpr: u8,
    dst_sel: u8,
    dst_unused: u8,
    src0_sel: u8,
    src1_sel: u8,
) -> [u32; 2] {
    let ext = (src0_vgpr as u32)
        | (dst_sel as u32 & 7) << 8
        | (dst_unused as u32 & 3) << 11
        | (src0_sel as u32 & 7) << 16
        | (src1_sel as u32 & 7) << 24;
    [vop2(op, vdst, vsrc1, 0xF9), ext]
}

/// VOPC `op vcc, src0, vsrc1`.
const fn vopc(op: u8, src0: u16, vsrc1: u8) -> u32 {
    0x7C00_0000 | (op as u32) << 17 | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

/// VOP3 `op vdst, src0, src1, src2` with optional `opsel` (bits 14:11) and `neg` (bits 31:29 of w1).
const fn vop3(op: u16, vdst: u8, src0: u16, src1: u16, src2: u16, opsel: u8, neg: u8) -> [u32; 2] {
    [
        (0x35 << 26) | (op as u32) << 16 | ((opsel as u32 & 0xF) << 11) | vdst as u32,
        ((neg as u32 & 0x7) << 29) | (src2 as u32) << 18 | (src1 as u32) << 9 | src0 as u32,
    ]
}

/// MUBUF `op vdata, vaddr, s[srsrc:srsrc+3], 0 [idxen] offset:byte_off`.
const fn mubuf(op: u8, vdata: u8, vaddr: u8, srsrc: u8, idxen: bool, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26
            | (op as u32 >> 7 & 1) << 25
            | (op as u32 & 0x7F) << 18
            | (idxen as u32) << 13
            | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8 | vaddr as u32,
    ]
}

const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    mubuf(0x1C, vdata, 0, srsrc, false, byte_off)
}

/// MTBUF `op vdata, off, s[srsrc:srsrc+3], 0 format:format`.
const fn mtbuf(op: u8, vdata: u8, srsrc: u8, format: u8) -> [u32; 2] {
    [
        0x3A << 26 | (format as u32 & 0x7F) << 19 | (op as u32 & 7) << 16,
        0x80 << 24 | (op as u32 >> 3 & 1) << 21 | (srsrc as u32 >> 2 & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

fn empty_container() -> Container<'static> {
    Container {
        digest: [0; 16],
        version: (0, 0),
        size: 0,
        parts: Vec::new(),
        raw: &[],
    }
}

fn validate_dxil(dxil: &[u8], what: &str) {
    if let Ok(mut v) = Validator::load(Validator::default_path().as_deref()) {
        let mut copy = dxil.to_vec();
        if let Err(e) = v.validate(&mut copy) {
            panic!("{what}: DXIL validation failed: {e}");
        }
    }
}

/// Translates a synthetic Compute program with 4 root constants (`s0..s3` copied
/// to `v1..v4`), a UAV descriptor from a table (`s4`) in `s[8:11]`, optional
/// extra view at table offset 8 (`s[16:19]`), runs `body`, and stores `v0` to
/// byte 0 of `s[8:11]`.
fn try_emit_cs(
    body: &[u32],
    threads: [u32; 3],
    wave64: bool,
    extra_srv: bool,
) -> Result<(ir::Program, HostShader), ShaderError> {
    let mut words = vec![s_mov_b32(5, 0x80)];
    words.extend_from_slice(&s_load_dwordx4(8, 4));
    if extra_srv {
        // Load a second buffer descriptor at byte offset 32 (dword offset 8) into s[16:19].
        words.extend_from_slice(&[
            0x3D << 26 | 0x02 << 18 | (16u32) << 6 | (4u32 >> 1),
            125 << 25 | 32,
        ]);
    }
    for i in 0..4u8 {
        words.push(vop1(0x01, i + 1, sgpr(i)));
    }
    words.extend_from_slice(body);
    words.extend_from_slice(&buffer_store_dword(0, 8, 0));
    words.push(S_ENDPGM);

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
    if extra_srv {
        used.push(UsedResource {
            kind: ResourceType::Srv,
            table_offset_dwords: 8,
            ..used[0]
        });
    }
    let native = NativeProgram {
        stage: HwStage::Cs,
        wave64,
        vgprs: 12,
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
            rsrc2: 5 << 1,
            threads,
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
    };
    let p = ir::build(&native.code, native.wave64, native.vgprs)?;
    let st = structure::structure(&p)?;
    let res = resource::track(&p, &native.layout, native.stage, Some(&st))?;
    let io = io::raise(&p, &native)?;
    let c = empty_container();
    let shader = emit::emit(&c, &native, &p, &st, &io, &res)?;
    Ok((p, shader))
}

fn emit_cs(body: &[u32], threads: [u32; 3], wave64: bool, what: &str) -> HostShader {
    let (_, shader) = try_emit_cs(body, threads, wave64, false)
        .unwrap_or_else(|e| panic!("{what}: translation failed: {e}"));
    validate_dxil(&shader.dxil, what);
    shader
}

/// Translates a synthetic Mesh program (`StageIo::Ms`) with 1 table UAV (`s[12:15]`),
/// 2 root constants (`s2..s3` copied to `v1..v2`), runs `body`, and stores `v0`.
fn try_emit_ms(body: &[u32], threads: u32, wave64: bool) -> Result<HostShader, ShaderError> {
    let mut words = vec![s_mov_b32(9, 0x80)];
    words.extend_from_slice(&s_load_dwordx4(12, 8));
    // Copy user constants s2..s3 into v1..v2 (s8 = table ptr at user_data 0; wait: user_data 0 -> s8 in MS!).
    words.push(vop1(0x01, 1, sgpr(9)));
    words.push(vop1(0x01, 2, sgpr(10)));
    words.extend_from_slice(body);
    words.extend_from_slice(&buffer_store_dword(0, 12, 0));
    words.push(S_ENDPGM);

    let native = NativeProgram {
        stage: HwStage::Ms,
        wave64,
        vgprs: 8,
        layout: vec![
            RootParam {
                root: RootType::Table,
                table_offset_dwords: 0,
                sgprs: 1,
                base_register: 0,
                user_data: 0,
                slot: 0,
            },
            RootParam {
                root: RootType::Constants,
                table_offset_dwords: 0,
                sgprs: 2,
                base_register: 0,
                user_data: 2,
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
            user_data: 0,
            slot: 0,
        }],
        io: StageIo::Ms(MeshIo {
            outputs: Vec::new(),
            clip_cntl: 0,
            threads,
            max_vertices: 3,
            max_primitives: 1,
            topology: 2,
            lds_bytes: 0,
        }),
        code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
    };
    let p = ir::build(&native.code, native.wave64, native.vgprs)?;
    let st = structure::structure(&p)?;
    let res = resource::track(&p, &native.layout, native.stage, Some(&st))?;
    let io = io::raise(&p, &native)?;
    let c = empty_container();
    emit::emit(&c, &native, &p, &st, &io, &res)
}

// ============================================================================
// 1. v_med3_f32 / v_med3_f16 with NaN operands (fastpath vs baseline)
// ============================================================================

#[test]
fn med3_f32_two_const_fastpath_vs_dynamic_and_nan_baseline() {
    // Two non-NaN constants in all 3 permutations: NVIDIA enables bit 2 (2-op
    // FMin(FMax(v, lo), hi), which still returns lo == V_MIN3(NaN, lo, hi) on NaN),
    // while non-NVIDIA uses the integer-is_nan_f32 + V_MIN3 baseline.
    for perm in [
        [vgpr(1), INLINE_ZERO, INLINE_ONE_F32],
        [INLINE_ZERO, vgpr(1), INLINE_ONE_F32],
        [INLINE_ZERO, INLINE_ONE_F32, vgpr(1)],
    ] {
        let body = vop3(0x157, 0, perm[0], perm[1], perm[2], 0, 0);
        let nv = with_host(true, true, || emit_cs(&body, [1, 1, 1], false, "med3_f32_nv"));
        let amd = with_host(false, false, || emit_cs(&body, [1, 1, 1], false, "med3_f32_amd"));
        assert_ne!(
            nv.dxil, amd.dxil,
            "two-const v_med3_f32 should use bit-2 clamp fastpath on NVIDIA and baseline on non-NVIDIA"
        );
        assert!(
            nv.dxil.len() <= amd.dxil.len(),
            "NVIDIA med3 fastpath must not be larger than baseline"
        );
    }

    // Dynamic 3-VGPR v_med3_f32: MUST keep the full integer-NaN + V_MIN3 fallback
    // on BOTH NVIDIA and non-NVIDIA (no unsafe fastpath).
    let dyn_body = vop3(0x157, 0, vgpr(1), vgpr(2), vgpr(3), 0, 0);
    let nv_dyn = with_host(true, true, || emit_cs(&dyn_body, [1, 1, 1], false, "med3_dyn_nv"));
    let amd_dyn = with_host(false, false, || emit_cs(&dyn_body, [1, 1, 1], false, "med3_dyn_amd"));
    assert_eq!(
        nv_dyn.dxil, amd_dyn.dxil,
        "dynamic v_med3_f32 must emit identical NaN-safe DXIL on NVIDIA and non-NVIDIA"
    );

    // Constant qNaN among the two constants: MUST NOT take the 2-const clamp shortcut.
    let mut nan_body = v_mov_lit(2, 0x7FC0_0000).to_vec();
    nan_body.extend_from_slice(&v_mov_lit(3, 1.0f32.to_bits()));
    nan_body.extend_from_slice(&vop3(0x157, 0, vgpr(1), vgpr(2), vgpr(3), 0, 0));
    let nv_nan = with_host(true, true, || emit_cs(&nan_body, [1, 1, 1], false, "med3_nan_nv"));
    let amd_nan = with_host(false, false, || emit_cs(&nan_body, [1, 1, 1], false, "med3_nan_amd"));
    assert_eq!(
        nv_nan.dxil, amd_nan.dxil,
        "v_med3_f32 with qNaN constant must keep identical NaN-safe baseline on NVIDIA and non-NVIDIA"
    );
}

#[test]
fn med3_f16_emits_valid_dxil_and_preserves_other_halfword() {
    // v_med3_f16 v0, v1, v2, v3 with opsel:[0,0,0,0] vs opsel:[0,0,0,1].
    let mut lo_seeded = v_mov_lit(0, 0xA55A_1234).to_vec();
    lo_seeded.extend_from_slice(&vop3(0x357, 0, vgpr(1), vgpr(2), vgpr(3), 0b0000, 0));

    let mut lo_zero = v_mov_lit(0, 0x0000_0000).to_vec();
    lo_zero.extend_from_slice(&vop3(0x357, 0, vgpr(1), vgpr(2), vgpr(3), 0b0000, 0));

    let mut hi_seeded = v_mov_lit(0, 0xABCD_1234).to_vec();
    hi_seeded.extend_from_slice(&vop3(0x357, 0, vgpr(1), vgpr(2), vgpr(3), 0b1000, 0));

    let mut hi_zero = v_mov_lit(0, 0x0000_0000).to_vec();
    hi_zero.extend_from_slice(&vop3(0x357, 0, vgpr(1), vgpr(2), vgpr(3), 0b1000, 0));

    with_host(true, true, || {
        let d_lo_s = emit_cs(&lo_seeded, [1, 1, 1], false, "med3_f16_lo_seeded");
        let d_lo_z = emit_cs(&lo_zero, [1, 1, 1], false, "med3_f16_lo_zero");
        let d_hi_s = emit_cs(&hi_seeded, [1, 1, 1], false, "med3_f16_hi_seeded");
        let d_hi_z = emit_cs(&hi_zero, [1, 1, 1], false, "med3_f16_hi_zero");
        // If write_half zeroed the untouched halfword, opt.rs would DCE the seed literal
        // and the seeded/zeroed DXILs would become byte-identical.
        assert_ne!(d_lo_s.dxil, d_lo_z.dxil, "v_med3_f16 opsel[3]=0 must preserve high half");
        assert_ne!(d_hi_s.dxil, d_hi_z.dxil, "v_med3_f16 opsel[3]=1 must preserve low half");
        assert_ne!(d_lo_s.dxil, d_hi_s.dxil, "v_med3_f16 opsel[3]=0 vs 1 must differ");
    });
}

// ============================================================================
// 2. FP16 destination halfword preservation (9 ops + v_fma_f16 OPSEL + SDWA)
// ============================================================================

#[test]
fn fp16_ops_preserve_untouched_halfword_in_ir_and_dxil() {
    let cases: [(&str, Vec<u32>); 10] = [
        ("v_add_f16", vec![vop2(0x32, 0, 2, vgpr(1))]),
        ("v_sub_f16", vec![vop2(0x33, 0, 2, vgpr(1))]),
        ("v_subrev_f16", vec![vop2(0x34, 0, 2, vgpr(1))]),
        ("v_mul_f16", vec![vop2(0x35, 0, 2, vgpr(1))]),
        ("v_max_f16", vec![vop2(0x39, 0, 2, vgpr(1))]),
        ("v_min_f16", vec![vop2(0x3A, 0, 2, vgpr(1))]),
        ("v_fmac_f16", vec![vop2(0x36, 0, 2, vgpr(1))]),
        ("v_cvt_f16_f32", vec![vop1(0x0A, 0, vgpr(1))]),
        ("v_fma_f16_lo", vop3(0x34B, 0, vgpr(1), vgpr(2), vgpr(3), 0b0000, 0).to_vec()),
        ("v_fma_f16_hi", vop3(0x34B, 0, vgpr(1), vgpr(2), vgpr(3), 0b1000, 0).to_vec()),
    ];

    with_host(true, true, || {
        for (label, inst_words) in &cases {
            // Verify decoding matches expected mnemonic.
            let bytes: Vec<u8> = inst_words
                .iter()
                .chain(&[S_ENDPGM])
                .flat_map(|w| w.to_le_bytes())
                .collect();
            let decoded = gfx10::decode(&bytes).unwrap();
            assert_eq!(decoded.len(), 2, "{label}: expected 1 instruction + s_endpgm");
            let expected_name = label.trim_end_matches("_lo").trim_end_matches("_hi");
            assert_eq!(decoded[0].name(), Some(expected_name), "{label}: wrong decode");

            let mut seeded = v_mov_lit(0, 0xA55A_1234).to_vec();
            seeded.extend_from_slice(inst_words);

            let mut zeroed = v_mov_lit(0, 0x0000_0000).to_vec();
            zeroed.extend_from_slice(inst_words);

            let (p_s, s_s) = try_emit_cs(&seeded, [1, 1, 1], false, false)
                .unwrap_or_else(|e| panic!("{label} seeded failed: {e}"));
            let (_, s_z) = try_emit_cs(&zeroed, [1, 1, 1], false, false)
                .unwrap_or_else(|e| panic!("{label} zeroed failed: {e}"));
            validate_dxil(&s_s.dxil, label);
            validate_dxil(&s_z.dxil, label);

            // 1) IR must include implicit read of destination VGPR v0.
            let target = p_s
                .blocks
                .iter()
                .flat_map(|b| &b.insts)
                .find(|ins| ins.name() == expected_name)
                .unwrap_or_else(|| panic!("{label}: missing in IR"));
            assert!(
                target.read(Reg::V(0)).is_some(),
                "{label}: IR must implicitly read destination Reg::V(0) for halfword preservation"
            );

            // 2) Emitted DXIL must preserve the pre-seeded untouched halfword.
            assert_ne!(
                s_s.dxil, s_z.dxil,
                "{label}: untouched destination halfword was zeroed / dropped!"
            );
        }
    });
}

#[test]
fn fp16_sdwa_preserve_vs_pad_distinguishes_untouched_halfword() {
    // v_add_f16_sdwa v0, v1, v2 dst_sel:WORD_0 dst_unused:UNUSED_PRESERVE(2) vs UNUSED_PAD(0)
    let preserve = vop2_sdwa(0x32, 0, 2, 1, 4, 2, 4, 4);
    let pad = vop2_sdwa(0x32, 0, 2, 1, 4, 0, 4, 4);

    // Seed v0 from v3 vs v4 (same register pool, no extra literal constants in Module::consts):
    // under UNUSED_PRESERVE, v3 vs v4 survives in the high halfword (DXIL differs);
    // under UNUSED_PAD, v0's prior value is completely overwritten (DXIL is byte-identical).
    let mut pres_a = vec![vop1(0x01, 0, vgpr(3))];
    pres_a.extend_from_slice(&preserve);
    let mut pres_b = vec![vop1(0x01, 0, vgpr(4))];
    pres_b.extend_from_slice(&preserve);

    let mut pad_a = vec![vop1(0x01, 0, vgpr(3))];
    pad_a.extend_from_slice(&pad);
    let mut pad_b = vec![vop1(0x01, 0, vgpr(4))];
    pad_b.extend_from_slice(&pad);

    with_host(true, true, || {
        let pa = emit_cs(&pres_a, [1, 1, 1], false, "sdwa_preserve_a");
        let pb = emit_cs(&pres_b, [1, 1, 1], false, "sdwa_preserve_b");
        let za = emit_cs(&pad_a, [1, 1, 1], false, "sdwa_pad_a");
        let zb = emit_cs(&pad_b, [1, 1, 1], false, "sdwa_pad_b");
        assert_ne!(pa.dxil, pb.dxil, "SDWA UNUSED_PRESERVE must keep upper halfword");
        assert_eq!(za.dxil, zb.dxil, "SDWA UNUSED_PAD must zero upper halfword (prior v0 unused)");
    });
}

// ============================================================================
// 3. Wave64 small-group (<= 32) & Mesh v_mbcnt / s_cmp_eq_u64 / s_bcnt1_i32_b64
// ============================================================================

#[test]
fn wave64_small_group_compute_vcc_exec_cmp_and_bcnt_both_hosts() {
    // Minimal Audit B2 case (a): numthreads(8,1,1), wave64:
    //   v_cmp_eq_u32 vcc, v1, v1
    //   s_cmp_eq_u64 vcc, exec
    //   s_cselect_b32 s12, 1, 0
    //   v_mov_b32 v0, s12
    let cmp_body = [
        vopc(0xC2, vgpr(1), 1),
        s_cmp_eq_u64(VCC_LO, EXEC_LO),
        s_cselect_b32(12, INLINE_ONE_INT as u8, INLINE_ZERO as u8),
        vop1(0x01, 0, sgpr(12)),
    ];
    // Bitcount on VCC in an 8-thread Wave64 group:
    //   v_cmp_eq_u32 vcc, v1, v1
    //   s_bcnt1_i32_b64 s12, vcc
    //   v_mov_b32 v0, s12
    let bcnt_body = [
        vopc(0xC2, vgpr(1), 1),
        s_bcnt1_i32_b64(12, VCC_LO),
        vop1(0x01, 0, sgpr(12)),
    ];

    for (wave32, nvidia, tag) in [(true, true, "wave32_nv"), (false, false, "wave64_amd")] {
        with_host(wave32, nvidia, || {
            let s_cmp = emit_cs(&cmp_body, [8, 1, 1], true, &format!("w64_small_cmp_{tag}"));
            let s_bcnt = emit_cs(&bcnt_body, [8, 1, 1], true, &format!("w64_small_bcnt_{tag}"));
            // Small group (<= 32) needs zero LDS meetings even on wave32 hosts.
            assert_eq!(s_cmp.lds_meetings, [0, 0], "{tag}: small-group cmp needs no LDS sync");
            assert_eq!(s_bcnt.lds_meetings, [0, 0], "{tag}: small-group bcnt needs no LDS sync");
        });
    }
}

#[test]
fn wave64_full_group_compute_mbcnt_vopc_mask_both_hosts() {
    // 64-thread Wave64 compute with VOPC mask fed into v_mbcnt_lo + v_mbcnt_hi:
    let body = [
        vopc(0xC2, vgpr(1), 2),
        vop3(0x365, 0, sgpr(VCC_LO), INLINE_ZERO, 0, 0, 0)[0],
        vop3(0x365, 0, sgpr(VCC_LO), INLINE_ZERO, 0, 0, 0)[1],
        vop3(0x366, 0, sgpr(VCC_LO + 1), vgpr(0), 0, 0, 0)[0],
        vop3(0x366, 0, sgpr(VCC_LO + 1), vgpr(0), 0, 0, 0)[1],
    ];
    for (wave32, nvidia, tag) in [(true, true, "wave32_nv"), (false, false, "wave64_amd")] {
        with_host(wave32, nvidia, || {
            let _ = emit_cs(&body, [64, 1, 1], true, &format!("w64_64_mbcnt_{tag}"));
        });
    }
}

#[test]
fn mesh_wave64_mbcnt_scalar_accepted_and_vopc_masks_safely_refused() {
    // (a) Scalar mask (e.g. bits 1 and 35 -> lo=2, hi=8) and all-ones (-1) in Wave64 Mesh:
    //     uses console lane (`mesh_thread() & 63`), valid on BOTH wave32 and wave64 hosts.
    let mut scalar_mbcnt = vop3(0x365, 0, INLINE_ZERO + 2, INLINE_ZERO, 0, 0, 0).to_vec();
    scalar_mbcnt.extend_from_slice(&vop3(0x366, 0, INLINE_ZERO + 8, vgpr(0), 0, 0, 0));

    let mut all_ones_mbcnt = vop3(0x365, 0, INLINE_NEG_ONE_INT, INLINE_ZERO, 0, 0, 0).to_vec();
    all_ones_mbcnt.extend_from_slice(&vop3(0x366, 0, INLINE_NEG_ONE_INT, vgpr(0), 0, 0, 0));

    // (b) VOPC mask in Mesh v_mbcnt: MaskData::None MUST cleanly refuse (no silent miscompile).
    let mut vopc_mbcnt = vec![vopc(0xC2, vgpr(1), 2)];
    vopc_mbcnt.extend_from_slice(&vop3(0x365, 0, sgpr(VCC_LO), INLINE_ZERO, 0, 0, 0));

    // (c) s_cmp_eq_u64 vcc, exec and non-uniform_test s_bcnt1_i32_b64 vcc in 8-thread Mesh:
    //     MaskData::None MUST cleanly refuse.
    let mesh_cmp = [
        vopc(0xC2, vgpr(1), 1),
        s_cmp_eq_u64(VCC_LO, EXEC_LO),
        s_cselect_b32(16, INLINE_ONE_INT as u8, INLINE_ZERO as u8),
        vop1(0x01, 0, sgpr(16)),
    ];
    let mesh_bcnt = [
        vopc(0xC2, vgpr(1), 1),
        s_bcnt1_i32_b64(16, VCC_LO),
        vop1(0x01, 0, sgpr(16)),
    ];

    for (wave32, nvidia, tag) in [(true, true, "wave32_nv"), (false, false, "wave64_amd")] {
        with_host(wave32, nvidia, || {
            let s1 = try_emit_ms(&scalar_mbcnt, 64, true)
                .unwrap_or_else(|e| panic!("{tag}: mesh scalar mbcnt failed: {e}"));
            validate_dxil(&s1.dxil, &format!("mesh_scalar_mbcnt_{tag}"));

            let s2 = try_emit_ms(&all_ones_mbcnt, 64, true)
                .unwrap_or_else(|e| panic!("{tag}: mesh -1 mbcnt failed: {e}"));
            validate_dxil(&s2.dxil, &format!("mesh_all_ones_mbcnt_{tag}"));

            assert!(
                matches!(try_emit_ms(&vopc_mbcnt, 64, true), Err(ShaderError::Unsupported { .. })),
                "{tag}: mesh v_mbcnt with VOPC lane mask must be refused, not miscompiled"
            );
            assert!(
                matches!(try_emit_ms(&mesh_cmp, 8, true), Err(ShaderError::Unsupported { .. })),
                "{tag}: mesh s_cmp_eq_u64 vcc, exec must be refused, not miscompiled"
            );
            assert!(
                matches!(try_emit_ms(&mesh_bcnt, 8, true), Err(ShaderError::Unsupported { .. })),
                "{tag}: mesh non-uniform_test s_bcnt1_i32_b64 vcc must be refused, not miscompiled"
            );
        });
    }
}

// ============================================================================
// 4. d16 packing/unpacking & tbuffer_load_format formats
// ============================================================================

#[test]
fn tbuffer_load_format_key_formats_emit_valid_dxil_both_hosts() {
    // Representative GFX10 UfmtGFX10 formats across all numeric families:
    //   24 = 16_16_SNORM, 36 = 10_11_11_FLOAT, 50 = 2_10_10_10_UNORM,
    //   51 = 2_10_10_10_SNORM (2-bit alpha edge case), 56 = 8_8_8_8_UNORM,
    //   71 = 16_16_16_16_FLOAT, 74 = 32_32_32_FLOAT.
    let formats: [(&str, u8, u8); 7] = [
        ("16_16_snorm", 0x01, 24),
        ("10_11_11_float", 0x02, 36),
        ("2_10_10_10_unorm", 0x03, 50),
        ("2_10_10_10_snorm", 0x03, 51),
        ("8_8_8_8_unorm", 0x03, 56),
        ("16_16_16_16_float", 0x03, 71),
        ("32_32_32_float", 0x02, 74),
    ];

    for (wave32, nvidia, host_tag) in [(true, true, "nv"), (false, false, "amd")] {
        with_host(wave32, nvidia, || {
            for (name, op, fmt) in formats {
                let mut body = mtbuf(op, 4, 16, fmt).to_vec();
                // Combine loaded channels into v0 so none are DCE'd.
                body.push(vop2(0x03, 0, 5, vgpr(4))); // v_add_f32 v0, v4, v5
                let (_, shader) = try_emit_cs(&body, [1, 1, 1], false, true)
                    .unwrap_or_else(|e| panic!("{host_tag} {name}: failed: {e}"));
                validate_dxil(&shader.dxil, &format!("tbuffer_{name}_{host_tag}"));
            }
        });
    }
}

#[test]
fn buffer_format_d16_accepted_and_d16_hi_cleanly_refused() {
    with_host(true, true, || {
        // buffer_load_format_d16_xyzw (0x83) -> 2 packed VGPRs v[4:5], store via buffer_store_format_d16_xyzw (0x87)
        let mut d16_load = mubuf(0x83, 4, 1, 16, true, 0).to_vec();
        d16_load.push(vop2(0x13, 0, 5, vgpr(4))); // v_or_b32 v0, v4, v5
        let (_, shader) = try_emit_cs(&d16_load, [1, 1, 1], false, true)
            .expect("buffer_load_format_d16_xyzw should translate");
        validate_dxil(&shader.dxil, "buffer_load_format_d16_xyzw");

        // buffer_load_format_d16_hi_x (0x26) and buffer_store_format_d16_hi_x (0x27)
        // are not yet lowered and MUST be cleanly refused rather than miscompiled.
        let load_hi = mubuf(0x26, 0, 1, 16, true, 0);
        let store_hi = mubuf(0x27, 1, 2, 8, true, 0);
        assert!(
            matches!(
                try_emit_cs(&load_hi, [1, 1, 1], false, true),
                Err(ShaderError::Unsupported { .. })
            ),
            "buffer_load_format_d16_hi_x must be refused"
        );
        assert!(
            matches!(
                try_emit_cs(&store_hi, [1, 1, 1], false, false),
                Err(ShaderError::Unsupported { .. })
            ),
            "buffer_store_format_d16_hi_x must be refused"
        );
    });
}

#[test]
fn tbuffer_load_format_d16_gap_pinned() {
    // GAP AUDIT (see docs/noti-isa-edge-audit.md):
    // MTBUF op 0x09 (`tbuffer_load_format_d16_xy`) decodes as 1 destination VGPR
    // (fields.rs:769 `n = n.div_ceil(2)`), so `v0` must receive TWO packed f16
    // channels `[ch0_f16 | (ch1_f16 << 16)]`.
    // Currently, `lower.rs:17136` computes `d16 = name.starts_with("buffer_") && ...`,
    // leaving `d16 = false` for `tbuffer_load_format_d16_*`, so `lower.rs:17561`
    // calls `format_load` and writes 32-bit channel 0 into `v0` (identical to
    // non-d16 `tbuffer_load_format_x`) while silently dropping channel 1!
    let d16_xy = mtbuf(0x09, 0, 16, 29); // format 29 = 16_16_FLOAT
    let bytes: Vec<u8> = d16_xy
        .iter()
        .chain(&[S_ENDPGM])
        .flat_map(|w| w.to_le_bytes())
        .collect();
    let decoded = gfx10::decode(&bytes).unwrap();
    assert_eq!(decoded[0].name(), Some("tbuffer_load_format_d16_xy"));
    match decoded[0].fields(false) {
        Fields::Buffer {
            data: Some(Operand::Vector { reg: 0, dwords }),
            format: Some(29),
            ..
        } => assert_eq!(dwords, 1, "tbuffer_load_format_d16_xy writes 1 packed VGPR"),
        other => panic!("unexpected fields: {other:?}"),
    }

    let plain_x = mtbuf(0x00, 0, 16, 29); // tbuffer_load_format_x (32-bit float ch0)
    with_host(true, true, || {
        let (_, s_d16) = try_emit_cs(&d16_xy, [1, 1, 1], false, true)
            .expect("currently accepted by lower.rs (gap documented)");
        let (_, s_x) = try_emit_cs(&plain_x, [1, 1, 1], false, true).expect("plain_x");
        // This equality pins the real lowering gap: `tbuffer_load_format_d16_xy`
        // currently emits the exact same DXIL as 32-bit `tbuffer_load_format_x`!
        // Once fixed (packing both 16-bit channels into `v0`), flip this to `assert_ne!`.
        assert_eq!(
            s_d16.dxil, s_x.dxil,
            "tbuffer_load_format_d16_xy gap changed — update test & audit report!"
        );
    });
}

// ============================================================================
// 5. v_mul_legacy_f32 (0 * Inf/NaN == +0.0) & v_rcp_f32 quantized rounding
// ============================================================================

#[test]
fn legacy_mul_keeps_zero_guards_and_safe_fastpaths() {
    with_host(true, true, || {
        // (a) Dynamic operands: v_mul_legacy_f32 MUST NOT collapse to plain v_mul_f32.
        let leg_dyn = [vop2(0x07, 0, 2, vgpr(1))];
        let plain_dyn = [vop2(0x08, 0, 2, vgpr(1))];
        assert_ne!(
            emit_cs(&leg_dyn, [1, 1, 1], false, "leg_dyn").dxil,
            emit_cs(&plain_dyn, [1, 1, 1], false, "plain_dyn").dxil,
            "dynamic v_mul_legacy_f32 must preserve 0 * Inf/NaN -> +0.0 guard"
        );

        // (b) Same operand WITHOUT neg: x * x has (+0)*(+0)=+0 and (-0)*(-0)=+0 -> matches plain mul.
        let leg_sq = [vop2(0x07, 0, 1, vgpr(1))];
        let plain_sq = [vop2(0x08, 0, 1, vgpr(1))];
        assert_eq!(
            emit_cs(&leg_sq, [1, 1, 1], false, "leg_sq").dxil,
            emit_cs(&plain_sq, [1, 1, 1], false, "plain_sq").dxil,
            "v_mul_legacy_f32(v1, v1) safely uses plain fmul"
        );

        // (c) Same VGPR WITH neg on src1 (`v1 * -v1`): (+0.0)*(-0.0) is -0.0 in IEEE
        //     but MUST be +0.0 in legacy_mul -> MUST NOT match plain `v_mul_f32 v1, -v1`!
        let leg_neg_sq = vop3(0x107, 0, vgpr(1), vgpr(1), 0, 0, 0b010);
        let plain_neg_sq = vop3(0x108, 0, vgpr(1), vgpr(1), 0, 0, 0b010);
        assert_ne!(
            emit_cs(&leg_neg_sq, [1, 1, 1], false, "leg_neg_sq").dxil,
            emit_cs(&plain_neg_sq, [1, 1, 1], false, "plain_neg_sq").dxil,
            "v_mul_legacy_f32(v1, -v1) must NOT trigger same_fsrc fastpath"
        );

        // (d) Literal +0.0 and -0.0 MUST both fold to constant +0.0 (`0x0000_0000`),
        //     dropping the runtime multiply (unlike plain `v_mul_f32` where `0 * Inf = NaN`
        //     and `-0 * +x = -0`).
        let leg_pos0 = [vop2(0x07, 0, 1, INLINE_ZERO)];
        let plain_pos0 = [vop2(0x08, 0, 1, INLINE_ZERO)];
        let leg_neg0 = [vop2(0x07, 0, 1, 0xFF), 0x8000_0000];
        let plain_neg0 = [vop2(0x08, 0, 1, 0xFF), 0x8000_0000];
        let d_leg_p0 = emit_cs(&leg_pos0, [1, 1, 1], false, "leg_pos0");
        let d_pln_p0 = emit_cs(&plain_pos0, [1, 1, 1], false, "plain_pos0");
        let d_leg_n0 = emit_cs(&leg_neg0, [1, 1, 1], false, "leg_neg0");
        let d_pln_n0 = emit_cs(&plain_neg0, [1, 1, 1], false, "plain_neg0");
        assert!(
            d_leg_p0.dxil.len() < d_pln_p0.dxil.len(),
            "v_mul_legacy_f32(+0.0, v1) must fold to constant +0.0 (shorter than plain fmul)"
        );
        assert!(
            d_leg_n0.dxil.len() < d_pln_n0.dxil.len(),
            "v_mul_legacy_f32(-0.0, v1) must fold to constant +0.0 (shorter than plain fmul)"
        );
    });

    // (e) Runtime provably-nonzero finite factor (`med3(v2, 1.0, 2.0)` -> in [1.0, 2.0]):
    //     NVIDIA bit-1 drops its zero compare (1 compare total), while non-NVIDIA keeps
    //     both compares (2 compares + Or). Meanwhile, a subnormal literal (`0x0000_0001`)
    //     must stay identical across NVIDIA and non-NVIDIA (never takes the normal shortcut).
    let mut nz_body = vop3(0x157, 4, vgpr(2), INLINE_ONE_F32, INLINE_TWO_F32, 0, 0).to_vec();
    nz_body.push(vop2(0x07, 0, 1, vgpr(4)));
    let sub_body = [vop2(0x07, 0, 1, 0xFF), 0x0000_0001];
    let nz_nv = with_host(true, true, || emit_cs(&nz_body, [1, 1, 1], false, "leg_nz_nv"));
    let nz_amd = with_host(false, false, || emit_cs(&nz_body, [1, 1, 1], false, "leg_nz_amd"));
    let sub_nv = with_host(true, true, || emit_cs(&sub_body, [1, 1, 1], false, "leg_sub_nv"));
    let sub_amd = with_host(false, false, || emit_cs(&sub_body, [1, 1, 1], false, "leg_sub_amd"));
    assert_ne!(nz_nv.dxil, nz_amd.dxil, "provably-nonzero factor should use NVIDIA bit-1 fastpath");
    assert!(nz_nv.dxil.len() <= nz_amd.dxil.len());
    assert_eq!(sub_nv.dxil, sub_amd.dxil, "subnormal literal must stay on 2-compare baseline");
}

#[test]
fn rcp_f32_quantized_triggers_refinement_and_iflag_skips_it() {
    with_host(true, true, || {
        // Bare v_rcp_f32 (no downstream quantizer): fast 1/x.
        let bare = [vop1(0x2A, 0, vgpr(1))];
        // Quantized v_rcp_f32 -> v_mul_f32 -> v_ceil_f32 (depth 1 carrier): triggers rcp_rounded!
        let quantized = [
            vop1(0x2A, 4, vgpr(1)),      // v_rcp_f32 v4, v1
            vop2(0x08, 4, 2, vgpr(4)),   // v_mul_f32 v4, v4, v2
            vop1(0x22, 0, vgpr(4)),      // v_ceil_f32 v0, v4
        ];
        // Same chain with v_rcp_iflag_f32 -> v_mul_f32 -> v_cvt_u32_f32: skips rcp_rounded!
        let rcp_cvt = [
            vop1(0x2A, 4, vgpr(1)),
            vop2(0x08, 4, 2, vgpr(4)),
            vop1(0x07, 0, vgpr(4)), // v_cvt_u32_f32
        ];
        let iflag_cvt = [
            vop1(0x2B, 4, vgpr(1)), // v_rcp_iflag_f32
            vop2(0x08, 4, 2, vgpr(4)),
            vop1(0x07, 0, vgpr(4)),
        ];

        let s_bare = emit_cs(&bare, [1, 1, 1], false, "rcp_bare");
        let s_quant = emit_cs(&quantized, [1, 1, 1], false, "rcp_quantized");
        let s_rcp_cvt = emit_cs(&rcp_cvt, [1, 1, 1], false, "rcp_cvt");
        let s_iflag_cvt = emit_cs(&iflag_cvt, [1, 1, 1], false, "rcp_iflag_cvt");

        assert!(
            s_quant.dxil.len() > s_bare.dxil.len() + 200,
            "quantized v_rcp_f32 should emit rcp_rounded refinement (bare={}, quant={})",
            s_bare.dxil.len(),
            s_quant.dxil.len()
        );
        assert!(
            s_rcp_cvt.dxil.len() > s_iflag_cvt.dxil.len() + 200,
            "v_rcp_iflag_f32 must skip rcp_rounded while v_rcp_f32 applies it (rcp={}, iflag={})",
            s_rcp_cvt.dxil.len(),
            s_iflag_cvt.dxil.len()
        );
    });
}
