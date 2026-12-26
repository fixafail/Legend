//! Typed buffer accesses as the console's buffer unit makes them, after
//! cool_fox 9a6c829d6 (whose `valu_tests` these follow):
//!
//! - Normalized buffer codes load as the float nearest their quotient
//!   (`lower.rs` `norm_quotient`, `exact_norm`; VIctory da82e444). The
//!   method itself is checked for every code of every width it takes, on
//!   the CPU, by a model of the emitted arithmetic (`u32` integers,
//!   conversions of integers below 2^24 to `f32`).
//! - d16 data through a typed view of an integer format the program picks
//!   from the view heap keeps its 16 bits (`lower.rs` `integer_view`,
//!   `shader.rs` `VIEW_INTEGER`; VIctory 4243a96a).
//!
//! On Windows, synthetic console programs are translated and run on the
//! host GPU and on WARP, their results compared bit for bit.

/// `(Q, r)`: `Q = floor(a * 2^32 / d)` as the translation computes it in
/// 32 bits, `d = 2^w - 1`, and the remainder of `a * (2^32 mod d)` by `d`.
fn quotient(a: u32, w: u32) -> (u32, u32) {
    let d = (1u64 << w) - 1;
    let (kk, r) = ((1u64 << 32) / d, (1u64 << 32) % d);
    let mut q = a.wrapping_mul(kk as u32);
    let mut rem = a;
    if r != 1 {
        let t = a.wrapping_mul(r as u32);
        q = q.wrapping_add(t / d as u32);
        rem = t % d as u32;
    }
    (q, rem)
}

/// A model of `Lower::norm_quotient` (widths but 11 and 12).
fn model_quotient(a: u32, w: u32) -> u32 {
    let (q, _) = quotient(a, w);
    let top = ((q >> 8) as f32).to_bits();
    let e = top >> 23;
    let shift = if q < 1 << 24 { 0 } else { e.wrapping_sub(127 + 15) };
    let up = (q << 1) >> shift & 1;
    let m = (q >> shift) + up;
    let scale = f32::from_bits((shift + 127 - 32) << 23);
    (m as f32 * scale).to_bits()
}

/// A model of `Lower::exact_norm`.
fn model_exact(a: u32, w: u32) -> u32 {
    let d = (1u64 << w) - 1;
    let kk = (1u64 << 32) / d;
    let (mut q, mut rem) = quotient(a, w);
    let mut bias = 127 + 23 - 32u32;
    if kk < 1 << 24 && q < 1 << 24 {
        let t = rem << 8;
        q = (q << 8) | (t / d as u32);
        rem = t % d as u32;
        bias = 127 + 23 - 40;
    }
    let shift = 1 + (25..32).filter(|&bit| q >= 1 << bit).count() as u32;
    let mant = q >> shift;
    let half = q >> (shift - 1) & 1;
    let rest = (q & ((1 << (shift - 1)) - 1)) | rem;
    let up = half & if rest != 0 { 1 } else { mant & 1 };
    let mant = mant + up;
    let carry = mant >> 24;
    let mant = mant >> carry;
    let bits = (bias + shift + carry) << 23 | (mant & 0x7F_FFFF);
    if a == 0 { 0 } else { bits }
}

/// The bits of the float nearest to `a / d`, ties to even, by exact
/// integer comparison of the candidates around the host's quotient.
fn nearest(a: u32, d: u32) -> u32 {
    if a == 0 {
        return 0;
    }
    let f = (f64::from(a) / f64::from(d)) as f32;
    // |m * 2^e * d - a| as an exact rational over 2^-e: compare
    // |m * d - a * 2^-e| at a common scale (the floats here lie in (0, 1)).
    let error = |bits: u32| -> u128 {
        let (exp, frac) = (bits >> 23 & 0xFF, bits & 0x7F_FFFF);
        let m = u128::from(frac | 0x80_0000);
        let k = 150 - exp; // value = m / 2^k
        let lhs = m * u128::from(d);
        let rhs = u128::from(a) << k;
        lhs.abs_diff(rhs)
    };
    let b = f.to_bits();
    let mut best = b;
    for c in [b - 1, b + 1] {
        let (ec, eb) = (error(c), error(best));
        if ec < eb || (ec == eb && c & 1 == 0) {
            best = c;
        }
    }
    best
}

/// Every code of every width from 2 to 16 gives the nearest float by the
/// method `norm_quotient` takes for its width, and by `exact_norm` for any.
#[test]
fn normalized_quotients_are_nearest_for_every_code() {
    for w in 2..=16u32 {
        let d = (1u32 << w) - 1;
        for a in 0..d {
            let want = nearest(a, d);
            let exact = model_exact(a, w);
            assert_eq!(exact, want, "exact_norm: {w}-bit code {a}: {exact:#010x}, want {want:#010x}");
            if !matches!(w, 11 | 12) {
                let got = model_quotient(a, w);
                assert_eq!(got, want, "norm_quotient: {w}-bit code {a}: {got:#010x}, want {want:#010x}");
            }
        }
    }
}

#[cfg(windows)]
pub(super) mod gpu {
    use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
    use windows::Win32::Graphics::Direct3D12::*;
    use windows::Win32::Graphics::Dxgi::Common::*;
    use windows::Win32::Graphics::Dxgi::*;
    use windows::core::Interface;

    use super::super::host::Host;
    use super::super::{HostShader, lower, validator};
    use crate::native::{ComputeIo, HwStage, NativeProgram, ResourceType, RootParam, RootType, StageIo, UsedResource};
    use crate::{io, ir, resource, structure};

    const S_ENDPGM: u32 = 0xBF81_0000;

    /// SOP1 `s_mov_b32 sdst, src0`.
    const fn s_mov_b32(sdst: u8, src0: u8) -> u32 {
        0xBE80_0000 | (sdst as u32) << 16 | 0x03 << 8 | src0 as u32
    }

    /// SMEM `s_load_dwordx4 s[dst:dst+3], s[base:base+1], 0` (soffset = null).
    const fn s_load_dwordx4(dst: u8, base: u8) -> [u32; 2] {
        [0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1), 125 << 25]
    }

    /// VOP1 `op vdst, src0` (`src0`: 0..105 = SGPR, 256..511 = VGPR).
    const fn vop1(op: u16, vdst: u8, src0: u16) -> u32 {
        0x7E00_0000 | (vdst as u32) << 17 | (op as u32) << 9 | (src0 as u32 & 0x1FF)
    }

    /// MUBUF `buffer_store_dword vdata, off, s[srsrc:srsrc+3], 0 offset:byte_off`.
    const fn buffer_store_dword(vdata: u8, srsrc: u8, byte_off: u16) -> [u32; 2] {
        [
            0x38 << 26 | 0x1C << 18 | (byte_off as u32 & 0xFFF),
            0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8,
        ]
    }

    /// MTBUF `op vdata, off, s[srsrc:srsrc+3], 0 format:format` (at byte 0).
    const fn mtbuf(op: u8, vdata: u8, srsrc: u8, format: u8) -> [u32; 2] {
        [
            0x3A << 26 | (format as u32 & 0x7F) << 19 | (op as u32 & 7) << 16,
            0x80 << 24 | (op as u32 >> 3 & 1) << 21 | (srsrc as u32 >> 2 & 0x1F) << 16 | (vdata as u32) << 8,
        ]
    }

    const fn sgpr(n: u8) -> u16 {
        n as u16
    }

    const fn vgpr(n: u8) -> u16 {
        256 + n as u16
    }

    /// MUBUF `op vdata, vaddr, s[srsrc:srsrc+3], 0 [idxen] offset:byte_off`
    /// (soffset the inline constant 0).
    const fn mubuf(op: u8, vdata: u8, vaddr: u8, srsrc: u8, idxen: bool, byte_off: u16) -> [u32; 2] {
        [
            0x38 << 26 | (op as u32 >> 7 & 1) << 25 | (op as u32 & 0x7F) << 18 | (idxen as u32) << 13 | (byte_off as u32 & 0xFFF),
            0x80 << 24 | ((srsrc as u32 >> 2) & 0x1F) << 16 | (vdata as u32) << 8 | vaddr as u32,
        ]
    }

    /// SMEM `s_load_dwordx4 s[dst:dst+3], s[base:base+1], s<soffset>`.
    const fn s_load_dwordx4_at(dst: u8, base: u8, soffset: u8) -> [u32; 2] {
        [0x3D << 26 | 0x02 << 18 | (dst as u32) << 6 | (base as u32 >> 1), (soffset as u32) << 25]
    }

    /// A one-thread console compute program: 4 dwords of root constants in
    /// `s0..s3` (copied to `v1..v4`), the descriptor of a raw buffer from a
    /// table (user data `s4`) in `s[8:11]`; runs `body`, then stores `v0` to
    /// byte 0 of the buffer. Translated, and validated where `dxil.dll` is.
    fn build_valu_cs(body: &[u32]) -> HostShader {
        build_cs(body, false)
    }

    /// [`build_valu_cs`], with `heap` the view heap's address in `s6` (a
    /// `ResourceHeap` parameter; the body sets `s7`), for descriptors the
    /// body picks from it.
    fn build_cs(body: &[u32], heap: bool) -> HostShader {
        build_cs_full(body, heap, [1, 1, 1], false, false, None, |_| {})
    }

    /// Validates `dxil` where a validator loads; a validator named by `LARP_DXIL` that
    /// does not load fails the test instead of skipping the check.
    fn validate_dxil(dxil: &[u8], what: &str) {
        match validator::Validator::load(validator::Validator::default_path().as_deref()) {
            Ok(mut v) => {
                let mut copy = dxil.to_vec();
                if let Err(e) = v.validate(&mut copy) {
                    panic!("{what}: DXIL validation failed: {e}");
                }
            }
            Err(e) => assert!(
                std::env::var_os("LARP_DXIL").is_none(),
                "{what}: LARP_DXIL is set but its validator does not load: {e}"
            ),
        }
    }

    /// [`build_cs`] for `threads`, a wave64 program with `wave64`; `emitted`: through
    /// [`super::super::emit`] (its retries included, such as taking per-lane branches
    /// wave-wide), else lowered once.
    fn build_cs_with(body: &[u32], heap: bool, threads: [u32; 3], wave64: bool, emitted: bool) -> HostShader {
        build_cs_full(body, heap, threads, wave64, emitted, None, |_| {})
    }

    fn build_cs_with_table_entry(
        body: &[u32],
        heap: bool,
        extra_view: Option<(u32, ResourceType)>,
        check: impl FnOnce(&lower::Lowered),
    ) -> HostShader {
        build_cs_full(body, heap, [1, 1, 1], false, false, extra_view, check)
    }

    fn build_cs_full(
        body: &[u32],
        heap: bool,
        threads: [u32; 3],
        wave64: bool,
        emitted: bool,
        extra_view: Option<(u32, ResourceType)>,
        check: impl FnOnce(&lower::Lowered),
    ) -> HostShader {
        let _limit = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
        let native = cs_native(body, heap, threads, wave64, extra_view);
        finish_cs(native, emitted, check)
    }

    fn cs_native(
        body: &[u32],
        heap: bool,
        threads: [u32; 3],
        wave64: bool,
        extra_view: Option<(u32, ResourceType)>,
    ) -> NativeProgram {
        let mut words = vec![s_mov_b32(5, 0x80)];
        words.extend_from_slice(&s_load_dwordx4(8, 4));
        for i in 0..4u8 {
            words.push(vop1(0x001, i + 1, sgpr(i)));
        }
        words.extend_from_slice(body);
        words.extend_from_slice(&buffer_store_dword(0, 8, 0));
        words.push(S_ENDPGM);
        let mut native = NativeProgram {
            stage: HwStage::Cs,
            wave64,
            vgprs: 8,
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
                rsrc2: 5 << 1, // 5 user SGPRs: s0..s4
                threads,
            }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        if let Some((table_offset_dwords, kind)) = extra_view {
            native.used.push(UsedResource { table_offset_dwords, kind, ..native.used[0] });
        }
        if heap {
            native.layout.push(RootParam {
                root: RootType::ResourceHeap,
                table_offset_dwords: 0,
                sgprs: 1,
                base_register: 0,
                user_data: 6,
                slot: 2,
            });
            native.io = StageIo::Cs(ComputeIo {
                rsrc2: 8 << 1, // 8 user SGPRs: s0..s7
                threads,
            });
        }
        native
    }

    /// The table address was taken from the first active lane before EXEC
    /// changed. A second first-lane read at the load itself would use lane 0.
    #[test]
    fn code_table_keeps_the_producers_first_active_lane() {
        let was = lower::TEST_HOST_WAVE32.replace(Some(true));
        for lane in [0u32, 1, 31, 32, 37, 63] {
            let mut body = vec![
                0xbe80_1f00, // getpc s[0:1]
                0x8000_ff00, 0, // s0 += table offset (filled below)
                0x8201_8001, // addc s1, s1, 0
                0x3002_009f, // v1 = v0 >> 31 (signed)
                0xd6ff_0001, 0x0002_0082, // v[1:2] = v[0:1] << 2
                0xd70f_6a01, 0x0000_0101, 0x5004_0401, // add s[0:1] with carry
                v_cmp_eq_v0(lane), s_and_saveexec_vcc64(20),
                0x7e04_0501, 0x7e06_0502, // s[2:3] = first active address
                s_or_exec64(20),
                0xf400_0181, 0xfa00_0000, // s_load_dword s6, s[2:3], null
                v_cmp_eq_v0(0), s_and_saveexec_vcc64(20),
                vop1(1, 0, sgpr(6)), // only lane 0 stores
            ];
            body[2] = 4 * (body.len() as u32 - 1 + 3); // epilogue is store + end
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            native.code.extend((0..64u32).flat_map(|i| (0xbf80_0000 | i).to_le_bytes()));
            let shader = {
                let _limit = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
                finish_cs(native, false, |_| {})
            };
            validate_dxil(&shader.dxil, "code table load");
            run_cases(&shader, &[[0; 4]], |device, _, value| {
                assert_eq!(value, 0xbf80_0000 | lane, "{device} selected lane {lane}");
            });
        }
        lower::TEST_HOST_WAVE32.set(was);
    }

    fn try_lower_buffer(native: &NativeProgram) -> Result<lower::Lowered, crate::ShaderError> {
        let _limit = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
        let p = ir::build(&native.code, native.wave64, native.vgprs).unwrap();
        let st = structure::structure(&p).unwrap();
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).unwrap();
        let io = io::raise(&p, native).unwrap();
        lower::lower(&lower::Parts {
            native, p: &p, st: &st, io: &io, res: &res, inputs: Vec::new(),
            outputs: Vec::new(), prims: Vec::new(), mesh_stride: 0,
        })
    }

    #[test]
    fn narrow_cbv_reads_must_not_return_the_containing_dword() {
        for op in [8, 9, 10, 11, 12] {
            for at in 1..=3 {
                let mut descriptor = s_load_dwordx4(12, 4);
                descriptor[1] |= 32;
                let mut body = descriptor.to_vec();
                body.extend(mubuf(op, 0, 0, 12, false, if op == 12 { 4 } else { at }));
                let native = cs_native(&body, false, [1; 3], false, Some((8, ResourceType::Cbv)));
                let result = try_lower_buffer(&native);
                if op == 12 {
                    result.unwrap();
                } else {
                    assert!(matches!(result, Err(crate::ShaderError::Unsupported {
                        what: "a narrow access through a constant buffer", ..
                    })), "op={op} at={at} {:?}", result.err());
                }
            }
        }
    }

    #[test]
    fn selected_buffer_requires_compatible_descriptors() {
        let mut body = Vec::new();
        for (reg, offset) in [(12, 32), (16, 64)] {
            let mut descriptor = s_load_dwordx4(reg, 4);
            descriptor[1] |= offset;
            body.extend(descriptor);
        }
        body.push(0xbf06_8000); // s_cmp_eq_u32 s0, 0
        for i in 0..4 {
            // s_cselect_b32 s[20+i], s[12+i], s[16+i]
            body.push(0x8500_0000 | ((20 + i) << 16) | ((16 + i) << 8) | (12 + i));
        }
        body.extend(mubuf(0x0c, 0, 1, 20, true, 0));
        for (stride, kind) in [(4, ResourceType::Srv), (16, ResourceType::Srv), (4, ResourceType::Uav)] {
            let mut native = cs_native(&body, false, [1; 3], false, Some((8, ResourceType::Srv)));
            native.used[1].stride = 4;
            native.used.push(UsedResource { table_offset_dwords: 16, kind, stride, ..native.used[1] });
            let result = try_lower_buffer(&native);
            if stride == 4 && kind == ResourceType::Srv {
                result.unwrap();
            } else {
                assert!(matches!(result, Err(crate::ShaderError::Unsupported {
                    what: "incompatible selected descriptor metadata", ..
                })), "{stride} {kind:?} {:?}", result.err());
            }
        }
    }

    #[test]
    fn sdwa_half_destination_controls_the_unused_word() {
        for (sel, unused) in [(4, 1), (4, 0), (4, 2), (5, 1), (5, 0), (5, 2)] {
            // v_cvt_i16_f16 v0, v1, reading WORD_0
            let shader = build_valu_cs(&[
                vop1(1, 0, vgpr(2)),
                vop1(0x53, 0, 0xf9), 1 | (sel << 8) | (unused << 11) | (4 << 16),
            ]);
            let inputs = [(0xbc00, -1i32), (0x3c00, 1), (0xf800, -32768), (0, 0)];
            let cases = inputs.map(|(h, n)| [h, 0x1234_abcd, n as u32, 0]);
            run_cases(&shader, &cases, |device, [_, old, n, _], got| {
                let want = match (sel, unused) {
                    (4, 1) => n,
                    (4, 2) => (old & 0xffff_0000) | (n & 0xffff),
                    (4, _) => n & 0xffff,
                    (5, 2) => (n << 16) | (old & 0xffff),
                    _ => n << 16,
                };
                assert_eq!(got, want, "{device} sel={sel} unused={unused}");
            });
        }
    }

    #[test]
    fn typed_store_requires_zero_byte_offset() {
        for soffset in [128, 132, 0, 5] {
            // XYZW, idxen. Inline zero, inline four, dynamic s0 or s5 = 4.
            let mut store = mubuf(7, 1, 5, 12, true, 0);
            store[1] = (store[1] & 0x00ff_ffff) | (soffset << 24);
            let mut body = vec![s_mov_b32(7, 0x80), vop1(1, 5, 128)];
            body.extend(s_load_dwordx4_at(12, 6, 3));
            body.push(s_mov_b32(5, 132));
            body.extend(store);
            let native = cs_native(&body, true, [1; 3], false, None);
            let result = try_lower_buffer(&native);
            if soffset == 128 {
                result.unwrap();
            } else {
                assert!(matches!(result, Err(crate::ShaderError::Unsupported {
                    what: "a typed buffer store of some channels or at an offset", ..
                })), "soffset={soffset} {:?}", result.err());
            }
        }
    }

    fn finish_cs(native: NativeProgram, emitted: bool, check: impl FnOnce(&lower::Lowered)) -> HostShader {
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource::track");
        let io = io::raise(&p, &native).expect("io::raise");
        if emitted {
            let c = crate::dxbc::Container { digest: [0; 16], version: (0, 0), size: 0, parts: Vec::new(), raw: &[] };
            let shader = super::super::emit(&c, &native, &p, &st, &io, &res).expect("emit");
            if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
                let mut copy = shader.dxil.clone();
                v.validate(&mut copy).expect("DXIL validation failed");
            }
            return shader;
        }
        let l = lower::lower(&lower::Parts {
            native: &native,
            p: &p,
            st: &st,
            io: &io,
            res: &res,
            inputs: Vec::new(),
            outputs: Vec::new(),
            prims: Vec::new(),
            mesh_stride: 0,
        })
        .expect("lower");
        check(&l);
        let shader = HostShader {
            stage: HwStage::Cs,
            dxil: l.dxil,
            user_data: l.user_data,
            static_samplers: Vec::new(),
            samplers: l.samplers,
            root_cbvs: l.root_cbvs,
            root_srvs: l.root_srvs,
            root_uavs: l.root_uavs,
            root_indexed_views: res.root_indexed_views.clone(),
            half_views: l.half_views,
            half_accesses: l.half_accesses,
            lds_meetings: l.lds_meetings,
            constant_reads: l.constant_reads,
            slot_views: l.slot_views,
            direct_views: l.direct_views,
        };
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = shader.dxil.clone();
            v.validate(&mut copy).expect("DXIL validation failed");
        }
        shader
    }

    /// Stores `v1` to the buffer, then reads it back into `v0` with the
    /// tbuffer load `op` in buffer format `format`.
    fn tbuffer_load_of_v1(op: u8, format: u8) -> HostShader {
        let mut body = buffer_store_dword(1, 8, 0).to_vec();
        body.extend(mtbuf(op, 0, 8, format));
        build_valu_cs(&body)
    }

    #[test]
    fn scalar_table_srv_reads_at_computed_offsets_take_a_bounded_view_by_hash() {
        use super::super::by_hash::{Lowering, enter_lowering};

        let mut descriptor = s_load_dwordx4(12, 4);
        descriptor[1] |= 32; // table slot 1, entry 1
        // s_buffer_load_dwordx2 s[16:17], s[12:15], immediate 8 or register s0.
        for listed in [false, true] {
            let _lowering = enter_lowering(Lowering {
                bounded_scalar_reads: listed,
                ..Lowering::default()
            });
            for (offset, computed) in [((125 << 25) | 8, false), (0, true)] {
                let mut body = descriptor.to_vec();
                body.extend([0xf424_0406, offset]);
                body.push(vop1(0x001, 0, sgpr(17)));
                build_cs_with_table_entry(&body, false, Some((8, ResourceType::Srv)), |lowered| {
                    // Only a read the code places may pass the view's end, and only a
                    // program `by_hash` names is bound by it: every other keeps the heap form.
                    assert_eq!(
                        lowered.slot_views.contains(&(1, 1)),
                        listed && computed,
                        "listed {listed}, computed {computed}"
                    );
                });
                build_cs_with_table_entry(&body, false, Some((8, ResourceType::Cbv)), |lowered| {
                    assert!(!lowered.slot_views.contains(&(1, 1)));
                });
            }
        }
    }

    /// Direct constants ([`super::super::direct`]): a compute program's read of a table's
    /// constant view at an offset its code fixes is noted in every mode; the direct variant
    /// reads it through `b0` of the direct space and loads no list word, the verify variant
    /// reads both ways and counts; a read at an offset the code computes is not noted.
    #[test]
    fn direct_constants_are_noted_and_read_through_their_root_constant_buffer() {
        use super::super::direct::{self, DirectView, Mode};

        assert!(
            validator::Validator::load(validator::Validator::default_path().as_deref()).is_ok(),
            "the variants must be validated here"
        );
        let mut descriptor = s_load_dwordx4(12, 4);
        descriptor[1] |= 32; // table slot 1, entry 1
        let view = DirectView { slot: 1, dword: 8, end: 16 };
        let program = |offset: u32| {
            // s_buffer_load_dwordx2 s[16:17], s[12:15], immediate 8 or register s0.
            let mut body = descriptor.to_vec();
            body.extend([0xf424_0406, offset]);
            body.push(vop1(0x001, 0, sgpr(17)));
            body
        };
        let run = |mode: Mode, body: &[u32], views: &[DirectView]| {
            let views = views.to_vec();
            super::super::shader::recording(|| {
                direct::with_mode(mode, || {
                    build_cs_with_table_entry(body, false, Some((8, ResourceType::Cbv)), |l| {
                        assert_eq!(l.direct_views, views, "{mode:?}");
                    })
                })
            })
        };
        let fixed = program((125 << 25) | 8);
        let (note, note_ops) = run(Mode::Note, &fixed, &[view]);
        let (read, read_ops) = run(Mode::Read, &fixed, &[view]);
        let (verify, verify_ops) = run(Mode::Verify, &fixed, &[view]);
        let count = |ops: &[String], name: &str| ops.iter().filter(|o| *o == name).count();
        let rows = count(&note_ops, "cbufferLoadLegacy.i32");
        let raw = count(&note_ops, "rawBufferLoad.i32");
        // Read: one row of `b0`, and neither the list word nor the raw view's row.
        assert_eq!(count(&read_ops, "cbufferLoadLegacy.i32"), rows + 1);
        assert_eq!(count(&read_ops, "rawBufferLoad.i32") + 2, raw);
        assert_eq!(count(&read_ops, "atomicBinOp.i32"), 0);
        // Verify: both, and the first lane's two counts.
        assert_eq!(count(&verify_ops, "cbufferLoadLegacy.i32"), rows + 1);
        assert_eq!(count(&verify_ops, "rawBufferLoad.i32"), raw);
        assert_eq!(count(&verify_ops, "atomicBinOp.i32"), 2);
        assert_eq!(count(&verify_ops, "waveReadLaneFirst.i32"), count(&note_ops, "waveReadLaneFirst.i32") + 1);
        assert_eq!(count(&note_ops, "atomicBinOp.i32"), 0);
        assert!(note.dxil != read.dxil && read.dxil != verify.dxil && note.dxil != verify.dxil);
        assert_eq!((note.direct_views.len(), read.direct_views.len()), (1, 1));
        // The ordinary translation does not depend on the mode it was not made in.
        let (again, _) = run(Mode::Note, &fixed, &[view]);
        assert_eq!(again.dxil, note.dxil);
        // An offset the code computes: nothing noted, every mode the same.
        let computed = program(0);
        let (plain, _) = run(Mode::Note, &computed, &[]);
        for mode in [Mode::Read, Mode::Verify] {
            assert_eq!(run(mode, &computed, &[]).0.dxil, plain.dxil, "{mode:?}");
        }
    }

    #[test]
    fn scalar_uint_table_uav_emits_integer_load_and_full_mask_store() {
        use super::super::by_hash::{Lowering, enter_lowering};

        let _lowering = enter_lowering(Lowering {
            uint_buffer: Some((4, 480)),
            ..Lowering::default()
        });
        for (dword, format, ty) in [(480, 0x105, "i32"), (484, 0x409, "f32")] {
            let mut body = vec![vop1(0x001, 5, 128)]; // element 0
            let mut descriptor = s_load_dwordx4(12, 4);
            descriptor[1] |= dword * 4;
            body.extend(descriptor);
            body.extend(mubuf(0x07, 1, 5, 12, true, 0));
            body.extend(mubuf(0x00, 0, 5, 12, true, 0));
            // Put the next descriptor inside the same declared UAV range; it is not the UINT view.
            build_cs_with_table_entry(&body, false, Some((480, ResourceType::Uav)), |lowered| {
                assert_eq!(
                    lowered.typed_buffer_accesses,
                    [
                        (format!("dx.op.bufferStore.{ty}"), [0x100a, format], Some(15)),
                        (format!("dx.op.bufferLoad.{ty}"), [0x100a, format], None),
                    ],
                    "table dword {dword}"
                );
            });
        }
    }

    /// One GPU test at a time (several at once on WARP have hung or
    /// crashed the test process in cool_fox's runs).
    static ONE_AT_A_TIME: std::sync::Mutex<()> = std::sync::Mutex::new(());

    /// Serializes tests that temporarily modify global `VIEW_LIMIT` / `TITLE_LIMIT`
    /// against concurrent shader-lowering tests in this module.
    static VIEW_LIMIT_LOCK: std::sync::RwLock<()> = std::sync::RwLock::new(());

    struct ResetLimits(u32, u32);
    impl Drop for ResetLimits {
        fn drop(&mut self) {
            super::super::set_view_heap_limit(self.0);
            super::super::set_view_title_limit(self.1);
        }
    }

    fn check_bounded_policy(force_nonuniform: bool) {
        use super::super::bitcode::Attr;
        use super::super::shader::{self, HEAP_HANDLES, HeapPolicy, Shader};

        let _limits = VIEW_LIMIT_LOCK.write().unwrap_or_else(|e| e.into_inner());
        let _reset = ResetLimits(super::super::view_heap_limit(), super::super::view_title_limit());
        super::super::set_view_heap_limit(999_999);
        super::super::set_view_title_limit(606_782);
        for (sampler, bounded) in [(false, true), (false, false), (true, false)] {
            let mut ps = Shader::new(true);
            let block = ps.entry;
            let z = ps.m.i32(0);
            let ty = ps.t.i32;
            let raw = ps.op(block, "cbufferLoadLegacy.i32", Attr::ReadOnly, ty, 59, &[z, z]);
            let title = ps.m.i32(super::super::view_title_limit());
            let index = ps.op(block, "binary.i32", Attr::ReadNone, ty, 40, &[raw, title]);
            HEAP_HANDLES.with(|h| h.borrow_mut().clear());
            let policy = HeapPolicy { first_lane: true, force_nonuniform, omit_clamp: bounded };
            let (_, ops) = shader::recording(|| {
                ps.heap_handle_with_amd(block, index, sampler, false, (11, 0), policy)
            });
            assert_eq!(HEAP_HANDLES.with(|h| h.take()), [(sampler, force_nonuniform)]);
            assert_eq!(ops.iter().any(|op| op == "waveReadLaneFirst.i32"), !force_nonuniform);
            assert_eq!(ops.iter().any(|op| op == "binary.i32"), !bounded);
        }
    }

    #[test]
    fn bounded_pixel_handle_keeps_amd_first_lane() {
        check_bounded_policy(false);
    }

    #[test]
    fn bounded_handle_keeps_forced_nonuniform_instead_of_scalarizing() {
        check_bounded_policy(true);
    }

    fn device(warp: bool) -> Result<Host, String> {
        let err = |e: windows::core::Error| e.message().to_string();
        // SAFETY: plain D3D12/DXGI calls with valid out pointers.
        unsafe {
            let factory: IDXGIFactory4 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).map_err(err)?;
            let mut device: Option<ID3D12Device> = None;
            if warp {
                let adapter: IDXGIAdapter = factory.EnumWarpAdapter().map_err(err)?;
                D3D12CreateDevice(&adapter, D3D_FEATURE_LEVEL_12_0, &mut device).map_err(err)?;
            } else {
                D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).map_err(err)?;
                if let Some(made) = &device
                    && let Ok(adapter) = factory.EnumAdapterByLuid::<IDXGIAdapter1>(made.GetAdapterLuid())
                    && let Ok(desc) = adapter.GetDesc1()
                    && (desc.Flags & 2 != 0 || (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c))
                {
                    return Err("the default device is the software adapter".to_owned());
                }
            }
            let device = device.ok_or("no device")?;
            let mut sm = D3D12_FEATURE_DATA_SHADER_MODEL { HighestShaderModel: D3D_SHADER_MODEL_6_6 };
            device
                .CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, (&raw mut sm).cast(), size_of_val(&sm) as u32)
                .map_err(err)?;
            if sm.HighestShaderModel.0 < D3D_SHADER_MODEL_6_6.0 {
                return Err(format!("SM {:#x} only", sm.HighestShaderModel.0));
            }
            Ok(Host { device })
        }
    }

    pub(in crate::emit) fn buffer(device: &ID3D12Device, bytes: u64, heap: D3D12_HEAP_TYPE, state: D3D12_RESOURCE_STATES) -> ID3D12Resource {
        let props = D3D12_HEAP_PROPERTIES { Type: heap, ..Default::default() };
        let desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
            Width: bytes,
            Height: 1,
            DepthOrArraySize: 1,
            MipLevels: 1,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            Flags: if heap == D3D12_HEAP_TYPE_DEFAULT {
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
            } else {
                D3D12_RESOURCE_FLAG_NONE
            },
            ..Default::default()
        };
        let mut r: Option<ID3D12Resource> = None;
        // SAFETY: valid descriptions and out pointer.
        unsafe { device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut r) }
            .expect("CreateCommittedResource");
        r.expect("a buffer")
    }

    pub(in crate::emit) fn transition(r: &ID3D12Resource, from: D3D12_RESOURCE_STATES, to: D3D12_RESOURCE_STATES) -> D3D12_RESOURCE_BARRIER {
        D3D12_RESOURCE_BARRIER {
            Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
            Anonymous: D3D12_RESOURCE_BARRIER_0 {
                Transition: std::mem::ManuallyDrop::new(D3D12_RESOURCE_TRANSITION_BARRIER {
                    // SAFETY: a borrowed pointer the barrier never releases.
                    pResource: unsafe { std::mem::transmute_copy(r) },
                    Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    StateBefore: from,
                    StateAfter: to,
                }),
            },
        }
    }

    /// What the view heap holds besides the raw view of the buffer at slot
    /// 0: at `slot`, a view of `format` (`view` says which), and the host's
    /// table of strides by slot ([`super::super::SLOT_STRIDES`]) its
    /// `stride` there.
    #[derive(Clone, Copy)]
    struct Typed {
        slot: u32,
        format: DXGI_FORMAT,
        stride: u32,
        view: TestView,
    }

    /// The view at [`Typed::slot`].
    #[derive(Clone, Copy)]
    enum TestView {
        /// An unordered view of 4 elements of the buffer from byte 64 (for
        /// stores; the translation reads a view the program picks from the
        /// heap and does not write as a shader resource).
        Store,
        /// A shader resource view of 4 elements of other memory whose first
        /// two dwords are these.
        Read([u32; 2]),
        /// A shader resource view of a one-row texture `width` wide at level
        /// 0, with `levels` levels, whose texel x holds x at every level (so a
        /// sample tells which texel it read).
        Texture { width: u32, levels: u16 },
        /// Two array slices. Each subresource has a distinct value.
        Array { width: u32, levels: u16 },
        /// Every texel identifies its cube face and mip, with zero reserved for an empty read.
        Cube { width: u32, levels: u16 },
    }

    /// Runs `shader` once per case (the case in its root constants) on
    /// `host`; the dword it stores, per case. The table's list (t252), the
    /// shifts (t253) and every other root view the translation declares
    /// read zeros (the table's descriptor is the raw view at heap slot 0),
    /// but the table of strides, which holds `typed`'s.
    fn run(host: &Host, shader: &HostShader, cases: &[[u32; 4]], typed: Option<Typed>) -> Result<Vec<u32>, String> {
        let (root, pso) = host.compute_pipeline(shader)?;
        let device = &host.device;
        let n = cases.len() as u64;
        // SAFETY: D3D12 calls on live objects with valid descriptions; the
        // list's resources outlive its execution (waited for below).
        unsafe {
            let queue: ID3D12CommandQueue = device
                .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                    Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                    ..Default::default()
                })
                .map_err(|e| e.to_string())?;
            let alloc: ID3D12CommandAllocator =
                device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT).map_err(|e| e.to_string())?;
            let list: ID3D12GraphicsCommandList = device
                .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None)
                .map_err(|e| e.to_string())?;
            let target = buffer(device, 256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            let zeros = buffer(device, 1 << 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            let back = buffer(device, 4 * n.max(1), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            let heap: ID3D12DescriptorHeap = device
                .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                    Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                    NumDescriptors: 16,
                    Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                    NodeMask: 0,
                })
                .map_err(|e| e.to_string())?;
            let uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                Format: DXGI_FORMAT_R32_TYPELESS,
                ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
                Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                    Buffer: D3D12_BUFFER_UAV {
                        FirstElement: 0,
                        NumElements: 64,
                        Flags: D3D12_BUFFER_UAV_FLAG_RAW,
                        ..Default::default()
                    },
                },
            };
            let step = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) as usize;
            let cpu = heap.GetCPUDescriptorHandleForHeapStart();
            device.CreateUnorderedAccessView(&target, None, Some(&uav), cpu);
            for k in 1..16 {
                let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + k * step };
                device.CreateUnorderedAccessView(&target, None, Some(&uav), at);
            }
            let strides = buffer(device, 1 << 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            let mut p = std::ptr::null_mut();
            strides.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
            std::ptr::write_bytes(p.cast::<u8>(), 0, 1 << 16);
            let mut _source = Vec::new();
            if let Some(t) = typed {
                p.cast::<u32>().add(t.slot as usize).write(t.stride);
                let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + t.slot as usize * step };
                match t.view {
                    TestView::Texture { width, levels }
                    | TestView::Array { width, levels }
                    | TestView::Cube { width, levels } => {
                        let cube = matches!(t.view, TestView::Cube { .. });
                        let array = matches!(t.view, TestView::Array { .. });
                        let faces = if cube { 6 } else if array { 2 } else { 1 };
                        let desc = D3D12_RESOURCE_DESC {
                            Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                            Width: u64::from(width),
                            Height: if cube { width } else { 1 },
                            DepthOrArraySize: faces,
                            MipLevels: levels,
                            Format: t.format,
                            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                            ..Default::default()
                        };
                        let props = D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() };
                        let mut tex: Option<ID3D12Resource> = None;
                        device
                            .CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, None, &mut tex)
                            .map_err(|e| e.to_string())?;
                        let tex = tex.ok_or("a texture")?;
                        for sub in 0..faces * levels {
                            let (face, mip) = (sub / levels, sub % levels);
                            let width = (width >> mip).max(1);
                            let height = if cube { width } else { 1 };
                            let pitch = (4 * width).next_multiple_of(256);
                            let bytes = u64::from(pitch) * u64::from(height);
                            let up = buffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                            let mut q = std::ptr::null_mut();
                            up.Map(0, None, Some(&mut q)).map_err(|e| e.to_string())?;
                            for y in 0..height {
                                let row = q.cast::<u8>().add((y * pitch) as usize).cast::<f32>();
                                for x in 0..width {
                                    let value = if cube || array { f32::from(1 + 16 * face + mip) } else { x as f32 };
                                    row.add(x as usize).write(value);
                                }
                            }
                            up.Unmap(0, None);
                            let footprint = D3D12_PLACED_SUBRESOURCE_FOOTPRINT {
                                Offset: 0,
                                Footprint: D3D12_SUBRESOURCE_FOOTPRINT {
                                    Format: t.format,
                                    Width: width,
                                    Height: height,
                                    Depth: 1,
                                    RowPitch: pitch,
                                },
                            };
                            let src = D3D12_TEXTURE_COPY_LOCATION {
                                // SAFETY: borrowed pointers the copy never releases.
                                pResource: std::mem::transmute_copy(&up),
                                Type: D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { PlacedFootprint: footprint },
                            };
                            let dst = D3D12_TEXTURE_COPY_LOCATION {
                                // SAFETY: as above.
                                pResource: std::mem::transmute_copy(&tex),
                                Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
                                Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: sub.into() },
                            };
                            list.CopyTextureRegion(&dst, 0, 0, 0, &src, None);
                            _source.push(up);
                        }
                        list.ResourceBarrier(&[transition(
                            &tex,
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        )]);
                        let srv = D3D12_SHADER_RESOURCE_VIEW_DESC {
                            Format: t.format,
                            ViewDimension: D3D12_SRV_DIMENSION_TEXTURECUBE,
                            Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                            Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                                TextureCube: D3D12_TEXCUBE_SRV { MipLevels: levels.into(), ..Default::default() },
                            },
                        };
                        device.CreateShaderResourceView(&tex, cube.then_some(&srv as *const _), at);
                        _source.push(tex);
                    }
                    TestView::Store => {
                        let view = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                            Format: t.format,
                            ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
                            Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                                Buffer: D3D12_BUFFER_UAV { FirstElement: 8, NumElements: 4, ..Default::default() },
                            },
                        };
                        device.CreateUnorderedAccessView(&target, None, Some(&view), at);
                    }
                    TestView::Read(words) => {
                        let b = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                        let mut q = std::ptr::null_mut();
                        b.Map(0, None, Some(&mut q)).map_err(|e| e.to_string())?;
                        std::ptr::write_bytes(q.cast::<u8>(), 0, 256);
                        std::ptr::copy_nonoverlapping(words.as_ptr(), q.cast::<u32>(), 2);
                        b.Unmap(0, None);
                        let view = D3D12_SHADER_RESOURCE_VIEW_DESC {
                            Format: t.format,
                            ViewDimension: D3D12_SRV_DIMENSION_BUFFER,
                            Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                            Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                                Buffer: D3D12_BUFFER_SRV { FirstElement: 0, NumElements: 4, ..Default::default() },
                            },
                        };
                        device.CreateShaderResourceView(&b, Some(&view), at);
                        _source.push(b);
                    }
                }
            }
            strides.Unmap(0, None);
            list.SetDescriptorHeaps(&[Some(heap.clone())]);
            list.SetComputeRootSignature(&root);
            list.SetPipelineState(&pso);
            // Root views after the user data, by slot then kind, as
            // `Host::root_signature_for` declares them.
            let mut views: Vec<(u8, u8)> = shader
                .root_cbvs
                .iter()
                .map(|&r| (r, 0))
                .chain(shader.root_srvs.iter().map(|&r| (r, 1)))
                .chain(shader.root_uavs.iter().map(|&r| (r, 2)))
                .collect();
            views.sort_unstable();
            views.dedup();
            let zero_va = zeros.GetGPUVirtualAddress();
            let mut scratch = Vec::new();
            for (k, &(slot, kind)) in views.iter().enumerate() {
                let param = 1 + k as u32;
                match kind {
                    0 => list.SetComputeRootConstantBufferView(param, zero_va),
                    1 if slot == super::super::SLOT_STRIDES => {
                        list.SetComputeRootShaderResourceView(param, strides.GetGPUVirtualAddress())
                    }
                    1 => list.SetComputeRootShaderResourceView(param, zero_va),
                    _ => {
                        let b = buffer(device, 1 << 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        list.SetComputeRootUnorderedAccessView(param, b.GetGPUVirtualAddress());
                        scratch.push(b);
                    }
                }
            }
            let dwords = shader.user_data_dwords().max(1) as usize;
            for (i, case) in cases.iter().enumerate() {
                let mut ud = vec![0u32; dwords];
                for u in &shader.user_data {
                    ud[u.index as usize] = match (u.root, u.slot) {
                        (RootType::Constants, 0) => case[u.dword as usize],
                        (RootType::Table, 1) | (RootType::ResourceHeap, 2) => 0,
                        (RootType::Other(crate::emit::USER_ZERO), 0) => 0,
                        other => return Err(format!("unexpected user data {other:?}")),
                    };
                }
                list.SetComputeRoot32BitConstants(0, ud.len() as u32, ud.as_ptr().cast(), 0);
                list.Dispatch(1, 1, 1);
                list.ResourceBarrier(&[transition(
                    &target,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                )]);
                list.CopyBufferRegion(&back, 4 * i as u64, &target, 0, 4);
                list.ResourceBarrier(&[transition(
                    &target,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                )]);
            }
            list.Close().map_err(|e| e.to_string())?;
            queue.ExecuteCommandLists(&[Some(list.cast().map_err(|e| e.to_string())?)]);
            let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).map_err(|e| e.to_string())?;
            queue.Signal(&fence, 1).map_err(|e| e.to_string())?;
            let start = std::time::Instant::now();
            while fence.GetCompletedValue() < 1 {
                if let Err(e) = device.GetDeviceRemovedReason() {
                    return Err(format!("device removed: {e}"));
                }
                if start.elapsed().as_secs() > 60 {
                    return Err("the dispatches did not complete".to_owned());
                }
                std::thread::yield_now();
            }
            let mut p = std::ptr::null_mut();
            back.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
            let out = std::slice::from_raw_parts(p.cast::<u32>(), cases.len()).to_vec();
            back.Unmap(0, None);
            Ok(out)
        }
    }

    /// [`run`] on the hardware adapter and WARP (those there are), checking
    /// each result with `check(backend, case, result)`.
    fn run_cases(shader: &HostShader, cases: &[[u32; 4]], check: impl FnMut(&str, [u32; 4], u32)) {
        run_cases_with(shader, cases, None, check);
    }

    /// [`run_cases`] with a typed view in the heap ([`Typed`]).
    fn run_cases_with(
        shader: &HostShader,
        cases: &[[u32; 4]],
        typed: Option<Typed>,
        mut check: impl FnMut(&str, [u32; 4], u32),
    ) {
        let _one = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let mut ran = 0;
        for (label, warp) in [("hardware", false), ("warp", true)] {
            let host = match device(warp) {
                Ok(host) => host,
                Err(e) => {
                    eprintln!("no SM 6.6 {label} device ({e}); skipped");
                    continue;
                }
            };
            let got = run(&host, shader, cases, typed).unwrap_or_else(|e| panic!("{label}: {e}"));
            for (case, got) in cases.iter().zip(got) {
                check(label, *case, got);
            }
            ran += 1;
        }
        assert!(ran > 0, "no SM 6.6 device");
    }

    /// Codes of the normalized formats sampled below: every code of up to
    /// 10 bits; for 16 bits a stride, the RX 6700 XT's division misses
    /// (257, 261, ...) and the ends.
    fn normalized_codes(bits: u32) -> Vec<u32> {
        if bits <= 10 {
            return (0..1 << bits).collect();
        }
        let edges = [1, 2, 3, 255, 256, 257, 261, 265, 269, 511, 512, 1000, 0x7FFF, 0x8000, 0x8001, 0xFFFE, 0xFFFF];
        (0..=0xFFFF).step_by(257).chain(edges).collect()
    }

    #[test]
    fn mandatory_exchange_must_fit_the_compute_lds_budget() {
        let _lock = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
        let build = |units: u32| {
            let body = [0xd760_0006, 0x0001_4100, vop1(1, 0, 6)]; // read v0 of lane 32 into s6
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            let StageIo::Cs(ref mut io) = native.io else { unreachable!() };
            io.rsrc2 |= units << 15;
            let p = ir::build(&native.code, true, native.vgprs).unwrap();
            let st = structure::structure(&p).unwrap();
            let res = resource::track(&p, &native.layout, native.stage, Some(&st)).unwrap();
            let io = io::raise(&p, &native).unwrap();
            let c = crate::dxbc::Container { digest: [0; 16], version: (0, 0), size: 0, parts: Vec::new(), raw: &[] };
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            let out = super::super::emit(&c, &native, &p, &st, &io, &res);
            lower::TEST_HOST_WAVE32.set(was);
            out
        };
        let within = build(63).unwrap();
        validate_dxil(&within.dxil, "lane read below the shared memory limit");
        assert!(matches!(build(64), Err(crate::ShaderError::Unsupported {
            what: "compute LDS exceeds 8192 dwords", ..
        })));
    }

    #[test]
    fn masked_constant_setup_preserves_a_prior_lds_write() {
        let body = [
            0xbe86_047e, 0x7da4_0080, // save EXEC, select lane 0
            0xd834_0000, 0x0000_0104, // LDS[0] = v1, address v4 = 0
            0xbefe_0406, 0xbf8a_0000, // restore, barrier
            0x7daa_0080, 0x7da4_0080, // exclude lane 0, then intersect with lane 0
            vop1(1, 2, 128), vop1(1, 3, 135),
            0xd834_0000, 0x0000_0302, // empty EXEC cannot replace the sentinel with 7
            0xbefe_0406, 0xbf8a_0000,
            0x7da4_0080, 0xd8d8_0000, 0x0000_0004, // lane 0 returns LDS[0]
            0xbf8c_0000,
        ];
        let shader = {
            let _lock = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            let StageIo::Cs(ref mut io) = native.io else { unreachable!() };
            io.rsrc2 |= 1 << 15;
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            let shader = finish_cs(native, true, |_| {});
            lower::TEST_HOST_WAVE32.set(was);
            shader
        };
        let cases = [[9, 0, 0, 0], [u32::MAX, 0, 0, 0], [0xbabe_1234, 0, 0, 0]];
        run_cases(&shader, &cases, |label, c, got| assert_eq!(got, c[0], "{label}"));
    }

    #[test]
    fn paired_lds_tickets_agree_across_two_distinct_counters() {
        let body = [
            0xbe86_047e, 0x7da4_0080, // save EXEC, select lane 0
            0xd838_0100, 0x0001_0104, // initialize both counters from v1
            0xbefe_0406, // all 64 lanes
            0xd880_0000, 0x0500_0204, // ticket v5 from counter 0
            0xd880_0004, 0x0600_0204, // ticket v6 from counter 1
            0xbf8c_0000,
            0x7da4_0103, // select the ID in v3
            0x3a00_0d05, // xor v0, v5, v6
            0x3a00_0101, // xor v0, v1, v0 (nonzero sentinel on success)
        ];
        let shader = {
            let _lock = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            let StageIo::Cs(ref mut io) = native.io else { unreachable!() };
            io.rsrc2 |= 1 << 15;
            lower::with_lane_pairs(|| finish_cs(native, false, |l| assert_eq!(l.wave_size, Some(32))))
        };
        let cases: Vec<_> = (0..64)
            .flat_map(|lane| [[0xa100 + lane, 1, lane, 0], [u32::MAX - lane, 3, lane, 0]])
            .collect();
        run_cases(&shader, &cases, |label, c, got| assert_eq!(got, c[0], "{label} {c:?}"));
    }

    #[test]
    fn one_wave_pair_orders_returning_lds_counters() {
        let body = [
            0xbe86_047e, 0x7da4_0080, // save EXEC, select lane 0
            0xd834_0000, 0x0000_0104, // LDS[0] = v1
            0xbefe_0406, 0x7da4_00a0, // restore, select lane 32
            0xd880_0000, 0x0500_0204, // v5 = atomic_add(LDS[0], v2)
            0xbefe_0406, 0x7da4_0080, // restore, select lane 0
            0xd880_0000, 0x0000_0304, // v0 = atomic_add(LDS[0], v3)
            0xbf8c_0000,
        ];
        let shader = {
            let _lock = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            let StageIo::Cs(ref mut io) = native.io else { unreachable!() };
            io.rsrc2 |= 1 << 15;
            lower::with_lane_pairs(|| finish_cs(native, false, |l| assert_eq!(l.wave_size, Some(32))))
        };
        let cases = [[1, 7, 3, 0], [u32::MAX, 1, 7, 0], [0xbabe_1234, 3, 9, 0]];
        run_cases(&shader, &cases, |label, c, got| {
            assert_eq!(got, c[0].wrapping_add(c[1]), "{label}");
        });
    }

    #[test]
    fn varying_store_precedes_other_half_returning_atomic() {
        let body = [
            0x7daa_0081, 0xbf88_0008, // v_cmpx_ne 1, v0; skip on empty EXEC
            0xbe86_047e, // save EXEC
            0x7da4_0080, // lane 0
            0xd834_0000, 0x0000_0104, // ds_write_b32 v4, v1 (address 0)
            0xbefe_0406, // restore EXEC
            0x7da4_00a0, // lane 32
            0xd880_0000, 0x0000_0204, // ds_add_rtn_u32 v0, v4, v2
            // Only lane 32 stores the previous value into the output buffer.
        ];
        let shader = {
            let _lock = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
            let mut native = cs_native(&body, false, [64, 1, 1], true, None);
            let StageIo::Cs(ref mut io) = native.io else { unreachable!() };
            io.rsrc2 |= 1 << 15;
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            let shader = finish_cs(native, true, |_| {});
            lower::TEST_HOST_WAVE32.set(was);
            shader
        };
        assert!(shader.lds_meetings[0] >= 2);
        let cases = [[1, 7, 0, 0], [u32::MAX, 1, 0, 0], [0xbabe_1234, 3, 0, 0]];
        run_cases(&shader, &cases, |label, c, got| assert_eq!(got, c[0], "{label}"));
    }

    #[test]
    fn screen_probe_packers_keep_ray_and_probe_disjoint() {
        let cases = [
            [0, 0, 0, 0],
            [65535, 127, 0, 0],
            [65536, 0, 0, 0],
            [65536, 1, 0, 0],
            [76959, 2, 0, 0],
            [129599, 126, 0, 0],
            [131071, 127, 0, 0],
        ];
        for (hash, pc) in [(0x66d8f8f6a74feddb, 0x274), (0xffdb43445541c981, 0x7cc)] {
            let _key = super::super::by_hash::enter_hash(hash);
            // build_cs has seven setup words and gives v1 the probe and v2 the ray.
            let mut body = vec![0xbf80_0000; pc / 4 - 7];
            body.extend([0xd76f_0000, 0x0405_2102]);
            let shader = build_cs(&body, false);
            validate_dxil(&shader.dxil, "screen probe pack");
            run_cases(&shader, &cases, |device, [probe, ray, ..], word| {
                let expected = (probe % 65536) | (ray << 16) | ((probe / 65536) << 30);
                assert_eq!(word, expected, "{device} {hash:x} probe {probe}, ray {ray}");
            });
        }
    }

    #[test]
    fn screen_probe_trace_readers_restore_both_indices() {
        let cases = [
            [0, 0, 0, 0],
            [0x007fffff, 0, 0, 0],
            [0x40000000, 0, 0, 0],
            [0x40010000, 0, 0, 0],
            [0x407fffff, 0, 0, 0],
            [u32::MAX, 0, 0, 0],
        ];
        for (hash, pc, ops, probe, ray) in [
            (0xf22a76fcb967ee59, 0x84, [0x360c00ff, 65535, 0x2c0a0090], 6, 5),
            (0xb48d48f8304e5bd3, 0xd8, [0x2c060090, 0x360800ff, 65535], 4, 3),
        ] {
            for dst in [probe, ray] {
                let _key = super::super::by_hash::enter_hash(hash);
                let mut body = vec![vop1(1, 0, vgpr(1))];
                body.resize(pc / 4 - 7, 0xbf80_0000);
                body.extend(ops);
                body.push(vop1(1, 0, vgpr(dst)));
                let shader = build_cs(&body, false);
                validate_dxil(&shader.dxil, "screen probe unpack");
                run_cases(&shader, &cases, |device, [w, ..], got| {
                    let p = (w & 65535) + if w >> 23 == 128 { 65536 } else { 0 };
                    let r = if w >> 23 == 128 { w >> 16 & 127 } else { w >> 16 };
                    assert_eq!(got, if dst == probe { p } else { r }, "{device} {hash:x} {w:x}");
                });
            }
        }
    }

    #[test]
    fn screen_probe_resolve_preserves_reflections_and_sentinels() {
        let cases = [
            [0x40000000, 0, 0, 0],
            [0x407fffff, 0, 0, 0],
            [0x40010001, 4, 0, 0],
            [0x40010001, 5, 0, 0],
            [0x40010001, 6, 0, 0],
            [0x40010001, 1, 0, 0],
            [0x0001ffff, 0, 0, 0],
            [u32::MAX, 0, 0, 0],
            [0xc0010001, 0, 0, 0],
        ];
        for (hash, pc) in [
            (0xa5dcdb5ab74beaeb, 0xe0),
            (0xa9c43aa1a29e7b32, 0xe4),
            (0x44a9625f01769f33, 0xe0),
        ] {
            for dst in [0, 3] {
                let _key = super::super::by_hash::enter_hash(hash);
                let mut words = vec![s_mov_b32(5, 0x80)];
                words.extend(s_load_dwordx4(8, 4));
                words.extend([vop1(1, 0, sgpr(6)), vop1(1, 3, sgpr(7))]);
                words.resize(pc / 4, 0xbf80_0000);
                words.extend([0x2c060090, 0x360000ff, 65535]);
                words.extend(buffer_store_dword(dst, 8, 0));
                words.push(S_ENDPGM);
                let native = NativeProgram {
                    stage: HwStage::Cs,
                    wave64: false,
                    vgprs: 8,
                    layout: vec![
                        RootParam {
                            root: RootType::Constants,
                            table_offset_dwords: 0,
                            sgprs: 2,
                            base_register: 0,
                            user_data: 6,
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
                        rsrc2: 8 << 1,
                        threads: [1, 1, 1],
                    }),
                    code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
                };
                let shader = {
                    let _limit = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
                    finish_cs(native, false, |_| {})
                };
                validate_dxil(&shader.dxil, "shared screen probe resolver");
                run_cases(&shader, &cases, |device, [w, mode, ..], got| {
                    let wide = hash != 0x44a9625f01769f33 && mode == 0 && w >> 23 == 128;
                    let p = (w & 65535) + if wide { 65536 } else { 0 };
                    let r = if wide { w >> 16 & 127 } else { w >> 16 };
                    assert_eq!(got, if dst == 0 { p } else { r }, "{device} {hash:x} {w:x} mode {mode}");
                });
            }
        }
    }

    /// A normalized format's ends load as exactly 1.0 and -1.0, the signed
    /// formats' two lowest codes both -1.0.
    #[test]
    fn normalized_buffer_formats_load_their_ends_exactly() {
        // tbuffer_load_format_x; (format, dword stored, value loaded).
        let cases: &[(u8, u32, f32)] = &[
            (1, 0xFF, 1.0),   // 8_UNORM
            (7, 0xFFFF, 1.0), // 16_UNORM
            (2, 0x7F, 1.0),   // 8_SNORM: the top, the one above the lowest, the lowest
            (2, 0x81, -1.0),
            (2, 0x80, -1.0),
            (8, 0x7FFF, 1.0), // 16_SNORM
            (8, 0x8001, -1.0),
            (8, 0x8000, -1.0),
        ];
        for &(format, stored, want) in cases {
            let shader = tbuffer_load_of_v1(0, format);
            run_cases(&shader, &[[stored, 0, 0, 0]], |backend, _, got| {
                assert_eq!(got, want.to_bits(), "{backend}: format {format} of {stored:#x} = {got:#010x}, want {want}");
            });
        }
    }

    /// Every normalized code loads as the float nearest its exact quotient,
    /// as the console's buffer unit converts it, not as the host divides:
    /// unsigned and signed, 8, 10 (the x channel of 2_10_10_10) and 16
    /// bits, the signed formats' two lowest codes -1.0.
    #[test]
    fn normalized_buffer_formats_load_correctly_rounded_quotients() {
        // (format, bits, signed): 8_UNORM, 16_UNORM, 8_SNORM, 16_SNORM,
        // 2_10_10_10_UNORM and _SNORM.
        for (format, bits, signed) in [(1u8, 8u32, false), (7, 16, false), (2, 8, true), (8, 16, true), (50, 10, false), (51, 10, true)] {
            let shader = tbuffer_load_of_v1(0, format);
            let cases: Vec<[u32; 4]> = normalized_codes(bits).iter().map(|&a| [a, 0, 0, 0]).collect();
            run_cases(&shader, &cases, |backend, [a, ..], got| {
                // The magnitude's nearest quotient, its sign; the ends 1.0
                // and -1.0 (and the lowest code -1.0 too).
                let (m, d, negative) = if signed {
                    let top = (1i32 << (bits - 1)) - 1;
                    let s = (((a << (32 - bits)) as i32) >> (32 - bits)).max(-top);
                    (s.unsigned_abs(), top as u32, s < 0)
                } else {
                    (a, (1u32 << bits) - 1, false)
                };
                let q = if m == d { 1.0f32.to_bits() } else { super::nearest(m, d) };
                let want = if negative { q | 0x8000_0000 } else { q };
                let sign = if signed { "signed" } else { "unsigned" };
                assert_eq!(got, want, "{backend}: {bits}-bit {sign} normalized {a:#x} loads as {got:#010x}, want {want:#010x}");
            });
        }
    }

    /// A title truncates `x * (2^n - 1)` back to the code it stored (a
    /// material index read from a vertex colour's alpha, as
    /// `v_mul_legacy_f32` by 255.0 then `v_cvt_u32_f32`): every code comes
    /// back as itself, which a quotient one ulp low breaks.
    #[test]
    fn normalized_codes_truncate_back_to_themselves() {
        for (format, bits) in [(1u8, 8u32), (7, 16)] {
            let scale = (((1u32 << bits) - 1) as f32).to_bits();
            let mut body = buffer_store_dword(1, 8, 0).to_vec();
            body.extend(mtbuf(0, 0, 8, format));
            // v_mul_legacy_f32 v0, literal, v0; v_cvt_u32_f32 v0, v0.
            body.extend([0x07 << 25 | 0xFF, scale]);
            body.push(vop1(0x07, 0, vgpr(0)));
            let shader = build_valu_cs(&body);
            let cases: Vec<[u32; 4]> = normalized_codes(bits).iter().map(|&a| [a, 0, 0, 0]).collect();
            run_cases(&shader, &cases, |backend, [a, ..], got| {
                assert_eq!(got, a, "{backend}: {bits}-bit code {a} comes back as {got}");
            });
        }
    }

    /// d16 data through a typed view the program picks from the view heap,
    /// as the face network keeps its tensors (`R16G16B16A16_UINT`): stored
    /// (`buffer_store_format_d16_xyzw` at element 0 of the unordered view at
    /// slot 1, then the memory read back raw) and loaded
    /// (`buffer_load_format_d16_xyzw` of the view at slot 2), each channel's
    /// 16 bits through a view of an integer format, unsigned or signed, as
    /// they are; through a float view (`R16G16B16A16_FLOAT`) halves, as
    /// before.
    #[test]
    fn d16_data_of_integer_views_picked_from_the_heap_keeps_its_bits() {
        use super::super::{VIEW_INTEGER, VIEW_SIGNED};
        // s7 = 0, the heap address's high half; v_mov_b32 v5, 0: element 0;
        // s[12:15] the descriptor at byte s3 of the view heap.
        let program = |access: [u32; 2], out: [u32; 2]| {
            let mut body = vec![s_mov_b32(7, 0x80), vop1(0x001, 5, 128)];
            body.extend(s_load_dwordx4_at(12, 6, 3));
            body.extend(access);
            // The stored bytes are read back raw through another view of the
            // same memory: an s_barrier (a UAV fence on the host) makes the
            // typed view's store visible to it, as the console's waits before
            // a barrier do. Without it the read is unordered, and
            // vkd3d-proton (Proton, NVIDIA and RADV) returns the old bytes.
            body.push(S_BARRIER);
            body.extend(out);
            build_cs(&body, true)
        };
        // buffer_store_format_d16_xyzw v[1:2], v5, s[12:15] idxen, then
        // buffer_load_dword v0, off, s[8:11] offset:64 / 68.
        let store = mubuf(0x87, 1, 5, 12, true, 0);
        let stores = [mubuf(0x0C, 0, 0, 8, false, 64), mubuf(0x0C, 0, 0, 8, false, 68)];
        // buffer_load_format_d16_xyzw v[6:7], v5, s[12:15] idxen, then
        // v_mov_b32 v0, v6 / v7 (and once more, for two words).
        let load = mubuf(0x83, 6, 5, 12, true, 0);
        let loads = [6, 7].map(|r| [vop1(0x001, 0, vgpr(r)), vop1(0x001, 0, vgpr(r))]);
        // (format, the table's dword, two dwords of data)
        let views = [
            (DXGI_FORMAT_R16G16B16A16_UINT, 8 | VIEW_INTEGER, [0xBEEF_1234u32, 0x8001_7FFF]),
            (DXGI_FORMAT_R16G16B16A16_SINT, 8 | VIEW_INTEGER | VIEW_SIGNED, [0xBEEF_1234, 0x8001_7FFF]),
            (DXGI_FORMAT_R16G16B16A16_FLOAT, 8, [0x4000_3C00, 0x3555_C200]),
        ];
        let mut wrong = Vec::new();
        for (format, stride, data) in views {
            for k in 0..2 {
                for (what, slot, access, out, view) in [
                    ("stored", 1u32, store, stores[k], TestView::Store),
                    ("loaded", 2, load, loads[k], TestView::Read(data)),
                ] {
                    let typed = Typed { slot, format, stride, view };
                    let case = [data[0], data[1], 0, 32 * slot];
                    run_cases_with(&program(access, out), &[case], Some(typed), |backend, _, got| {
                        let want = data[k];
                        if got != want {
                            wrong.push(format!(
                                "{backend}: {format:?} ({stride:#x}), dword {k} {what}: {got:#010x}, want {want:#010x}"
                            ));
                        }
                    });
                }
            }
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
    }

    #[test]
    fn gather_explicit_level_honors_bias_min_max_and_the_pyramid_sampler() {
        let typed = Typed {
            slot: 1,
            format: DXGI_FORMAT_R32_FLOAT,
            stride: 0,
            view: TestView::Texture { width: 8, levels: 2 },
        };
        // u=13/16 maps the lower tap to x=6 at level 0 and x=2 at level 1.
        let mut errors = Vec::new();
        for (range, filter, lod, want) in [
            (0x00c0_0000, 0x1850_0000, 1.0f32, 2.0f32),
            (0x00c0_0000, 0x1850_0100, 0.0, 2.0), // bias +1
            (0x00c0_0000, 0x1850_3f00, 1.0, 6.0), // bias -1
            (0x00c0_0100, 0x1850_0000, 0.0, 2.0), // min 1
            (0, 0x1850_0000, 1.0, 6.0), // max 0
            (0x00c0_0000, 0x0050_0000, 1.0, 6.0), // no mip filter
        ] {
            let mut body = vec![s_mov_b32(7, 0x80), 0xf40c_0303, 3 << 25];
            for (reg, word) in [(20, 0x1b6), (21, range), (22, filter), (23, 0)] {
                body.extend([s_mov_b32(reg, 0xff), word]);
            }
            body.extend([0xf110_0108, 0x00a3_0401, 0xbf8c_0f70, 0x7e00_0304]);
            let shader = build_cs_full(&body, true, [1, 1, 1], false, true, None, |_| {});
            let input = [0.8125f32.to_bits(), 0, lod.to_bits(), 32];
            run_cases_with(&shader, &[input], Some(typed), |backend, _, got| {
                if got != want.to_bits() {
                    errors.push((backend.to_owned(), range, filter, lod, f32::from_bits(got), want));
                }
            });
        }
        assert!(errors.is_empty(), "{errors:?}");
    }

    #[test]
    fn gather_explicit_level_uses_sampler_and_view_bounds_per_tap() {
        // Reference cases adapted from larpcity/larp #171 (b824b0d2,
        // GPL-3.0-or-later). One row: v=0 puts the top taps at -1.
        let mut errors = Vec::new();
        // U/V modes, border, channel, tap, offset, U, V, LOD, slice, expected
        for (addr, border, ch, tap, offset, u, v, lod, layer, want) in [
            (0x36u32, 0u32, 0u32, 0u32, None, 1.25f32, 0.0f32, 0.0f32, None, 0.0f32),
            (0x36, 2, 0, 0, None, -0.5, 0.0, 0.0, None, 1.0),
            (0x36, 1, 0, 1, None, 1.25, 0.0, 0.0, None, 0.0),
            (0x36, 1, 3, 1, None, 1.25, 0.0, 0.0, None, 1.0),
            (0x36, 0, 0, 0, None, 1.0, 0.0, 0.0, None, 7.0),
            (0x36, 0, 0, 1, None, 1.0, 0.0, 0.0, None, 0.0),
            (0x36, 0, 0, 2, None, 0.5, 0.0, 0.0, None, 0.0),
            (0x36, 0, 0, 3, None, 0.5, 0.0, 0.0, None, 0.0),
            (0x32, 0, 0, 0, None, 1.5, 0.0, 0.0, None, 7.0),
            (0x16, 0, 0, 0, None, 0.5, -2.0, 0.0, None, 3.0),
            (0x12, 0, 0, 0, None, 1.5, 0.0, 20.0, None, 3.0),
            (0x12, 0, 0, 0, None, 1.5, 0.0, -2.0, None, 7.0),
            (0x36, 0, 0, 0, Some(2u32), 0.5, 0.0, 1.0, None, 3.0),
            (0x36, 0, 0, 0, Some(2), 0.75, 0.0, 1.0, None, 0.0),
            (0x36, 0, 0, 1, Some(0x3e), 0.5, 0.0, 0.0, None, 2.0),
            (0x12, 0, 0, 0, None, 0.5, 0.0, 0.0, Some(1.0f32), 17.0),
            (0x12, 0, 0, 0, None, 0.5, 0.0, 1.0, Some(1.0), 18.0),
            (0x12, 0, 0, 0, None, 0.5, 0.0, 20.0, Some(0.0), 2.0),
            (0x12, 0, 0, 0, None, 0.5, 0.0, 1.0, Some(0.5), 2.0),
        ] {
            let view = if layer.is_some() {
                TestView::Array { width: 8, levels: 2 }
            } else {
                TestView::Texture { width: 8, levels: 2 }
            };
            let typed = Typed { slot: 1, format: DXGI_FORMAT_R32_FLOAT, stride: 0, view };
            let mut body = vec![s_mov_b32(7, 0x80), 0xf40c_0303, 3 << 25];
            for (reg, word) in [(20, addr), (21, 12 << 20), (22, 1 << 26), (23, border << 30)] {
                body.extend([s_mov_b32(reg, 0xff), word]);
            }
            if offset.is_some() || layer.is_some() {
                body.extend([vop1(1, 4, 0xff), lod.to_bits()]);
            }
            let op = if offset.is_some() { 0x54 } else { 0x44 };
            let dim = if layer.is_some() { 5 } else { 1 };
            body.extend([
                0xf000_0000 | op << 18 | (1 << (8 + ch)) | dim << 3,
                1 | (4 << 8) | (3 << 16) | (5 << 21),
                0xbf8c_0f70,
                0x7e00_0304 + tap,
            ]);
            let shader = build_cs_full(&body, true, [1, 1, 1], false, true, None, |_| {});
            let input = match offset {
                Some(off) => [off, u.to_bits(), v.to_bits(), 32],
                None => [u.to_bits(), v.to_bits(), layer.unwrap_or(lod).to_bits(), 32],
            };
            run_cases_with(&shader, &[input], Some(typed), |backend, _, got| {
                if got != want.to_bits() {
                    let got = f32::from_bits(got);
                    errors.push(format!("{backend} {addr:x} {border} ch {ch} tap {tap} offset {offset:?} {u} {v} lod {lod} slice {layer:?}: {got} vs {want}"));
                }
            });
        }
        assert!(errors.is_empty(), "{}", errors.join("\n"));
    }

    /// In a program `by_hash::ROUNDED_POINT_SAMPLES` names (the test stands in for one with
    /// an override), a point sample through an immediate sampler whose truncation bit is clear
    /// reads the texel a 1/256 grid of a texel rounds to (ties to even, then truncated): at
    /// u = n * (1 / w), the corners the title's shadow min/max mips read (the host read n - 1
    /// there for most n on NVIDIA), and below each edge by 1/1024 and 1/560 of a texel (texel
    /// n) and by 1/480 and 1/256 (texel n - 1). Any truncating host, WARP too, reads n - 1 at
    /// the first two without the move, and a step outside 1/560 to 1/480 misses one pair. Each
    /// at the level the host reads: named (`image_sample_l`) or 0 (`image_sample_lz`), with the
    /// sampler's bias, within the sampler's levels, and within a view of fewer levels.
    #[test]
    fn point_samples_on_a_texel_edge_read_the_texel_after_it() {
        use super::super::by_hash::{Lowering, set_test_lowering};

        struct Restore(Option<Lowering>);
        impl Drop for Restore {
            fn drop(&mut self) {
                set_test_lowering(self.0);
            }
        }
        let listed = Lowering { rounded_points: true, ..Lowering::default() };
        let _restore = Restore(set_test_lowering(Some(listed)));
        // A 1D row in a 2D texture. Its mips have widths 80, 40 and 20.
        let typed = Typed {
            slot: 1,
            format: DXGI_FORMAT_R32_FLOAT,
            stride: 0,
            view: TestView::Texture { width: 80, levels: 3 },
        };
        let mut wrong = Vec::new();
        // (`_lz`, named LOD, bias in 1/256 units, minimum mip, maximum mip, expected mip).
        for (lz, lod, bias, min_mip, max_mip, mip) in [
            (false, 0.0f32, 0, 0, 2, 0),
            (false, 2.0, 0, 0, 2, 2),
            (false, 0.5, 0, 0, 2, 1),
            (false, 0.0, 512, 0, 2, 2),
            (false, 0.0, 0, 2, 2, 2),
            (false, 2.0, 0, 0, 1, 1),
            (false, 8.0, 0, 0, 12, 2),
            (true, 0.0, 0, 0, 2, 0),
            (true, 0.0, 512, 0, 2, 2),
            (true, 0.0, 0, 2, 2, 2),
        ] {
            // Load the image from the heap, then sample at (v1, v2), level v3 unless `_lz`,
            // through an immediate clamp sampler with point filters.
            let mut body = vec![s_mov_b32(7, 0x80)];
            body.extend([0x3D << 26 | 0x03 << 18 | 12 << 6 | 6 >> 1, 3 << 25]);
            let words = [(20, 0x92), (21, min_mip << 8 | max_mip << 20), (22, 1 << 26 | bias)];
            for (reg, word) in words {
                body.extend([s_mov_b32(reg, 0xFF), word]);
            }
            body.push(s_mov_b32(23, 0x80));
            let op: u32 = if lz { 0x27 } else { 0x24 };
            body.extend([0x3C << 26 | op << 18 | 0x108, 1 | 3 << 16 | 5 << 21]);
            let shader = build_cs_full(&body, true, [1, 1, 1], false, true, None, |_| {});

            let width = (80 >> mip) as u32;
            let w = width as f32;
            let case = |u: f32| [u.to_bits(), 0.5f32.to_bits(), lod.to_bits(), 32];
            let below = [1024.0, 560.0, 480.0, 256.0];
            let cases: Vec<_> = (0..width)
                .map(|n| case(n as f32 * (1.0 / w)))
                .chain((1..width).flat_map(|n| below.map(|d| case((n as f32 - 1.0 / d) / w))))
                .collect();
            let name = if lz { "_lz" } else { "_l" };
            run_cases_with(&shader, &cases, Some(typed), |backend, [u, ..], got| {
                let u = f32::from_bits(u);
                let scaled = f64::from(u) * f64::from(width);
                let texel = ((scaled * 256.0).round_ties_even() / 256.0).floor() as f32;
                if got != texel.to_bits() {
                    let got = f32::from_bits(got);
                    wrong.push(format!(
                        "{backend}: image_sample{name} lod={lod} bias={bias}/256 \
                         range={min_mip}..{max_mip} mip={mip} u={u}: read {got}, expected {texel}"
                    ));
                }
            });
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
    }

    #[test]
    fn image_gradient_width_is_independent_of_a16_on_gpu() {
        let tex = Typed {
            slot: 1, format: DXGI_FORMAT_R32_FLOAT, stride: 0,
            view: TestView::Texture { width: 16, levels: 5 },
        };
        let mut body = vec![s_mov_b32(7, 0x80)];
        body.extend([0x3D << 26 | 0x03 << 18 | 12 << 6 | 6 >> 1, 3 << 25]);
        for (reg, word) in [(20, 0x92), (21, 4 << 20), (22, 1 << 26)] {
            body.extend([s_mov_b32(reg, 0xff), word]);
        }
        // ddx=(s0,0), ddy=(s1,0) occupy four 32-bit words. Only
        // (0.59375, 0.5) in v4 is packed. Each mip stores its x index.
        body.push(s_mov_b32(23, 0x80));
        body.extend([vop1(1, 0, sgpr(0)), vop1(1, 1, 128)]);
        body.extend([vop1(1, 2, sgpr(1)), vop1(1, 3, 128)]);
        body.extend([vop1(1, 4, 255), 0x3800_38c0]);
        body.extend([0x3C << 26 | 0x22 << 18 | 0x108, 3 << 16 | 5 << 21 | 1 << 30]);
        let cases = [
            [0.0625f32.to_bits(), 0, 0, 32], [0, 0.125f32.to_bits(), 0, 32],
            [0.25f32.to_bits(), 0, 0, 32], [0, 0.5f32.to_bits(), 0, 32],
        ];
        for wave64 in [false, true] {
            let shader = build_cs_full(&body, true, [1, 1, 1], wave64, true, None, |_| {});
            let mut want = [9.0f32, 4.0, 2.0, 1.0].into_iter().cycle();
            run_cases_with(&shader, &cases, Some(tex), |backend, _, got| {
                assert_eq!(f32::from_bits(got), want.next().unwrap(), "{backend} wave64={wave64}");
            });
        }
    }

    // RDNA 2 MIMG 0x23. Keep the sampler and gradient operands independent of
    // the clamp. The 16-bit layout packs the face and clamp into one VGPR.
    fn cube_grad_shader(clamped: bool, a16: bool, wave64: bool, bias: i32, min: u32, max: u32) -> HostShader {
        let mut body = vec![s_mov_b32(7, 0x80)];
        body.extend([0x3D << 26 | 0x03 << 18 | 12 << 6 | 6 >> 1, 3 << 25]);
        let filter = 1 << 26 | ((bias * 256) as u32 & 0x3fff);
        for (reg, word) in [(20, 0x92), (21, min << 8 | max << 20), (22, filter)] {
            body.extend([s_mov_b32(reg, 0xff), word]);
        }
        body.push(s_mov_b32(23, 0x80));
        // s0 = derivative, s1 = face (packed with clamp for A16), s2 = clamp.
        body.push(vop1(1, 0, sgpr(0)));
        body.push(vop1(1, 1, 128));
        body.extend([vop1(1, 2, 128), vop1(1, 3, 128)]);
        if a16 {
            body.extend([vop1(1, 4, 255), 0x3e00_3e00, vop1(1, 5, sgpr(1))]);
        } else {
            for reg in [4, 5] {
                body.extend([vop1(1, reg, 255), 1.5f32.to_bits()]);
            }
            body.extend([vop1(1, 6, sgpr(1)), vop1(1, 7, sgpr(2))]);
        }
        let op = if clamped { 0x23 } else { 0x22 };
        body.extend([0x3C << 26 | op << 18 | 0x118, 3 << 16 | 5 << 21 | u32::from(a16) << 30]);
        build_cs_full(&body, true, [1, 1, 1], wave64, true, None, |_| {})
    }

    #[test]
    fn cube_grad_uses_native_min_lod_only_for_the_clamped_opcode() {
        for a16 in [false, true] {
            for wave64 in [false, true] {
                for clamped in [false, true] {
                    let (_, ops) = super::super::shader::recording(|| {
                        cube_grad_shader(clamped, a16, wave64, 0, 0, 4)
                    });
                    let samples: Vec<_> = ops.iter().filter(|s| s.starts_with("sample")).map(String::as_str).collect();
                    assert_eq!(samples, [if clamped { "sampleGrad.f32" } else { "sampleLevel.f32" }]);
                }
            }
        }
    }

    /// D3D11.3 sections 7.18.11 and 5.9.4.5.4. Integer mip levels with
    /// point filtering keep this comparison bit-exact on hardware and WARP.
    #[test]
    fn cube_grad_clamp_matches_sampler_order_on_gpu() {
        let tex = Typed {
            slot: 1,
            format: DXGI_FORMAT_R32_FLOAT,
            stride: 0,
            view: TestView::Cube { width: 16, levels: 5 },
        };
        let mut wrong = Vec::new();
        for (bias, min, max) in [(0, 0, 4), (1, 0, 4), (-1, 0, 4), (0, 2, 3)] {
            for a16 in [false, true] {
                for wave64 in [false, true] {
                    let shader = cube_grad_shader(true, a16, wave64, bias, min, max);
                    let mut cases = Vec::new();
                    let mut expected = Vec::new();
                    for face in 0..6 {
                        // Width 16: d=0.25 gives LOD 2. Clamp before bias
                        // would give the wrong level for both signs of bias.
                        for (gradient, clamp) in [
                            (0.25f32, 1.0f32),
                            (0.25, 2.0),
                            (0.25, 3.0),
                            (0.25, f32::NAN),
                            (0.0, 2.0),
                            (0.0625, 0.0),
                            (1.0, 0.0),
                            (0.25, 4.0),
                            (0.25, -1.0),
                            (0.25, f32::NEG_INFINITY),
                        ] {
                            let lod = (gradient * 16.0).log2() + bias as f32;
                            let level = lod.min(max as f32).max(min as f32).max(clamp);
                            expected.push((face, gradient, clamp, (1.0 + 16.0 * face as f32 + level).to_bits()));
                            let half = |n: f32| ref_f16_bits(n.to_bits(), false);
                            cases.push(if a16 {
                                [gradient.to_bits(), half(face as f32) | half(clamp) << 16, 0, 32]
                            } else {
                                [gradient.to_bits(), (face as f32).to_bits(), clamp.to_bits(), 32]
                            });
                        }
                    }
                    let mut next = expected.into_iter().cycle();
                    run_cases_with(&shader, &cases, Some(tex), |backend, _, got| {
                        let (face, grad, cl, want) = next.next().unwrap();
                        if got != want {
                            wrong.push(format!(
                                "{backend} a16={a16} wave64={wave64} bias={bias} min={min} max={max} \
                                 face={face} grad={grad} clamp={cl} got={} want={}",
                                f32::from_bits(got), f32::from_bits(want)
                            ));
                        }
                    });
                }
            }
        }
        assert!(wrong.is_empty(), "{} failures\n{}", wrong.len(), wrong.join("\n"));
    }

    /// A console compute program of one group of 8 threads (lanes 0..7 of one wave) that
    /// samples a one-row texture with implicit derivatives (`image_sample`, a point sampler
    /// over levels 0..6) in code only lanes 0..3 run (`s_and_saveexec` of `v_cmp_gt_u32 4, v0`,
    /// `s_cbranch_execz`), at u = `s0` + n * `s1` and v = 0.5, n the lane's low bit (plus 1
    /// with `looped`): the quad's coordinates differ across and not down, so that their
    /// level is the same however a host weighs the two. Only the lane `s2` names stores what
    /// it read (the others are out of EXEC at the store).
    ///
    /// Plain: u is made in the code of lanes 0..3 and the sample is in a branch that only the
    /// lane `s2` names takes, so its neighbours in the quad are at the block that made u and
    /// not at the sample.
    ///
    /// `looped`: u is made in a loop that a lane leaves after n rounds (`s1` added in each),
    /// and the four lanes sample together behind it, so the lanes are at the sample together
    /// and in the loop's block only while they go round.
    fn quad_sample_among_some_lanes(looped: bool) -> HostShader {
        let vop2 = host_float_tests::vop2;
        let s_and_exec_vcc = 0x8000_0000 | 0x0E << 23 | EXEC_LO << 16 | VCC_LO << 8 | EXEC_LO;
        // s7 = 0 (the heap's high dword); the image's descriptor from the heap at byte s3.
        let mut body = vec![s_mov_b32(7, 0x80)];
        body.extend([0x3D << 26 | 0x03 << 18 | 12 << 6 | 6 >> 1, 3 << 25]);
        for (reg, word) in [(20, 0x92), (21, 6 << 20), (22, 1 << 26)] {
            body.extend([s_mov_b32(reg, 0xFF), word]);
        }
        body.push(s_mov_b32(23, 0x80));
        if looped {
            body.extend([
                vop1(0x001, 5, vgpr(1)),                 // v_mov_b32 v5, v1 (u before the loop: s0)
                vop1(0x001, 6, 255),                     // v_mov_b32 v6, 0.5
                0.5f32.to_bits(),
                vop2(0x1B, 7, 0, 128 + 1),               // v_and_b32 v7, 1, v0
                vop2(0x25, 7, 7, 128 + 1),               // v_add_nc_u32 v7, 1, v7 (the lane's rounds)
                0x7C00_0000 | 0xC4 << 17 | (128 + 4),    // v_cmp_gt_u32 vcc_lo, 4, v0
                s_and_saveexec_vcc(24),
                s_cbranch_execz(12),                     // (the other lanes: to the store)
                s_mov_b32(26, EXEC_LO as u8),            // s_mov_b32 s26, exec_lo
                // the loop: a lane leaves EXEC when its rounds are done
                vop2(0x03, 5, 5, vgpr(2)),               // v_add_f32 v5, v2, v5
                vop2(0x25, 7, 7, 193),                   // v_add_nc_u32 v7, -1, v7
                0x7C00_0000 | 0xC5 << 17 | 7 << 9 | 128, // v_cmp_ne_u32 vcc_lo, 0, v7
                s_and_exec_vcc,                          // s_and_b32 exec_lo, exec_lo, vcc_lo
                0xBF80_0000 | 9 << 16 | 0xFFFB,          // s_cbranch_execnz -5 (the loop's first)
                s_mov_b32(EXEC_LO as u8, 26),            // s_mov_b32 exec_lo, s26
                // image_sample v3, v[5:6], s[12:19], s[20:23] (2D, one channel)
                0x3C << 26 | 0x20 << 18 | 0x108,
                5 | 3 << 8 | 3 << 16 | 5 << 21,
                0x7C00_0000 | 0xC2 << 17 | 2,            // v_cmp_eq_u32 vcc_lo, s2, v0
                s_and_exec_vcc,                          // s_and_b32 exec_lo, exec_lo, vcc_lo
                vop1(0x001, 0, vgpr(3)),                 // v_mov_b32 v0, v3
            ]);
        } else {
            body.extend([
                vop2(0x1B, 5, 0, 128 + 1),               // v_and_b32 v5, 1, v0
                vop1(0x06, 5, vgpr(5)),                  // v_cvt_f32_u32 v5, v5
                0x7C00_0000 | 0xC4 << 17 | (128 + 4),    // v_cmp_gt_u32 vcc_lo, 4, v0
                s_and_saveexec_vcc(24),
                s_cbranch_execz(9),                      // (the other lanes: to the store)
                vop2(0x08, 5, 5, vgpr(2)),               // v_mul_f32 v5, v2, v5
                vop2(0x03, 5, 5, vgpr(1)),               // v_add_f32 v5, v1, v5
                vop1(0x001, 6, 255),                     // v_mov_b32 v6, 0.5
                0.5f32.to_bits(),
                0x7C00_0000 | 0xC2 << 17 | 2,            // v_cmp_eq_u32 vcc_lo, s2, v0
                s_and_saveexec_vcc(25),
                s_cbranch_execz(2),                      // (the other lanes: to the store)
                // image_sample v0, v[5:6], s[12:19], s[20:23] (2D, one channel)
                0x3C << 26 | 0x20 << 18 | 0x108,
                5 | 3 << 16 | 5 << 21,
            ]);
        }
        build_cs_full(&body, true, [8, 1, 1], false, true, None, |_| {})
    }

    /// [`quad_sample_among_some_lanes`] on each backend that takes its pipeline (WARP refuses
    /// one that keeps the console's wave of 32 lanes), once for each of lanes 0..3 as the
    /// lane that stores: what does not read level 2 of the 64 texels, the level of the
    /// quad's coordinates (four texels apart across, none down). The texel read tells the
    /// level: texel x holds x at every level.
    fn quad_sample_levels(looped: bool) -> (Vec<&'static str>, Vec<String>) {
        let shader = quad_sample_among_some_lanes(looped);
        let typed = Typed {
            slot: 1,
            format: DXGI_FORMAT_R32_FLOAT,
            stride: 0,
            view: TestView::Texture { width: 64, levels: 7 },
        };
        // u of a lane: 33/128, and 1/16 more in the odd ones; clear of the texel edges of
        // levels 0..4.
        let (first, step) = (33.0f32 / 128.0, 1.0f32 / 16.0);
        let base = if looped { first - step } else { first };
        let cases: Vec<[u32; 4]> = (0..4).map(|lane| [base.to_bits(), step.to_bits(), lane, 32]).collect();
        let (mut ran, mut wrong) = (Vec::new(), Vec::new());
        let _one = super::super::host::GPU_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        for (label, warp) in [("hardware", false), ("warp", true)] {
            let host = match device(warp) {
                Ok(host) => host,
                Err(e) => {
                    eprintln!("no SM 6.6 {label} device ({e}); skipped");
                    continue;
                }
            };
            if let Err(e) = host.compute_pipeline(&shader) {
                eprintln!("{label}: no pipeline ({e}); skipped");
                continue;
            }
            let got = run(&host, &shader, &cases, Some(typed)).unwrap_or_else(|e| panic!("{label}: {e}"));
            for (lane, got) in got.into_iter().enumerate() {
                let u = first + (lane & 1) as f32 * step;
                let want = (u * 16.0).floor();
                if got != want.to_bits() {
                    let got = f32::from_bits(got);
                    let level = (0..7).find(|&l| (u * (64 >> l) as f32).floor() == got);
                    wrong.push(format!(
                        "{label}: lane {lane} at u = {u} read texel {got} (of level {level:?}), expected {want} of level 2"
                    ));
                }
            }
            ran.push(label);
        }
        (ran, wrong)
    }

    /// A compute program's sample with implicit derivatives in a branch that one lane of a
    /// quad takes alone, of a coordinate made where only some lanes of the wave are: the
    /// quad's lanes are read in the block that made the coordinate, where the neighbours are
    /// (`quad_lanes`), and the sample reads the level of their differences. Read at the
    /// sample, the neighbours are as the host gives a lane that is elsewhere: on an NVIDIA
    /// RTX 3060 Ti zero, which made the gradients the coordinate's own size, or nothing where
    /// the three lanes read were all elsewhere (levels 5, 4, 4 and 0 for lanes 0..3 here
    /// instead of 2).
    #[test]
    fn a_compute_sample_in_a_lane_branch_reads_its_quad_where_the_coordinate_was_made() {
        lower::QUAD_READS.set([0; 3]);
        let (ran, mut wrong) = quad_sample_levels(false);
        // (u and v, in each lowering of the program)
        let [whole, made, here] = lower::QUAD_READS.get();
        if !(made > 0 && whole == 0 && here == 0) {
            wrong.push(format!("the quad's lanes were read {whole} times whole, {made} where made, {here} here"));
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only where its lanes are read was checked");
        }
    }

    /// The same sample behind a loop that made its coordinate and that each lane left on its
    /// own, where only some lanes of the wave are: the quad's lanes are read at the sample,
    /// where the four are together again, not in the loop's block (there a lane in its last
    /// round has only the lanes that still go round). The other coordinate, made before the
    /// loop where every lane is, is read there.
    #[test]
    fn a_compute_sample_behind_a_lane_loop_reads_its_quad_at_the_sample() {
        lower::QUAD_READS.set([0; 3]);
        let (ran, mut wrong) = quad_sample_levels(true);
        // (u here, v where made, in each lowering of the program)
        let [whole, made, here] = lower::QUAD_READS.get();
        if !(here > 0 && made == here && whole == 0) {
            wrong.push(format!("the quad's lanes were read {whole} times whole, {made} where made, {here} here"));
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only where its lanes are read was checked");
        }
    }

    /// What the register of the coordinate u holds in the lanes of the quad that do not run
    /// the code that makes u ([`quad_sample_beside_some_lanes`]).
    #[derive(Clone, Copy, PartialEq)]
    enum Before {
        /// `s0`, written in every lane before.
        Block,
        /// `s0`, written in every lane before, and `s1` more in the odd lanes, added in a
        /// branch of their own that joins again before.
        Join,
        /// [`Self::Join`] with that branch and all after it in a branch that only lanes 0..3
        /// take: the join is no block every lane runs, and the odd lanes' write lies between
        /// the last such block that wrote the register and the sample.
        Branch,
        /// [`Self::Join`] with `s0` written in every lane in a piece laid out of line: the
        /// wave runs it before the odd lanes' branch, to which it jumps back, but it lies
        /// behind the join, between the last block every lane runs that has the register's
        /// value and the sample.
        Aside,
        /// [`Self::Branch`] with the odd lanes' branch twice: they hold `s1` twice more, from
        /// the second join.
        Twice,
        /// `s0`, written in every lane before, and a piece laid out of line behind the sample
        /// that the wave runs first and jumps back from.
        Behind,
        /// `s0`, written in every lane before, and `s1` more on the other way of a branch the
        /// wave takes together, which ends without coming by the sample.
        Apart,
        /// `s0`, written in every lane before, and `s1` more in the odd lanes in a branch of
        /// their own, from which the wave may go on without joining the even lanes.
        Astray,
        /// `s0`, written in lanes 0..3 only, in a branch that only they take: no block every
        /// lane runs wrote the register, nor did the hardware set it up on entry.
        Part,
        /// Nothing the program wrote, and nothing the hardware set up on entry.
        Nothing,
        /// All lanes of the first quad meet behind a loop before the even lanes sample.
        Rejoined,
        /// The thread's number in its group, which the hardware set up on entry: u is made in
        /// that register.
        Entry,
    }

    /// A console compute program of one group of 8 threads (lanes 0..7 of one wave) that
    /// samples the one-row texture of [`quad_sample_among_some_lanes`] with implicit
    /// derivatives in a branch that only the lane `s2` names takes, at v = 0.5 (made in every
    /// lane) and a u made in code only lanes 0 and 2 run (`v_cmp_eq_u32 0, v0 & 5`): `s0` +
    /// `s1`. Lanes 1 and 3 of the quad are not there: on the console their register holds what
    /// it held `before`, and the sampler takes that for the derivative across (lane 1's u less
    /// lane 0's; down, lane 2's u is lane 0's).
    fn quad_sample_beside_some_lanes(before: Before) -> HostShader {
        let vop2 = host_float_tests::vop2;
        // s7 = 0 (the heap's high dword); the image's descriptor from the heap at byte s3.
        let mut body = vec![s_mov_b32(7, 0x80)];
        body.extend([0x3D << 26 | 0x03 << 18 | 12 << 6 | 6 >> 1, 3 << 25]);
        for (reg, word) in [(20, 0x92), (21, 6 << 20), (22, 1 << 26)] {
            body.extend([s_mov_b32(reg, 0xFF), word]);
        }
        body.push(s_mov_b32(23, 0x80));
        if before == Before::Nothing {
            body.extend([
                vop1(0x001, 7, 255),                     // v_mov_b32 v7, 0.5
                0.5f32.to_bits(),
                vop2(0x1B, 5, 0, 128 + 5),               // v_and_b32 v5, 5, v0
                0x7C00_0000 | 0xC2 << 17 | 5 << 9 | 128, // v_cmp_eq_u32 vcc_lo, 0, v5
                s_and_saveexec_vcc(24),
                s_cbranch_execz(6),                      // (the other lanes: to the store)
                vop2(0x03, 6, 1, vgpr(2)),               // v_add_f32 v6, v2, v1 (u, in a register not written before)
                0x7C00_0000 | 0xC2 << 17 | 2,            // v_cmp_eq_u32 vcc_lo, s2, v0
                s_and_saveexec_vcc(25),
                s_cbranch_execz(2),                      // (the other lanes: to the store)
                // image_sample v0, v[6:7], s[12:19], s[20:23] (2D, one channel)
                0x3C << 26 | 0x20 << 18 | 0x108,
                6 | 3 << 16 | 5 << 21,
            ]);
            return build_cs_full(&body, true, [8, 1, 1], false, true, None, |_| {});
        }
        if before == Before::Entry {
            body.extend([
                vop1(0x001, 5, vgpr(1)),                 // v_mov_b32 v5, v1 (s0)
                vop1(0x001, 1, 255),                     // v_mov_b32 v1, 0.5 (v, in every lane)
                0.5f32.to_bits(),
                vop2(0x1B, 7, 0, 128 + 5),               // v_and_b32 v7, 5, v0
                0x7C00_0000 | 0xC2 << 17 | 7 << 9 | 128, // v_cmp_eq_u32 vcc_lo, 0, v7
                s_and_saveexec_vcc(24),
                s_cbranch_execz(6),                      // (the other lanes: to the store)
                0x7C00_0000 | 0xC2 << 17 | 2,            // v_cmp_eq_u32 vcc_lo, s2, v0 (the lane that samples)
                vop2(0x03, 0, 5, vgpr(2)),               // v_add_f32 v0, v2, v5 (u, in the thread number's register)
                s_and_saveexec_vcc(25),
                s_cbranch_execz(2),                      // (the other lanes: to the store)
                // image_sample v0, v[0:1], s[12:19], s[20:23] (2D, one channel)
                0x3C << 26 | 0x20 << 18 | 0x108,
                3 << 16 | 5 << 21,
            ]);
            return build_cs_full(&body, true, [8, 1, 1], false, true, None, |_| {});
        }
        if before != Before::Part {
            body.push(vop1(0x001, 5, vgpr(1)));          // v_mov_b32 v5, v1 (every lane: s0)
        }
        body.extend([
            vop1(0x001, 6, 255),                         // v_mov_b32 v6, 0.5
            0.5f32.to_bits(),
        ]);
        let rest = match before {
            Before::Branch => 16,
            Before::Twice => 22,
            Before::Part => 11,
            Before::Rejoined => 20,
            _ => 0,
        };
        if rest > 0 {
            body.extend([
                vop2(0x1B, 7, 0, 128 + 4),               // v_and_b32 v7, 4, v0
                0x7C00_0000 | 0xC2 << 17 | 7 << 9 | 128, // v_cmp_eq_u32 vcc_lo, 0, v7
                s_and_saveexec_vcc(27),
                s_cbranch_execz(rest),                   // (lanes 4..7: to the store)
            ]);
        }
        if before == Before::Rejoined {
            let s_and_exec_vcc = 0x8000_0000 | 0x0E << 23 | EXEC_LO << 16 | VCC_LO << 8 | EXEC_LO;
            body.extend([
                s_mov_b32(26, EXEC_LO as u8),
                vop2(0x1B, 7, 0, 128 + 1),               // v7 = lane & 1
                vop2(0x25, 7, 7, 128 + 1),               // one round for even lanes, two for odd
                vop2(0x03, 5, 5, vgpr(2)),               // v5 += s1
                vop2(0x25, 7, 7, 193),                   // v7 -= 1
                0x7C00_0000 | 0xC5 << 17 | 7 << 9 | 128, // v_cmp_ne_u32 vcc_lo, 0, v7
                s_and_exec_vcc,
                0xBF80_0000 | 9 << 16 | 0xFFFB,          // s_cbranch_execnz -5
                s_mov_b32(EXEC_LO as u8, 26),
                vop2(0x03, 5, 5, vgpr(2)),               // all four write after the loop
            ]);
        }
        if before == Before::Part {
            body.push(vop1(0x001, 5, vgpr(1)));          // v_mov_b32 v5, v1 (lanes 0..3: s0)
        }
        if before == Before::Behind {
            body.extend([
                0xBF06_0000 | 160 << 8 | 3,              // s_cmp_eq_u32 s3, 32 (so it is in every case)
                0xBF80_0000 | 5 << 16 | 11,              // s_cbranch_scc1 (the wave: to the piece)
            ]);
        }
        if before == Before::Apart {
            body.extend([
                0xBF06_0000 | 160 << 8 | 3,              // s_cmp_eq_u32 s3, 32 (so it is in every case)
                0xBF80_0000 | 5 << 16 | 2,               // s_cbranch_scc1 (the wave: over the other way)
                vop2(0x03, 5, 5, vgpr(2)),               // v_add_f32 v5, v2, v5 (every lane: s0 + s1)
                0xBF80_0000 | 2 << 16 | 10,              // s_branch (to the store)
            ]);
        }
        if before == Before::Astray {
            body.extend([
                vop2(0x1B, 7, 0, 128 + 1),               // v_and_b32 v7, 1, v0
                0x7C00_0000 | 0xC5 << 17 | 7 << 9 | 128, // v_cmp_ne_u32 vcc_lo, 0, v7
                s_and_saveexec_vcc(26),
                s_cbranch_execz(3),                      // (the even lanes: on)
                vop2(0x03, 5, 5, vgpr(2)),               // v_add_f32 v5, v2, v5 (the odd lanes: s0 + s1)
                0xBF06_0000 | 160 << 8 | 3,              // s_cmp_eq_u32 s3, 32 (so it is in every case)
                0xBF80_0000 | 4 << 16 | 11,              // s_cbranch_scc0 (never: to the store)
                s_mov_b32(EXEC_LO as u8, 26),            // s_mov_b32 exec_lo, s26
            ]);
        }
        if before == Before::Aside {
            body.extend([
                vop1(0x001, 5, vgpr(6)),                 // v_mov_b32 v5, v6 (every lane: 0.5, not s0)
                0xBF06_0000 | 160 << 8 | 3,              // s_cmp_eq_u32 s3, 32 (so it is in every case)
                0xBF80_0000 | 5 << 16 | 7,               // s_cbranch_scc1 (the wave: to the piece)
            ]);
        }
        let joins = match before {
            Before::Join | Before::Branch | Before::Aside => 1,
            Before::Twice => 2,
            _ => 0,
        };
        for _ in 0..joins {
            body.extend([
                vop2(0x1B, 7, 0, 128 + 1),               // v_and_b32 v7, 1, v0
                0x7C00_0000 | 0xC5 << 17 | 7 << 9 | 128, // v_cmp_ne_u32 vcc_lo, 0, v7
                s_and_saveexec_vcc(26),
                s_cbranch_execz(1),                      // (the even lanes: on)
                vop2(0x03, 5, 5, vgpr(2)),               // v_add_f32 v5, v2, v5 (the odd lanes: s0 + s1)
                s_mov_b32(EXEC_LO as u8, 26),            // s_mov_b32 exec_lo, s26
            ]);
        }
        if before == Before::Aside {
            body.extend([
                0xBF80_0000 | 2 << 16 | 2,               // s_branch (over the piece)
                vop1(0x001, 5, vgpr(1)),                 // v_mov_b32 v5, v1 (the piece: every lane, s0)
                0xBF80_0000 | 2 << 16 | 0xFFF7,          // s_branch -9 (back to the odd lanes' branch)
            ]);
        }
        body.extend([
            vop2(0x1B, 7, 0, 128 + 5),                   // v_and_b32 v7, 5, v0
            0x7C00_0000 | 0xC2 << 17 | 7 << 9 | 128,     // v_cmp_eq_u32 vcc_lo, 0, v7
            s_and_saveexec_vcc(24),
            s_cbranch_execz(6),                          // (the other lanes: to the store)
            vop2(0x03, 5, if before == Before::Rejoined { 1 } else { 5 }, vgpr(2)), // lanes 0 and 2: s0 + s1
            0x7C00_0000 | 0xC2 << 17 | 2,                // v_cmp_eq_u32 vcc_lo, s2, v0
            s_and_saveexec_vcc(25),
            s_cbranch_execz(2),                          // (the other lanes: to the store)
            // image_sample v0, v[5:6], s[12:19], s[20:23] (2D, one channel)
            0x3C << 26 | 0x20 << 18 | 0x108,
            5 | 3 << 16 | 5 << 21,
        ]);
        if before == Before::Behind {
            body.extend([
                0xBF80_0000 | 2 << 16 | 2,               // s_branch (over the piece)
                vop1(0x001, 7, vgpr(1)),                 // v_mov_b32 v7, v1 (the piece: another register)
                0xBF80_0000 | 2 << 16 | 0xFFF3,          // s_branch -13 (back to behind the wave's branch)
            ]);
        }
        build_cs_full(&body, true, [8, 1, 1], false, true, None, |_| {})
    }

    /// [`quad_sample_beside_some_lanes`] on each backend that takes its pipeline (WARP refuses
    /// one that keeps the console's wave of 32 lanes), once with lane 0 and once with lane 2 as
    /// the lane that samples and stores: what does not read `level` of the 64 texels. The texel
    /// read tells the level: texel x holds x at every level.
    fn quad_sample_beside_levels(before: Before, level: u32) -> (Vec<&'static str>, Vec<String>) {
        let shader = quad_sample_beside_some_lanes(before);
        let typed = Typed {
            slot: 1,
            format: DXGI_FORMAT_R32_FLOAT,
            stride: 0,
            view: TestView::Texture { width: 64, levels: 7 },
        };
        // u of lanes 0 and 2: 33/128 (s0 + s1), clear of the texel edges of levels 0..4; s1 is
        // four texels of level 0.
        let (u, step) = (33.0f32 / 128.0, 1.0f32 / 16.0);
        let lanes = [0u32, 2];
        let cases: Vec<[u32; 4]> = lanes.iter().map(|&lane| [(u - step).to_bits(), step.to_bits(), lane, 32]).collect();
        let (mut ran, mut wrong) = (Vec::new(), Vec::new());
        let _one = super::super::host::GPU_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        for (label, warp) in [("hardware", false), ("warp", true)] {
            let host = match device(warp) {
                Ok(host) => host,
                Err(e) => {
                    eprintln!("no SM 6.6 {label} device ({e}); skipped");
                    continue;
                }
            };
            if let Err(e) = host.compute_pipeline(&shader) {
                eprintln!("{label}: no pipeline ({e}); skipped");
                continue;
            }
            let got = run(&host, &shader, &cases, Some(typed)).unwrap_or_else(|e| panic!("{label}: {e}"));
            for (lane, got) in lanes.into_iter().zip(got) {
                let want = (u * (64 >> level) as f32).floor();
                if got != want.to_bits() {
                    let got = f32::from_bits(got);
                    let found = (0..7).find(|&l| (u * (64 >> l) as f32).floor() == got);
                    wrong.push(format!(
                        "{label}: lane {lane} at u = {u} read texel {got} (of level {found:?}), expected {want} of level {level}"
                    ));
                }
            }
            ran.push(label);
        }
        (ran, wrong)
    }

    // Legend[FAC] (FiXaFAiL) - an older loop must not hide the register at its exit.
    // The sample uses s0 + s1. Its odd neighbour has s0 + 3*s1 after two rounds
    // and the exit write. The difference is eight texels and therefore mip 3.
    #[test]
    fn a_compute_sample_after_rejoined_lane_loop_reads_the_exit_value() {
        lower::QUAD_STALE.set(0);
        let (ran, wrong) = quad_sample_beside_levels(Before::Rejoined, 3);
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        assert_ne!(lower::QUAD_STALE.get(), 0, "missing the post-loop value");
        if ran.is_empty() {
            eprintln!("no backend ran the program: only the register lookup was checked");
        }
    }

    /// A compute program's sample with implicit derivatives whose quad has lanes that did not
    /// run the code that made its coordinate: those lanes give what their register holds on
    /// the console, the value every lane wrote to it before (`quad_stale`), not what the host
    /// gives for a lane that is elsewhere. Lane 1 holds a u four texels from lane 0's: level 2.
    /// (With the host's zero for lane 1, as an NVIDIA RTX 3060 Ti gives it, the derivative is
    /// the coordinate itself: level 4.)
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_what_their_register_holds() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Block, 2);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same where the odd lanes added to that register in a branch of their own that joins
    /// again before the coordinate is made: the lanes that are elsewhere give what that join
    /// left in their register. Lane 1 then holds lane 0's u: no derivative, level 0.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_what_a_join_left_in_their_register() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Join, 0);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same where that join is in a branch that only lanes 0..3 take. The odd lanes'
    /// write is then in a block beside the way to the coordinate, after the last block every
    /// lane runs: every lane that ran it comes by the join, whose value has that write in it,
    /// so the lanes that are elsewhere still give what the join left in their register. Lane 1
    /// holds lane 0's u: no derivative, level 0.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_a_join_that_only_some_lanes_run() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Branch, 0);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same where the write of every lane before that join is in a piece laid out of line:
    /// the wave runs it first and jumps back from it, but it lies behind the join in the
    /// program. No lane can come to it after the join, so its write and its jump back do not
    /// count, and the lanes that are elsewhere give what the join left in their register,
    /// which has that write in it. Lane 1 holds lane 0's u: no derivative, level 0.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_a_join_before_a_piece_out_of_line() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Aside, 0);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with two such joins, one after the other, in the branch that only lanes 0..3
    /// take: the same lanes run both, so only the second is read, and the block before the
    /// branch, where every lane is. Lane 1 holds a u four texels from lane 0's: level 2.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_the_last_of_two_joins() {
        lower::QUAD_STALE.set(0);
        lower::QUAD_LEVELS.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Twice, 2);
        let (calls, levels) = (lower::QUAD_STALE.get(), lower::QUAD_LEVELS.get());
        if calls == 0 || levels != 2 * calls {
            wrong.push(format!("the register of the lanes that are elsewhere was read in {levels} blocks for {calls} values"));
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with a piece laid out of line behind the sample, which the wave runs before the
    /// coordinate is made and jumps back from: no way leads from the sample back to it, so the
    /// wave runs the sample once, after the piece, which does not write the register. Lane 1
    /// holds a u four texels from lane 0's: level 2.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_their_register_past_a_piece_behind_it() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Behind, 2);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with another write of the register after the last block every lane runs, on a
    /// way that does not lead to the sample: a wave that samples did not run it. Lane 1 holds
    /// a u four texels from lane 0's: level 2.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_their_register_past_a_write_on_another_way() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Apart, 2);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with a write that the wave may run before the sample in lanes that then need
    /// not come by a block whose value has it: what those lanes hold is not known, and the
    /// lanes are read as before, where the coordinate was made.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_that_may_have_written_since_reads_as_before() {
        lower::QUAD_STALE.set(0);
        lower::QUAD_READS.set([0; 3]);
        let _ = quad_sample_beside_some_lanes(Before::Astray);
        let [whole, made, here] = lower::QUAD_READS.get();
        assert_eq!(lower::QUAD_STALE.get(), 0, "a register without a known value was read");
        assert!(made > 0 && here == 0, "read {whole} times whole, {made} where made, {here} here");
    }

    /// The same with the register written by lanes 0..3 only before the coordinate is made:
    /// what the other lanes hold is not known (what the wave before left in it), but the quad's
    /// lanes that are elsewhere wrote it, and give what they wrote. Lane 1 holds a u four
    /// texels from lane 0's: level 2.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_a_register_that_only_some_lanes_wrote() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Part, 2);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with the coordinate made in the register of the thread's number, which the
    /// hardware sets up on entry and nothing wrote before: the lanes that are elsewhere give
    /// that number, as their register holds it on the console. Lane 1 holds 1, as a float next
    /// to nothing: the derivative is the coordinate itself, level 4. (So is it with the zero
    /// an NVIDIA RTX 3060 Ti gives for a lane that is elsewhere: on such a host this tells that
    /// the register is read and that the program runs, not what was read.)
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_reads_what_the_hardware_set_up_on_entry() {
        lower::QUAD_STALE.set(0);
        let (ran, mut wrong) = quad_sample_beside_levels(Before::Entry, 4);
        if lower::QUAD_STALE.get() == 0 {
            wrong.push("the register of the lanes that are elsewhere was not read".to_string());
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
        if ran.is_empty() {
            eprintln!("no backend ran the program: only that their register is read was checked");
        }
    }

    /// The same with the coordinate in a register that nothing wrote before and that the
    /// hardware did not set up on entry: what the console's register holds is not known (what
    /// the wave before left in it), and the lanes are read as before, where the coordinate was
    /// made.
    #[test]
    fn a_compute_sample_beside_absent_quad_lanes_of_an_unwritten_register_reads_as_before() {
        lower::QUAD_STALE.set(0);
        lower::QUAD_READS.set([0; 3]);
        let _ = quad_sample_beside_some_lanes(Before::Nothing);
        let [whole, made, here] = lower::QUAD_READS.get();
        assert_eq!(lower::QUAD_STALE.get(), 0, "a register without a known value was read");
        assert!(made > 0 && whole == 0 && here == 0, "read {whole} times whole, {made} where made, {here} here");
    }

    mod host_float_tests {
        use super::*;

        struct ResetFloatBits(Option<u32>);
        impl Drop for ResetFloatBits {
            fn drop(&mut self) {
                crate::emit::lower::set_test_host_float_bits(self.0);
            }
        }

        pub(super) fn with_float_bits<R>(bits: u32, f: impl FnOnce() -> R) -> R {
            let prev = crate::emit::lower::set_test_host_float_bits(Some(bits));
            let _guard = ResetFloatBits(prev);
            f()
        }

        pub(super) const fn vop2(op: u32, vdst: u8, vsrc1: u8, src0: u16) -> u32 {
            (op << 25) | ((vdst as u32) << 17) | ((vsrc1 as u32) << 9) | (src0 as u32 & 0x1FF)
        }

        const fn v_mov_lit(vdst: u8, lit: u32) -> [u32; 2] {
            [vop1(0x01, vdst, 0xFF), lit]
        }

        const fn vop3_med3(vdst: u8, src0: u16, src1: u16, src2: u16) -> [u32; 2] {
            [
                (0x35 << 26) | (0x157 << 16) | (vdst as u32),
                ((src2 as u32) << 18) | ((src1 as u32) << 9) | (src0 as u32),
            ]
        }

        pub(super) fn eval_shader(bits: u32, body: &[u32], cases: &[[u32; 4]]) -> Vec<(&'static str, Vec<u32>)> {
            let shader = with_float_bits(bits, || build_valu_cs(body));
            let mut by_backend: Vec<(&'static str, Vec<u32>)> = Vec::new();
            run_cases(&shader, cases, |label, _, got| {
                let static_label: &'static str = match label {
                    "hardware" => "hardware",
                    "warp" => "warp",
                    other => panic!("unexpected backend {other}"),
                };
                if let Some((_, vec)) = by_backend.iter_mut().find(|(l, _)| *l == static_label) {
                    vec.push(got);
                } else {
                    let mut vec = Vec::with_capacity(cases.len());
                    vec.push(got);
                    by_backend.push((static_label, vec));
                }
            });
            by_backend
        }

        const EDGE_F32: [u32; 13] = [
            0x0000_0000, // +0.0
            0x8000_0000, // -0.0
            0x3F80_0000, // 1.0
            0xBF80_0000, // -1.0
            0x3F00_0000, // 0.5
            0x4000_0000, // 2.0
            f32::MIN_POSITIVE.to_bits(),
            0x0000_0001, // +subnormal
            0x8000_0001, // -subnormal
            f32::INFINITY.to_bits(),
            f32::NEG_INFINITY.to_bits(),
            0x7FC0_0000, // +qNaN
            0xFFC0_0001, // -qNaN
        ];

        fn bits_match_nan_aware(got: u32, want: u32) -> bool {
            if f32::from_bits(got).is_nan() && f32::from_bits(want).is_nan() {
                true
            } else {
                got == want
            }
        }

        // Legend[FAC] (FiXaFAiL): all operand orders, not just med3(x, lo, hi).
        #[test]
        fn med3_keeps_the_general_path_for_sign_sensitive_bounds() {
            let [x, y, z] = [vgpr(1), vgpr(2), vgpr(3)];
            for (lo, hi) in [
                (0x8000_0000, 0),
                (0x8000_0000, 0x3f80_0000),
                (0x8000_0001, 1),
                (0x807f_ffff, 0x3f80_0000),
                (0, 0x007f_ffff),
            ] {
                for [i, j, k] in [[x, y, z], [x, z, y], [y, x, z], [y, z, x], [z, x, y], [z, y, x]] {
                    let mut code = v_mov_lit(2, lo).to_vec();
                    code.extend(v_mov_lit(3, hi));
                    code.extend(vop3_med3(0, i, j, k));
                    let baseline = with_float_bits(3, || build_valu_cs(&code).dxil);
                    let guarded = with_float_bits(7, || build_valu_cs(&code).dxil);
                    assert!(baseline == guarded, "bounds {lo:08x}, {hi:08x}, {i}, {j}, {k}");
                }
            }
        }

        #[test]
        fn bitmask_isolates_each_fast_path_in_emitted_dxil() {
            // 1. FMax/FMin: only bit 0 changes emitted DXIL.
            let max_body = [vop2(0x10, 0, 2, vgpr(1))];
            let dxil_0 = with_float_bits(0, || build_valu_cs(&max_body).dxil);
            let dxil_1 = with_float_bits(1, || build_valu_cs(&max_body).dxil);
            let dxil_2 = with_float_bits(2, || build_valu_cs(&max_body).dxil);
            let dxil_4 = with_float_bits(4, || build_valu_cs(&max_body).dxil);
            assert_ne!(dxil_0, dxil_1, "bit 0 must affect v_max_f32 lowering");
            assert_eq!(dxil_0, dxil_2, "bit 1 must not affect v_max_f32 lowering");
            assert_eq!(dxil_0, dxil_4, "bit 2 must not affect v_max_f32 lowering");

            // 2. legacy_mul (dynamic): bit 1 only optimizes constant factors; two dynamic operands stay unchanged.
            let mul_body = [vop2(0x07, 0, 2, vgpr(1))];
            let m0 = with_float_bits(0, || build_valu_cs(&mul_body).dxil);
            let m1 = with_float_bits(1, || build_valu_cs(&mul_body).dxil);
            let m2 = with_float_bits(2, || build_valu_cs(&mul_body).dxil);
            let m4 = with_float_bits(4, || build_valu_cs(&mul_body).dxil);
            assert_eq!(m0, m1, "bit 0 must not affect v_mul_legacy_f32 lowering");
            assert_eq!(m0, m2, "bit 1 must leave dynamic v_mul_legacy_f32 unchanged");
            assert_eq!(m0, m4, "bit 2 must not affect v_mul_legacy_f32 lowering");

            // 3. legacy_mul with inline normal constant vs subnormal literal:
            // normal constant skips its own zero check; subnormal literal must NOT.
            let sub_const_body = [vop2(0x07, 0, 1, 0xFF), 0x0000_0001];
            let norm_const_body = [vop2(0x07, 0, 1, 244)]; // 2.0 inline float
            let sub_dxil = with_float_bits(2, || build_valu_cs(&sub_const_body).dxil);
            let norm_base = with_float_bits(0, || build_valu_cs(&norm_const_body).dxil);
            let norm_dxil = with_float_bits(2, || build_valu_cs(&norm_const_body).dxil);
            assert_ne!(sub_dxil, norm_dxil, "subnormal constant must not use normal-constant shortcut");
            assert!(norm_dxil.len() <= norm_base.len(), "bit 1 constant shortcut must not bloat DXIL");

            // 4. med3 with two non-NaN inline constants in all 3 permutations: only bit 2 changes emitted DXIL.
            for perm in [
                [vgpr(1), 128u16, 242u16], // (v, 0.0, 1.0)
                [128u16, vgpr(1), 242u16], // (0.0, v, 1.0)
                [128u16, 242u16, vgpr(1)], // (0.0, 1.0, v)
            ] {
                let med_body = vop3_med3(0, perm[0], perm[1], perm[2]);
                let d0 = with_float_bits(0, || build_valu_cs(&med_body).dxil);
                let d1 = with_float_bits(1, || build_valu_cs(&med_body).dxil);
                let d2 = with_float_bits(2, || build_valu_cs(&med_body).dxil);
                let d4 = with_float_bits(4, || build_valu_cs(&med_body).dxil);
                assert_eq!(d0, d1, "bit 0 must not affect med3 lowering");
                assert_eq!(d0, d2, "bit 1 must not affect med3 lowering");
                assert_ne!(d0, d4, "bit 2 must affect two-constant med3 lowering");
            }

            // 5. med3 with a NaN constant or 3 dynamic operands stays byte-identical under bit 2.
            let mut nan_med = v_mov_lit(2, 0x7FC0_0000).to_vec();
            nan_med.extend_from_slice(&v_mov_lit(3, 1.0f32.to_bits()));
            nan_med.extend_from_slice(&vop3_med3(0, vgpr(1), vgpr(2), vgpr(3)));
            assert_eq!(
                with_float_bits(0, || build_valu_cs(&nan_med).dxil),
                with_float_bits(4, || build_valu_cs(&nan_med).dxil),
                "NaN constant in med3 must fall back to baseline lowering"
            );
            let dyn_med = vop3_med3(0, vgpr(1), vgpr(2), vgpr(3));
            assert_eq!(
                with_float_bits(0, || build_valu_cs(&dyn_med).dxil),
                with_float_bits(4, || build_valu_cs(&dyn_med).dxil),
                "dynamic med3 must fall back to baseline lowering"
            );
        }

        #[test]
        fn fmax_fmin_bit0_matches_baseline_across_edge_cases() {
            let mut cases = Vec::new();
            for &a in &EDGE_F32 {
                for &b in &EDGE_F32 {
                    cases.push([a, b, 0, 0]);
                }
            }
            for (op, name) in [(0x10u32, "v_max_f32"), (0x0F, "v_min_f32")] {
                let body = [vop2(op, 0, 2, vgpr(1))];
                let base = eval_shader(0, &body, &cases);
                let fast = eval_shader(1, &body, &cases);
                for ((label_b, b_res), (label_f, f_res)) in base.iter().zip(fast.iter()) {
                    assert_eq!(label_b, label_f);
                    for (idx, (&[a, b, ..], (&g0, &g1))) in cases.iter().zip(b_res.iter().zip(f_res.iter())).enumerate() {
                        let both_zero = (a & 0x7FFF_FFFF) == 0 && (b & 0x7FFF_FFFF) == 0;
                        if both_zero && *label_f == "warp" {
                            // DXIL FMax/FMin leaves +0 vs -0 sign unspecified when both inputs are zero;
                            // verify both results are zero.
                            assert_eq!(g1 & 0x7FFF_FFFF, 0, "warp {name} case {idx} ({a:#010x}, {b:#010x}): got {g1:#010x}");
                        } else {
                            assert!(
                                bits_match_nan_aware(g1, g0),
                                "{label_f} {name} mismatch at ({a:#010x}, {b:#010x}): fast={g1:#010x}, base={g0:#010x}"
                            );
                        }
                    }
                }
            }
        }

        #[test]
        fn legacy_mul_bit1_matches_baseline_across_edge_cases_and_constants() {
            let mut pair_cases = Vec::new();
            for &a in &EDGE_F32 {
                for &b in &EDGE_F32 {
                    pair_cases.push([a, b, 0, 0]);
                }
            }
            let dyn_body = [vop2(0x07, 0, 2, vgpr(1))];
            let base = eval_shader(0, &dyn_body, &pair_cases);
            let fast = eval_shader(2, &dyn_body, &pair_cases);
            for ((label_b, b_res), (label_f, f_res)) in base.iter().zip(fast.iter()) {
                assert_eq!(label_b, label_f);
                for (&[a, b, ..], (&g0, &g1)) in pair_cases.iter().zip(b_res.iter().zip(f_res.iter())) {
                    assert!(
                        bits_match_nan_aware(g1, g0),
                        "{label_f} dynamic legacy_mul ({a:#010x}, {b:#010x}): fast={g1:#010x}, base={g0:#010x}"
                    );
                }
            }

            let single_cases: Vec<[u32; 4]> = EDGE_F32.iter().map(|&a| [a, 0, 0, 0]).collect();
            for (cname, cbits) in [
                ("normal +2.0", 2.0f32.to_bits()),
                ("normal -0.5", (-0.5f32).to_bits()),
                ("subnormal", 0x0000_0001),
                ("zero", 0.0f32.to_bits()),
                ("inf", f32::INFINITY.to_bits()),
                ("qNaN", 0x7FC0_0000),
            ] {
                let body = [vop2(0x07, 0, 1, 0xFF), cbits];
                let base_c = eval_shader(0, &body, &single_cases);
                let fast_c = eval_shader(2, &body, &single_cases);
                for ((_, b_res), (label_f, f_res)) in base_c.iter().zip(fast_c.iter()) {
                    for (&[a, ..], (&g0, &g1)) in single_cases.iter().zip(b_res.iter().zip(f_res.iter())) {
                        // Under bit 1, normal-constant `legacy_mul` emits plain `fmul`,
                        // matching baseline on every non-zero/Inf/NaN/subnormal value and
                        // allowing signed zero (-0.0 vs +0.0) when the input is zero.
                        if (g0 & 0x7FFF_FFFF) == 0 && (g1 & 0x7FFF_FFFF) == 0 {
                            continue;
                        }
                        assert!(
                            bits_match_nan_aware(g1, g0),
                            "{label_f} const({cname}) legacy_mul ({a:#010x}): fast={g1:#010x}, base={g0:#010x}"
                        );
                    }
                }
            }
        }

        #[test]
        fn med3_bit2_matches_baseline_for_all_permutations_and_edge_cases() {
            let single_cases: Vec<[u32; 4]> = EDGE_F32.iter().map(|&a| [a, 0, 0, 0]).collect();
            let configs: [(&str, u32, u32, [u32; 2]); 5] = [
                ("perm0 (v, 0, 1)", 0.0f32.to_bits(), 1.0f32.to_bits(), vop3_med3(0, vgpr(1), 128, 242)),
                ("perm1 (0, v, 1)", 0.0f32.to_bits(), 1.0f32.to_bits(), vop3_med3(0, 128, vgpr(1), 242)),
                ("perm2 (0, 1, v)", 0.0f32.to_bits(), 1.0f32.to_bits(), vop3_med3(0, 128, 242, vgpr(1))),
                ("reversed (v, 1, -1)", 1.0f32.to_bits(), (-1.0f32).to_bits(), vop3_med3(0, vgpr(1), 242, 243)),
                ("signed zeros (v, -0, +0)", 0x8000_0000, 0x0000_0000, vop3_med3(0, vgpr(1), 240, 128)),
            ];
            for (label, c1, c2, body) in configs {
                // For the signed-zeros check use v_mov_lit(-0.0) + inline +0.0 (`128`);
                // for the first four inline-constant configs, emit `vop3_med3` directly.
                let body_vec: Vec<u32> = if c1 == 0x8000_0000 {
                    let mut v = v_mov_lit(2, 0x8000_0000).to_vec();
                    v.extend_from_slice(&vop3_med3(0, vgpr(1), vgpr(2), 128));
                    v
                } else {
                    body.to_vec()
                };
                let base = eval_shader(0, &body_vec, &single_cases);
                let fast = eval_shader(4, &body_vec, &single_cases);
                let lo_bits = if f32::from_bits(c1).total_cmp(&f32::from_bits(c2)).is_le() { c1 } else { c2 };
                for ((_, b_res), (backend, f_res)) in base.iter().zip(fast.iter()) {
                    for (&[a, ..], (&g0, &g1)) in single_cases.iter().zip(b_res.iter().zip(f_res.iter())) {
                        if f32::from_bits(a).is_nan() {
                            if (lo_bits & 0x7FFF_FFFF) == 0 && (c2 & 0x7FFF_FFFF) == 0 && *backend == "warp" {
                                assert_eq!(g1 & 0x7FFF_FFFF, 0, "warp med3 {label} NaN input {a:#010x}: got {g1:#010x}");
                            } else {
                                // For med3(NaN, lo, hi), clamp yields lo (the non-NaN minimum), matching RDNA2.
                                assert_eq!(
                                    g1, lo_bits,
                                    "{backend} med3 {label} NaN input {a:#010x}: expected lo={lo_bits:#010x}, got {g1:#010x}"
                                );
                            }
                        } else if (g0 & 0x7FFF_FFFF) == 0
                            && (g1 & 0x7FFF_FFFF) == 0
                            && (*backend == "warp" || ((c1 & 0x7FFF_FFFF) == 0 && (c2 & 0x7FFF_FFFF) == 0))
                        {
                            // WARP's DXIL FMax/FMin and raw hardware FMin(FMax)/FMax(FMin) on (-0.0, +0.0)
                            // may differ in zero sign.
                        } else {
                            assert_eq!(
                                g1, g0,
                                "{backend} med3 {label} input {a:#010x}: fast={g1:#010x}, base={g0:#010x}"
                            );
                        }
                    }
                }
            }
        }

        #[test]
        fn all_bitmask_combinations_match_baseline_on_combined_shader() {
            // Exercises v_max_f32, v_min_f32, v_mul_legacy_f32, and med3(x, -1.0, 1.0) together.
            let body = [
                vop2(0x10, 5, 2, vgpr(1)), // v5 = max(v1, v2)
                vop2(0x0F, 6, 2, vgpr(1)), // v6 = min(v1, v2)
                vop2(0x07, 7, 6, vgpr(5)), // v7 = legacy_mul(v5, v6)
                vop3_med3(0, vgpr(7), 243, 242)[0], // v0 = med3(v7, -1.0, 1.0)
                vop3_med3(0, vgpr(7), 243, 242)[1],
            ];

            let mut cases = Vec::new();
            for &a in &EDGE_F32 {
                for &b in &EDGE_F32 {
                    cases.push([a, b, 0, 0]);
                }
            }
            let base = eval_shader(0, &body, &cases);
            for mask in 1..=7u32 {
                let fast = eval_shader(mask, &body, &cases);
                for ((_, b_res), (backend, f_res)) in base.iter().zip(fast.iter()) {
                    for (&[a, b, ..], (&g0, &g1)) in cases.iter().zip(b_res.iter().zip(f_res.iter())) {
                        // When bit 2 is set and v7 is NaN, clamp produces -1.0 while baseline returns min = -1.0 too;
                        // if WARP leaves +/-0 sign unspecified under bit 0, check magnitude for all-zero pairs.
                        let both_zero = (a & 0x7FFF_FFFF) == 0 && (b & 0x7FFF_FFFF) == 0;
                        if both_zero && *backend == "warp" && (mask & 1 != 0) {
                            assert_eq!(g1 & 0x7FFF_FFFF, 0);
                        } else if f32::from_bits(g0).is_nan() && (mask & 4 != 0) {
                            assert_eq!(g1, (-1.0f32).to_bits());
                        } else {
                            assert!(
                                bits_match_nan_aware(g1, g0),
                                "{backend} combined mask={mask} ({a:#010x}, {b:#010x}): fast={g1:#010x}, base={g0:#010x}"
                            );
                        }
                    }
                }
            }
        }

        #[test]
        fn wave32_non_nvidia_keeps_host_float_disabled_while_nvidia_enables_it() {
            assert_eq!(crate::emit::lower::resolve_host_float_bits(0b111, false), 0);
            assert_eq!(crate::emit::lower::resolve_host_float_bits(0b111, true), 0b111);
            assert_eq!(crate::emit::lower::resolve_host_float_bits(0b101, true), 0b101);

            let max_body = [vop2(0x10, 0, 2, vgpr(1))];
            let prev_wave = crate::emit::lower::TEST_HOST_WAVE32.replace(Some(true));
            let base_w32 = with_float_bits(0, || build_valu_cs(&max_body).dxil);
            let non_nv_w32 = with_float_bits(
                crate::emit::lower::resolve_host_float_bits(0b111, false),
                || build_valu_cs(&max_body).dxil,
            );
            let nv_w32 = with_float_bits(
                crate::emit::lower::resolve_host_float_bits(0b111, true),
                || build_valu_cs(&max_body).dxil,
            );
            crate::emit::lower::TEST_HOST_WAVE32.set(prev_wave);

            assert_eq!(base_w32, non_nv_w32, "wave32 non-NVIDIA must match baseline DXIL");
            assert_ne!(base_w32, nv_w32, "wave32 NVIDIA with LARP_HOST_FLOAT must emit optimized DXIL");
        }
    }

    const VCC_LO: u32 = 106;
    const EXEC_LO: u32 = 126;
    /// VOPC `v_cmp_eq_u32 vcc_lo, k, v0` (`k` an inline constant 0..=64; v0: the thread's id).
    const fn v_cmp_eq_v0(k: u32) -> u32 {
        0x7C00_0000 | 0xC2 << 17 | (128 + k)
    }
    /// SOP1 `s_and_saveexec_b32 s<sdst>, vcc_lo`.
    const fn s_and_saveexec_vcc(sdst: u32) -> u32 {
        0xBE80_0000 | sdst << 16 | 0x3C << 8 | VCC_LO
    }
    /// SOP2 `s_or_b32 exec_lo, exec_lo, s<s>`.
    const fn s_or_exec(s: u32) -> u32 {
        0x8000_0000 | 0x10 << 23 | EXEC_LO << 16 | s << 8 | EXEC_LO
    }
    /// SOPP `s_cbranch_execz` `skip` dwords ahead of the next instruction.
    const fn s_cbranch_execz(skip: u32) -> u32 {
        0xBF80_0000 | 8 << 16 | skip
    }

    /// SOPP `s_barrier`.
    const S_BARRIER: u32 = 0xBF8A_0000;
    /// SOP1 `s_and_saveexec_b64 s[sdst:sdst+1], vcc`.
    const fn s_and_saveexec_vcc64(sdst: u32) -> u32 {
        0xBE80_0000 | sdst << 16 | 0x24 << 8 | VCC_LO
    }
    /// SOP2 `s_or_b64 exec, exec, s[s:s+1]`.
    const fn s_or_exec64(s: u32) -> u32 {
        0x8000_0000 | 0x11 << 23 | EXEC_LO << 16 | s << 8 | EXEC_LO
    }

    fn scalar_load_skip_body() -> [u32; 9] {
        [
            0xBE94_047E, // s_mov_b64 s[20:21], exec
            0x7DA4_0080, // v_cmpx_eq_u32 exec, 0, v0
            s_cbranch_execz(6),
            0x3D << 26 | 8 << 18 | 12 << 6 | 4, // s_buffer_load_dword s12, s[8:11], 0
            125 << 25,
            0x3D << 26 | 8 << 18 | 13 << 6 | 4, // s_buffer_load_dword s13, s[8:11], 4
            125 << 25 | 4,
            vop1(0x001, 0, sgpr(12)),
            0x08 << 25 | 13, // v_mul_f32 v0, s13, v0
        ]
    }

    fn emit_scalar_load_test(body: &[u32], enabled: bool) -> (HostShader, Vec<String>) {
        let was = lower::TEST_HOST_WAVE32.replace(Some(true));
        let setting = super::super::TEST_EXEC_LOAD_SKIPS.replace(Some(enabled));
        let result = super::super::shader::recording(|| build_cs_with(body, false, [64, 1, 1], true, true));
        super::super::TEST_EXEC_LOAD_SKIPS.set(setting);
        lower::TEST_HOST_WAVE32.set(was);
        result
    }

    #[test]
    fn scalar_load_skip_votes_and_keeps_the_store_after_restoring_exec() {
        let mut body = scalar_load_skip_body().to_vec();
        body.push(0xBEFE_0414); // s_mov_b64 exec, s[20:21]
        let (shader, ops) = emit_scalar_load_test(&body, true);
        let container = crate::Container::parse(&shader.dxil).unwrap();
        let sfi = container.part(crate::FourCC::SFI0).unwrap();
        let features = u64::from_le_bytes(sfi.data.try_into().unwrap());
        assert_ne!(features & 0x4000, 0, "the skip needs a wave vote");
        assert!(ops.iter().any(|op| op.contains("BufferStore") || op.starts_with("bufferStore")));
    }

    #[test]
    fn scalar_load_skip_off_is_the_original_and_unused_votes_need_no_lds() {
        let mut body = scalar_load_skip_body().to_vec();
        body.push(0xBEFE_0414);
        let (off, _) = emit_scalar_load_test(&body, false);
        let (fixed, ops) = emit_scalar_load_test(&body, true);
        let was = lower::TEST_HOST_WAVE32.replace(Some(true));
        let base = build_cs_with(&body, false, [64, 1, 1], true, false);
        lower::TEST_HOST_WAVE32.set(was);
        assert_eq!(off.dxil, base.dxil);
        assert_ne!(fixed.dxil, base.dxil);
        assert!(!ops.iter().any(|op| op.starts_with("lds:")), "{ops:?}");
        let base = crate::Container::parse(&base.dxil).unwrap();
        let fixed = crate::Container::parse(&fixed.dxil).unwrap();
        assert_eq!(
            fixed.part(crate::FourCC::PSV0).unwrap().data,
            base.part(crate::FourCC::PSV0).unwrap().data,
        );
    }

    #[test]
    fn scalar_load_live_after_the_exec_restore_rejects_even_a_partial_overlap() {
        for (opcode, live_reg) in [(8, 12), (9, 13), (10, 15)] {
            let words = [
                s_mov_b32(live_reg, 128),
                0xBE94_047E, // s_mov_b64 s[20:21], exec
                0x7DA4_0080, // v_cmpx_eq_u32 exec, 0, v0
                s_cbranch_execz(3),
                0x3D << 26 | opcode << 18 | 12 << 6 | 4,
                125 << 25,
                vop1(0x001, 0, sgpr(12)),
                0xBEFE_0414, // s_mov_b64 exec, s[20:21]
                vop1(0x001, 0, sgpr(live_reg)),
                S_ENDPGM,
            ];
            let code: Vec<_> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            let p = ir::build(&code, true, 8).unwrap();
            assert!(p.blocks.iter().flat_map(|b| &b.phis).any(|phi| phi.reg == ir::Reg::S(live_reg)));
            assert!(ir::with_scalar_load_skips(|| ir::without_scalar_load_skips(&p)).is_none());
            let body = &words[..words.len() - 1];
            assert_eq!(emit_scalar_load_test(body, true).0.dxil, emit_scalar_load_test(body, false).0.dxil);
        }
    }

    #[test]
    fn scalar_load_skip_to_a_final_exec_restore_is_not_an_early_out() {
        let mut body = scalar_load_skip_body().to_vec();
        body.extend([0xBEFE_0414, S_ENDPGM]);
        let code: Vec<_> = body.iter().flat_map(|w| w.to_le_bytes()).collect();
        let p = ir::build(&code, true, 8).unwrap();
        ir::with_scalar_load_skips(|| {
            let stripped = ir::without_scalar_load_skips(&p).expect("a proven scalar-load skip");
            let sites = ir::left(&stripped);
            assert_eq!(sites.len(), 1);
            let join = sites[0].to.unwrap();
            assert_eq!(stripped.blocks[join].exit, ir::Exit::End);
            assert!(!sites[0].ends);
        });
    }

    /// The heap handles (`(sampler, nonuniform)`) that translating `body` (a wave64 program
    /// with `wave64`) in a group of `threads` as `emit` does makes, and how many branches it
    /// took wave-wide. `host_wave32`: on a host whose widest wave is 32 lanes.
    fn translated(body: &[u32], threads: u32, wave64: bool, host_wave32: bool) -> (Vec<(bool, bool)>, usize) {
        super::super::shader::HEAP_HANDLES.with(|h| h.borrow_mut().clear());
        super::super::WIDENED.set(0);
        let was = lower::TEST_HOST_WAVE32.replace(Some(host_wave32));
        build_cs_with(body, false, [threads, 1, 1], wave64, true);
        lower::TEST_HOST_WAVE32.set(was);
        let handles = super::super::shader::HEAP_HANDLES.with(|h| h.take());
        assert!(!handles.is_empty(), "no heap handle made");
        (handles, super::super::WIDENED.get())
    }

    /// A lane leaves the loop as soon as its thread ID is selected. The
    /// first-lane read on the next trip must still see both host waves.
    #[test]
    fn loop_header_readfirstlane_takes_the_backedge_together() {
        let body = [
            0xbe94_047e, // save exec in s[20:21]
            0x7e0c_0500, // loop: readfirstlane s6, v0
            0xd4c2_0002, 0x0002_0006, // v_cmp_eq_u32 s[2:3], s6, v0
            0xbe82_2402, // saveexec
            vop1(1, 1, sgpr(6)),
            0x89fe_027e, // exec ^= saved
            0xbf89_fff9, // s_cbranch_execnz loop
            0xbefe_0414, // restore exec
            v_cmp_eq_v0(0), s_and_saveexec_vcc64(20),
            0x7e00_0301, // lane 0 stores v1
        ];
        let (_, widened) = translated(&body, 64, true, true);
        assert_eq!(widened, 1);
    }

    #[test]
    fn last_wave_ballot_excludes_an_absent_half() {
        let body = [
            0x7d82_0087, // 7 < v0
            0xbe86_106a, // s_bcnt1_i32_b64 s6, vcc
            v_cmp_eq_v0(64), s_and_saveexec_vcc64(20),
            vop1(1, 0, sgpr(6)), // thread 64 writes the count for the last wave
        ];
        for group in [80, 96, 97, 128] {
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            let shader = build_cs_with(&body, false, [group, 1, 1], true, true);
            lower::TEST_HOST_WAVE32.set(was);
            validate_dxil(&shader.dxil, "last Wave64 ballot");
            run_cases(&shader, &[[1; 4]], |device, _, value| {
                assert_eq!(value, group - 64, "{device} group {group}");
            });
        }
    }

    #[test]
    fn partial_split_assigns_every_thread_once() {
        for threads in [[6, 6, 1], [8, 6, 1], [48, 1, 1], [64, 1, 1], [8, 14, 1]] {
            let group = threads.iter().product::<u32>();
            let body = [0x7e0c_0500, vop1(1, 0, sgpr(6))]; // readfirstlane s6, v0
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            let (shader, ops) = super::super::shader::recording(|| {
                build_cs_with(&body, false, threads, true, true)
            });
            lower::TEST_HOST_WAVE32.set(was);
            validate_dxil(&shader.dxil, "partial split group");
            for op in ["waveAllOp", "wavePrefixOp"] {
                assert_eq!(ops.iter().filter(|name| *name == op).count(), usize::from(!group.is_multiple_of(32)), "{group} {ops:?}");
            }
        }
    }

    /// Lane 32 must see the lower half's first active thread. Check a
    /// nonzero first index too, so no missing store can pass as lane 0.
    #[test]
    fn first_lane_inside_a_partial_wave_branch() {
        let mut body = [
            0xd765_0007, 193 | (128 << 9), // mbcnt_lo
            0x7c00_0000 | (0xc4 << 17) | (128 + 40), // 40 > v0
            s_and_saveexec_vcc64(20), s_cbranch_execz(2),
            0x7e0c_0500, // s6 = readfirstlane(v0)
            vop1(1, 1, sgpr(6)),
            s_or_exec64(20),
            v_cmp_eq_v0(32), s_and_saveexec_vcc64(20),
            0x7e00_0301, // lane 32 stores v1
        ];
        for (cmp, expected) in [(body[2], 0), (0x7d82_0087, 8)] { // second case: 7 < v0
            body[2] = cmp;
            let was = lower::TEST_HOST_WAVE32.replace(Some(true));
            super::super::WIDENED.set(0);
            let shader = build_cs_with(&body, false, [64, 1, 1], true, true);
            lower::TEST_HOST_WAVE32.set(was);
            assert_eq!(super::super::WIDENED.get(), 1);
            validate_dxil(&shader.dxil, "first lane under EXEC");
            run_cases(&shader, &[[1; 4]], |device, _, value| {
                assert_eq!(value, expected, "{device} value selected by lane 32");
            });
        }
    }

    /// [`translated`] for a wave32 program in a group of 32 threads.
    fn handles_of(body: &[u32]) -> (Vec<(bool, bool)>, usize) {
        translated(body, 32, false, false)
    }

    fn all_uniform(handles: &[(bool, bool)]) -> bool {
        handles.iter().all(|&(_, nonuniform)| !nonuniform)
    }

    fn all_non_uniform(handles: &[(bool, bool)]) -> bool {
        handles.iter().all(|&(_, nonuniform)| nonuniform)
    }

    /// A descriptor loaded again in a region that lanes skip on their own (`s_and_saveexec`
    /// of a per-lane compare, `s_cbranch_execz`), used after the join: a phi of two edges,
    /// the skip's and the region's.
    fn per_lane_skip() -> Vec<u32> {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc(20), s_cbranch_execz(2)];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.push(s_or_exec(20));
        body
    }

    /// [`per_lane_skip`] in wave64 form (`s_and_saveexec_b64`, `s_or_b64 exec`).
    fn per_lane_skip64() -> Vec<u32> {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc64(20), s_cbranch_execz(2)];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.push(s_or_exec64(20));
        body
    }

    /// [`per_lane_skip`]: the descriptor phi joins the skip's edge and the region's. On the
    /// console the region's scalar load runs once for the wave; the lowering asks for the skip
    /// to be the wave's, the retry takes that one branch wave-wide, and the joined descriptor
    /// is the wave's one, a uniform handle.
    #[test]
    fn a_descriptor_joined_from_two_edges_after_a_per_lane_skip_takes_the_skip_wave_wide() {
        let (handles, widened) = handles_of(&per_lane_skip());
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// Per-lane skips one inside the other, each loading the descriptor: both taken
    /// wave-wide, uniform.
    #[test]
    fn a_descriptor_joined_after_nested_per_lane_skips_takes_both_wave_wide() {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc(20), s_cbranch_execz(8)];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.extend([v_cmp_eq_v0(1), s_and_saveexec_vcc(21), s_cbranch_execz(2)]);
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.extend([s_or_exec(21), s_or_exec(20)]);
        let (handles, widened) = handles_of(&body);
        assert_eq!(widened, 2, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// A wave32 program on a wave32 host in a group of one wave: the console wave is the
    /// host's, the skip is taken wave-wide.
    #[test]
    fn a_wave32_join_on_a_wave32_host_takes_the_skip_wave_wide() {
        let (handles, widened) = translated(&per_lane_skip(), 32, false, true);
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// A wave64 program on a host of 64-lane waves in a group of one wave: the console wave is
    /// the host's, the skip is taken wave-wide.
    #[test]
    fn a_wave64_join_on_a_wave64_host_takes_the_skip_wave_wide() {
        let (handles, widened) = translated(&per_lane_skip64(), 64, true, false);
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// The same joins in groups of several console waves (four of 32 lanes, on either host;
    /// two of 64 on a wave64 host): each wave would take the skip on its own, so it is not
    /// taken wave-wide. Each lane keeps its own descriptor (non-uniform), nothing is asked of
    /// the retry, and the program is still translated.
    #[test]
    fn a_join_in_a_group_of_several_waves_falls_back_to_non_uniform() {
        for (body, threads, wave64, host_wave32) in [
            (per_lane_skip(), 128, false, true),
            (per_lane_skip(), 128, false, false),
            (per_lane_skip64(), 128, true, false),
        ] {
            let (handles, widened) = translated(&body, threads, wave64, host_wave32);
            let case = format!("{threads} threads, wave64 {wave64}, wave32 host {host_wave32}");
            assert_eq!(widened, 0, "{case}: {handles:?}");
            assert!(all_non_uniform(&handles), "{case}: {handles:?}");
        }
    }

    /// [`per_lane_skip`] with a group barrier (`s_barrier`) in the skipped region, in a group of
    /// four waves: taking the skip wave-wide would leave the barrier to the waves with a lane
    /// in the region, and the group would wait for the others forever. Not widened: each
    /// lane's own descriptor, non-uniform, and still a translation.
    #[test]
    fn a_join_after_a_skip_holding_a_group_barrier_in_several_waves_falls_back_to_non_uniform() {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc(20), s_cbranch_execz(3)];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.extend([S_BARRIER, s_or_exec(20)]);
        for host_wave32 in [true, false] {
            let (handles, widened) = translated(&body, 128, false, host_wave32);
            assert_eq!(widened, 0, "wave32 host {host_wave32}: {handles:?}");
            assert!(all_non_uniform(&handles), "wave32 host {host_wave32}: {handles:?}");
        }
    }

    /// A panic inside [`lower::with_split_joins`] (caught, as a compile worker does) leaves the
    /// setting it found: the next program on the thread is widened again, and inside an outer
    /// `with_split_joins` it stays per-lane.
    #[test]
    fn a_panic_inside_with_split_joins_restores_the_setting_before() {
        let caught = std::panic::catch_unwind(|| lower::with_split_joins(|| panic!("a lowering that panics")));
        assert!(caught.is_err());
        let (handles, widened) = handles_of(&per_lane_skip());
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
        lower::with_split_joins(|| {
            let caught = std::panic::catch_unwind(|| lower::with_split_joins(|| panic!("a lowering that panics")));
            assert!(caught.is_err());
            let (handles, widened) = handles_of(&per_lane_skip());
            assert_eq!(widened, 0, "{handles:?}");
            assert!(all_non_uniform(&handles), "{handles:?}");
        });
    }

    /// A console mesh program of one wave of 32 lanes with a raw buffer view in its table (user
    /// data 0, so `s8` after the 8 system SGPRs: [`HwStage::user_sgpr`]): `s[12:15]` holds the
    /// view's descriptor, the lane's number is in `v0`, then `body` runs and every lane stores
    /// `v0` through `s[12:15]`. It exports nothing. Translated as `emit` does, and validated
    /// where `dxil.dll` is. The heap handles it made.
    fn mesh_handles_of(body: &[u32]) -> Vec<(bool, bool)> {
        let mut words = vec![s_mov_b32(9, 0x80)];
        words.extend_from_slice(&s_load_dwordx4(12, 8));
        // v_mbcnt_lo_u32_b32 v0, -1, 0
        words.extend([0xD765_0000, 193 | 128 << 9]);
        words.extend_from_slice(body);
        words.extend_from_slice(&buffer_store_dword(0, 12, 0));
        words.push(S_ENDPGM);
        let native = NativeProgram {
            stage: HwStage::Ms,
            wave64: false,
            vgprs: 8,
            layout: vec![RootParam {
                root: RootType::Table,
                table_offset_dwords: 0,
                sgprs: 1,
                base_register: 0,
                user_data: 0,
                slot: 0,
            }],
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
            io: StageIo::Ms(crate::native::MeshIo {
                outputs: Vec::new(),
                clip_cntl: 0,
                threads: 32,
                max_vertices: 3,
                max_primitives: 1,
                topology: 2,
                lds_bytes: 0,
            }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource::track");
        let io = io::raise(&p, &native).expect("io::raise");
        let c = crate::dxbc::Container { digest: [0; 16], version: (0, 0), size: 0, parts: Vec::new(), raw: &[] };
        super::super::shader::HEAP_HANDLES.with(|h| h.borrow_mut().clear());
        super::super::WIDENED.set(0);
        let shader = super::super::emit(&c, &native, &p, &st, &io, &res).expect("emit");
        assert_eq!(shader.stage, HwStage::Ms);
        assert_eq!(super::super::WIDENED.get(), 0, "a mesh program is not widened");
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = shader.dxil.clone();
            v.validate(&mut copy).expect("DXIL validation failed");
        }
        let handles = super::super::shader::HEAP_HANDLES.with(|h| h.take());
        assert!(!handles.is_empty(), "no heap handle made");
        handles
    }

    /// [`per_lane_skip`] in a mesh program (the descriptor `s[12:15]`, loaded again in the
    /// region from the table at `s[8:9]`): only compute programs take a skip wave-wide, so each
    /// lane keeps its own descriptor (non-uniform) and the mesh program still translates.
    #[test]
    fn a_descriptor_joined_after_a_per_lane_skip_in_a_mesh_program_is_non_uniform() {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc(20), s_cbranch_execz(2)];
        body.extend_from_slice(&s_load_dwordx4(12, 8));
        body.push(s_or_exec(20));
        let handles = mesh_handles_of(&body);
        assert!(all_non_uniform(&handles), "{handles:?}");
    }

    /// The control for [`a_descriptor_joined_after_a_per_lane_skip_in_a_mesh_program_is_non_uniform`]:
    /// the same mesh program without the skip makes a uniform handle.
    #[test]
    fn a_descriptor_loaded_once_in_a_mesh_program_is_uniform() {
        let handles = mesh_handles_of(&[]);
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// A wave64 program on a wave32 host, in a group of one console wave and of two: each
    /// console wave is two host waves, and such programs go through the forms of their own
    /// (`emit_forms`), so the skip is not taken wave-wide. Each lane keeps its own descriptor
    /// (non-uniform), nothing is asked of the retry, and the program is still translated.
    #[test]
    fn a_wave64_join_split_across_wave32_halves_falls_back_to_non_uniform() {
        for threads in [64, 128] {
            let (handles, widened) = translated(&per_lane_skip64(), threads, true, true);
            assert_eq!(widened, 0, "{threads} threads: {handles:?}");
            assert!(all_non_uniform(&handles), "{threads} threads: {handles:?}");
        }
    }

    /// [`per_lane_skip`] where the skip is not taken wave-wide (the form after the retry
    /// failed): each lane's own descriptor, a non-uniform handle, and still a translation.
    #[test]
    fn a_descriptor_joined_after_a_skip_left_per_lane_falls_back_to_non_uniform() {
        let (handles, widened) = lower::with_split_joins(|| handles_of(&per_lane_skip()));
        assert_eq!(widened, 0, "{handles:?}");
        assert!(all_non_uniform(&handles), "{handles:?}");
    }

    /// The same join after a branch on SCC of a scalar compare: the whole wave goes one way;
    /// uniform, nothing asked.
    #[test]
    fn a_descriptor_joined_after_a_scalar_branch_stays_uniform() {
        let mut body = vec![
            // s_cmp_eq_u32 s0, 0
            0xBF00_0000 | 0x06 << 16 | 128 << 8,
            // s_cbranch_scc0 over the load
            0xBF80_0000 | 4 << 16 | 2,
        ];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        let (handles, widened) = handles_of(&body);
        assert_eq!(widened, 0, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// [`per_lane_skip`] with another scalar the region writes (`s12`) read past the join: with
    /// the skip the wave's, every lane holds the wave's `s12` as on the console; uniform.
    #[test]
    fn a_descriptor_joined_beside_another_escaping_scalar_is_uniform_once_the_skip_is_the_waves() {
        let mut body = vec![s_mov_b32(12, 128), v_cmp_eq_v0(0), s_and_saveexec_vcc(20), s_cbranch_execz(3)];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.extend([s_mov_b32(12, 133), s_or_exec(20), vop1(0x001, 0, sgpr(12))]);
        let (handles, widened) = handles_of(&body);
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// [`per_lane_skip`] taken by `s_cbranch_execnz` (the region runs only when no lane is left
    /// in the mask): wave-wide too, uniform.
    #[test]
    fn a_descriptor_joined_after_an_execnz_skip_is_uniform_once_the_skip_is_the_waves() {
        let mut body = vec![v_cmp_eq_v0(0), s_and_saveexec_vcc(20), 0xBF80_0000 | 9 << 16 | 2];
        body.extend_from_slice(&s_load_dwordx4(8, 4));
        body.push(s_or_exec(20));
        let (handles, widened) = handles_of(&body);
        assert_eq!(widened, 1, "{handles:?}");
        assert!(all_uniform(&handles), "{handles:?}");
    }

    /// A one-group console compute program of 32 threads (wave32) with two raw buffer views in
    /// its table, at table bytes 0 and 32 (`s4` the table, `s0..s3` root constants): `s[8:11]`
    /// holds the first view's descriptor, then `body` runs. Translated as `emit` does, and
    /// validated where `dxil.dll` is.
    fn build_two_view_cs(body: &[u32]) -> HostShader {
        let mut words = vec![s_mov_b32(5, 0x80)];
        words.extend_from_slice(&s_load_dwordx4(8, 4));
        words.extend_from_slice(body);
        words.push(S_ENDPGM);
        let used = |at: u32| UsedResource {
            kind: ResourceType::Uav,
            root: RootType::Table,
            table_offset_dwords: at,
            lower_bound: at / 8,
            stride: 0,
            dwords: 4,
            user_data: 4,
            slot: 1,
        };
        let native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 8,
            layout: vec![
                RootParam { root: RootType::Constants, table_offset_dwords: 0, sgprs: 4, base_register: 0, user_data: 0, slot: 0 },
                RootParam { root: RootType::Table, table_offset_dwords: 0, sgprs: 1, base_register: 0, user_data: 4, slot: 1 },
            ],
            used: vec![used(0), used(8)],
            io: StageIo::Cs(ComputeIo { rsrc2: 5 << 1, threads: [32, 1, 1] }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource::track");
        let io = io::raise(&p, &native).expect("io::raise");
        // (as `emit` translates it, its retries included)
        let c = crate::dxbc::Container { digest: [0; 16], version: (0, 0), size: 0, parts: Vec::new(), raw: &[] };
        let shader = super::super::emit(&c, &native, &p, &st, &io, &res).expect("emit");
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = shader.dxil.clone();
            v.validate(&mut copy).expect("DXIL validation failed");
        }
        shader
    }

    /// A device as [`device`] makes it, with the debug layer and GPU-based validation on when
    /// `LARP_TEST_GBV` is set: then an error if either cannot be turned on or the device has no
    /// info queue (no debug layer on it), rather than a device without them.
    fn checked_device(warp: bool) -> Result<Host, String> {
        let gbv = std::env::var_os("LARP_TEST_GBV").is_some();
        if gbv {
            // SAFETY: a plain D3D12 call with a valid out pointer, before any device is made.
            unsafe {
                let mut debug: Option<ID3D12Debug1> = None;
                D3D12GetDebugInterface(&mut debug)
                    .map_err(|e| format!("LARP_TEST_GBV: no debug interface: {}", e.message()))?;
                let d = debug.ok_or("LARP_TEST_GBV: no ID3D12Debug1 for GPU-based validation")?;
                d.EnableDebugLayer();
                d.SetEnableGPUBasedValidation(true);
            }
        }
        let host = device(warp)?;
        if gbv {
            host.device
                .cast::<ID3D12InfoQueue>()
                .map_err(|e| format!("LARP_TEST_GBV: the device has no info queue: {}", e.message()))?;
        }
        Ok(host)
    }

    /// Forgets the debug layer's stored messages on `host`'s device.
    fn clear_debug_messages(host: &Host) {
        if let Ok(queue) = host.device.cast::<ID3D12InfoQueue>() {
            // SAFETY: a plain call on a live info queue.
            unsafe { queue.ClearStoredMessages() };
        }
    }

    /// The debug layer's stored messages on `host`'s device (none without it), each with its
    /// severity (`D3D12_MESSAGE_SEVERITY`: 0 corruption, 1 error, 2 warning, 3 info, 4 message).
    /// An error if the device has no info queue (no debug layer).
    fn debug_messages(host: &Host) -> Result<Vec<(i32, String)>, String> {
        let queue = host.device.cast::<ID3D12InfoQueue>().map_err(|e| format!("no info queue: {}", e.message()))?;
        let mut out = Vec::new();
        // SAFETY: the message is read into a buffer of the length the queue reports.
        unsafe {
            for i in 0..queue.GetNumStoredMessages() {
                let mut len = 0usize;
                let _ = queue.GetMessage(i, None, &mut len);
                let mut buffer = vec![0u64; len.div_ceil(8)];
                let m = buffer.as_mut_ptr().cast::<D3D12_MESSAGE>();
                if queue.GetMessage(i, Some(m), &mut len).is_ok() {
                    let m = &*m;
                    let b = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength.saturating_sub(1));
                    out.push((m.Severity.0, String::from_utf8_lossy(b).into_owned()));
                }
            }
        }
        Ok(out)
    }

    /// Runs `shader` (from [`build_two_view_cs`]) as one group of 32 threads on `host`, the
    /// table's first view the raw buffer view of bytes 0..256 of a buffer (heap slot 0), the
    /// second that of bytes 256..512 (slot 1); the table's list (t252) names them. The buffer's
    /// 128 dwords after the run.
    fn run_two_views(host: &Host, shader: &HostShader) -> Result<Vec<u32>, String> {
        let (root, pso) = host.compute_pipeline(shader)?;
        let device = &host.device;
        // SAFETY: D3D12 calls on live objects with valid descriptions; the list's resources
        // outlive its execution (waited for below).
        unsafe {
            let queue: ID3D12CommandQueue = device
                .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC { Type: D3D12_COMMAND_LIST_TYPE_DIRECT, ..Default::default() })
                .map_err(|e| e.to_string())?;
            let alloc: ID3D12CommandAllocator =
                device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT).map_err(|e| e.to_string())?;
            let list: ID3D12GraphicsCommandList =
                device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None).map_err(|e| e.to_string())?;
            let target = buffer(device, 512, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            let zeros = buffer(device, 1 << 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            let back = buffer(device, 512, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            let heap: ID3D12DescriptorHeap = device
                .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                    Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                    NumDescriptors: 2,
                    Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                    NodeMask: 0,
                })
                .map_err(|e| e.to_string())?;
            // (the root signature indexes the sampler heap too: one must be bound)
            let samplers: ID3D12DescriptorHeap = device
                .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                    Type: D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                    NumDescriptors: 1,
                    Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                    NodeMask: 0,
                })
                .map_err(|e| e.to_string())?;
            let step = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) as usize;
            let cpu = heap.GetCPUDescriptorHandleForHeapStart();
            for k in 0..2u64 {
                let uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                    Format: DXGI_FORMAT_R32_TYPELESS,
                    ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
                    Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                        Buffer: D3D12_BUFFER_UAV {
                            FirstElement: 64 * k,
                            NumElements: 64,
                            Flags: D3D12_BUFFER_UAV_FLAG_RAW,
                            ..Default::default()
                        },
                    },
                };
                let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + k as usize * step };
                device.CreateUnorderedAccessView(&target, None, Some(&uav), at);
            }
            // the table's list: the descriptor at table byte b is the view at the slot in dword b / 32
            let lists = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            let mut p = std::ptr::null_mut();
            lists.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
            std::ptr::write_bytes(p.cast::<u8>(), 0, 256);
            p.cast::<u32>().add(1).write(1);
            lists.Unmap(0, None);
            list.SetDescriptorHeaps(&[Some(heap.clone()), Some(samplers.clone())]);
            list.SetComputeRootSignature(&root);
            list.SetPipelineState(&pso);
            let mut views: Vec<(u8, u8)> = shader
                .root_cbvs
                .iter()
                .map(|&r| (r, 0))
                .chain(shader.root_srvs.iter().map(|&r| (r, 1)))
                .chain(shader.root_uavs.iter().map(|&r| (r, 2)))
                .collect();
            views.sort_unstable();
            views.dedup();
            let zero_va = zeros.GetGPUVirtualAddress();
            let mut scratch = Vec::new();
            for (k, &(slot, kind)) in views.iter().enumerate() {
                let param = 1 + k as u32;
                match kind {
                    0 => list.SetComputeRootConstantBufferView(param, zero_va),
                    1 if slot == super::super::SLOT_TABLES => list.SetComputeRootShaderResourceView(param, lists.GetGPUVirtualAddress()),
                    1 => list.SetComputeRootShaderResourceView(param, zero_va),
                    _ => {
                        let b = buffer(device, 1 << 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
                        list.SetComputeRootUnorderedAccessView(param, b.GetGPUVirtualAddress());
                        scratch.push(b);
                    }
                }
            }
            let dwords = shader.user_data_dwords().max(1) as usize;
            let mut ud = vec![0u32; dwords];
            for u in &shader.user_data {
                ud[u.index as usize] = match (u.root, u.slot) {
                    (RootType::Constants, 0) | (RootType::Table, 1) => 0,
                    (RootType::Other(crate::emit::USER_ZERO), 0) => 0,
                    other => return Err(format!("unexpected user data {other:?}")),
                };
            }
            list.SetComputeRoot32BitConstants(0, ud.len() as u32, ud.as_ptr().cast(), 0);
            list.Dispatch(1, 1, 1);
            list.ResourceBarrier(&[transition(&target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)]);
            list.CopyBufferRegion(&back, 0, &target, 0, 512);
            list.Close().map_err(|e| e.to_string())?;
            queue.ExecuteCommandLists(&[Some(list.cast().map_err(|e| e.to_string())?)]);
            let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).map_err(|e| e.to_string())?;
            queue.Signal(&fence, 1).map_err(|e| e.to_string())?;
            let start = std::time::Instant::now();
            while fence.GetCompletedValue() < 1 {
                if let Err(e) = device.GetDeviceRemovedReason() {
                    return Err(format!("device removed: {e}"));
                }
                if start.elapsed().as_secs() > 60 {
                    return Err("the dispatch did not complete".to_owned());
                }
                std::thread::yield_now();
            }
            let mut p = std::ptr::null_mut();
            back.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
            let out = std::slice::from_raw_parts(p.cast::<u32>(), 128).to_vec();
            back.Unmap(0, None);
            Ok(out)
        }
    }

    fn check_two_views(shader: &HostShader, expected: &[u32; 128]) {
        let gbv = std::env::var_os("LARP_TEST_GBV").is_some();
        let _one = ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner());
        let host = match checked_device(false) {
            Ok(host) => host,
            Err(e) if gbv => panic!("missing debug device: {e}"),
            Err(_) => return,
        };
        clear_debug_messages(&host);
        let got = run_two_views(&host, shader).expect("two-view readback");
        assert_eq!(got, *expected);
        if gbv {
            for (severity, message) in debug_messages(&host).expect("info queue") {
                assert!(severity > 2, "two-view readback: {message}");
            }
        }
    }

    // Identical inputs with either 32 different keys per wave or runs
    // of identical keys. A bound of 127 deliberately keeps the loop.
    #[test]
    fn sample_waterfall_preserves_selected_words_on_gpu() {
        use crate::emit::bitcode::{Attr, Bin, Cast, Term, pred};
        use crate::emit::shader::{Shader, flags};
        for limit in [127, 256] {
            let mut s = Shader::new(false);
            s.threads = Some([64, 1, 1]);
            s.wave_size = Some(32);
            s.flags |= flags::WAVE_OPS;
            let b = s.entry;
            let (h, end) = (s.m.new_block(), s.m.new_block());
            let (z, one, yes) = (s.m.i32(0), s.m.i32(1), s.m.bool(true));
            let (bound, two, bit) = (s.m.i32(limit), s.m.i32(2), s.m.i32(32));
            let tid = s.op(
                b,
                "flattenedThreadIdInGroup.i32",
                Attr::ReadNone,
                s.t.i32,
                96,
                &[],
            );
            let slot = s.heap_handle(b, z, false, false, (0x100b, 0));
            let other_slot = s.heap_handle(b, one, false, false, (0x100b, 0));
            let at = s.m.bin(b, Bin::Shl, tid, two);
            let half = s.m.bin(b, Bin::And, tid, bit);
            let unique = s.m.cmp(b, pred::EQ, half, z);
            let coarse = s.m.bin(b, Bin::LShr, tid, two);
            let key = s.m.select(b, unique, tid, coarse);
            let payload = s.m.bin(b, Bin::Add, tid, one);
            let tag = s.m.bin(b, Bin::Xor, payload, key);
            let ty = s.m.int(64);
            let orig = s.m.cast(b, Cast::ZExt, key, ty);
            s.m.terminate(b, Term::Br(h));
            let count = s.m.phi(h, s.t.i32);
            let acc = s.m.phi(h, s.t.i32);
            let acc2 = s.m.phi(h, s.t.i32);
            let first = s.op(
                h,
                "waveReadLaneFirst.i32",
                Attr::ReadOnly,
                s.t.i32,
                118,
                &[key],
            );
            let elected = s.m.cast(h, Cast::ZExt, first, ty);
            let same = s.m.cmp(h, pred::EQ, elected, orig);
            let result = s.m.select(h, same, payload, acc);
            let result2 = s.m.select(h, same, tag, acc2);
            let retry = s.m.bin(h, Bin::Xor, same, yes);
            let next = s.m.bin(h, Bin::Add, count, one);
            let under = s.m.cmp(h, pred::IULT, next, bound);
            let again = s.m.bin(h, Bin::And, retry, under);
            s.m.set_phi(count, vec![(z, b), (next, h)]);
            s.m.set_phi(acc, vec![(z, b), (result, h)]);
            s.m.set_phi(acc2, vec![(z, b), (result2, h)]);
            s.m.terminate(h, Term::CondBr(again, h, end));
            let (u, mask, four) = (s.m.undef(s.t.i32), s.m.i8(1), s.m.i32(4));
            for (dst, word) in [(slot, result), (other_slot, result2)] {
                s.op(
                    end,
                    "rawBufferStore.i32",
                    Attr::NoUnwind,
                    s.t.void,
                    140,
                    &[dst, at, u, word, u, u, u, mask, four],
                );
            }
            s.m.terminate(end, Term::Ret);
            s.flags |= flags::INT64;
            assert_eq!(s.m.collapse_sample_waterfalls(), limit == 256);
            let shader = HostShader {
                stage: HwStage::Cs,
                dxil: s.finish_stage().expect("waterfall"),
                user_data: Vec::new(),
                samplers: Vec::new(),
                static_samplers: Vec::new(),
                root_cbvs: Vec::new(),
                root_srvs: Vec::new(),
                root_uavs: Vec::new(),
                root_indexed_views: Vec::new(),
                half_views: Vec::new(),
                half_accesses: 0,
                constant_reads: Vec::new(),
                slot_views: Vec::new(),
                direct_views: Vec::new(),
                lds_meetings: [0; 2],
            };
            if let Ok(mut v) =
                validator::Validator::load(validator::Validator::default_path().as_deref())
            {
                v.validate(&mut shader.dxil.clone())
                    .expect("waterfall DXIL");
            }
            check_two_views(
                &shader,
                &std::array::from_fn(|i| {
                    let lane = (i % 64) as u32;
                    let key = if lane < 32 { lane } else { lane >> 2 };
                    if i < 64 { lane + 1 } else { (lane + 1) ^ key }
                }),
            );
        }
    }

    /// Store the scalar iteration to disjoint halves of view 0 through one
    /// table descriptor. View 1 and every byte outside the stores stay zero.
    #[test]
    fn loop_header_table_word_addresses_the_same_view_on_gpu() {
        let body = [
            0x1A << 25 | 1 << 17 | (128 + 2), // v_lshlrev_b32 v1, 2, v0
            s_mov_b32(13, 128),
            0x8000_0000 | 13 << 16 | 129 << 8 | 13, // s_add_u32 s13, s13, 1
            vop1(1, 2, sgpr(13)),
            0x38 << 26 | 0x1C << 18 | 1 << 12, // buffer_store_dword v2, v1, s[8:11], 0 offen
            0x80 << 24 | (8 >> 2) << 16 | 2 << 8 | 1,
            0x25 << 25 | 1 << 17 | 1 << 9 | (128 + 64), // v_add_nc_u32 v1, 64, v1
            0x25 << 25 | 1 << 17 | 1 << 9 | (128 + 64),
            0xBF06_0000 | 130 << 8 | 13, // s_cmp_eq_u32 s13, 2
            0xBF84_FFF8, // s_cbranch_scc0 to s_add_u32
        ];
        let shader = build_two_view_cs(&body);
        let mut expected = [0; 128];
        expected[..32].fill(1);
        expected[32..64].fill(2);
        check_two_views(&shader, &expected);
    }

    /// Lanes 0..7 of a wave of 32 load the table's second descriptor in a region the others
    /// skip (`s_and_saveexec` of `v_cmp_gt_u32 8, v0`, `s_cbranch_execz`), and after the join
    /// every lane stores 1 at byte `4 * (lane + 1)` through `s[8:11]`. On the console the
    /// region's scalar load runs once for the wave, so every lane stores through the second
    /// view. Per backend (hardware, WARP): the view each lane stored through. With
    /// `LARP_TEST_GBV` (the debug layer and GPU-based validation) the hardware backend must run
    /// and the debug layer must report no corruption, error or warning; WARP may refuse the
    /// console's wave size.
    #[test]
    fn lanes_that_skipped_a_region_store_through_the_descriptor_it_loaded() {
        let gbv = std::env::var_os("LARP_TEST_GBV").is_some();
        const VCC_LO: u32 = 106;
        const EXEC_LO: u32 = 126;
        let body = [
            // v_cmp_gt_u32 vcc_lo, 8, v0
            0x7C00_0000 | 0xC4 << 17 | (128 + 8),
            // s_mov_b32 s13, 32
            s_mov_b32(13, 128 + 32),
            // s_and_saveexec_b32 s20, vcc_lo
            0xBE80_0000 | 20 << 16 | 0x3C << 8 | VCC_LO,
            // s_cbranch_execz over the load
            0xBF80_0000 | 8 << 16 | 2,
            // s_load_dwordx4 s[8:11], s[4:5], s13 (the table's second descriptor)
            s_load_dwordx4_at(8, 4, 13)[0],
            s_load_dwordx4_at(8, 4, 13)[1],
            // s_or_b32 exec_lo, exec_lo, s20
            0x8000_0000 | 0x10 << 23 | EXEC_LO << 16 | 20 << 8 | EXEC_LO,
            // v_lshlrev_b32 v1, 2, v0; v_add_nc_u32 v1, 4, v1; v_mov_b32 v2, 1
            0x1A << 25 | 1 << 17 | (128 + 2), // (vsrc1 v0: 0 in bits 9..17)
            0x25 << 25 | 1 << 17 | 1 << 9 | (128 + 4),
            vop1(0x001, 2, 128 + 1),
            // buffer_store_dword v2, v1, s[8:11], 0 offen
            0x38 << 26 | 0x1C << 18 | 1 << 12,
            0x80 << 24 | (8 >> 2) << 16 | 2 << 8 | 1,
        ];
        let shader = build_two_view_cs(&body);
        let mut wrong = Vec::new();
        let mut ran = Vec::new();
        let mut skipped = Vec::new();
        for (backend, warp) in [("hardware", false), ("WARP", true)] {
            let _one = ONE_AT_A_TIME.lock().unwrap_or_else(|e| e.into_inner());
            let host = match checked_device(warp) {
                Ok(host) => host,
                Err(e) => {
                    eprintln!("{backend}: no device: {e}");
                    skipped.push(format!("{backend}: no device: {e}"));
                    continue;
                }
            };
            // (what the debug layer said of making the device, such as CheckFeatureSupport being
            // superseded under the Agility SDK, is not this program's)
            clear_debug_messages(&host);
            // (WARP's waves are not of 32 lanes: a pipeline that keeps the console's wave of 32
            // is refused there)
            if let Err(e) = host.compute_pipeline(&shader) {
                eprintln!("{backend}: no pipeline: {e}");
                skipped.push(format!("{backend}: no pipeline: {e}"));
                continue;
            }
            let got = run_two_views(&host, &shader);
            let messages = match debug_messages(&host) {
                Ok(messages) => messages,
                Err(e) if gbv => panic!("{backend}: LARP_TEST_GBV: {e}"),
                Err(_) => Vec::new(),
            };
            for (severity, m) in messages {
                eprintln!("{backend} debug layer ({severity}): {m}");
                if gbv && severity <= 2 {
                    wrong.push(format!("{backend}: debug layer message of severity {severity}: {m}"));
                }
            }
            ran.push(backend);
            let words = match got {
                Ok(words) => words,
                Err(e) => panic!("{backend}: {e}"),
            };
            let by: Vec<char> = (0..32)
                .map(|lane| match (words[lane + 1], words[64 + lane + 1]) {
                    (0, 1) => 'B',
                    (1, 0) => 'A',
                    (0, 0) => '-',
                    _ => '?',
                })
                .collect();
            let by: String = by.into_iter().collect();
            eprintln!("{backend}: lanes 0..31 stored through {by}");
            if by != "B".repeat(32) {
                wrong.push(format!("{backend}: a lane that skipped the region stored through another view: {by}"));
            }
        }
        if gbv {
            assert!(ran.contains(&"hardware"), "LARP_TEST_GBV: the hardware backend did not run ({})", skipped.join("; "));
        }
        assert!(wrong.is_empty(), "{}", wrong.join("\n"));
    }

    /// MUBUF `buffer_atomic_add` (0x32) or `buffer_atomic_cmpswap` (0x31)
    /// `vdata, vaddr, s[srsrc:srsrc+3], 0 [idxen]`, returning the memory's
    /// value with `glc`.
    const fn buffer_atomic(op: u8, vdata: u8, vaddr: u8, srsrc: u8, idxen: bool, glc: bool) -> [u32; 2] {
        let [w0, w1] = mubuf(op, vdata, vaddr, srsrc, idxen, 0);
        [w0 | (glc as u32) << 14, w1]
    }

    /// A buffer atomic (`op`) through a view picked from the heap, at
    /// element 1 of the slot in root constant 3, or at byte 0 of the
    /// table's raw view (`heap` false): the `dx.op` calls and handles it
    /// emits.
    fn atomic_ops(op: u8, heap: bool) -> Vec<String> {
        // s7 = 0 (the heap's high dword), v5 = 1 (the element), v0 = 7, v1 = 3.
        let mut body = vec![s_mov_b32(7, 0x80), vop1(0x001, 5, 129), vop1(0x001, 0, 135), vop1(0x001, 1, 131)];
        let srsrc = if heap {
            body.extend(s_load_dwordx4_at(12, 6, 3));
            12
        } else {
            8
        };
        body.extend(buffer_atomic(op, 0, 5, srsrc, heap, true));
        let (_, ops) = super::super::shader::recording(|| build_cs(&body, heap));
        ops
    }

    fn after<'a>(ops: &'a [String], handle: &str) -> Vec<&'a str> {
        let at = ops.iter().position(|o| o == handle).unwrap_or_else(|| panic!("no {handle} in {ops:?}"));
        ops[at + 1..].iter().map(String::as_str).collect()
    }

    /// An atomic through a view the program picks from the heap is a typed
    /// one at the element where the host's table marks the slot's view as
    /// one of a 32-bit integer format (a typed view on the host, unsigned
    /// or signed as the table says), raw
    /// elsewhere; one through the table's view stays raw alone.
    #[test]
    fn heap_atomics_go_typed_through_integer_views_and_raw_elsewhere() {
        for (op, name) in [(0x32, "atomicBinOp.i32"), (0x31, "atomicCompareExchange.i32")] {
            let ops = atomic_ops(op, true);
            for handle in ["handle 0x100a 0x105", "handle 0x100a 0x104"] {
                let typed = after(&ops, handle);
                assert_eq!(typed.iter().find(|o| o.starts_with("atomic")), Some(&name), "{handle}: {ops:?}");
            }
            assert_eq!(ops.iter().filter(|o| *o == name).count(), 3, "two typed and a raw {name}: {ops:?}");
            assert!(ops.iter().any(|o| o == "handle 0x100b 0x0"), "the raw handle: {ops:?}");

            let ops = atomic_ops(op, false);
            assert!(!ops.iter().any(|o| o.starts_with("handle 0x100a")), "no typed handle: {ops:?}");
            assert_eq!(ops.iter().filter(|o| *o == name).count(), 1, "{ops:?}");
        }
    }

    #[test]
    fn scoped_reachability_witness() {
        let plain: Vec<u32> = Vec::new();
        let skip32 = per_lane_skip();
        let skip64 = per_lane_skip64();
        // `v_mbcnt_lo_u32_b32 v1, -1, 0`: crosses 32-lane halves so wave64>32 on a
        // wave32 host enters split-wave lowering and calls `own_bits::find`.
        let cross_half = [0xD765_0001u32, 193 | (128 << 9)];
        let mut saw_own_positive = false;
        for wave64 in [false, true] {
            let skip = if wave64 { &skip64 } else { &skip32 };
            let bodies: [(&str, &[u32]); 3] = [
                ("plain", &plain),
                ("per_lane_skip", skip),
                ("cross_half", &cross_half),
            ];
            for threads in [32u32, 64, 128] {
                for host_wave32 in [false, true] {
                    for (label, body) in bodies {
                        super::super::own_bits::FIND_HITS.set(0);
                        super::super::alike::FIND_HITS.set(0);
                        lower::rayquery::SYNTHETIC_HITS.set(0);
                        let was = lower::TEST_HOST_WAVE32.replace(Some(host_wave32));
                        let _ = build_cs_with(body, false, [threads, 1, 1], wave64, true);
                        lower::TEST_HOST_WAVE32.set(was);

                        let program = NativeProgram {
                            stage: HwStage::Cs,
                            wave64,
                            vgprs: 8,
                            layout: Vec::new(),
                            used: Vec::new(),
                            io: StageIo::Cs(ComputeIo { rsrc2: 0, threads: [threads, 1, 1] }),
                            code: Vec::new(),
                        };
                        let gate13 = super::super::by_hash::tag13_gate(&program, host_wave32);
                        let own_hits = super::super::own_bits::FIND_HITS.get();
                        let alike_hits = super::super::alike::FIND_HITS.get();
                        let syn_hits = lower::rayquery::SYNTHETIC_HITS.get();
                        assert!(
                            own_hits == 0 || gate13,
                            "own_bits ran without tag 13 gate ({label}, wave64={wave64}, threads={threads}, host32={host_wave32})"
                        );
                        if own_hits > 0 {
                            saw_own_positive = true;
                        }
                        assert_eq!(alike_hits, 0, "alike ran for unlisted shader");
                        assert_eq!(syn_hits, 0, "synthetic ran for unlisted shader");
                    }
                }
            }
        }
        assert!(saw_own_positive, "expected at least one wave64>32 on wave32-host case to run own_bits::find");
    }

    /// Reference CPU model of the console's f32 -> f16 conversion (RTZ or RTNE),
    /// as `Lower::f16_bits` emits it.
    fn ref_f16_bits(x: u32, rtz: bool) -> u32 {
        let sign = (x >> 16) & 0x8000;
        let a = x & 0x7FFF_FFFF;
        let infinity = 0x7F80_0000u32;
        if a > infinity {
            return sign | 0x7E00 | ((a >> 13) & 0x3FF);
        }
        if a == infinity {
            return sign | 0x7C00;
        }
        let min_normal = 0x3880_0000u32;
        if a < min_normal {
            let e = a >> 23;
            let s = 126u32.wrapping_sub(e).min(31);
            let mant = if e == 0 { 0 } else { (a & 0x7F_FFFF) | 0x80_0000 };
            let q = mant >> s;
            let den = if rtz {
                q
            } else {
                let s1 = s.wrapping_sub(1);
                let half = (mant >> s1) & 1;
                let below = (1u32 << s1).wrapping_sub(1);
                let rest = u32::from((mant & below) != 0);
                let lsb = q & 1;
                q + (half & (rest | lsb))
            };
            return sign | den;
        }
        let rebased = a.wrapping_sub(0x3800_0000);
        let normal = if rtz {
            rebased >> 13
        } else {
            let lsb = (rebased >> 13) & 1;
            (rebased.wrapping_add(0xFFF).wrapping_add(lsb)) >> 13
        };
        let big = if rtz { 0x7BFF } else { 0x7C00 };
        let r = if normal >= 0x7C00 { big } else { normal };
        sign | r
    }

    #[test]
    fn f16_literal_rounding_covers_every_exponent_and_half_mantissa() {
        for high in 0..(1u32 << 19) {
            for rest in [0, 1, 0xfff, 0x1000, 0x1001, 0x1fff] {
                let x = high << 13 | rest;
                for rtz in [false, true] {
                    let got = super::super::lower::half_literal(x, rtz);
                    assert_eq!(got, ref_f16_bits(x, rtz), "x={x:08x}, rtz={rtz}");
                }
            }
        }
    }

    #[test]
    fn f16_subnormal_ties_preserve_the_other_word_on_gpu() {
        // Each lane converts lane * 2^-25 to half (alternating ties).
        // Keep the high word through the partial write to v2.
        let shader = build_two_view_cs(&[
            0x1A << 25 | 1 << 17 | (128 + 2),
            vop1(1, 2, 255), 0xabcd_0000,
            vop1(0x06, 3, 256),
            host_float_tests::vop2(0x08, 3, 3, 255), 0x3300_0000,
            vop1(0x0a, 2, 259),
            0x38 << 26 | 0x1C << 18 | 1 << 12,
            0x80 << 24 | (8 >> 2) << 16 | 2 << 8 | 1,
        ]);
        let mut expected = [0; 128];
        for (i, dst) in expected[..32].iter_mut().enumerate() {
            let lane = i as u32;
            *dst = 0xabcd_0000 | (lane / 2 + u32::from(lane % 4 == 3));
        }
        check_two_views(&shader, &expected);
    }

    /// Both console f32 -> f16 roundings come out with the console's bits on every
    /// backend, the host's own conversion not being used: WARP's `fptrunc` rounds
    /// toward zero where NVIDIA's rounds to nearest, and NaN payloads are the host's
    /// choice there.
    #[test]
    fn a5_f32_to_f16_rtne_and_rtz_keep_the_console_bits_on_gpu() {
        // Cases covering zeros, subnormals, normals, ties, 65504, 65519,
        // 65520, 65536, 1e10, +/-Inf, qNaN.
        let edge_f32: &[u32] = &[
            0x0000_0000, // +0.0
            0x8000_0000, // -0.0
            0x0000_0001, // smallest f32 subnormal
            0x3300_0000, // 2^-25 (halfway to smallest f16 subnormal -> 0 RTNE, 0 RTZ)
            0x3380_0000, // 2^-24 (smallest f16 subnormal -> 1)
            0x33C0_0000, // 1.5 * 2^-24 (tie -> 2 RTNE, 1 RTZ)
            0x3400_0000, // 2^-23 (-> 2)
            0x387F_E000, // largest f16 subnormal (0x03FF)
            0x3880_0000, // smallest f16 normal (2^-14 -> 0x0400)
            0x3F80_0000, // +1.0
            0xBF80_0000, // -1.0
            0x3F80_1000, // 1.0 + 2^-12 (tie to even -> 0x3C00 RTNE, 0x3C00 RTZ)
            0x3F80_3000, // 1.0 + 3*2^-12 (tie to odd -> 0x3C02 RTNE, 0x3C01 RTZ)
            0x3EAA_AAAB, // 1/3
            0x477F_E000, // 65504.0 (max finite f16 -> 0x7BFF)
            0x477F_EF00, // 65519.0 (< 65520 -> 0x7BFF RTNE, 0x7BFF RTZ)
            0x477F_F000, // 65520.0 (midpoint -> 0x7C00 Inf RTNE, 0x7BFF RTZ)
            0x4780_0000, // 65536.0 (overflow -> 0x7C00 Inf RTNE, 0x7BFF RTZ)
            0x5015_02F9, // 1e10 (overflow)
            0xD015_02F9, // -1e10 (overflow)
            0x7F80_0000, // +Inf
            0xFF80_0000, // -Inf
            0x7FC0_0000, // +qNaN
            0xFFC0_0001, // -qNaN
        ];
        let cases: Vec<[u32; 4]> = edge_f32.iter().map(|&x| [x, 0, 0, 0]).collect();
        let mut mismatches = Vec::new();

        // 1. To nearest even: `v_cvt_f16_f32 v0, v1` (VOP1 opcode 0x00A).
        let rtne_shader = build_valu_cs(&[vop1(0x00A, 0, 256 + 1)]);
        validate_dxil(&rtne_shader.dxil, "v_cvt_f16_f32");
        run_cases(&rtne_shader, &cases, |backend, [x, ..], got| {
            let want = ref_f16_bits(x, false);
            if got != want {
                mismatches.push(format!("{backend} RTNE f16({x:#010x}): got {got:#06x}, want {want:#06x}"));
            }
        });

        // 2. Toward zero: `v_cvt_pkrtz_f16_f32 v0, v1, v1` (VOP2 opcode 0x2F), both halves.
        let rtz_shader = build_valu_cs(&[host_float_tests::vop2(0x2F, 0, 1, 256 + 1)]);
        validate_dxil(&rtz_shader.dxil, "v_cvt_pkrtz_f16_f32");
        run_cases(&rtz_shader, &cases, |backend, [x, ..], got| {
            let want = ref_f16_bits(x, true);
            let want = want | want << 16;
            if got != want {
                mismatches.push(format!("{backend} RTZ pk f16({x:#010x}): got {got:#010x}, want {want:#010x}"));
            }
        });
        assert!(mismatches.is_empty(), "f16 mismatches:\n{}", mismatches.join("\n"));
    }

    /// Inputs for the host's narrowing: every exponent of both signs, with
    /// the mantissas around a half's last place (ties to even and to odd,
    /// their neighbours), the largest, and quiet and signalling NaN payloads.
    fn narrow_cases() -> Vec<[u32; 4]> {
        let mut cases = Vec::new();
        for sign in [0, 0x8000_0000u32] {
            for e in (0..=255u32).step_by(3).chain([101, 102, 112, 113, 142, 143, 254, 255]) {
                for m in [0, 1, 0x0FFF, 0x1000, 0x1001, 0x3000, 0x7F_FFFF, 0x40_0000, 0x00_2000] {
                    cases.push([sign | e << 23 | m, 0, 0, 0]);
                }
            }
        }
        cases.sort_unstable();
        cases.dedup();
        cases
    }

    /// The probe counts every input: with round toward zero in the host
    /// conversion's place it must find differences outside NaNs, the least
    /// at 2^-25 + one f32 step (to nearest that rounds up to the least half
    /// subnormal, toward zero to 0), and none for NaNs.
    #[test]
    fn narrow_probe_counts_every_input_and_finds_a_wrong_rounding() {
        use super::super::narrow16::{self as n, NativeNarrow};
        let _one = super::super::host::GPU_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let dxil = n::probe_dxil_rtz();
        validate_dxil(&dxil, "narrow probe (rtz)");
        let host = match device(false) {
            Ok(host) => host,
            Err(e) => {
                eprintln!("no SM 6.6 hardware device ({e}); skipped");
                return;
            }
        };
        let words = super::super::host::probe_words(&host.device, &dxil, std::time::Duration::from_secs(20))
            .unwrap_or_else(|e| panic!("probe: {e}"));
        eprintln!("rtz probe: {words:08x?}");
        assert_eq!(words[n::PROBE_GROUPS_RAN], n::PROBE_GROUPS, "every group ran");
        assert_ne!(words[n::PROBE_MISMATCH], 0, "differences outside NaNs");
        assert_eq!(words[n::PROBE_NAN_MISMATCH], 0, "no NaN differences");
        assert_eq!(words[n::PROBE_FIRST_NAN], 0);
        let first = !words[n::PROBE_FIRST];
        assert_eq!(first, 0x3300_0001, "least differing input {first:#010x}");
        assert_ne!(ref_f16_bits(first, false), ref_f16_bits(first, true));
        assert_eq!(ref_f16_bits(first - 1, false), ref_f16_bits(first - 1, true));
        assert_eq!(n::NativeNarrow::from_probe(&words), NativeNarrow::Off);
        assert!(words[5..].iter().all(|&w| w == 0), "unused words stay zero");
    }

    /// The host's conversion where this device's probe allows it gives the
    /// console's bits ([`ref_f16_bits`]), declares native 16-bit operations
    /// and validates; toward zero, and with the mode off, the bits are made
    /// as before and nothing 16-bit is declared.
    #[test]
    fn native_narrow_keeps_the_console_bits_where_the_probe_allows_it() {
        use super::super::narrow16::{self as n, NativeNarrow, TEST_NATIVE_NARROW};
        let declared = |dxil: &[u8]| {
            let container = crate::Container::parse(dxil).unwrap();
            let sfi = container.part(crate::FourCC::SFI0).unwrap();
            u64::from_le_bytes(sfi.data.try_into().unwrap()) & 0x4_0000 != 0
        };
        let build = |mode: NativeNarrow| {
            let was = TEST_NATIVE_NARROW.replace(Some(mode));
            let rtne = build_valu_cs(&[vop1(0x00A, 0, 256 + 1)]);
            let rtz = build_valu_cs(&[host_float_tests::vop2(0x2F, 0, 1, 256 + 1)]);
            TEST_NATIVE_NARROW.set(was);
            (rtne, rtz)
        };
        let (off, off_rtz) = build(NativeNarrow::Off);
        assert!(!declared(&off.dxil) && !declared(&off_rtz.dxil));
        for mode in [NativeNarrow::Guarded, NativeNarrow::Plain] {
            let (rtne, rtz) = build(mode);
            validate_dxil(&rtne.dxil, "native v_cvt_f16_f32");
            assert!(declared(&rtne.dxil), "{mode:?} declares native 16-bit operations");
            assert!(!declared(&rtz.dxil), "toward zero stays on the bits");
            assert_eq!(rtz.dxil, off_rtz.dxil, "toward zero is unchanged");
            assert_ne!(rtne.dxil, off.dxil);
        }
        let _one = super::super::host::GPU_TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let host = match device(false) {
            Ok(host) => host,
            Err(e) => {
                eprintln!("no SM 6.6 hardware device ({e}); skipped");
                return;
            }
        };
        let start = std::time::Instant::now();
        let words = super::super::host::native_narrow_probe(&host.device, std::time::Duration::from_secs(20))
            .unwrap_or_else(|e| panic!("probe: {e}"));
        let allowed = n::NativeNarrow::from_probe(&words);
        eprintln!("probe: {words:08x?} in {:?}: {allowed:?}", start.elapsed());
        assert_eq!(words[n::PROBE_GROUPS_RAN], n::PROBE_GROUPS, "every group ran");
        let cases = narrow_cases();
        let mut mismatches = Vec::new();
        let modes: &[NativeNarrow] = match allowed {
            NativeNarrow::Plain => &[NativeNarrow::Plain, NativeNarrow::Guarded],
            NativeNarrow::Guarded => &[NativeNarrow::Guarded],
            NativeNarrow::Off => &[],
        };
        for &mode in modes {
            let (rtne, _) = build(mode);
            let got = run(&host, &rtne, &cases, None).unwrap_or_else(|e| panic!("{mode:?}: {e}"));
            for ([x, ..], got) in cases.iter().zip(got) {
                let want = ref_f16_bits(*x, false);
                if got != want {
                    mismatches.push(format!("{mode:?} f16({x:#010x}): got {got:#06x}, want {want:#06x}"));
                }
            }
        }
        assert!(mismatches.is_empty(), "{} mismatches:\n{}", mismatches.len(), mismatches.join("\n"));
    }

    #[test]
    fn a6_norm_quotient_nvidia_fma_and_w10_shift_exact() {
        // 1. Exhaustive CPU proof: double-word FMA is bit-exact for ALL w=1..=16, 0 <= a < 2^w - 1.
        for w in 1..=16u32 {
            let d = (1u32 << w) - 1;
            let inv = 1.0f64 / f64::from(d);
            let hi = inv as f32;
            let lo = (inv - f64::from(hi)) as f32;
            for a in 0..d {
                let fa = a as f32;
                let got = fa.mul_add(hi, fa * lo).to_bits();
                let want = super::nearest(a, d);
                assert_eq!(got, want, "FMA norm_quotient w={w} a={a}: got {got:#010x}, want {want:#010x}");
            }
        }
        // 2. Universal w=10 identity: floor(4 * a / 1023) == a >> 8 for all 0 <= a < 1023.
        for a in 0..1023u32 {
            assert_eq!((a * 4) / 1023, a >> 8, "w=10 shift identity failed at a={a}");
        }
        // 3. Live RTX 5080 hardware verification of NVIDIA FMA norm_quotient (hardware only;
        // WARP does not guarantee fused FMA for DXIL FMad).
        let _one = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let Ok(host) = device(false) else {
            return;
        };
        let prev_nv = lower::TEST_HOST_NVIDIA.replace(Some(true));
        for (format, bits, signed) in [
            (1u8, 8u32, false),
            (7, 16, false),
            (2, 8, true),
            (8, 16, true),
            (50, 10, false),
            (51, 10, true),
        ] {
            let shader = tbuffer_load_of_v1(0, format);
            if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
                let mut copy = shader.dxil.clone();
                v.validate(&mut copy)
                    .expect("NVIDIA FMA norm_quotient shader must validate");
            }
            let cases: Vec<[u32; 4]> = normalized_codes(bits).iter().map(|&a| [a, 0, 0, 0]).collect();
            let got = run(&host, &shader, &cases, None).expect("NVIDIA hardware run");
            for ([a, ..], got) in cases.iter().zip(got) {
                let (m, d, negative) = if signed {
                    let top = (1i32 << (bits - 1)) - 1;
                    let s = (((*a << (32 - bits)) as i32) >> (32 - bits)).max(-top);
                    (s.unsigned_abs(), top as u32, s < 0)
                } else {
                    (*a, (1u32 << bits) - 1, false)
                };
                let q = if m == d { 1.0f32.to_bits() } else { super::nearest(m, d) };
                let want = if negative { q | 0x8000_0000 } else { q };
                assert_eq!(got, want, "NVIDIA FMA {bits}-bit signed={signed} {a:#x}: got {got:#010x}, want {want:#010x}");
            }
        }
        lower::TEST_HOST_NVIDIA.set(prev_nv);
    }

    #[test]
    fn a1_s_buffer_load_vectorization_and_cached_listed_shift_i32() {
        // Construct a compute shader with a table SRV loaded via `s_buffer_load_dwordx4` and `x8`.
        // s_load_dwordx4 s[4:7], s[0:1], 0        (load SRV descriptor from table at offset 0)
        // s_buffer_load_dwordx4 s[8:11], s[4:7], 0  (SMEM op 0x0A)
        // s_buffer_load_dwordx8 s[12:19], s[4:7], 16 (SMEM op 0x0B)
        // v_mov_b32 v0, s8; ... sum into v0; buffer_store_dword v0 -> output UAV
        let smem_buf = |op: u32, sdata: u8, sbase: u8, offset: u32| -> [u32; 2] {
            [
                (0x3Du32 << 26) | (op << 18) | (u32::from(sdata) << 6) | u32::from(sbase >> 1),
                (125u32 << 25) | (offset & 0x1F_FFFF),
            ]
        };
        let mut words: Vec<u32> = vec![s_mov_b32(1, 0x80), s_mov_b32(3, 0x80)];
        // s_load_dwordx4 s[4:7], s[0:1], 0 (table 0, entry 0 -> SRV)
        words.extend_from_slice(&s_load_dwordx4(4, 0));
        // s_load_dwordx4 s[20:23], s[2:3], 0 (table 1, entry 0 -> UAV)
        words.extend_from_slice(&s_load_dwordx4(20, 2));
        // s_buffer_load_dwordx4 s[8:11], s[4:7], 0
        words.extend_from_slice(&smem_buf(0x0A, 8, 4, 0));
        // s_buffer_load_dwordx8 s[12:19], s[4:7], 16
        words.extend_from_slice(&smem_buf(0x0B, 12, 4, 16));
        // v0 = s8 + s9 + s10 + s11 + s12 + s15 + s19
        words.push(vop1(0x001, 0, 8));
        for s in [9u16, 10, 11, 12, 15, 19] {
            // v_add_nc_u32 v0, s<s>, v0 (VOP2 op 0x25)
            words.push((0x25u32 << 25) | u32::from(s));
        }
        words.extend_from_slice(&buffer_store_dword(0, 20, 0));
        words.push(S_ENDPGM);

        let native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 4,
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
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 2,
                    slot: 1,
                },
            ],
            used: vec![
                UsedResource {
                    kind: ResourceType::Srv,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 0,
                    slot: 0,
                },
                UsedResource {
                    kind: ResourceType::Uav,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 2,
                    slot: 1,
                },
            ],
            io: StageIo::Cs(ComputeIo { rsrc2: 4 << 1, threads: [1, 1, 1] }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
        let stage_io = io::raise(&p, &native).expect("io");
        let (lowered, ops) = super::super::shader::recording(|| {
            lower::lower(&lower::Parts {
                native: &native,
                p: &p,
                st: &st,
                io: &stage_io,
                res: &res,
                inputs: Vec::new(),
                outputs: Vec::new(),
                prims: Vec::new(),
                mesh_stride: 0,
            })
            .expect("lower")
        });
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = lowered.dxil.clone();
            v.validate(&mut copy)
                .expect("vectorized s_buffer_load + rawBufferLoad.i32 must pass DXIL validator");
        }
        // Pre-opt rawBufferLoad.i32 calls (straight-line cached handle + shift):
        // - SRV handle (1 t252) + SRV shift (1 t252, decoded from bits 28..29; 0 t253!), both reused by dwordx8
        // - dwordx4: 1x mask=15 (was 4x mask=1)
        // - dwordx8: 2x mask=15 (was 8x mask=1)
        // - UAV shift (1 t252, decoded from bits 28..29; 0 t253!) + UAV handle (1 t252)
        // Total = 7 pre-opt rawBufferLoad.i32 calls (0 rawBufferLoad.f32, 0 SLOT_SHIFTS)!
        let raw_i32 = ops.iter().filter(|o| *o == "rawBufferLoad.i32").count();
        let raw_f32 = ops.iter().filter(|o| *o == "rawBufferLoad.f32").count();
        assert_eq!(raw_f32, 0, "integer raw buffer loads must use rawBufferLoad.i32: {ops:?}");
        assert!(
            !lowered.root_srvs.contains(&super::super::SLOT_SHIFTS),
            "pure-table raw buffer shader must not declare SLOT_SHIFTS (t253): {:?}",
            lowered.root_srvs
        );
        assert_eq!(
            raw_i32, 7,
            "expected 7 pre-opt rawBufferLoad.i32 calls (1x4 + 2x4 + cached t252 handle/shift, 0 t253), got {raw_i32}: {ops:?}"
        );
    }

    #[test]
    fn a4_provably_finite_legacy_mul_and_const_max_min() {
        // 1. Provably-finite non-negative legacy_mul: UIToFP(v1) * UIToFP(v2) -> byte-exact plain fmul even at bits=0!
        // v_cvt_f32_u32 v3, v1; v_cvt_f32_u32 v4, v2; v_mul_legacy_f32 / v_mul_f32 v0, v3, v4
        let finite_legacy = [
            vop1(0x006, 3, 256 + 1),
            vop1(0x006, 4, 256 + 2),
            host_float_tests::vop2(0x07, 0, 4, 256 + 3),
        ];
        let finite_plain = [
            vop1(0x006, 3, 256 + 1),
            vop1(0x006, 4, 256 + 2),
            host_float_tests::vop2(0x08, 0, 4, 256 + 3), // v_mul_f32
        ];
        let d_legacy = host_float_tests::with_float_bits(0, || build_valu_cs(&finite_legacy).dxil);
        let d_plain = host_float_tests::with_float_bits(0, || build_valu_cs(&finite_plain).dxil);
        assert_eq!(d_legacy, d_plain, "UIToFP * UIToFP legacy_mul must emit identical DXIL to plain v_mul_f32");

        // 2. Provably-finite signed legacy_mul under bit 1: SIToFP(v1) * SIToFP(v2) keeps its
        // compares, as `-3 * 0` is -0 where the legacy product is +0
        // (`legacy_mul_of_zero_is_plus_zero_whatever_the_signs` runs it).
        let signed_legacy = [
            vop1(0x005, 3, 256 + 1),
            vop1(0x005, 4, 256 + 2),
            host_float_tests::vop2(0x07, 0, 4, 256 + 3),
        ];
        let signed_plain = [
            vop1(0x005, 3, 256 + 1),
            vop1(0x005, 4, 256 + 2),
            host_float_tests::vop2(0x08, 0, 4, 256 + 3),
        ];
        let ds_legacy = host_float_tests::with_float_bits(2, || build_valu_cs(&signed_legacy).dxil);
        let ds_plain = host_float_tests::with_float_bits(2, || build_valu_cs(&signed_plain).dxil);
        assert_ne!(ds_legacy, ds_plain, "SIToFP * SIToFP legacy_mul under bit 1 must not be a plain v_mul_f32");

        // 3. pow(0, 0) safety: `v_log_f32 v3, v2; v_mul_legacy_f32 v0, v1, v3`
        // log2(0) = -Inf (NOT provably finite!), so `0.0 * log2(0.0)` MUST return +0.0 (not NaN) even with bits=7!
        let pow_body = [
            vop1(0x027, 3, 256 + 2), // v_log_f32 v3, v2
            host_float_tests::vop2(0x07, 0, 3, 256 + 1), // v_mul_legacy_f32 v0, v1, v3
        ];
        let pow_cases = [[0.0f32.to_bits(), 0.0f32.to_bits(), 0, 0]];
        let res = host_float_tests::eval_shader(7, &pow_body, &pow_cases);
        for (backend, out) in res {
            assert_eq!(
                out[0],
                0.0f32.to_bits(),
                "{backend} pow(0,0) safety failed: 0 * log2(0) returned {:#010x}",
                out[0]
            );
        }

        // 4. Unconditional const max_min skip even at bits=0: `v_max_f32 v0, 1.0, v1`
        let max_const = [host_float_tests::vop2(0x10, 0, 1, 242)]; // 242 = 1.0 inline float
        let d0 = host_float_tests::with_float_bits(0, || build_valu_cs(&max_const).dxil);
        let d1 = host_float_tests::with_float_bits(1, || build_valu_cs(&max_const).dxil);
        assert_eq!(d0, d1, "nonzero-const v_max_f32 must skip -0/+0 fixup unconditionally even at bits=0");
    }

    #[test]
    fn a7_mbcnt_all_ones_fast_path_eliminates_countbits() {
        // v_mbcnt_lo_u32_b32 v0, -1, 0; v_mbcnt_hi_u32_b32 v0, -1, v0
        let body = [
            0xD765_0000u32,
            193 | (128 << 9),
            0xD766_0000u32,
            193 | ((256 + 0) << 9),
        ];
        for (wave64, threads) in [(false, 32u32), (true, 64)] {
            let (shader, ops) = super::super::shader::recording(|| {
                build_cs_with(&body, false, [threads, 1, 1], wave64, false)
            });
            if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
                let mut copy = shader.dxil.clone();
                v.validate(&mut copy).expect("mbcnt(-1) shader must validate");
            }
            assert!(
                !ops.iter().any(|o| o == "unaryBits.i32"),
                "v_mbcnt(-1) (wave64={wave64}) must not emit countbits (unaryBits.i32): {ops:?}"
            );
        }
        // Live RTX 5080 hardware execution check (WaveSize(32) compute shaders):
        // lane 0 has 0 bits below it -> v_mbcnt_lo(-1, 5) == 5, v_mbcnt_hi(-1, 7) == 7.
        let _one = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if let Ok(host) = device(false) {
            let lo_body = [0xD765_0000u32, 193 | ((128 + 5) << 9)];
            let lo_shader = build_cs_with(&lo_body, false, [32, 1, 1], false, false);
            let got = run(&host, &lo_shader, &[[0, 0, 0, 0]], None).expect("hardware mbcnt_lo");
            assert_eq!(got[0], 5, "hardware v_mbcnt_lo(-1, 5) on lane 0 must be 5");

            let hi_body = [0xD766_0000u32, 193 | ((128 + 7) << 9)];
            let hi_shader = build_cs_with(&hi_body, false, [32, 1, 1], false, false);
            let got = run(&host, &hi_shader, &[[0, 0, 0, 0]], None).expect("hardware mbcnt_hi");
            assert_eq!(got[0], 7, "hardware v_mbcnt_hi(-1, 7) on lane 0 must be 7");
        }
    }

    fn pixel_ops(words: &[u32]) -> Vec<String> {
        pixel_shader(words, None).1
    }

    fn pixel_shader(words: &[u32], attr: Option<crate::native::PsInput>) -> (Vec<i64>, Vec<String>) {
        let native = NativeProgram {
            stage: HwStage::Ps,
            wave64: false,
            vgprs: if attr.is_some() { 8 } else { 4 },
            layout: Vec::new(),
            used: Vec::new(),
            io: StageIo::Ps {
                inputs: attr.into_iter().collect(),
                input_addr: if attr.is_some() { 2 } else { 0 },
                db_shader_control: 0,
                cb_shader_mask: 0xf,
                patches: Vec::new(),
            },
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
        let stage_io = io::raise(&p, &native).expect("io");
        let target = super::super::container::SigElement {
            name: "SV_Target".into(),
            index: 0,
            kind: 16,
            comp: 9,
            interp: 0,
            row: Some(0),
            col: 0,
            cols: 4,
            usage: 15,
            half: false,
        };
        let inputs = attr.into_iter().map(|a| super::super::container::SigElement {
            name: "TEXCOORD".into(),
            index: 0,
            kind: 0,
            comp: 9,
            interp: if a.flat { 1 } else { 2 },
            row: Some(0),
            col: 0,
            cols: 1,
            usage: 0,
            half: false,
        }).collect();
        let (lowered, ops) = super::super::shader::recording(|| {
            lower::lower(&lower::Parts {
                native: &native,
                p: &p,
                st: &st,
                io: &stage_io,
                res: &res,
                inputs,
                outputs: vec![target],
                prims: Vec::new(),
                mesh_stride: 0,
            })
            .expect("lower")
        });
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = lowered.dxil.clone();
            v.validate(&mut copy).expect("pixel shader must validate");
        }
        (lowered.select_fallbacks, ops)
    }

    #[test]
    fn masked_interpolation_keeps_inactive_pixels() {
        // v0:v1 are perspective barycentrics. Only lane 2 updates v5. Restore
        // EXEC before export so every other lane must keep its old v5.
        let cases: &[(&str, &[u32], bool)] = &[
            ("flat", &[0xc816_0002], false), // mov v5, p0, attr0.x
            ("pair", &[0xc814_0000, 0xc815_0001], false),
            ("high", &[0xd742_0004, 0x0002_0000, 0xd75a_4005, 0x0412_0200], true),
            ("low", &[0xd742_0004, 0x0002_0000, 0xd75a_0005, 0x0412_0200], true),
        ];
        let mut lost = vec![];
        for &(name, interp, fp16) in cases {
            let input = crate::native::PsInput {
                usage: crate::native::Usage::Generic,
                row: 0, mask: 1, attr: 0, flat: name == "flat",
                fp16, pack2: false, row2: 0,
            };
            let emit = |old, masked| {
                let mut words = vec![vop1(1, 5, 255), old];
                if masked {
                    words.extend([
                        0xd765_0002, 193 | (128 << 9), // mbcnt_lo v2, -1, 0
                        v_cmp_eq_v0(2) | (2 << 9),
                        s_and_saveexec_vcc(20),
                    ]);
                }
                words.extend(interp);
                if masked {
                    words.push(s_or_exec(20));
                }
                words.extend([0xf800_180f, 0x0505_0505, S_ENDPGM]);
                pixel_shader(&words, Some(input)).0.contains(&i64::from(old))
            };
            let old = 0x3f80_1234;
            assert!(!emit(old, false), "{name}: full EXEC");
            if !emit(old, true) {
                lost.push(name);
            }
        }
        assert!(lost.is_empty(), "lost inactive values in {lost:?}");
    }

    #[test]
    fn pixel_mask_counts_and_computed_reads_share_a_wave32_half() {
        let words = [
            0xd765_0000, 193 | (128 << 9), // v_mbcnt_lo v0, -1, 0
            v_cmp_eq_v0(2),
            0x8700_7e6a, // s_and_b32 s0, vcc_lo, exec_lo
            0xbe81_1300, // s_ff1_i32_b32 s1, s0
            0xd760_0002, 0x300, // v_readlane_b32 s2, v0, s1
            0xbe83_0f00, // s_bcnt1_i32_b32 s3, s0
            0xd765_0001, 128 << 9, // v_mbcnt_lo v1, s0, 0
            vop1(1, 2, 2),
            vop1(1, 3, 3),
            0xf800_180f, 0x0302_0100, S_ENDPGM,
        ];
        let emit = |narrow| {
            let prev = lower::TEST_HOST_WAVE32.replace(Some(narrow));
            let ops = pixel_ops(&words);
            lower::TEST_HOST_WAVE32.set(prev);
            assert!(ops.iter().any(|op| op == "waveActiveBallot"), "{ops:?}");
            assert!(ops.iter().any(|op| op == "waveReadLaneAt.i32"), "{ops:?}");
            ops.iter().filter(|op| *op == "waveGetLaneIndex").count()
        };
        let narrow = emit(true);
        // Both the ballot at its definition and the shuffle at its use
        // need the half selector, in addition to the two prefixes.
        assert_eq!(emit(false), narrow + 2);
    }

    #[test]
    fn a7_quad_live_uses_quad_op_across_x_and_y() {
        // Pixel shader with `s_and_b32` + `s_cbranch_scc0` + `s_wqm_b32` that triggers `Atom::QuadLive`:
        let words: &[u32] = &[
            // v_cmp_eq_u32 vcc_lo, 0, v0
            v_cmp_eq_v0(0),
            // s_and_b32 s0, exec_lo, vcc_lo (SOP2 op 0x0E)
            0x8000_0000 | (0x0E << 23) | (0 << 16) | (106 << 8) | 126,
            // s_cbranch_scc0 +4 (SOPP op 0x04 -> skips s_wqm, v_mov, exp[2])
            0xBF84_0004,
            // s_wqm_b32 exec_lo, s0 (SOP1 op 0x09)
            0xBE80_0000 | (126 << 16) | (0x09 << 8) | 0,
            // v_mov_b32 v1, 1.0 (inline 242)
            vop1(0x001, 1, 242),
            // exp mrt0 v1, v1, v1, v1 done vm
            0xF800_180F,
            0x0101_0101,
            S_ENDPGM,
        ];
        let ops = pixel_ops(words);
        assert!(
            !ops.iter().any(|o| o == "quadReadLaneAt.i32"),
            "quad_live must not emit 4x quadReadLaneAt.i32: {ops:?}"
        );
        let quad_ops = ops.iter().filter(|o| *o == "quadOp.i32").count();
        assert_eq!(
            quad_ops, 2,
            "quad_live must emit exactly 2x quadOp.i32 (AcrossX + AcrossY), got {quad_ops}: {ops:?}"
        );
    }

    #[test]
    fn m1_dynamic_deferred_mesh_alloc_and_fallback() {
        let sop2 = |op: u32, sdst: u8, src0: u8, src1: u8| -> u32 {
            (2u32 << 30) | (op << 23) | (u32::from(sdst) << 16) | (u32::from(src1) << 8) | u32::from(src0)
        };
        let sopc = |op: u32, src0: u8, src1: u8| -> u32 {
            0xBF00_0000 | (op << 16) | (u32::from(src1) << 8) | u32::from(src0)
        };
        let lower_mesh = |verts_sgpr: u8, prims_sgpr: u8, unconditional: bool| -> (lower::Lowered, Vec<String>) {
            let words: &[u32] = &[
                // BB0 (idom, uniform across all 128 threads):
                // s_lshr_b32 s10, s3 (MergedWaveInfo), 24
                sop2(0x20, 10, 3, 128 + 24),
                // s_cmp_eq_u32 s10, 0
                sopc(0x06, 10, 128),
                // s_cbranch_scc0 +4 (waves 1..3 skip BB_alloc's 4 dwords)
                0xBF84_0004,
                // BB1 (BB_alloc, wave 0 only):
                // s_lshl_b32 s11, s<prims>, 12
                sop2(0x1E, 11, prims_sgpr, 128 + 12),
                // s_or_b32 s11, s11, s<verts>
                sop2(0x10, 11, 11, verts_sgpr),
                // s_mov_b32 m0 (124), s11
                s_mov_b32(124, 11),
                // s_sendmsg sendmsg(GS_ALLOC_REQ = 9)
                0xBF90_0009,
                // BB2 (exports):
                // v_mov_b32 v0, 0 (prim indices = 0,0,0)
                vop1(0x001, 0, 128),
                // v_mov_b32 v1, 1.0 (inline 242)
                vop1(0x001, 1, 242),
                // exp prim v0, off, off, off (target 20, en=1)
                0xF800_0141,
                0x0000_0000,
                // exp pos0 v1, v1, v1, v1 done (target 12, done=1, en=0xF)
                0xF800_08CF,
                0x0101_0101,
                S_ENDPGM,
            ];
            let words = if unconditional {
                let mut whole = words[3..7].to_vec(); // unconditional GS_ALLOC_REQ
                whole.extend([
                    0xd765_0000, 193 | (128 << 9), // mbcnt_lo
                    0xd766_0000, 193 | (256 << 9), // mbcnt_hi
                    0x3404_0082, // v2 = 4 * lane
                    0xd834_0000, 0x0000_0002, // LDS[v2] = v0
                    0xbf8a_0000, // s_barrier
                    0x3a04_04ff, 128, // v2 ^= 32 * 4
                    0xd8d8_0000, 0x0100_0002, // v1 = LDS[v2] from the other half
                    vop1(1, 0, 128),
                ]);
                whole.extend_from_slice(&words[9..]); // exports
                whole
            } else {
                words.to_vec()
            };
            let native = NativeProgram {
                stage: HwStage::Ms,
                wave64: unconditional,
                vgprs: 4,
                layout: vec![RootParam {
                    root: RootType::Constants,
                    table_offset_dwords: 0,
                    sgprs: 2,
                    base_register: 0,
                    user_data: 0,
                    slot: 0,
                }],
                used: Vec::new(),
                io: StageIo::Ms(crate::native::MeshIo {
                    outputs: Vec::new(),
                    clip_cntl: 0,
                    threads: if unconditional { 64 } else { 128 },
                    max_vertices: 128,
                    max_primitives: 128,
                    topology: 2,
                    lds_bytes: if unconditional { 256 } else { 0 },
                }),
                code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
            };
            let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
            let st = structure::structure(&p).expect("structure");
            let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
            let stage_io = io::raise(&p, &native).expect("io");
            let pos = super::super::container::SigElement {
                name: "SV_Position".into(),
                index: 0,
                kind: 3,
                comp: 9,
                interp: 0,
                row: Some(0),
                col: 0,
                cols: 4,
                usage: 15,
                half: false,
            };
            super::super::shader::recording(|| {
                lower::lower(&lower::Parts {
                    native: &native,
                    p: &p,
                    st: &st,
                    io: &stage_io,
                    res: &res,
                    inputs: Vec::new(),
                    outputs: vec![pos],
                    prims: Vec::new(),
                    mesh_stride: 0,
                })
                .expect("lower mesh")
            })
        };

        // An unconditional request does not replace the following LDS fence.
        let (whole, ops) = lower_mesh(8, 9, true);
        validate_dxil(&whole.dxil, "all-lane mesh alloc and LDS barrier");
        assert_eq!(ops.iter().filter(|op| *op == "barrier").count(), 1);

        // 1. Uniform user-data counts (s8, s9): M1 activates -> deferred dynamic SetMeshOutputCounts!
        let (dyn_mesh, dyn_ops) = lower_mesh(8, 9, false);
        validate_dxil(&dyn_mesh.dxil, "M1 dynamic deferred mesh shader must pass DXIL validator");
        let cbuf_pos = dyn_ops
            .iter()
            .position(|o| o == "cbufferLoadLegacy.i32")
            .expect("user-data cbuffer load");
        let counts_pos = dyn_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("setMeshOutputCounts");
        let emit_pos = dyn_ops
            .iter()
            .position(|o| o == "emitIndices")
            .expect("emitIndices");
        assert!(
            counts_pos > cbuf_pos,
            "M1 must defer setMeshOutputCounts until after user-data counts are loaded: {dyn_ops:?}"
        );
        assert!(
            emit_pos > counts_pos,
            "emitIndices must follow dynamic setMeshOutputCounts: {dyn_ops:?}"
        );
        // Dynamic counts emit two UMin clamps (`binary.i32`) before `setMeshOutputCounts`.
        let umins_before = dyn_ops[..counts_pos]
            .iter()
            .filter(|o| *o == "binary.i32")
            .count();
        assert_eq!(
            umins_before, 2,
            "M1 must clamp dynamic out_v and out_p against declared maxima before setMeshOutputCounts: {dyn_ops:?}"
        );

        // 2. Non-uniform count (`s3` MergedWaveInfo): M1 MUST reject and fall back to static prologue!
        let (fb_mesh, fb_ops) = lower_mesh(3, 9, false);
        validate_dxil(&fb_mesh.dxil, "M1 fallback mesh shader must pass DXIL validator");
        let fb_counts = fb_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("fallback setMeshOutputCounts");
        let fb_umins_before = fb_ops[..fb_counts]
            .iter()
            .filter(|o| *o == "binary.i32")
            .count();
        assert_eq!(
            fb_umins_before, 0,
            "non-uniform MergedWaveInfo count must fall back to static mesh_prologue: {fb_ops:?}"
        );
    }

    #[test]
    fn m1_mesh_alloc_oob_phase_b_and_lds_broadcast() {
        let sop1 = |op: u32, sdst: u8, src0: u8| -> u32 {
            0xBE80_0000 | (u32::from(sdst) << 16) | (op << 8) | u32::from(src0)
        };
        let sop2 = |op: u32, sdst: u8, src0: u8, src1: u8| -> u32 {
            (2u32 << 30)
                | (op << 23)
                | (u32::from(sdst) << 16)
                | (u32::from(src1) << 8)
                | u32::from(src0)
        };
        let sopk = |op: u32, sdst: u8, imm: u16| -> u32 {
            (0xBu32 << 28) | (op << 23) | (u32::from(sdst) << 16) | u32::from(imm)
        };
        let sopc = |op: u32, src0: u8, src1: u8| -> u32 {
            0xBF00_0000 | (op << 16) | (u32::from(src1) << 8) | u32::from(src0)
        };
        let sopp = |op: u32, imm: u16| -> u32 { 0xBF80_0000 | (op << 16) | u32::from(imm) };
        let vopc = |op: u32, vsrc1: u8, src0: u16| -> u32 {
            0x7C00_0000 | (op << 17) | (u32::from(vsrc1) << 9) | (u32::from(src0) & 0x1FF)
        };
        let vop3 = |op: u32, vdst: u8, src0: u16, src1: u16, src2: u16| -> [u32; 2] {
            [
                0xD400_0000 | (op << 16) | u32::from(vdst),
                (u32::from(src2) << 18) | (u32::from(src1) << 9) | u32::from(src0),
            ]
        };

        enum Counts { Raw, Masked, Aligned(u8) }
        let lower_title_mesh = |non_uniform_counts: bool, guarded_count: bool, counts: Counts| -> (lower::Lowered, Vec<String>) {
            let mut w: Vec<u32> = Vec::new();
            // Compute flat thread ID in v0 (the title's wave64 pattern):
            //   s_bfe_u32 s10, s3 (MergedWaveInfo), (4 << 16) | 24
            //   v_mbcnt_lo_u32_b32 v0, -1, 0
            //   v_mbcnt_hi_u32_b32 v0, -1, v0
            //   v_lshl_add_u32 v0, s10, 6, v0
            w.push(sop2(0x27, 10, 3, 0xFF));
            w.push((4u32 << 16) | 24);
            w.extend(vop3(0x365, 0, 193, 128, 0));
            w.extend(vop3(0x366, 0, 193, 256, 0));
            w.extend(vop3(0x346, 0, 10, 128 + 6, 256));
            // v1 = 1.0 (vertex pos), v3 = 0 (prim indices)
            w.push(vop1(0x001, 1, 242));
            w.push(vop1(0x001, 3, 128));
            // Read MeshGroup (v5) via v_readfirstlane_b32 s12, v5 (the title's pattern).
            w.push(vop1(0x002, 12, 256 + 5));
            if non_uniform_counts {
                // Multi-instance style: count cone touches v0 (flat) via v_readfirstlane_b32.
                w.extend(vop3(0x125, 2, 256, 8, 0)); // v_add_nc_u32 v2, v0, s8
                w.push(vop1(0x002, 22, 256 + 2)); // v_readfirstlane_b32 s22, v2
                w.push(s_mov_b32(28, 9));
            } else {
                // As the title has it: counts derived from MeshGroup (v5) + user data (s8, s9).
                w.push(sop2(0x10, 22, 8, 12)); // s_or_b32 s22, s8, s12
                w.push(s_mov_b32(28, 9));
            }
            match counts {
                Counts::Raw => {}
                Counts::Masked => {
                    for reg in [22, 28] {
                        w.push(sop2(0x0e, reg, reg, 0xff));
                        w.push(0x7f);
                    }
                }
                Counts::Aligned(shift) => {
                    // min(s22, 128 >> s9) << shift, copied into both fields.
                    w.push(sop2(0x20, 13, 0xff, 9));
                    w.push(128);
                    w.push(sop2(7, 22, 22, 13));
                    w.push(sop2(0x1e, 22, 22, shift));
                    w.push(s_mov_b32(28, 22));
                }
            }
            // The title's BB_idom `oob` check + (1, 1) workaround + `tid == 0` guard:
            //   s_cmp_eq_u32 s22, 0; s_movk_i32 s14, 128; s_cselect_b64 s[0:1], EXEC, 0
            //   s_cmp_eq_u32 s28, 0; s_cselect_b64 s[2:3], EXEC, 0
            //   s_cmp_lt_u32 s14, s22; s_cselect_b64 s[4:5], EXEC, 0
            //   s_cmp_lt_u32 s14, s28; s_cselect_b64 s[6:7], EXEC, 0
            w.push(sopc(0x06, 22, 128));
            w.push(sopk(0x00, 14, 128));
            w.push(sop2(0x0B, 0, 126, 128));
            w.push(sopc(0x06, 28, 128));
            w.push(sop2(0x0B, 2, 126, 128));
            w.push(sopc(0x0A, 14, 22));
            w.push(sop2(0x0B, 4, 126, 128));
            w.push(sopc(0x0A, 14, 28));
            w.push(sop2(0x0B, 6, 126, 128));
            // Combine masks -> v_cndmask_b32 -> v_readfirstlane_b32 -> s[2:3] = oob ? EXEC : 0
            w.push(sop2(0x11, 0, 0, 2)); // s_or_b64 s[0:1], s[0:1], s[2:3]
            w.push(sop2(0x11, 2, 4, 6)); // s_or_b64 s[2:3], s[4:5], s[6:7]
            w.push(sop2(0x11, 0, 2, 0)); // s_or_b64 s[0:1], s[2:3], s[0:1]
            w.extend(vop3(0x101, 6, 128, 129, 0)); // v_cndmask_b32 v6, 0, 1, s[0:1]
            w.push(vop1(0x002, 0, 256 + 6)); // v_readfirstlane_b32 s0, v6
            w.push(sop2(0x0E, 0, 129, 0)); // s_and_b32 s0, 1, s0
            w.push(sopc(0x06, 0, 129)); // s_cmp_eq_u32 s0, 1
            w.push(sop1(0x04, 0, 126)); // s_mov_b64 s[0:1], EXEC
            w.push(sop2(0x0B, 2, 126, 128)); // s_cselect_b64 s[2:3], EXEC, 0
            w.extend(vop3(0x101, 6, 22, 129, 2)); // v_cndmask_b32 v6, s22, 1, s[2:3]
            w.extend(vop3(0x101, 7, 28, 129, 2)); // v_cndmask_b32 v7, s28, 1, s[2:3]
            w.push(sop2(0x13, 4, 2, 193)); // s_xor_b64 s[4:5], s[2:3], -1
            w.push(vop1(0x002, 6, 256 + 6)); // v_readfirstlane_b32 s6, v6
            w.push(vop1(0x002, 7, 256 + 7)); // v_readfirstlane_b32 s7, v7
            w.push(vopc(0xD2, 0, 128)); // v_cmpx_eq_u32 0, v0
            let br_skip_alloc = w.len();
            w.push(sopp(0x08, 0)); // s_cbranch_execz BB_join (patched below)

            // The title's BB_alloc 6-inst template:
            w.push(sop2(0x1E, 7, 7, 128 + 12)); // s_lshl_b32 s7, s7, 12
            w.push(sop2(0x15, 106, 126, 2)); // s_andn2_b64 vcc, EXEC, s[2:3]
            w.push(sop2(0x10, 6, 7, 6)); // s_or_b32 s6, s7, s6
            w.push(s_mov_b32(124, 6)); // s_mov_b32 m0, s6
            w.push(sopp(0x10, 9)); // s_sendmsg GS_ALLOC_REQ (9)
            let br_skip_oob = w.len();
            w.push(sopp(0x07, 0)); // s_cbranch_vccnz BB_join (patched below)

            // The title's BB_oob (tid == 0 && oob):
            w.push(sopp(0x0A, 0)); // s_barrier
            w.push(vop1(0x038, 6, 129)); // v_bfrev_b32 v6, 1 -> 0x80000000
            w.extend([0xF800_08C0, 0x0000_0000]); // exp pos0 off, done
            w.extend([0xF800_0941, 0x0000_0006]); // exp prim v6, done

            // The title's BB_join (BB_real prim guard):
            let bb_join = w.len();
            w.push(sop1(0x04, 126, 0)); // s_mov_b64 EXEC, s[0:1]
            w.push(sopp(0x0A, 0)); // s_barrier
            if guarded_count {
                // Only thread zero receives s28. After EXEC is restored,
                // all other threads still compare against zero.
                w.push(vop1(1, 4, 128));
                w.push(vopc(0xC2, 0, 128));
                w.push(s_and_saveexec_vcc64(10));
                w.push(vop1(1, 4, 28));
                w.push(s_or_exec64(10));
                w.push(vopc(0xC4, 0, 256 + 4));
            } else {
                w.push(vopc(0xC4, 0, 28)); // v_cmp_gt_u32 vcc, s28, v0
            }
            w.push(sop2(0x0F, 0, 106, 4)); // s_and_b64 s[0:1], vcc, s[4:5]
            w.push(sop1(0x24, 6, 0)); // s_and_saveexec_b64 s[6:7], s[0:1]
            let br_skip_prim = w.len();
            w.push(sopp(0x08, 0)); // s_cbranch_execz BB_vert_chk (patched below)

            // BB_real prim export:
            w.extend([0xF800_0941, 0x0000_0003]); // exp prim v3, done

            // BB_vert_chk (BB_real vert guard):
            let bb_vert_chk = w.len();
            w.push(sop1(0x04, 126, 6)); // s_mov_b64 EXEC, s[6:7]
            w.push(vopc(0xC4, 0, 22)); // v_cmp_gt_u32 vcc, s22, v0
            w.push(sop2(0x0F, 0, 106, 4)); // s_and_b64 s[0:1], vcc, s[4:5]
            w.push(sop1(0x24, 0, 0)); // s_and_saveexec_b64 s[0:1], s[0:1]
            let br_skip_vert = w.len();
            w.push(sopp(0x08, 0)); // s_cbranch_execz BB_end (patched below)

            // BB_real vert export:
            w.extend([0xF800_08CF, 0x0101_0101]); // exp pos0 v1, v1, v1, v1, done

            // BB_end:
            let bb_end = w.len();
            w.push(S_ENDPGM);

            // Patch relative dword branch targets.
            let patch = |words: &mut [u32], at: usize, target: usize| {
                let rel = (target as isize - (at as isize + 1)) as i16 as u16;
                words[at] = (words[at] & 0xFFFF_0000) | u32::from(rel);
            };
            patch(&mut w, br_skip_alloc, bb_join);
            patch(&mut w, br_skip_oob, bb_join);
            patch(&mut w, br_skip_prim, bb_vert_chk);
            patch(&mut w, br_skip_vert, bb_end);

            let native = NativeProgram {
                stage: HwStage::Ms,
                wave64: true,
                vgprs: 8,
                layout: vec![RootParam {
                    root: RootType::Constants,
                    table_offset_dwords: 0,
                    sgprs: 2,
                    base_register: 0,
                    user_data: 0,
                    slot: 0,
                }],
                used: Vec::new(),
                io: StageIo::Ms(crate::native::MeshIo {
                    outputs: Vec::new(),
                    clip_cntl: 0,
                    threads: 128,
                    max_vertices: 128,
                    max_primitives: 128,
                    topology: 2,
                    lds_bytes: 0,
                }),
                code: w.iter().flat_map(|x| x.to_le_bytes()).collect(),
            };
            let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
            let st = structure::structure(&p).expect("structure");
            let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
            let stage_io = io::raise(&p, &native).expect("io");
            let pos = super::super::container::SigElement {
                name: "SV_Position".into(),
                index: 0,
                kind: 3,
                comp: 9,
                interp: 0,
                row: Some(0),
                col: 0,
                cols: 4,
                usage: 15,
                half: false,
            };
            super::super::shader::recording(|| {
                lower::lower(&lower::Parts {
                    native: &native,
                    p: &p,
                    st: &st,
                    io: &stage_io,
                    res: &res,
                    inputs: Vec::new(),
                    outputs: vec![pos],
                    prims: Vec::new(),
                    mesh_stride: 128,
                })
                .expect("lower the title's mesh")
            })
        };

        // 1. The title's mesh shader: pure group-uniform counts via MeshGroup (v5) +
        //    user data + v_cndmask_b32/v_readfirstlane_b32 `oob` (1,1)->(0,0) + Phase B!
        let (std_mesh, std_ops) = lower_title_mesh(false, false, Counts::Masked);
        validate_dxil(&std_mesh.dxil, "M1 standard mesh shader must pass DXIL validator");
        let std_cbuf = std_ops
            .iter()
            .position(|o| o == "cbufferLoadLegacy.i32")
            .expect("user-data cbuffer load");
        let std_counts = std_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("setMeshOutputCounts");
        assert!(
            std_counts > std_cbuf,
            "M1 must defer setMeshOutputCounts after user-data & compute: {std_ops:?}"
        );
        let std_umins_before = std_ops[..std_counts]
            .iter()
            .filter(|o| *o == "binary.i32")
            .count();
        assert!(
            std_umins_before >= 2,
            "M1 must clamp dynamic out_v/out_p before setMeshOutputCounts: {std_ops:?}"
        );
        assert!(
            !std_ops.iter().any(|o| o == "barrier"),
            "Pure uniform M1 must not emit an LDS broadcast barrier: {std_ops:?}"
        );
        let std_emits = std_ops.iter().filter(|o| *o == "emitIndices").count();
        assert_eq!(
            std_emits, 2,
            "Phase B must omit Phase-A pre-init emitIndices (leaving only BB_oob + BB_real): {std_ops:?}"
        );

        // A high bit of the vertex operand could raise the packed primitive
        // count above the operand used in the export comparison.
        let (wide, ops) = lower_title_mesh(false, false, Counts::Raw);
        validate_dxil(&wide.dxil, "unbounded mesh inputs");
        assert_eq!(ops.iter().filter(|o| *o == "emitIndices").count(), 3);

        for (shift, expected) in [(9, 2), (8, 3)] {
            let (shader, ops) = lower_title_mesh(false, false, Counts::Aligned(shift));
            validate_dxil(&shader.dxil, "variable instance size");
            assert_eq!(ops.iter().filter(|o| *o == "emitIndices").count(), expected);
        }

        let (masked, ops) = lower_title_mesh(false, true, Counts::Masked);
        validate_dxil(&masked.dxil, "masked count must still produce valid mesh DXIL");
        assert_eq!(
            ops.iter().filter(|o| *o == "emitIndices").count(), 3,
            "a masked count move cannot prove complete primitive coverage: {ops:?}"
        );

        // 2. Multi-instance mesh shader: non-uniform `flat`-derived count cone
        //    with `tid == 0` guard -> M1 activates via Thread-0 LDS Broadcast + Phase A!
        let (inst_mesh, inst_ops) = lower_title_mesh(true, false, Counts::Raw);
        validate_dxil(&inst_mesh.dxil, "M1 LDS-broadcast mesh shader must pass DXIL validator");
        let inst_barrier = inst_ops
            .iter()
            .position(|o| o == "barrier")
            .expect("LDS broadcast barrier before setMeshOutputCounts");
        let inst_counts = inst_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("setMeshOutputCounts");
        assert!(
            inst_barrier < inst_counts,
            "Thread-0 LDS broadcast barrier must precede setMeshOutputCounts: {inst_ops:?}"
        );
        let inst_emits = inst_ops.iter().filter(|o| *o == "emitIndices").count();
        assert_eq!(
            inst_emits, 3,
            "LDS-broadcast M1 must keep Phase-A emitIndices pre-init (Phase A + BB_oob + BB_real): {inst_ops:?}"
        );
    }

    #[test]
    fn s1a_memory_urem_sunk_and_raw_load_i32() {
        // Compute shader with `global_load_dword v0, v[1:2], off` (routes through `Lower::memory()`).
        let words: &[u32] = &[
            // v_mov_b32 v1, s0; v_mov_b32 v2, s1
            vop1(0x001, 1, 0),
            vop1(0x001, 2, 1),
            // global_load_dword v0, v[1:2], off (Encoding::Global, op 0x0C, saddr=NULL=125)
            (0x37u32 << 26) | (0x0C << 18) | (2 << 14),
            (125u32 << 16) | 1,
            // Store result to UAV in table at s[2:3]
            s_mov_b32(3, 0x80),
            s_load_dwordx4(4, 2)[0],
            s_load_dwordx4(4, 2)[1],
            buffer_store_dword(0, 4, 0)[0],
            buffer_store_dword(0, 4, 0)[1],
            S_ENDPGM,
        ];
        let native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 4,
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
                user_data: 2,
                slot: 1,
            }],
            io: StageIo::Cs(ComputeIo { rsrc2: 4 << 1, threads: [1, 1, 1] }),
            code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
        let st = structure::structure(&p).expect("structure");
        let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
        let stage_io = io::raise(&p, &native).expect("io");
        let (lowered, ops) = super::super::shader::recording(|| {
            lower::lower(&lower::Parts {
                native: &native,
                p: &p,
                st: &st,
                io: &stage_io,
                res: &res,
                inputs: Vec::new(),
                outputs: Vec::new(),
                prims: Vec::new(),
                mesh_stride: 0,
            })
            .expect("lower memory shader")
        });
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = lowered.dxil.clone();
            v.validate(&mut copy)
                .expect("S1a sunk-URem memory() shader must pass DXIL validator");
        }
        assert!(
            !ops.iter().any(|o| o == "rawBufferLoad.f32"),
            "memory() directory and data loads must use rawBufferLoad.i32: {ops:?}"
        );
        assert!(
            ops.iter().any(|o| o == "rawBufferLoad.i32")
                && ops.iter().any(|o| o == "rawBufferStore.i32"),
            "expected rawBufferLoad.i32 and fault rawBufferStore.i32: {ops:?}"
        );
    }

    #[test]
    fn s3_shifted_and_umin_elision_small_vs_dynamic_offsets() {
        let lower_with_soffset = |soffset: u8| -> (lower::Lowered, Vec<String>) {
            // s_buffer_load_dword s16, s[8:11], soffset + 16 (SMEM op 0x08)
            let smem_load = [
                (0x3Du32 << 26) | (0x08 << 18) | (16u32 << 6) | (8u32 >> 1),
                (u32::from(soffset) << 25) | 16,
            ];
            let mut words: Vec<u32> = vec![s_mov_b32(1, 0x80), s_mov_b32(3, 0x80)];
            words.extend_from_slice(&s_load_dwordx4(8, 0));
            words.extend_from_slice(&s_load_dwordx4(12, 2));
            words.extend_from_slice(&smem_load);
            words.push(vop1(0x001, 0, 16));
            words.extend_from_slice(&buffer_store_dword(0, 12, 0));
            words.push(S_ENDPGM);
            let native = NativeProgram {
                stage: HwStage::Cs,
                wave64: false,
                vgprs: 2,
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
                        root: RootType::Table,
                        table_offset_dwords: 0,
                        sgprs: 1,
                        base_register: 0,
                        user_data: 2,
                        slot: 1,
                    },
                    RootParam {
                        root: RootType::Constants,
                        table_offset_dwords: 0,
                        sgprs: 1,
                        base_register: 0,
                        user_data: 4,
                        slot: 2,
                    },
                ],
                used: vec![
                    UsedResource {
                        kind: ResourceType::Srv,
                        root: RootType::Table,
                        table_offset_dwords: 0,
                        lower_bound: 0,
                        stride: 0,
                        dwords: 4,
                        user_data: 0,
                        slot: 0,
                    },
                    UsedResource {
                        kind: ResourceType::Uav,
                        root: RootType::Table,
                        table_offset_dwords: 0,
                        lower_bound: 0,
                        stride: 0,
                        dwords: 4,
                        user_data: 2,
                        slot: 1,
                    },
                ],
                io: StageIo::Cs(ComputeIo { rsrc2: 5 << 1, threads: [1, 1, 1] }),
                code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
            };
            let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
            let st = structure::structure(&p).expect("structure");
            let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
            let stage_io = io::raise(&p, &native).expect("io");
            super::super::shader::recording(|| {
                lower::lower(&lower::Parts {
                    native: &native,
                    p: &p,
                    st: &st,
                    io: &stage_io,
                    res: &res,
                    inputs: Vec::new(),
                    outputs: Vec::new(),
                    prims: Vec::new(),
                    mesh_stride: 0,
                })
                .expect("lower")
            })
        };

        let _limit = VIEW_LIMIT_LOCK.read().unwrap_or_else(|e| e.into_inner());
        // Constant small offset (16 <= 0xffc0, soffset = NULL = 125):
        // omits BOTH `shifted()` wrap check AND `UMin(0x7fff_ffc0)` on the SRV load!
        let (small, small_ops) = lower_with_soffset(125);
        // Dynamic unproven offset (soffset = s4 user constant):
        // preserves BOTH `shifted()` wrap check AND `UMin(0x7fff_ffc0)` Blackwell hang guard!
        let (dyn_s, dyn_ops) = lower_with_soffset(4);
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut c1 = small.dxil.clone();
            v.validate(&mut c1).expect("S3 small-offset shader must validate");
            let mut c2 = dyn_s.dxil.clone();
            v.validate(&mut c2).expect("S3 dynamic-offset shader must validate");
        }
        let small_umins = small_ops.iter().filter(|o| *o == "binary.i32").count();
        let dyn_umins = dyn_ops.iter().filter(|o| *o == "binary.i32").count();
        assert_eq!(
            dyn_umins,
            small_umins + 1,
            "small constant offset must omit UMin(0x7fffffc0) while dynamic offset keeps it (small={small_umins}, dyn={dyn_umins})"
        );
    }

    /// `v_mul_legacy_f32` gives +0 whenever a factor is ±0, whatever the sign of the
    /// other, with every `LARP_HOST_FLOAT` bit: a plain product would give -0 for a
    /// negative factor times +0, or a positive one times -0, which a later reciprocal,
    /// `sign` or `< 0` tells apart.
    #[test]
    fn legacy_mul_of_zero_is_plus_zero_whatever_the_signs() {
        let (p0, n0) = (0.0f32.to_bits(), (-0.0f32).to_bits());
        let neg3 = (-3i32) as u32;
        // Both factors finite: `v_cvt_f32_i32` of `v1` and of `v2`.
        let finite_both = [
            vop1(0x005, 3, 256 + 1),
            vop1(0x005, 4, 256 + 2),
            host_float_tests::vop2(0x07, 0, 4, 256 + 3), // v_mul_legacy_f32 v0, v3, v4
        ];
        let finite_both_cases = [[neg3, 0, 0, 0], [3, 0, 0, 0], [0, neg3, 0, 0], [neg3, 2, 0, 0]];
        let finite_both_want = [p0, p0, p0, (-6.0f32).to_bits()];
        // One factor finite (`v_cvt_f32_i32 v1`), the other the raw bits of `v2`.
        let finite_one = [
            vop1(0x005, 3, 256 + 1),
            host_float_tests::vop2(0x07, 0, 2, 256 + 3), // v_mul_legacy_f32 v0, v3, v2
        ];
        let finite_one_cases = [
            [neg3, p0, 0, 0],
            [5, n0, 0, 0],
            [neg3, n0, 0, 0],
            [0, f32::NEG_INFINITY.to_bits(), 0, 0],
            [5, 3.0f32.to_bits(), 0, 0],
        ];
        let finite_one_want = [p0, p0, p0, p0, 15.0f32.to_bits()];
        // A nonzero constant factor (inline -2.0) times the raw bits of `v2`.
        let constant = [host_float_tests::vop2(0x07, 0, 2, 245)]; // v_mul_legacy_f32 v0, -2.0, v2
        let constant_cases = [[0, p0, 0, 0], [0, n0, 0, 0], [0, 3.0f32.to_bits(), 0, 0]];
        let constant_want = [p0, p0, (-6.0f32).to_bits()];
        for bits in [0, 2, 7] {
            for (what, body, cases, want) in [
                ("finite * finite", &finite_both[..], &finite_both_cases[..], &finite_both_want[..]),
                ("finite * any", &finite_one[..], &finite_one_cases[..], &finite_one_want[..]),
                ("-2.0 * any", &constant[..], &constant_cases[..], &constant_want[..]),
            ] {
                for (backend, got) in host_float_tests::eval_shader(bits, body, cases) {
                    for ((case, &g), &w) in cases.iter().zip(&got).zip(want) {
                        assert_eq!(
                            g, w,
                            "{backend} LARP_HOST_FLOAT={bits} {what} {case:x?}: got {g:#010x}, want {w:#010x}"
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn s5_raw_buffer_load_i32_and_finite_legacy_mul() {
        // 1. legacy_mul of `v_cvt_f32_i32 v3, v1` (provably finite) and `v2` (unproven
        // dynamic, may be Inf/NaN/0). A finite factor alone drops neither compare (the
        // other's zero sets the sign of a plain product), so bit 1 of `LARP_HOST_FLOAT`
        // leaves the DXIL as it is.
        let body = [
            vop1(0x005, 3, 256 + 1), // v_cvt_f32_i32 v3, v1
            host_float_tests::vop2(0x07, 0, 2, 256 + 3), // v_mul_legacy_f32 v0, v3, v2
        ];
        let d0 = host_float_tests::with_float_bits(0, || build_valu_cs(&body).dxil);
        let d2 = host_float_tests::with_float_bits(2, || build_valu_cs(&body).dxil);
        assert_eq!(d0, d2, "a finite factor alone must not change legacy_mul under bit 1");
        // Hardware/WARP bit-exactness on edge cases (0 * Inf == +0.0, 0 * NaN == +0.0, 5 * 0 == +0.0, 5 * 3 == 15):
        let cases = [
            [0u32, f32::INFINITY.to_bits(), 0, 0],
            [0u32, f32::NEG_INFINITY.to_bits(), 0, 0],
            [0u32, 0x7FC0_0000, 0, 0],
            [5u32, 0.0f32.to_bits(), 0, 0],
            [5u32, 3.0f32.to_bits(), 0, 0],
            [5u32, f32::INFINITY.to_bits(), 0, 0],
        ];
        let expected = [
            0.0f32.to_bits(),
            0.0f32.to_bits(),
            0.0f32.to_bits(),
            0.0f32.to_bits(),
            15.0f32.to_bits(),
            f32::INFINITY.to_bits(),
        ];
        for (backend, got) in host_float_tests::eval_shader(2, &body, &cases) {
            for (idx, (&g, &want)) in got.iter().zip(&expected).enumerate() {
                assert_eq!(
                    g, want,
                    "{backend} finite legacy_mul case {idx} mismatch: got {g:#010x}, want {want:#010x}"
                );
            }
        }

        // 2. `rawBufferLoad.i32` (`ResRet.i32`) DXIL validation + live GPU execution:
        let (shader, ops) = super::super::shader::recording(|| build_valu_cs(&[vop1(0x001, 0, 256 + 1)]));
        if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
            let mut copy = shader.dxil.clone();
            v.validate(&mut copy)
                .expect("rawBufferLoad.i32 shader must pass DXIL validator");
        }
        assert!(
            ops.iter().any(|o| o == "rawBufferLoad.i32")
                && !ops.iter().any(|o| o == "rawBufferLoad.f32"),
            "buffer_load_dwordx4 must lower to rawBufferLoad.i32: {ops:?}"
        );
        let _one = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if let Ok(host) = device(false) {
            let pattern = [0xDEADBEEFu32, 0x7FC0_0001, 0x8000_0000, 0x1234_5678];
            let got = run(&host, &shader, &[pattern], None).expect("hardware rawBufferLoad.i32");
            assert_eq!(
                got[0], pattern[0],
                "hardware rawBufferLoad.i32 must preserve exact raw integer bits"
            );
        }
    }

    #[test]
    fn p3c1_t252_packed_shift_eliminates_t253_and_preserves_safety() {
        let _gpu_lock = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let _limit_write = VIEW_LIMIT_LOCK.write().unwrap_or_else(|e| e.into_inner());
        let _reset = ResetLimits(
            super::super::view_heap_limit(),
            super::super::view_title_limit(),
        );

        let lower_program = |native: &NativeProgram| -> (HostShader, Vec<String>) {
            let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
            let st = structure::structure(&p).expect("structure");
            let res = resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
            let stage_io = io::raise(&p, native).expect("io");
            let (l, ops) = super::super::shader::recording(|| {
                lower::lower(&lower::Parts {
                    native,
                    p: &p,
                    st: &st,
                    io: &stage_io,
                    res: &res,
                    inputs: Vec::new(),
                    outputs: Vec::new(),
                    prims: Vec::new(),
                    mesh_stride: 0,
                })
                .expect("lower")
            });
            let shader = HostShader {
                stage: HwStage::Cs,
                dxil: l.dxil,
                user_data: l.user_data,
                static_samplers: Vec::new(),
                samplers: l.samplers,
                root_cbvs: l.root_cbvs,
                root_srvs: l.root_srvs,
                root_uavs: l.root_uavs,
                root_indexed_views: res.root_indexed_views.clone(),
                half_views: l.half_views,
                half_accesses: l.half_accesses,
                lds_meetings: l.lds_meetings,
                constant_reads: l.constant_reads,
                slot_views: l.slot_views,
                direct_views: l.direct_views,
            };
            if let Ok(mut v) = validator::Validator::load(validator::Validator::default_path().as_deref()) {
                let mut copy = shader.dxil.clone();
                v.validate(&mut copy).expect("P3C-1 shader must pass DXIL validator");
            }
            (shader, ops)
        };

        let smem_buf = |op: u32, sdata: u8, sbase: u8, offset: u32| -> [u32; 2] {
            [
                (0x3Du32 << 26) | (op << 18) | (u32::from(sdata) << 6) | u32::from(sbase >> 1),
                (125u32 << 25) | (offset & 0x1F_FFFF),
            ]
        };

        // 1. Pure-table raw SRV (s[4:7], Table slot 0) + raw UAV (s[8:11], Table slot 1).
        let mut pure_words: Vec<u32> = vec![s_mov_b32(1, 0x80), s_mov_b32(3, 0x80)];
        pure_words.extend_from_slice(&s_load_dwordx4(4, 0));
        pure_words.extend_from_slice(&s_load_dwordx4(8, 2));
        pure_words.extend_from_slice(&smem_buf(0x08, 12, 4, 0)); // s_buffer_load_dword s12, s[4:7], 0
        pure_words.push(vop1(0x001, 0, sgpr(12)));
        pure_words.extend_from_slice(&buffer_store_dword(0, 8, 0));
        pure_words.push(S_ENDPGM);
        let pure_native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 4,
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
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 2,
                    slot: 1,
                },
            ],
            used: vec![
                UsedResource {
                    kind: ResourceType::Srv,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 0,
                    slot: 0,
                },
                UsedResource {
                    kind: ResourceType::Uav,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 2,
                    slot: 1,
                },
            ],
            io: StageIo::Cs(ComputeIo { rsrc2: 4 << 1, threads: [1, 1, 1] }),
            code: pure_words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };

        // At VIEW_LIMIT = 0: 0 t253 loads, no heap-index UMin.
        super::super::set_view_heap_limit(0);
        super::super::set_view_title_limit(0);
        let (pure_nolim, nolim_ops) = lower_program(&pure_native);
        assert!(
            !pure_nolim.root_srvs.contains(&super::super::SLOT_SHIFTS),
            "pure-table raw shader must not use SLOT_SHIFTS (t253): {:?}",
            pure_nolim.root_srvs
        );
        let nolim_umins = nolim_ops.iter().filter(|o| *o == "binary.i32").count();

        // At VIEW_LIMIT = 15, TITLE_LIMIT = 13 (heap_view_slot() = 14, NULL_SLOT = 15),
        // both list words clamp to the null slot, UMin(15): the raw SRV's
        // (`props == (11, 0)`, pure table) as well as the raw UAV's. A list word is read
        // at an offset the title computes, so neither is known to be in the heap.
        super::super::set_view_heap_limit(15);
        super::super::set_view_title_limit(13);
        let (pure_shader, lim_ops) = lower_program(&pure_native);
        assert!(
            !pure_shader.root_srvs.contains(&super::super::SLOT_SHIFTS),
            "pure-table raw shader with VIEW_LIMIT must not declare SLOT_SHIFTS (t253): {:?}",
            pure_shader.root_srvs
        );
        let lim_umins = lim_ops.iter().filter(|o| *o == "binary.i32").count();
        assert_eq!(
            lim_umins,
            nolim_umins + 2,
            "pure-table raw SRV and raw UAV must both keep the VIEW_LIMIT UMin (nolim={nolim_umins}, lim={lim_umins})"
        );

        // 2. Mixed Table + ResourceHeap `Source::Phi` (`!through_tables(src, true)`):
        //    MUST fall back cleanly to `t253` (`SLOT_SHIFTS`) with `index & 0xCFFF_FFFF`.
        let mut mixed_words: Vec<u32> = vec![s_mov_b32(3, 0x80), s_mov_b32(5, 0x80), s_mov_b32(7, 0x80)];
        mixed_words.extend_from_slice(&s_load_dwordx4(8, 2)); // Table SRV
        mixed_words.extend_from_slice(&s_load_dwordx4(12, 6)); // Table UAV
        mixed_words.push(0xBF00_0000 | (0x06 << 16) | (128 << 8)); // s_cmp_eq_u32 s0, 0
        mixed_words.push(0xBF80_0000 | (4 << 16) | 2); // s_cbranch_scc0 +2 (skip ResourceHeap load when s0 != 0)
        mixed_words.extend_from_slice(&[
            (0x3D << 26) | (0x02 << 18) | (8 << 6) | (4 >> 1),
            (125 << 25) | (3 * 32),
        ]); // ResourceHeap SRV at slot 3 (byte offset 96)
        mixed_words.extend_from_slice(&mubuf(0x0C, 0, 0, 8, false, 0)); // buffer_load_dword v0, off, s[8:11], 0
        mixed_words.extend_from_slice(&buffer_store_dword(0, 12, 0));
        mixed_words.push(S_ENDPGM);
        let mixed_native = NativeProgram {
            stage: HwStage::Cs,
            wave64: false,
            vgprs: 4,
            layout: vec![
                RootParam {
                    root: RootType::Constants,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 0,
                    slot: 0,
                },
                RootParam {
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 2,
                    slot: 0,
                },
                RootParam {
                    root: RootType::ResourceHeap,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 4,
                    slot: 2,
                },
                RootParam {
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    sgprs: 1,
                    base_register: 0,
                    user_data: 6,
                    slot: 1,
                },
            ],
            used: vec![
                UsedResource {
                    kind: ResourceType::Srv,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 2,
                    slot: 0,
                },
                UsedResource {
                    kind: ResourceType::Uav,
                    root: RootType::Table,
                    table_offset_dwords: 0,
                    lower_bound: 0,
                    stride: 0,
                    dwords: 4,
                    user_data: 6,
                    slot: 1,
                },
            ],
            io: StageIo::Cs(ComputeIo { rsrc2: 8 << 1, threads: [1, 1, 1] }),
            code: mixed_words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let (mixed_shader, _) = lower_program(&mixed_native);
        assert!(
            mixed_shader.root_srvs.contains(&super::super::SLOT_SHIFTS),
            "mixed Table + ResourceHeap Phi must fall back to SLOT_SHIFTS (t253): {:?}",
            mixed_shader.root_srvs
        );

        // 3. End-to-end GPU execution (hardware & WARP):
        //    - Packed shifts 0, 4, 8, 12 + BYTES_IN_HEAP on pure-table raw SRV
        //    - Packed shift 8 on pure-table raw UAV
        //    - Guardrail B: CONSTANTS_IN_HEAP | 2 on raw UAV clamps via UMin(15) to NULL_SLOT (slot 2 untouched!)
        //    - Mixed Table + ResourceHeap Phi fallback through t253
        //    - A raw SRV list word past the heap reads the null view (slot 15 a null SRV
        //      while `null_srv_at_limit` is set, else a null UAV)
        let null_srv_at_limit = std::cell::Cell::new(false);
        let run_p3c1 = |host: &Host,
                        shader: &HostShader,
                        t252_words: &[u32],
                        t253_words: &[u32],
                        const0: u32,
                        heap_byte_off: u32|
         -> Result<(Vec<u32>, u32), String> {
            let (root, pso) = host.compute_pipeline(shader)?;
            let device = &host.device;
            // SAFETY: D3D12 objects and buffers remain alive through fence completion.
            unsafe {
                let queue: ID3D12CommandQueue = device
                    .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                        Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                        ..Default::default()
                    })
                    .map_err(|e| e.to_string())?;
                let alloc: ID3D12CommandAllocator = device
                    .CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT)
                    .map_err(|e| e.to_string())?;
                let list: ID3D12GraphicsCommandList = device
                    .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None)
                    .map_err(|e| e.to_string())?;

                let src_buf = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                let mut p = std::ptr::null_mut();
                src_buf.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                let src_data: [u32; 8] = [
                    0x1111_0000,
                    0x2222_0004,
                    0x3333_0008,
                    0x4444_000C,
                    0x5555_0010,
                    0x6666_0014,
                    0x7777_0018,
                    0x8888_001C,
                ];
                std::ptr::write_bytes(p.cast::<u8>(), 0, 256);
                std::ptr::copy_nonoverlapping(src_data.as_ptr(), p.cast::<u32>(), src_data.len());
                src_buf.Unmap(0, None);

                let zeros = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                zeros.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                std::ptr::write_bytes(p.cast::<u8>(), 0, 256);
                zeros.Unmap(0, None);

                let sentinel_init = buffer(device, 64, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                sentinel_init.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                for i in 0..16 {
                    p.cast::<u32>().add(i).write(0xDEAD_BEEF);
                }
                sentinel_init.Unmap(0, None);

                let out_buf = buffer(device, 64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
                let sentinel_buf = buffer(device, 64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
                let back_out = buffer(device, 64, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
                let back_sentinel = buffer(device, 64, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

                let lists = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                lists.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                std::ptr::write_bytes(p.cast::<u8>(), 0, 256);
                std::ptr::copy_nonoverlapping(t252_words.as_ptr(), p.cast::<u32>(), t252_words.len());
                lists.Unmap(0, None);

                let shifts = buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                shifts.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                std::ptr::write_bytes(p.cast::<u8>(), 0, 256);
                std::ptr::copy_nonoverlapping(t253_words.as_ptr(), p.cast::<u32>(), t253_words.len());
                shifts.Unmap(0, None);

                let heap: ID3D12DescriptorHeap = device
                    .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                        Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                        NumDescriptors: 16,
                        Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                        NodeMask: 0,
                    })
                    .map_err(|e| e.to_string())?;
                let samplers: ID3D12DescriptorHeap = device
                    .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                        Type: D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                        NumDescriptors: 1,
                        Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                        NodeMask: 0,
                    })
                    .map_err(|e| e.to_string())?;

                let step = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) as usize;
                let cpu = heap.GetCPUDescriptorHandleForHeapStart();
                let at = |slot: usize| D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + slot * step };

                let raw_srv = D3D12_SHADER_RESOURCE_VIEW_DESC {
                    Format: DXGI_FORMAT_R32_TYPELESS,
                    ViewDimension: D3D12_SRV_DIMENSION_BUFFER,
                    Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                    Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                        Buffer: D3D12_BUFFER_SRV {
                            FirstElement: 0,
                            NumElements: 64,
                            Flags: D3D12_BUFFER_SRV_FLAG_RAW,
                            ..Default::default()
                        },
                    },
                };
                let null_srv = D3D12_SHADER_RESOURCE_VIEW_DESC {
                    Format: DXGI_FORMAT_R32_TYPELESS,
                    ViewDimension: D3D12_SRV_DIMENSION_BUFFER,
                    Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                    Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                        Buffer: D3D12_BUFFER_SRV {
                            FirstElement: 0,
                            NumElements: 0,
                            Flags: D3D12_BUFFER_SRV_FLAG_RAW,
                            ..Default::default()
                        },
                    },
                };
                let raw_uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                    Format: DXGI_FORMAT_R32_TYPELESS,
                    ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
                    Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                        Buffer: D3D12_BUFFER_UAV {
                            FirstElement: 0,
                            NumElements: 16,
                            Flags: D3D12_BUFFER_UAV_FLAG_RAW,
                            ..Default::default()
                        },
                    },
                };
                let null_uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                    Format: DXGI_FORMAT_R32_TYPELESS,
                    ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
                    Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                        Buffer: D3D12_BUFFER_UAV {
                            FirstElement: 0,
                            NumElements: 0,
                            Flags: D3D12_BUFFER_UAV_FLAG_RAW,
                            ..Default::default()
                        },
                    },
                };

                for s in 0..16 {
                    device.CreateShaderResourceView(None::<&ID3D12Resource>, Some(&null_srv), at(s));
                }
                // Slot 0 & Slot 3 & Slot 14 (`heap_view_slot() == 14`): raw SRV of `src_buf`.
                device.CreateShaderResourceView(&src_buf, Some(&raw_srv), at(0));
                device.CreateShaderResourceView(&src_buf, Some(&raw_srv), at(3));
                device.CreateShaderResourceView(&src_buf, Some(&raw_srv), at(14));
                // Slot 1: raw UAV of `out_buf`; Slot 2: raw UAV of `sentinel_buf`.
                device.CreateUnorderedAccessView(&out_buf, None::<&ID3D12Resource>, Some(&raw_uav), at(1));
                device.CreateUnorderedAccessView(&sentinel_buf, None::<&ID3D12Resource>, Some(&raw_uav), at(2));
                // Slot 15 (`VIEW_LIMIT`): null raw UAV, or the null raw SRV from above.
                if !null_srv_at_limit.get() {
                    device.CreateUnorderedAccessView(None::<&ID3D12Resource>, None::<&ID3D12Resource>, Some(&null_uav), at(15));
                }

                list.CopyBufferRegion(&out_buf, 0, &zeros, 0, 64);
                list.CopyBufferRegion(&sentinel_buf, 0, &sentinel_init, 0, 64);
                list.ResourceBarrier(&[
                    transition(&out_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    transition(&sentinel_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                ]);

                list.SetDescriptorHeaps(&[Some(heap.clone()), Some(samplers.clone())]);
                list.SetComputeRootSignature(&root);
                list.SetPipelineState(&pso);

                let mut views: Vec<(u8, u8)> = shader
                    .root_cbvs
                    .iter()
                    .map(|&r| (r, 0))
                    .chain(shader.root_srvs.iter().map(|&r| (r, 1)))
                    .chain(shader.root_uavs.iter().map(|&r| (r, 2)))
                    .collect();
                views.sort_unstable();
                views.dedup();
                let zero_va = zeros.GetGPUVirtualAddress();
                let mut scratch = Vec::new();
                for (k, &(slot, kind)) in views.iter().enumerate() {
                    let param = 1 + k as u32;
                    match kind {
                        0 => list.SetComputeRootConstantBufferView(param, zero_va),
                        1 if slot == super::super::SLOT_TABLES => {
                            list.SetComputeRootShaderResourceView(param, lists.GetGPUVirtualAddress());
                        }
                        1 if slot == super::super::SLOT_SHIFTS => {
                            list.SetComputeRootShaderResourceView(param, shifts.GetGPUVirtualAddress());
                        }
                        1 => list.SetComputeRootShaderResourceView(param, zero_va),
                        _ => {
                            let b = buffer(device, 1 << 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
                            list.SetComputeRootUnorderedAccessView(param, b.GetGPUVirtualAddress());
                            scratch.push(b);
                        }
                    }
                }

                let dwords = shader.user_data_dwords().max(1) as usize;
                let mut ud = vec![0u32; dwords];
                for u in &shader.user_data {
                    ud[u.index as usize] = match (u.root, u.slot) {
                        (RootType::Constants, 0) => const0,
                        (RootType::Table, 0) => 0,
                        (RootType::Table, 1) => 32,
                        (RootType::ResourceHeap, 2) => heap_byte_off,
                        (RootType::Other(crate::emit::USER_ZERO), 0) => 0,
                        other => return Err(format!("unexpected user data {other:?}")),
                    };
                }
                list.SetComputeRoot32BitConstants(0, ud.len() as u32, ud.as_ptr().cast(), 0);
                list.Dispatch(1, 1, 1);

                list.ResourceBarrier(&[
                    transition(&out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    transition(&sentinel_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                ]);
                list.CopyBufferRegion(&back_out, 0, &out_buf, 0, 64);
                list.CopyBufferRegion(&back_sentinel, 0, &sentinel_buf, 0, 64);
                list.Close().map_err(|e| e.to_string())?;
                queue.ExecuteCommandLists(&[Some(list.cast().map_err(|e| e.to_string())?)]);
                let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).map_err(|e| e.to_string())?;
                queue.Signal(&fence, 1).map_err(|e| e.to_string())?;
                let start = std::time::Instant::now();
                while fence.GetCompletedValue() < 1 {
                    if let Err(e) = device.GetDeviceRemovedReason() {
                        return Err(format!("device removed: {e}"));
                    }
                    if start.elapsed().as_secs() > 60 {
                        return Err("P3C-1 dispatch did not complete".to_owned());
                    }
                    std::thread::yield_now();
                }

                back_out.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                let out = std::slice::from_raw_parts(p.cast::<u32>(), 16).to_vec();
                back_out.Unmap(0, None);
                back_sentinel.Map(0, None, Some(&mut p)).map_err(|e| e.to_string())?;
                let sentinel = p.cast::<u32>().read();
                back_sentinel.Unmap(0, None);
                Ok((out, sentinel))
            }
        };

        for (label, warp) in [("hardware", false), ("warp", true)] {
            let host = match device(warp) {
                Ok(h) => h,
                Err(_) => continue,
            };
            // Pure-table shifts 0, 4, 8, 12 (with t253 deliberately empty/poisoned to prove t252 decode!).
            let poison_t253 = [12u32, 12, 12, 12];
            for (shift, want) in [
                (0u32, 0x1111_0000u32),
                (4, 0x2222_0004),
                (8, 0x3333_0008),
                (12, 0x4444_000C),
            ] {
                let word = ((shift >> 2) << 28) | 0;
                let (out, sentinel) = run_p3c1(&host, &pure_shader, &[word, 1], &poison_t253, 0, 0)
                    .unwrap_or_else(|e| panic!("{label} pure shift {shift}: {e}"));
                assert_eq!(out[0], want, "{label}: pure-table shift={shift} mismatch");
                assert_eq!(sentinel, 0xDEAD_BEEF, "{label}: sentinel corrupted on shift={shift}");
            }
            // Pure-table BYTES_IN_HEAP at offset 16 bytes (units = 1 -> slot 14 byte 16).
            let (out, sentinel) = run_p3c1(
                &host,
                &pure_shader,
                &[super::super::BYTES_IN_HEAP | 1, 1],
                &poison_t253,
                0,
                0,
            )
            .unwrap_or_else(|e| panic!("{label} BYTES_IN_HEAP: {e}"));
            assert_eq!(out[0], 0x5555_0010, "{label}: BYTES_IN_HEAP offset 16 mismatch");
            assert_eq!(sentinel, 0xDEAD_BEEF);

            // Pure-table raw UAV packed shift = 8 (writes byte 8 -> out[2], leaves out[0] == 0).
            let (out, sentinel) = run_p3c1(&host, &pure_shader, &[0, (2 << 28) | 1], &poison_t253, 0, 0)
                .unwrap_or_else(|e| panic!("{label} raw UAV shift=8: {e}"));
            assert_eq!(out[0], 0, "{label}: raw UAV shift=8 must not write byte 0");
            assert_eq!(out[2], 0x1111_0000, "{label}: raw UAV shift=8 must write byte 8 (out[2])");
            assert_eq!(sentinel, 0xDEAD_BEEF);

            // Guardrail B: CONSTANTS_IN_HEAP | 2 (`0x8000_0002`) on raw UAV (`props != (11, 0)`)
            // MUST preserve bit 31 (`& 0xCFFF_FFFF`) and clamp via UMin(15) to NULL_SLOT (slot 15),
            // NEVER indexing live sentinel slot 2!
            let (out, sentinel) = run_p3c1(
                &host,
                &pure_shader,
                &[0, super::super::CONSTANTS_IN_HEAP | 2],
                &poison_t253,
                0,
                0,
            )
            .unwrap_or_else(|e| panic!("{label} CONSTANTS_OTHER_KIND UAV: {e}"));
            assert_eq!(out[0], 0, "{label}: CONSTANTS_OTHER_KIND UAV must not write out_buf");
            assert_eq!(
                sentinel, 0xDEAD_BEEF,
                "{label}: CONSTANTS_OTHER_KIND UAV must clamp to NULL_SLOT and NEVER overwrite slot 2!"
            );

            // Mixed Table + ResourceHeap Phi fallback through t253 (slot 0 -> shift 4, slot 3 -> shift 8).
            let mixed_t253 = [4u32, 0, 0, 8];
            let (out_tbl, _) = run_p3c1(
                &host,
                &mixed_shader,
                &[(1 << 28) | 0, 1],
                &mixed_t253,
                1,      // s0 != 0 -> Table arm (slot 0 with packed shift 4 stripped by 0xCFFF_FFFF -> t253[0] = 4)
                3 * 32, // ResourceHeap slot 3
            )
            .unwrap_or_else(|e| panic!("{label} mixed Table arm: {e}"));
            assert_eq!(out_tbl[0], 0x2222_0004, "{label}: mixed Phi Table arm mismatch");

            let (out_heap, _) = run_p3c1(
                &host,
                &mixed_shader,
                &[(1 << 28) | 0, 1],
                &mixed_t253,
                0,      // s0 == 0 -> ResourceHeap arm (slot 3 -> t253[3] = 8)
                3 * 32, // ResourceHeap slot 3
            )
            .unwrap_or_else(|e| panic!("{label} mixed ResourceHeap arm: {e}"));
            assert_eq!(out_heap[0], 0x3333_0008, "{label}: mixed Phi ResourceHeap arm mismatch");

            let (out_inheap, _) = run_p3c1(
                &host,
                &mixed_shader,
                &[super::super::BYTES_IN_HEAP | 1, 1],
                &mixed_t253,
                1,      // s0 != 0 -> Table arm with BYTES_IN_HEAP | 1 -> slot 14 byte 16
                3 * 32,
            )
            .unwrap_or_else(|e| panic!("{label} mixed BYTES_IN_HEAP arm: {e}"));
            assert_eq!(out_inheap[0], 0x5555_0010, "{label}: mixed Phi BYTES_IN_HEAP arm mismatch");

            // A raw SRV list word whose slot lies past the heap (a read one entry past a
            // list finds whatever the title keeps there) reads the null view at
            // VIEW_LIMIT, not slot `0x0FFF_FFF0` of a 16-slot heap. Slots 0, 3 and 14 hold
            // `src_buf`, so a read of a live slot would not give 0.
            null_srv_at_limit.set(true);
            for word in [16u32, 0x0FFF_FFF0, (3 << 28) | 0x0FFF_FFF0] {
                let (out, sentinel) = run_p3c1(&host, &pure_shader, &[word, 1], &poison_t253, 0, 0)
                    .unwrap_or_else(|e| panic!("{label} raw SRV word {word:#010x} past the heap: {e}"));
                assert_eq!(out[0], 0, "{label}: raw SRV word {word:#010x} past the heap must read the null view");
                assert_eq!(sentinel, 0xDEAD_BEEF, "{label}: sentinel corrupted on word {word:#010x}");
            }
            null_srv_at_limit.set(false);
        }
    }

    #[test]
    fn p4_1_hoisted_mesh_alloc_pure_cone_and_empty_early_return() {
        let sop2 = |op: u32, sdst: u8, src0: u8, src1: u8| -> u32 {
            (2u32 << 30)
                | (op << 23)
                | (u32::from(sdst) << 16)
                | (u32::from(src1) << 8)
                | u32::from(src0)
        };
        let sopc = |op: u32, src0: u8, src1: u8| -> u32 {
            0xBF00_0000 | (op << 16) | (u32::from(src1) << 8) | u32::from(src0)
        };

        let lower_hoisted_mesh = |with_global_store: bool| -> (lower::Lowered, Vec<String>) {
            let mut words: Vec<u32> = vec![
                // Early compute BEFORE late-scheduled `prims = s9 + 1` and `GS_ALLOC_REQ`:
                vop1(0x001, 1, 242),     // v_mov_b32 v1, 1.0
                vop1(0x036, 1, vgpr(1)), // v_cos_f32 v1, v1 (`unary.f32`)
                vop1(0x001, 0, 128),     // v_mov_b32 v0, 0
            ];
            if with_global_store {
                // `Fields::Buffer` `buffer_store_dword` via Table UAV at s10 (external side effect!)
                words.push(s_mov_b32(11, 0x80));
                words.extend_from_slice(&s_load_dwordx4(16, 10));
                words.extend_from_slice(&buffer_store_dword(1, 16, 0));
            }
            // Late-scheduled `prims = prims_minus_1 + 1` (`s_add_u32 s12, s9, 1`)
            // right before the wave-0 `GS_ALLOC_REQ` branch:
            words.extend_from_slice(&[
                sop2(0x00, 12, 9, 129),       // s_add_u32 s12, s9, 1
                sop2(0x20, 10, 3, 128 + 24),  // s_lshr_b32 s10, s3 (MergedWaveInfo), 24
                sopc(0x06, 10, 128),          // s_cmp_eq_u32 s10, 0
                0xBF84_0004,                  // s_cbranch_scc0 +4
                // BB_alloc (wave 0 only):
                sop2(0x1E, 11, 12, 128 + 12), // s_lshl_b32 s11, s12, 12
                sop2(0x10, 11, 11, 8),        // s_or_b32 s11, s11, s8
                s_mov_b32(124, 11),           // s_mov_b32 m0, s11
                0xBF90_0009,                  // s_sendmsg GS_ALLOC_REQ (9)
                // BB_export:
                0xF800_0141,
                0x0000_0000, // exp prim v0
                0xF800_08CF,
                0x0101_0101, // exp pos0 v1, v1, v1, v1, done
                S_ENDPGM,
            ]);
            let native = NativeProgram {
                stage: HwStage::Ms,
                wave64: false,
                vgprs: 4,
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
                    user_data: 2,
                    slot: 1,
                }],
                io: StageIo::Ms(crate::native::MeshIo {
                    outputs: Vec::new(),
                    clip_cntl: 0,
                    threads: 128,
                    max_vertices: 128,
                    max_primitives: 128,
                    topology: 2,
                    lds_bytes: 0,
                }),
                code: words.iter().flat_map(|w| w.to_le_bytes()).collect(),
            };
            let p = ir::build(&native.code, native.wave64, native.vgprs).expect("ir::build");
            let st = structure::structure(&p).expect("structure");
            let res =
                resource::track(&p, &native.layout, native.stage, Some(&st)).expect("resource");
            let stage_io = io::raise(&p, &native).expect("io");
            let pos = super::super::container::SigElement {
                name: "SV_Position".into(),
                index: 0,
                kind: 3,
                comp: 9,
                interp: 0,
                row: Some(0),
                col: 0,
                cols: 4,
                usage: 15,
                half: false,
            };
            super::super::shader::recording(|| {
                lower::lower(&lower::Parts {
                    native: &native,
                    p: &p,
                    st: &st,
                    io: &stage_io,
                    res: &res,
                    inputs: Vec::new(),
                    outputs: vec![pos],
                    prims: Vec::new(),
                    mesh_stride: 0,
                })
                .expect("lower P4-1 mesh")
            })
        };

        // 1. Pure mesh shader: `add(prims_minus_1, 1)` hoists ABOVE `v_cos_f32` (`unary.f32`)
        //    AND emits `if (out_v == 0) ret void` early return (`dxil_ret_count >= 2`).
        let (pure_mesh, pure_ops) = lower_hoisted_mesh(false);
        validate_dxil(&pure_mesh.dxil, "P4-1 hoisted pure mesh shader must pass DXIL validator");
        let counts_pos = pure_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("setMeshOutputCounts");
        let cos_pos = pure_ops
            .iter()
            .position(|o| o == "unary.f32")
            .expect("v_cos_f32 unary.f32");
        assert!(
            counts_pos < cos_pos,
            "P4-1 pure-cone hoist must emit setMeshOutputCounts before vertex compute (counts={counts_pos}, cos={cos_pos}): {pure_ops:?}"
        );
        let pure_rets = lower::dxil_ret_count(&pure_mesh.dxil);
        assert!(
            pure_rets >= 2,
            "P4-1 pure mesh shader must emit early-return `ret void` for empty meshlets (rets={pure_rets})"
        );

        // 2. Mesh shader with `Fields::Flat` `global_store_dword`:
        //    still hoists `setMeshOutputCounts`, but MUST disable early return (`rets == 1`)!
        let (store_mesh, store_ops) = lower_hoisted_mesh(true);
        validate_dxil(&store_mesh.dxil, "P4-1 global_store mesh shader must pass DXIL validator");
        let store_counts = store_ops
            .iter()
            .position(|o| o == "setMeshOutputCounts")
            .expect("setMeshOutputCounts");
        let store_cos = store_ops
            .iter()
            .position(|o| o == "unary.f32")
            .expect("v_cos_f32 unary.f32");
        assert!(
            store_counts < store_cos,
            "P4-1 global_store mesh shader should still hoist setMeshOutputCounts before compute: {store_ops:?}"
        );
        let store_rets = lower::dxil_ret_count(&store_mesh.dxil);
        assert_eq!(
            store_rets, 1,
            "P4-1 mesh shader with Fields::Flat global_store MUST disable early return (rets={store_rets})"
        );
    }

    #[test]
    fn p4_3_bdd_picker_avoids_reordered_blowup() {
        use crate::ir::Value;
        use crate::structure::{Atom, Bools, Reordered};

        let mut b = Bools::test_new();
        // Selectors born FIRST (0..4), 16 data inputs born AFTER (4..20).
        // Forward order: 16-way MUX has 31 nodes. Reversed order: ~65,535 nodes!
        let sels: Vec<_> = (0..4u32)
            .map(|k| b.test_atom(Atom::Lane(Value(k)), k as usize))
            .collect();
        let data: Vec<_> = (0..16u32)
            .map(|k| b.test_atom(Atom::Lane(Value(100 + k)), (4 + k) as usize))
            .collect();

        // Build 4-way MUX (`s0, s1` over `d0..d3`): 7 forward nodes, > 7 reversed nodes.
        let m4_lo = b.test_ite(sels[1], data[1], data[0]);
        let m4_hi = b.test_ite(sels[1], data[3], data[2]);
        let mux4 = b.test_ite(sels[0], m4_hi, m4_lo);

        // Build 16-way MUX (`s0..s3` over `d0..d15`): 31 forward nodes, ~65,535 reversed nodes.
        let mut level = data.clone();
        for &sel in sels.iter().rev() {
            let mut next = Vec::with_capacity(level.len() / 2);
            for pair in level.chunks_exact(2) {
                next.push(b.test_ite(sel, pair[1], pair[0]));
            }
            level = next;
        }
        let mux16 = level[0];
        let orig16 = b.uncached_ops(mux16, 512, |_| false);
        assert_eq!(orig16, 31, "16-way MUX in forward order must have 31 nodes");

        let small = b.and(sels[0], sels[1]);
        let not_s0 = b.not(sels[0]);
        assert_eq!(b.lookup_not(sels[0]), Some(not_s0));
        assert_eq!(b.lookup_not(not_s0), Some(sels[0]));

        let mut reordered = Reordered::new(&b);
        // 1. Exponential blowup on `mux16` MUST abort via per-call budget -> `None`.
        assert_eq!(
            reordered.import(&b, mux16),
            None,
            "Reordered::import must abort exponential MUX blowup within per-call budget"
        );
        // 2. Repeated import of the same blown-up node also returns `None` immediately.
        assert_eq!(reordered.import(&b, mux16), None);
        // 3. Budget abort MUST NOT poison `reordered`: importing `small` afterwards succeeds!
        let r_small = reordered
            .import(&b, small)
            .expect("per-call budget abort must NOT poison Reordered for subsequent small nodes");
        assert_eq!(reordered.uncached_ops(r_small, 64, |_| false), 2);

        // 4. For `mux4` (fits in budget 64), `reordered` has strictly MORE uncached ops than
        //    `st.bools`, so `lower.rs::boolean`'s `reordered_ops <= orig_ops` picker chooses `st.bools`.
        let orig4 = b.uncached_ops(mux4, 64, |_| false);
        assert_eq!(orig4, 7);
        let r_mux4 = reordered
            .import(&b, mux4)
            .expect("small 4-way MUX fits in per-call budget");
        let reord4 = reordered.uncached_ops(r_mux4, orig4 + 1, |_| false);
        assert!(
            reord4 > orig4,
            "reversed 4-way MUX should have more ops than original ({reord4} vs {orig4})"
        );
    }

    #[test]
    fn p4_4_wave64_emulation_readfirstlane_pair_and_ballot_dedup() {
        let _gpu_lock = super::super::host::GPU_TEST_LOCK
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let sop1 = |op: u32, sdst: u8, src0: u8| -> u32 {
            0xBE80_0000 | (u32::from(sdst) << 16) | (op << 8) | u32::from(src0)
        };
        let sop2 = |op: u32, sdst: u8, src0: u8, src1: u8| -> u32 {
            (2u32 << 30)
                | (op << 23)
                | (u32::from(sdst) << 16)
                | (u32::from(src1) << 8)
                | u32::from(src0)
        };
        let sopc = |op: u32, src0: u8, src1: u8| -> u32 {
            0xBF00_0000 | (op << 16) | (u32::from(src1) << 8) | u32::from(src0)
        };
        let vopc = |op: u32, vsrc1: u8, src0: u16| -> u32 {
            0x7C00_0000 | (op << 17) | (u32::from(vsrc1) << 9) | (u32::from(src0) & 0x1FF)
        };

        // 1. Wave64-emulated compute shader (`threads = [64, 1, 1]`, `TEST_HOST_WAVE32 = true`)
        //    combining guarded `v_readfirstlane_b32` (4.1: 4 -> 2 barriers + caches ballot)
        //    with `s_bcnt1_i32_b64` (`mask_dword` on `vcc`) and `s_cmp_lg_u64` on a distinct
        //    mask SSA value `s[24:25] = vcc & exec` with the SAME `Bool` `m` (`v0 >= s0`)
        //    in BB0 (4.4: 0 extra barriers each!).
        let body: Vec<u32> = vec![
            vopc(0xC3, 0, 0),             // v_cmp_le_u32 vcc, s0, v0  (m: v0 >= s0)
            s_and_saveexec_vcc64(20),     // s_and_saveexec_b64 s[20:21], vcc
            vop1(0x002, 22, vgpr(0)),     // v_readfirstlane_b32 s22, v0 (guarded by m -> 2 bars + cache)
            sop1(0x04, 126, 20),          // s_mov_b64 exec, s[20:21]
            sop1(0x10, 23, 106),          // s_bcnt1_i32_b64 s23, vcc (`wave64_ballots` hit -> 0 bars)
            sop2(0x0F, 24, 106, 126),     // s_and_b64 s[24:25], vcc, exec (distinct Value, same Bool m)
            sopc(0x13, 24, 128),          // s_cmp_lg_u64 s[24:25], 0 (`wave64_ballots` hit -> 0 bars)
            sop2(0x0A, 24, 129, 128),     // s_cselect_b32 s24, 1, 0
            sop2(0x1E, 23, 23, 128 + 8),  // s_lshl_b32 s23, s23, 8
            sop2(0x1E, 24, 24, 128 + 16), // s_lshl_b32 s24, s24, 16
            sop2(0x10, 22, 22, 23),       // s_or_b32 s22, s22, s23
            sop2(0x10, 22, 22, 24),       // s_or_b32 s22, s22, s24
            vop1(0x001, 0, sgpr(22)),     // v_mov_b32 v0, s22
        ];
        struct ResetWave32(Option<bool>);
        impl Drop for ResetWave32 {
            fn drop(&mut self) {
                lower::TEST_HOST_WAVE32.set(self.0);
            }
        }
        let _wave_reset = ResetWave32(lower::TEST_HOST_WAVE32.replace(Some(true)));
        let (shader, ops) = super::super::shader::recording(|| {
            build_cs_with(&body, false, [64, 1, 1], true, false)
        });
        let barriers = ops.iter().filter(|o| *o == "barrier").count();
        assert!(
            barriers <= 3,
            "P4-4 must reduce 9 barriers (1 wave_base + 4 readfirstlane + 2 mask_dword + 2 scc_some) to <= 3, got {barriers}: {ops:?}"
        );

        // 2. Partial-wave (`threads = [48, 1, 1]`, `group % 64 != 0`) `wave_wide(any = false)`
        //    via `structure_wide` on `s_cbranch_execz`:
        //    must test `(lo_not | hi_not) == 0`, NEVER `(lo & hi) == u32::MAX`!
        let mut partial_words = vec![s_mov_b32(5, 0x80)];
        partial_words.extend_from_slice(&s_load_dwordx4(8, 4));
        for i in 0..4u8 {
            partial_words.push(vop1(0x001, i + 1, sgpr(i)));
        }
        partial_words.extend_from_slice(&[
            s_mov_b32(22, 128),           // s_mov_b32 s22, 0
            vopc(0xC3, 0, 0),             // v_cmp_le_u32 vcc, s0, v0 (v0 >= s0)
            s_and_saveexec_vcc64(20),     // s_and_saveexec_b64 s[20:21], vcc
            s_cbranch_execz(1),           // skip s_mov_b32 s22, 7 when exec == 0 across wave
            s_mov_b32(22, 128 + 7),       // s_mov_b32 s22, 7
            s_or_exec64(20),              // s_or_b64 exec, exec, s[20:21]
            vop1(0x001, 0, sgpr(22)),     // v_mov_b32 v0, s22
        ]);
        partial_words.extend_from_slice(&buffer_store_dword(0, 8, 0));
        partial_words.push(S_ENDPGM);
        let partial_native = NativeProgram {
            stage: HwStage::Cs,
            wave64: true,
            vgprs: 8,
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
            io: StageIo::Cs(ComputeIo { rsrc2: 5 << 1, threads: [48, 1, 1] }),
            code: partial_words.iter().flat_map(|w| w.to_le_bytes()).collect(),
        };
        let pp = ir::build(&partial_native.code, true, partial_native.vgprs).expect("ir::build");
        let wide: std::collections::HashSet<usize> = [0].into_iter().collect();
        let pst = structure::structure_wide(&pp, &wide).expect("structure_wide");
        assert_eq!(
            pst.wave_any.first().copied().flatten(),
            Some(false),
            "block 0 s_cbranch_execz must have wave_any == Some(false)"
        );
        let pres =
            resource::track(&pp, &partial_native.layout, HwStage::Cs, Some(&pst)).expect("res");
        let pio = io::raise(&pp, &partial_native).expect("io");
        let pl = lower::lower(&lower::Parts {
            native: &partial_native,
            p: &pp,
            st: &pst,
            io: &pio,
            res: &pres,
            inputs: Vec::new(),
            outputs: Vec::new(),
            prims: Vec::new(),
            mesh_stride: 0,
        })
        .expect("lower partial-wave wave_wide(any=false)");
        let partial_shader = HostShader {
            stage: HwStage::Cs,
            dxil: pl.dxil,
            user_data: pl.user_data,
            static_samplers: Vec::new(),
            samplers: pl.samplers,
            root_cbvs: pl.root_cbvs,
            root_srvs: pl.root_srvs,
            root_uavs: pl.root_uavs,
            root_indexed_views: pres.root_indexed_views,
            half_views: pl.half_views,
            half_accesses: pl.half_accesses,
            lds_meetings: pl.lds_meetings,
            constant_reads: pl.constant_reads,
            slot_views: pl.slot_views,
            direct_views: pl.direct_views,
        };
        if let Ok(mut v) =
            validator::Validator::load(validator::Validator::default_path().as_deref())
        {
            let mut copy = partial_shader.dxil.clone();
            v.validate(&mut copy).expect("partial_shader DXIL validation failed");
        }

        // 3. Execute BOTH shaders bit-exact on hardware GPU and WARP.
        let cases = [
            [10u32, 0, 0, 0], // both halves active: first=10, count=54, some=1
            [40u32, 0, 0, 0], // upper half only: first=40, count=24, some=1
            [64u32, 0, 0, 0], // neither half active: first=0 (lane 0), count=0, some=0
        ];
        let expected = [
            10u32 | (54 << 8) | (1 << 16),
            40u32 | (24 << 8) | (1 << 16),
            0u32,
        ];
        let partial_cases = [
            [0u32, 0, 0, 0],  // all 48 lanes active -> branch not taken -> 7
            [40u32, 0, 0, 0], // lanes 40..47 active -> branch not taken -> 7
            [48u32, 0, 0, 0], // 0 of 48 lanes active (partial wave!) -> branch taken -> 0
        ];
        let partial_expected = [7u32, 7, 0];
        for (label, warp) in [("hardware", false), ("warp", true)] {
            let host = match device(warp) {
                Ok(h) => h,
                Err(_) => continue,
            };
            // These shaders are compiled for wave32 hosts (`WaveSize(32)`); skip adapters
            // (such as WARP, whose wave size is 4..16) that cannot run WaveSize(32) PSOs.
            let mut opts1 = D3D12_FEATURE_DATA_D3D12_OPTIONS1::default();
            let supports_wave32 = unsafe {
                host.device
                    .CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS1,
                        std::ptr::from_mut(&mut opts1).cast(),
                        std::mem::size_of::<D3D12_FEATURE_DATA_D3D12_OPTIONS1>() as u32,
                    )
                    .is_ok()
            } && opts1.WaveLaneCountMin <= 32
                && opts1.WaveLaneCountMax >= 32;
            if !supports_wave32 {
                continue;
            }
            let got = run(&host, &shader, &cases, None)
                .unwrap_or_else(|e| panic!("{label} P4-4 readfirstlane/ballot: {e}"));
            assert_eq!(
                got, expected,
                "{label}: P4-4 readfirstlane_pair + ballot_dedup mismatch"
            );
            let got_partial = run(&host, &partial_shader, &partial_cases, None)
                .unwrap_or_else(|e| panic!("{label} P4-4 partial-wave wave_wide: {e}"));
            assert_eq!(
                got_partial, partial_expected,
                "{label}: P4-4 partial-wave wave_wide(any=false) mismatch"
            );
        }
    }
}
