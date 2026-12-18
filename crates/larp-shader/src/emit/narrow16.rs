// Adapted after larpcity/larp 0a7a86bd (PR #232, GPL-3.0-or-later). See CREDITS.md.
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Legend[FAC] source file with adapted parts. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! An f32 narrowed to the f16 bits of the console's 16-bit float results,
//! rounded to nearest even: on the bits ([`emulated`]), or by the host's own
//! conversion ([`native`]) where a probe of every f32 on this device showed
//! it gives the same bits ([`NativeNarrow`]).
//!
//! DXIL leaves open how `fptrunc` rounds (D3D lets a conversion to f16 round
//! toward zero; software adapters cut the low bits off), so the host's
//! conversion is used only after [`probe_dxil`] compared it with
//! [`emulated`] for all 2^32 inputs on the device that runs the title.
//! Arithmetic stays in f32: for +, -, *, / and sqrt one f32 rounding then
//! one rounding to f16 is the correctly rounded f16 result (24 >= 2*11+2);
//! fused multiply-adds keep their round-to-odd intermediate.
//!
//! The same narrowing is in larpcity/larp@0a7a86bd (GPL-3.0-or-later) as
//! part of a full f16 lowering with a probe of selected inputs; here only
//! the narrowing changes, which measured as the cost of the 16-bit code.

use std::sync::atomic::{AtomicU8, Ordering};

use super::bitcode::{Attr, Bin, Cast, Term, V, pred};
use super::shader::{Shader, flags};

/// Whether translations narrow with the host's conversion.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NativeNarrow {
    /// On the bits ([`emulated`]): no probe ran, or it found a difference
    /// outside NaNs.
    Off,
    /// The host's conversion, with a NaN's bits made as on the console: the
    /// probe found differences only for NaN inputs.
    Guarded,
    /// The host's conversion alone: the probe found no difference.
    Plain,
}

impl NativeNarrow {
    fn from_u8(v: u8) -> Self {
        match v {
            1 => Self::Guarded,
            2 => Self::Plain,
            _ => Self::Off,
        }
    }

    /// The mode a probe's result allows ([`probe_dxil`]'s buffer). A probe
    /// that did not run every group allows nothing.
    pub fn from_probe(result: &[u32; PROBE_WORDS]) -> Self {
        if result[PROBE_GROUPS_RAN] != PROBE_GROUPS || result[PROBE_MISMATCH] != 0 {
            Self::Off
        } else if result[PROBE_NAN_MISMATCH] != 0 {
            Self::Guarded
        } else {
            Self::Plain
        }
    }
}

static MODE: AtomicU8 = AtomicU8::new(0);

#[cfg(test)]
thread_local! {
    /// For tests on this thread: [`native_narrow`] as if set to this.
    pub(crate) static TEST_NATIVE_NARROW: std::cell::Cell<Option<NativeNarrow>> =
        const { std::cell::Cell::new(None) };
}

/// Sets how translations narrow to f16 from now on. The host sets it once,
/// from its probe, before the first translation: a translation's identity
/// holds it ([`native_narrow`]).
pub fn set_native_narrow(mode: NativeNarrow) {
    MODE.store(mode as u8, Ordering::Relaxed);
}

/// How translations narrow to f16 ([`set_native_narrow`]).
pub fn native_narrow() -> NativeNarrow {
    #[cfg(test)]
    if let Some(mode) = TEST_NATIVE_NARROW.get() {
        return mode;
    }
    NativeNarrow::from_u8(MODE.load(Ordering::Relaxed))
}

/// `f` as an f16 in the low bits, rounded toward zero (`rtz`) or to nearest
/// even, on the bits. f32 denormals read as zero (they round to a zero
/// either way); an overflow is infinity to nearest, the largest half toward
/// zero; a NaN keeps the top of its payload, quieted (as RDNA2 converts).
/// `exact`: `f` is already a half value, nothing to round.
///
/// Based on skuza-oss/vodka via fixafail/Razor 20d5248, GPL-3.0-or-later.
pub(super) fn emulated(s: &mut Shader, c: usize, f: V, rtz: bool, exact: bool) -> V {
    let x = s.m.cast(c, Cast::Bitcast, f, s.t.i32);
    let (k13, k16) = (s.m.i32(13), s.m.i32(16));
    let t = s.m.bin(c, Bin::LShr, x, k16);
    let m = s.m.i32(0x8000);
    let sign = s.m.bin(c, Bin::And, t, m);
    let m = s.m.i32(0x7FFF_FFFF);
    let a = s.m.bin(c, Bin::And, x, m);
    // Normal halves: the exponent rebased, the mantissa rounded.
    let bias = s.m.i32(0x3800_0000);
    let rebased = s.m.bin(c, Bin::Sub, a, bias);
    let normal = if exact || rtz {
        s.m.bin(c, Bin::LShr, rebased, k13)
    } else {
        let one = s.m.i32(1);
        let lsb = s.m.bin(c, Bin::LShr, rebased, k13);
        let lsb = s.m.bin(c, Bin::And, lsb, one);
        let half = s.m.i32(0xFFF);
        let up = s.m.bin(c, Bin::Add, rebased, half);
        let up = s.m.bin(c, Bin::Add, up, lsb);
        s.m.bin(c, Bin::LShr, up, k13)
    };
    let inf = s.m.i32(0x7C00);
    let infinity = s.m.i32(0x7F80_0000);
    let over = s.m.cmp(c, pred::IUGE, normal, inf);
    let normal = if rtz && !exact {
        let big = s.m.i32(0x7BFF);
        let clipped = s.m.select(c, over, big, normal);
        let is_inf = s.m.cmp(c, pred::EQ, a, infinity);
        s.m.select(c, is_inf, inf, clipped)
    } else {
        s.m.select(c, over, inf, normal)
    };
    // The small path is evaluated even for normal numbers, infinity
    // and NaNs. Bound it before the bitcast so fptoui is always defined.
    // For 0 < exponent < 113 this adds 24 to the exponent exactly:
    // the rounded integer counts units of the least half subnormal.
    // Exponent-zero inputs stay below half a unit, including -0.
    let min_normal = s.m.i32(0x3880_0000);
    let small = s.m.cmp(c, pred::IULT, a, min_normal);
    let zero = s.m.i32(0);
    let bounded = s.m.select(c, small, a, zero);
    let scale = s.m.i32(24 << 23);
    let scaled = s.m.bin(c, Bin::Add, bounded, scale);
    let units = s.m.cast(c, Cast::Bitcast, scaled, s.t.f32);
    let rounded = if exact {
        units
    } else {
        let f32t = s.t.f32;
        s.op(c, "unary.f32", Attr::ReadNone, f32t, if rtz { 29 } else { 26 }, &[units])
    };
    let den = s.m.cast(c, Cast::FpToUi, rounded, s.t.i32);
    let r = s.m.select(c, small, den, normal);
    let is_nan = s.m.cmp(c, pred::IUGT, a, infinity);
    let payload = s.m.bin(c, Bin::LShr, a, k13);
    let (low10, quiet) = (s.m.i32(0x3FF), s.m.i32(0x7E00));
    let payload = s.m.bin(c, Bin::And, payload, low10);
    let nan = s.m.bin(c, Bin::Or, payload, quiet);
    let r = s.m.select(c, is_nan, nan, r);
    s.m.bin(c, Bin::Or, r, sign)
}

/// `f` as an f16 in the low bits by the host's conversion (`fptrunc` to
/// half, its bits zero-extended), rounded to nearest even on a device whose
/// probe allowed it ([`NativeNarrow`]). `guarded`: a NaN's bits are made as
/// [`emulated`] makes them, from the input.
pub(super) fn native(s: &mut Shader, c: usize, f: V, guarded: bool) -> V {
    let half = s.m.half();
    let h = s.m.cast(c, Cast::FpTrunc, f, half);
    let i16t = s.m.int(16);
    let bits = s.m.cast(c, Cast::Bitcast, h, i16t);
    let r = s.m.cast(c, Cast::ZExt, bits, s.t.i32);
    s.flags |= flags::MIN_PRECISION | flags::NATIVE_16BIT;
    if !guarded {
        return r;
    }
    let x = s.m.cast(c, Cast::Bitcast, f, s.t.i32);
    let m = s.m.i32(0x7FFF_FFFF);
    let a = s.m.bin(c, Bin::And, x, m);
    let infinity = s.m.i32(0x7F80_0000);
    let is_nan = s.m.cmp(c, pred::IUGT, a, infinity);
    let k13 = s.m.i32(13);
    let payload = s.m.bin(c, Bin::LShr, a, k13);
    let (low10, quiet) = (s.m.i32(0x3FF), s.m.i32(0x7E00));
    let payload = s.m.bin(c, Bin::And, payload, low10);
    let nan = s.m.bin(c, Bin::Or, payload, quiet);
    let k16 = s.m.i32(16);
    let t = s.m.bin(c, Bin::LShr, x, k16);
    let m = s.m.i32(0x8000);
    let sign = s.m.bin(c, Bin::And, t, m);
    let nan = s.m.bin(c, Bin::Or, nan, sign);
    s.m.select(c, is_nan, nan, r)
}

/// Words of [`probe_dxil`]'s buffer (a raw UAV at `u0, space1`, zeroed
/// before the dispatch).
pub const PROBE_WORDS: usize = 8;
/// Inputs outside NaNs whose host conversion differs from [`emulated`].
pub const PROBE_MISMATCH: usize = 0;
/// NaN inputs whose host conversion differs.
pub const PROBE_NAN_MISMATCH: usize = 1;
/// `!x` of the least input outside NaNs that differs (0: none).
pub const PROBE_FIRST: usize = 2;
/// `!x` of the least NaN input that differs (0: none).
pub const PROBE_FIRST_NAN: usize = 3;
/// Groups that ran: [`PROBE_GROUPS`] when every input was compared.
pub const PROBE_GROUPS_RAN: usize = 4;
/// The probe's group width and its dispatch: input `x` is thread
/// `x & 1023` of group `(x >> 10 & 4095, x >> 22)`.
pub const PROBE_THREADS: u32 = 1024;
pub const PROBE_DISPATCH: [u32; 3] = [4096, 1024, 1];
pub const PROBE_GROUPS: u32 = PROBE_DISPATCH[0] * PROBE_DISPATCH[1];

/// A compute program that narrows every f32 bit pattern both ways (the
/// host's conversion without the NaN guard, and [`emulated`] to nearest
/// even, the code translations use) and counts the inputs where they
/// differ: [`PROBE_MISMATCH`] and the other words. The host gives a
/// root UAV at slot 0, zeroed, of [`PROBE_WORDS`] words.
pub fn probe_dxil() -> Vec<u8> {
    probe_comparing(|s, b, f| native(s, b, f, false))
}

/// [`probe_dxil`] with the round-toward-zero narrowing in the host
/// conversion's place: a probe that must find differences outside NaNs (and
/// none for NaNs, whose bits do not depend on the rounding).
#[cfg(test)]
pub(super) fn probe_dxil_rtz() -> Vec<u8> {
    probe_comparing(|s, b, f| emulated(s, b, f, true, false))
}

/// The probe program, comparing `host`'s narrowing of each input with
/// [`emulated`] to nearest even.
fn probe_comparing(host: impl FnOnce(&mut Shader, usize, V) -> V) -> Vec<u8> {
    let mut s = Shader::new(false);
    s.threads = Some([PROBE_THREADS, 1, 1]);
    let b = s.entry;
    let i32t = s.t.i32;
    let zero = s.m.i32(0);
    let one = s.m.i32(1);
    let lane = s.op(b, "threadIdInGroup.i32", Attr::ReadNone, i32t, 95, &[zero]);
    let gx = s.op(b, "groupId.i32", Attr::ReadNone, i32t, 94, &[zero]);
    let gy = s.op(b, "groupId.i32", Attr::ReadNone, i32t, 94, &[one]);
    let (k10, k22) = (s.m.i32(10), s.m.i32(22));
    let hi = s.m.bin(b, Bin::Shl, gy, k22);
    let mid = s.m.bin(b, Bin::Shl, gx, k10);
    let x = s.m.bin(b, Bin::Or, hi, mid);
    let x = s.m.bin(b, Bin::Or, x, lane);
    let f = s.m.cast(b, Cast::Bitcast, x, s.t.f32);
    let host = host(&mut s, b, f);
    let ours = emulated(&mut s, b, f, false, false);
    let differs = s.m.cmp(b, pred::NE, host, ours);
    let m = s.m.i32(0x7FFF_FFFF);
    let a = s.m.bin(b, Bin::And, x, m);
    let infinity = s.m.i32(0x7F80_0000);
    let is_nan = s.m.cmp(b, pred::IUGT, a, infinity);
    let t = s.m.bool(true);
    let not_nan = s.m.bin(b, Bin::Xor, is_nan, t);
    let plain = s.m.bin(b, Bin::And, differs, not_nan);
    let nan = s.m.bin(b, Bin::And, differs, is_nan);
    let u = s.root_uav_handle(0);
    let ones = s.m.i32(u32::MAX);
    let inv = s.m.bin(b, Bin::Xor, x, ones);
    let (max, unsigned) = (s.m.i8(3), s.m.i8(1));
    let mut block = b;
    for (flag, count, first) in [
        (plain, PROBE_MISMATCH, PROBE_FIRST),
        (nan, PROBE_NAN_MISMATCH, PROBE_FIRST_NAN),
    ] {
        // Two atomics a wave at most: by its first lane that differs, the
        // number of lanes that differ and the greatest `!x` among them.
        let n = s.op(block, "waveAllOp", Attr::NoUnwind, i32t, 135, &[flag]);
        let rank = s.op(block, "wavePrefixOp", Attr::NoUnwind, i32t, 136, &[flag]);
        let mine = s.m.select(block, flag, inv, zero);
        let top = s.op(block, "waveActiveOp.i32", Attr::NoUnwind, i32t, 119, &[mine, max, unsigned]);
        let ahead = s.m.cmp(block, pred::EQ, rank, zero);
        let lead = s.m.bin(block, Bin::And, flag, ahead);
        let write = s.m.new_block();
        let next = s.m.new_block();
        s.m.terminate(block, Term::CondBr(lead, write, next));
        atomic(&mut s, write, u, ADD, count, n);
        atomic(&mut s, write, u, UMAX, first, top);
        s.m.terminate(write, Term::Br(next));
        block = next;
    }
    let first_thread = s.op(block, "flattenedThreadIdInGroup.i32", Attr::ReadNone, i32t, 96, &[]);
    let is_first = s.m.cmp(block, pred::EQ, first_thread, zero);
    let count = s.m.new_block();
    let done = s.m.new_block();
    s.m.terminate(block, Term::CondBr(is_first, count, done));
    atomic(&mut s, count, u, ADD, PROBE_GROUPS_RAN, one);
    s.m.terminate(count, Term::Br(done));
    s.m.terminate(done, Term::Ret);
    s.flags |= flags::WAVE_OPS;
    s.finish()
}

/// DXIL `AtomicBinOpCode`s.
const ADD: u32 = 0;
const UMAX: u32 = 7;

/// `atomicBinOp` `op` of `v` on word `word` of raw buffer `u`.
fn atomic(s: &mut Shader, block: usize, u: V, op: u32, word: usize, v: V) {
    let i32t = s.t.i32;
    let undef = s.m.undef(i32t);
    let op = s.m.i32(op);
    let offset = s.m.i32((word * 4) as u32);
    s.op(
        block,
        "atomicBinOp.i32",
        Attr::NoUnwind,
        i32t,
        78,
        &[u, op, offset, undef, undef, v],
    );
}
