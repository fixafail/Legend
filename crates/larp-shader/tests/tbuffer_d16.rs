// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Regression tests for `tbuffer_load_format_d16_{x,xy,xyz,xyzw}` packing.
//!
//! Verifies that MTBUF D16 format loads (`0x08..=0x0B`) pack 16-bit channels
//! into `count.div_ceil(2)` VGPRs (low half first, matching `buffer_load_format_d16_*`)
//! for float, normalized, and integer formats across both wave32 (NVIDIA) and
//! wave64 (AMD) hosts, and pass `dxil.dll` validation.

use std::sync::Mutex;

use larp_shader::dxbc::Container;
use larp_shader::emit::validator::Validator;
use larp_shader::emit::{self, HostShader, set_host_max_wave, set_host_nvidia};
use larp_shader::gfx10::{self, Fields, Operand};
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

const S_ENDPGM: u32 = 0xBF81_0000;

const fn vgpr(n: u8) -> u16 {
    256 + n as u16
}

const fn s_mov_b32(sdst: u8, ssrc0: u8) -> u32 {
    0xBE80_0000 | (sdst as u32) << 16 | 0x03 << 8 | ssrc0 as u32
}

const fn s_load_dwordx4(dst: u8, base: u8, byte_off: u32) -> [u32; 2] {
    [
        0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1),
        125 << 25 | byte_off,
    ]
}

const fn vop2(op: u32, vdst: u8, vsrc1: u8, src0: u16) -> u32 {
    (op << 25) | (vdst as u32) << 17 | (vsrc1 as u32) << 9 | (src0 as u32 & 0x1FF)
}

const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
    [
        0x38 << 26 | 0x1C << 18 | (byte_off as u32 & 0xFFF),
        0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

/// MTBUF `op vdata, off, s[srsrc:srsrc+3], 0 format:format`.
const fn mtbuf(op: u8, vdata: u8, srsrc: u8, format: u8) -> [u32; 2] {
    [
        0x3A << 26 | (format as u32 & 0x7F) << 19 | (op as u32 & 7) << 16,
        0x80 << 24 | (op as u32 >> 3 & 1) << 21 | (srsrc as u32 >> 2 & 0x1F) << 16 | (vdata as u32) << 8,
    ]
}

fn validate_dxil(dxil: &[u8], what: &str) {
    if let Ok(mut v) = Validator::load(Validator::default_path().as_deref()) {
        let mut copy = dxil.to_vec();
        if let Err(e) = v.validate(&mut copy) {
            panic!("{what}: DXIL validation failed: {e}");
        }
    }
}

fn try_emit_tbuffer_cs(body: &[u32], wave64: bool) -> Result<HostShader, ShaderError> {
    let mut words = vec![s_mov_b32(5, 0x80)];
    words.extend_from_slice(&s_load_dwordx4(8, 4, 0));
    words.extend_from_slice(&s_load_dwordx4(16, 4, 32));
    words.extend_from_slice(body);
    words.extend_from_slice(&buffer_store_dword(0, 8, 0));
    words.push(S_ENDPGM);

    let uav = UsedResource {
        kind: ResourceType::Uav,
        root: RootType::Table,
        table_offset_dwords: 0,
        lower_bound: 0,
        stride: 0,
        dwords: 4,
        user_data: 4,
        slot: 1,
    };
    let srv = UsedResource {
        kind: ResourceType::Srv,
        table_offset_dwords: 8,
        ..uav
    };
    let native = NativeProgram {
        stage: HwStage::Cs,
        wave64,
        vgprs: 12,
        layout: vec![RootParam {
            root: RootType::Table,
            table_offset_dwords: 0,
            sgprs: 1,
            base_register: 0,
            user_data: 4,
            slot: 1,
        }],
        used: vec![uav, srv],
        io: StageIo::Cs(ComputeIo {
            rsrc2: 5 << 1,
            threads: [1, 1, 1],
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

#[test]
fn tbuffer_load_format_d16_packs_all_widths_and_formats_on_wave32_and_wave64() {
    // MTBUF ops: 0x08=d16_x (1 VGPR), 0x09=d16_xy (1 VGPR), 0x0A=d16_xyz (2 VGPRs), 0x0B=d16_xyzw (2 VGPRs).
    // Formats: 29 = 16_16_FLOAT, 27 = 16_16_UINT, 28 = 16_16_SINT, 56 = 8_8_8_8_UNORM, 71 = 16_16_16_16_FLOAT.
    let cases: [(&str, u8, u8, u8); 7] = [
        ("d16_x_f16", 0x08, 29, 1),
        ("d16_xy_f16", 0x09, 29, 1),
        ("d16_xy_u16", 0x09, 27, 1),
        ("d16_xy_s16", 0x09, 28, 1),
        ("d16_xyz_unorm8", 0x0A, 56, 2),
        ("d16_xyzw_unorm8", 0x0B, 56, 2),
        ("d16_xyzw_f16", 0x0B, 71, 2),
    ];

    for (wave32, nvidia, wave64_prog, host_tag) in [
        (true, true, false, "wave32_nv"),
        (false, false, true, "wave64_amd"),
    ] {
        with_host(wave32, nvidia, || {
            for (label, op, fmt, expected_vgprs) in cases {
                let load = mtbuf(op, 4, 16, fmt);
                let bytes: Vec<u8> = load
                    .iter()
                    .chain(&[S_ENDPGM])
                    .flat_map(|w| w.to_le_bytes())
                    .collect();
                let decoded = gfx10::decode(&bytes).unwrap();
                match decoded[0].fields(wave64_prog) {
                    Fields::Buffer {
                        data: Some(Operand::Vector { reg: 4, dwords }),
                        format: Some(f),
                        ..
                    } => {
                        assert_eq!(dwords, expected_vgprs, "{label}: unexpected VGPR count");
                        assert_eq!(f, fmt);
                    }
                    other => panic!("{label}: unexpected fields: {other:?}"),
                }

                let mut body = load.to_vec();
                if expected_vgprs == 2 {
                    // Combine both packed VGPRs v4 and v5 into v0 so both halves stay live.
                    body.push(vop2(0x13, 0, 5, vgpr(4))); // v_or_b32 v0, v4, v5
                } else {
                    body.push(0x7E00_0200 | vgpr(4) as u32); // v_mov_b32 v0, v4
                }
                let shader = try_emit_tbuffer_cs(&body, wave64_prog)
                    .unwrap_or_else(|e| panic!("{host_tag} {label}: failed: {e}"));
                validate_dxil(&shader.dxil, &format!("tbuffer_{label}_{host_tag}"));
            }

            // Regression check: `tbuffer_load_format_d16_xy` (packed f16 pair in v0) MUST NOT
            // collapse to non-d16 `tbuffer_load_format_x` (unpacked 32-bit float in v0).
            let d16_xy = mtbuf(0x09, 0, 16, 29);
            let plain_x = mtbuf(0x00, 0, 16, 29);
            let s_d16 = try_emit_tbuffer_cs(&d16_xy, wave64_prog).expect("d16_xy");
            let s_plain = try_emit_tbuffer_cs(&plain_x, wave64_prog).expect("plain_x");
            validate_dxil(&s_d16.dxil, &format!("d16_xy_{host_tag}"));
            assert_ne!(
                s_d16.dxil, s_plain.dxil,
                "{host_tag}: tbuffer_load_format_d16_xy must pack 2 f16 halves, not emit 32-bit format_x"
            );

            // Float vs Uint d16 packing must differ (f16 conversion vs raw 16-bit integer mask).
            let d16_xy_u16 = mtbuf(0x09, 0, 16, 27);
            let s_u16 = try_emit_tbuffer_cs(&d16_xy_u16, wave64_prog).expect("d16_xy_u16");
            validate_dxil(&s_u16.dxil, &format!("d16_xy_u16_{host_tag}"));
            assert_ne!(
                s_d16.dxil, s_u16.dxil,
                "{host_tag}: float vs uint tbuffer_load_format_d16_xy must lower differently"
            );

            // Negative: `tbuffer_store_format_d16_x` (MTBUF op 0x0C) remains cleanly refused.
            let store_d16 = mtbuf(0x0C, 0, 8, 29);
            assert!(
                matches!(
                    try_emit_tbuffer_cs(&store_d16, wave64_prog),
                    Err(ShaderError::Unsupported { .. })
                ),
                "{host_tag}: tbuffer_store_format_d16_x must remain cleanly refused"
            );
        });
    }
}
