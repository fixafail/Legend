//! `LARP_FMA_SPLIT` on the host GPU: the difference of two nearly equal products, the shape
//! of the normal rebuild in the tiled cascade shadow program `0xab5455fc6abb804f`
//! (`CS_ShadowRenderTiledCascadesAlpha`: `v_fma_f32 v41, v17, v19, -v41` after a
//! `v_fma_f32` chain, console disassembly in `Uebergabe-HauptKI.md` of the report).
//!
//! The split gives a multiply then an add, each rounded (no fast-math flag, so the driver must
//! not fuse them again). This test runs the pair on the real adapter, Wave32 and Wave64, and
//! compares every lane bit for bit with that two-rounding model. With the switch off
//! (`LARP_FMA_SPLIT=0`, DXIL `FMad`) it only reports how often the host's result is the fused one.
//!
//! Offline test. Changing the translation option changes the shader cache key.

#![cfg(windows)]

#[path = "rdna2_oracle/mod.rs"]
mod rdna2_oracle;

use rdna2_oracle::asm::{assemble_compute_program, v_mul_f32, vgpr, vop3a_mod};
use rdna2_oracle::gpu::run_on_gpu;

/// `v_fma_f32` in VOP3.
const V_FMA_F32: u16 = 0x14B;

/// A small xorshift generator: the same lanes on every run.
fn next(state: &mut u64) -> u64 {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    *state
}

/// `a`, `b`, `c = a` and `d` a few bits off `b`: `a * b` and `c * d` are nearly equal, so their
/// difference is of the size of a rounding error and the fused and unfused results differ.
fn lane_inputs(lanes: usize) -> Vec<[u32; 4]> {
    let mut state = 0x9E37_79B9_7F4A_7C15u64;
    (0..lanes)
        .map(|_| {
            let r = next(&mut state);
            let a = 1.0 + (r & 0x7F_FFFF) as f32 / 8_388_608.0;
            let b = 1.0 + ((r >> 24) & 0x7F_FFFF) as f32 / 8_388_608.0;
            let off = (r >> 52) as u32 & 3; // 0..=3 units in the last place
            let d = f32::from_bits(b.to_bits() + off);
            [a.to_bits(), b.to_bits(), a.to_bits(), d.to_bits()]
        })
        .collect()
}

/// `v8 = a * b - p` with `p = v9 = c * d` rounded (`v_mul_f32`), the `v_fma_f32` with `-src2`.
fn body() -> Vec<u32> {
    let mut body = vec![v_mul_f32(9, vgpr(3), 4)];
    body.extend_from_slice(&vop3a_mod(V_FMA_F32, 8, vgpr(1), vgpr(2), vgpr(9), 0, 0b100, 0, false, 0));
    body
}

fn run(wave64: bool, lanes: usize) -> Option<(String, bool, Vec<[u32; 4]>, Vec<[u32; 4]>)> {
    let inputs = lane_inputs(lanes);
    let native = assemble_compute_program(&body(), wave64, lanes as u32, 2);
    let out = run_on_gpu(&native, lanes, 2, [0; 4], &inputs).expect("the program runs");
    let outputs = out.outputs?;
    Some((out.adapter_name, out.is_warp, inputs, outputs))
}

fn check(wave64: bool, lanes: usize) {
    let Some((adapter, is_warp, inputs, outputs)) = run(wave64, lanes) else {
        eprintln!("[fma_split] wave64={wave64}: not run on this adapter");
        return;
    };
    assert_eq!(outputs.len(), lanes, "incomplete GPU readback");
    let split = larp_shader::emit::fma_split();
    let (mut as_fused, mut as_split, mut differ) = (0usize, 0usize, 0usize);
    for (lane, (i, o)) in inputs.iter().zip(&outputs).enumerate() {
        let [a, b, c, d] = i.map(f32::from_bits);
        let p = c * d;
        assert_eq!(o[1], p.to_bits(), "lane {lane}: the product itself");
        let fused = a.mul_add(b, -p).to_bits();
        let unfused = (a * b + -p).to_bits();
        differ += usize::from(fused != unfused);
        as_fused += usize::from(o[0] == fused);
        as_split += usize::from(o[0] == unfused);
        assert!(o[0] == fused || o[0] == unfused, "lane {lane} on {adapter}: unexpected rounding");
        if split {
            assert_eq!(
                o[0], unfused,
                "lane {lane} on {adapter}: {a:e} * {b:e} - {p:e} is {:e}, a multiply then an add gives {:e} \
                 (fused would be {:e}): the driver fused the pair again",
                f32::from_bits(o[0]),
                f32::from_bits(unfused),
                f32::from_bits(fused),
            );
        }
    }
    assert!(differ >= lanes / 4, "the inputs must tell fused from unfused apart ({differ} of {lanes} lanes)");
    eprintln!(
        "[fma_split] {adapter}{} wave{} split={split}: {lanes} lanes, fused and unfused differ in {differ}; \
         host equals fused in {as_fused}, equals multiply-then-add in {as_split}",
        if is_warp { " (WARP)" } else { "" },
        if wave64 { 64 } else { 32 },
    );
}

#[test]
fn near_equal_products_wave32() {
    check(false, 32);
}

#[test]
fn near_equal_products_wave64() {
    check(true, 64);
}
