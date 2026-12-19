// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! The schedule of `super::finish` with the lanes side by side (AVX2): one
//! pass of the loop is one round, and leaves every lane as the round of the
//! scalar loop would, down to the byte each lane takes. The lanes of a
//! round do not see each other but through the number of bytes taken before
//! them, so all can step at once and the bytes are then dealt out in order.
//!
//! The loop runs while a whole round's bytes are left in the stream; the
//! scalar loop takes over from the state it leaves ([`Schedule`]), and gives a
//! stream that runs out its error.
//!
//! A lane's state is below 2^32: its halves, and everything else a lane
//! holds, are 16-bit values in vectors of one per lane.

use std::arch::x86_64::*;

use super::{BUCKETS, Error, Lane, ROUND_BYTES, Schedule, STUCK, STUCK_AFTER, Tables};

/// Whether this processor has what [`rounds`] is made of.
pub(super) fn usable() -> bool {
    is_x86_feature_detected!("avx2") && is_x86_feature_detected!("popcnt")
}

const LANES: usize = 16;
/// The buckets a search steps over at most.
const STEPS: usize = BUCKETS - 1;

/// One value per lane.
#[derive(Clone, Copy)]
#[repr(align(32))]
struct Row([u16; LANES]);

/// A model as the loop reads it: bucket 0's frequency and first slot, then
/// what each further bucket adds to them. The bucket of a slot is the number
/// of `last` values below it.
#[derive(Clone, Copy)]
pub(super) struct Model {
    freq: u16,
    start: u16,
    /// The last slot of bucket `k`, its top bit flipped (the vector compare
    /// is a signed one).
    last: [u16; STEPS],
    freq_add: [u16; STEPS],
    start_add: [u16; STEPS],
}

impl Model {
    pub(super) fn new(freq: &[u32; BUCKETS], start: &[u32; BUCKETS + 1]) -> Model {
        // Bucket 0's one symbol does not own slot 0: it starts at slot 1 and
        // is one shorter. Past the model's last bucket `last` is 65535,
        // which no slot is above.
        let f = |b: usize| (freq[b] as u16).wrapping_sub(u16::from(b == 0));
        let s = |b: usize| (start[b] as u16).wrapping_add(u16::from(b == 0));
        Model {
            freq: f(0),
            start: s(0),
            last: std::array::from_fn(|k| (start[k + 1] - 1) as u16 ^ 0x8000),
            freq_add: std::array::from_fn(|k| f(k + 1).wrapping_sub(f(k))),
            start_add: std::array::from_fn(|k| s(k + 1).wrapping_sub(s(k))),
        }
    }
}

/// The lanes' models, one column per lane.
struct Models {
    freq: Row,
    start: Row,
    last: [Row; STEPS],
    freq_add: [Row; STEPS],
    start_add: [Row; STEPS],
}

impl Models {
    fn set(&mut self, lane: usize, m: &Model) {
        self.freq.0[lane] = m.freq;
        self.start.0[lane] = m.start;
        for k in 0..STEPS {
            self.last[k].0[lane] = m.last[k];
            self.freq_add[k].0[lane] = m.freq_add[k];
            self.start_add[k].0[lane] = m.start_add[k];
        }
    }
}

/// Per mask of eight lanes, how many of it come before each.
const BEFORE: [[u8; 8]; 256] = {
    let mut all = [[0; 8]; 256];
    let mut mask = 0;
    while mask < 256 {
        let (mut k, mut n) = (0, 0);
        while k < 8 {
            all[mask][k] = n;
            n += (mask >> k & 1) as u8;
            k += 1;
        }
        mask += 1;
    }
    all
};

/// Bucket -> its first symbol.
const FIRST_SYMBOL: [u8; 16] = [0, 1, 2, 4, 8, 16, 32, 64, 128, 0, 0, 0, 0, 0, 0, 0];

#[inline]
#[target_feature(enable = "avx2")]
fn load(r: &Row) -> __m256i {
    // SAFETY: a `Row` is 32 bytes at a multiple of 32.
    unsafe { _mm256_load_si256(r.0.as_ptr().cast()) }
}

#[inline]
#[target_feature(enable = "avx2")]
fn save(v: __m256i) -> Row {
    let mut r = Row([0; LANES]);
    // SAFETY: as in `load`.
    unsafe { _mm256_store_si256(r.0.as_mut_ptr().cast(), v) };
    r
}

/// The low byte of each lane's value (below 256), or a mask's bytes.
#[inline]
#[target_feature(enable = "avx2")]
fn bytes(v: __m256i, mask: bool) -> __m128i {
    let (lo, hi) = (_mm256_castsi256_si128(v), _mm256_extracti128_si256::<1>(v));
    if mask { _mm_packs_epi16(lo, hi) } else { _mm_packus_epi16(lo, hi) }
}

/// A mask's lanes as bits.
#[inline]
#[target_feature(enable = "avx2")]
fn bits(mask: __m256i) -> u32 {
    _mm_movemask_epi8(bytes(mask, true)) as u32
}

#[inline]
#[target_feature(enable = "avx2")]
fn none(mask: __m256i) -> bool {
    _mm256_testz_si256(mask, mask) != 0
}

/// Writes the symbols of one block record: `first` and `second` hold symbol
/// 0 and 1 of each lane (`second` only where a lane has two per block).
#[inline]
#[target_feature(enable = "avx2")]
fn write_record(records: &mut [u8], at: usize, stride: usize, first: __m128i, second: Option<__m128i>) {
    let (lo, hi) = match second {
        None => (first, _mm_setzero_si128()),
        Some(second) => (_mm_unpacklo_epi8(first, second), _mm_unpackhi_epi8(first, second)),
    };
    let mut whole = [0u8; 32];
    // A store past this record's end lands in the next one, which is
    // written later; the last records are copied to their length.
    let to = match records.get_mut(at..at + 32) {
        Some(to) => to,
        None => &mut whole[..],
    };
    // SAFETY: `to` is 32 bytes.
    unsafe {
        _mm_storeu_si128(to.as_mut_ptr().cast(), lo);
        _mm_storeu_si128(to.as_mut_ptr().add(16).cast(), hi);
    }
    if records.len() < at + 32 {
        records[at..at + stride].copy_from_slice(&whole[..stride]);
    }
}

/// Runs rounds from the start of the stream `src` while a round's bytes are
/// left in it and blocks are owed; returns the bytes taken and leaves `run`
/// as the scalar loop has it at that point.
///
/// # Safety
/// The processor must have AVX2 and POPCNT ([`usable`]).
#[target_feature(enable = "avx2,popcnt")]
pub(super) unsafe fn rounds(
    t: &Tables,
    per: usize,
    blocks: usize,
    src: &[u8],
    records: &mut [u8],
    run: &mut Schedule,
) -> Result<usize, Error> {
    let n = run.lanes().len();
    let (total, stride) = (blocks * per, n * per);
    assert!(n <= LANES && (per == 1 || per == 2) && stride <= 32 && records.len() == blocks * stride);

    let zero = _mm256_setzero_si256();
    let ones = _mm256_cmpeq_epi16(zero, zero);
    let one = _mm256_set1_epi16(1);
    let flip = _mm256_set1_epi16(i16::MIN);
    let byte = _mm256_set1_epi16(0xff);
    let low_top = _mm256_set1_epi16(0x100);
    // SAFETY: 16 bytes.
    let symbols = _mm256_broadcastsi128_si256(unsafe { _mm_loadu_si128(FIRST_SYMBOL.as_ptr().cast()) });
    let round_bytes = _mm_set1_epi8(ROUND_BYTES as i8);

    let alive = load(&Row(std::array::from_fn(|j| if j < n { !0 } else { 0 })));
    let dead = _mm256_xor_si256(alive, ones);

    // Masks: all bits of a lane's value set or none. A lane past the
    // format's last is never active and always done.
    let mut need = alive;
    let mut done = dead;
    let (mut payload, mut latched, mut has_out, mut stalled) = (zero, zero, zero, zero);
    let mut reset = zero;
    // Values. `left` holds at most 65535 of a fragment's bytes, `more` the
    // rest (a fragment has up to 65792).
    let (mut xl, mut xh, mut left, mut latch, mut out) = (zero, zero, zero, zero, zero);
    let (mut row, mut first) = (zero, _mm_setzero_si128());
    let mut more = [0u16; LANES];
    let mut some_more = 0u32;
    let blank = Row([0; LANES]);
    let mut models =
        Models { freq: blank, start: blank, last: [blank; STEPS], freq_add: [blank; STEPS], start_add: [blank; STEPS] };
    let lanes = run.lanes_mut();

    let (mut used, mut pos, mut idle) = (0usize, 0usize, 0u32);
    while pos < total && src.len() - used >= ROUND_BYTES {
        // The step of every lane that is not stalled. First the lanes that
        // are in a fragment's payload, by the state before the headers.
        let active = _mm256_andnot_si256(stalled, alive);
        let p = _mm256_and_si256(active, payload);
        let header = _mm256_andnot_si256(payload, _mm256_and_si256(active, latched));
        if !none(header) {
            // A header or length byte: one lane after another.
            let mut which = bits(header);
            let bytes = save(latch);
            let (mut l, mut pay, mut rst) = (save(left), save(payload), save(reset));
            while which != 0 {
                let j = which.trailing_zeros() as usize;
                which &= which - 1;
                let lane = &mut lanes[j];
                let was = lane.phase;
                lane.header(bytes.0[j] as u8);
                if was == 0 {
                    models.set(j, &t.wide[usize::from(lane.model)]);
                    rst.0[j] = if lane.reset { !0 } else { 0 };
                }
                if lane.phase == 3 {
                    // The mask says so from here; the fragment's end finds
                    // the phase back at 0.
                    lane.phase = 0;
                    pay.0[j] = !0;
                    l.0[j] = lane.left.min(0xffff) as u16;
                    more[j] = (lane.left - u32::from(l.0[j])) as u16;
                    some_more |= u32::from(more[j] != 0) << j;
                }
            }
            (left, payload, reset) = (load(&l), load(&pay), load(&rst));
            latched = _mm256_andnot_si256(header, latched);
            need = _mm256_or_si256(need, header);
        }
        // Below 2^24 the latched byte goes in.
        let small = _mm256_cmpeq_epi16(_mm256_min_epu16(xh, byte), xh);
        let take = _mm256_and_si256(p, _mm256_and_si256(small, latched));
        let x1l = _mm256_blendv_epi8(xl, _mm256_or_si256(_mm256_slli_epi16::<8>(xl), latch), take);
        let x1h = _mm256_blendv_epi8(
            xh,
            _mm256_or_si256(_mm256_slli_epi16::<8>(xh), _mm256_srli_epi16::<8>(xl)),
            take,
        );
        latched = _mm256_andnot_si256(take, latched);
        left = _mm256_add_epi16(left, take);
        let mut spent = _mm256_cmpeq_epi16(left, zero);
        if some_more != 0 {
            let mut which = bits(_mm256_and_si256(p, spent)) & some_more;
            if which != 0 {
                some_more &= !which;
                let mut l = save(left);
                while which != 0 {
                    let j = which.trailing_zeros() as usize;
                    which &= which - 1;
                    l.0[j] = std::mem::take(&mut more[j]);
                }
                left = load(&l);
                spent = _mm256_cmpeq_epi16(left, zero);
            }
        }
        let empty = _mm256_xor_si256(latched, ones);
        need = _mm256_blendv_epi8(need, _mm256_andnot_si256(spent, empty), p);
        // Above 2^24 a symbol comes out; at or below it a lane with no bytes
        // left has come to its fragment's end.
        let below = _mm256_cmpeq_epi16(_mm256_min_epu16(x1h, byte), x1h);
        let at = _mm256_and_si256(_mm256_cmpeq_epi16(x1h, low_top), _mm256_cmpeq_epi16(x1l, zero));
        let low = _mm256_or_si256(below, at);
        let decodes = _mm256_andnot_si256(low, p);
        let ends = _mm256_and_si256(_mm256_and_si256(low, p), spent);

        // The bucket of the slot, with its frequency and first slot.
        let slot = x1l;
        let s = _mm256_xor_si256(slot, flip);
        let mut bucket = zero;
        let (mut freq, mut start) = (load(&models.freq), load(&models.start));
        for k in 0..STEPS {
            let past = _mm256_cmpgt_epi16(s, load(&models.last[k]));
            bucket = _mm256_sub_epi16(bucket, past);
            freq = _mm256_add_epi16(freq, _mm256_and_si256(past, load(&models.freq_add[k])));
            start = _mm256_add_epi16(start, _mm256_and_si256(past, load(&models.start_add[k])));
        }
        // Which of the bucket's symbols: the offset over the frequency. Both
        // are below 2^16, where the rounded single-precision quotient is
        // below the next whole number whenever the exact one is (they are at
        // least 2^-16 of it apart). Bucket 0 has one symbol.
        let offset = _mm256_sub_epi16(slot, start);
        let over = |o: __m256i, f: __m256i| _mm256_cvttps_epi32(_mm256_div_ps(_mm256_cvtepi32_ps(o), _mm256_cvtepi32_ps(f)));
        let q = _mm256_packus_epi32(
            over(_mm256_unpacklo_epi16(offset, zero), _mm256_unpacklo_epi16(freq, zero)),
            over(_mm256_unpackhi_epi16(offset, zero), _mm256_unpackhi_epi16(freq, zero)),
        );
        let q = _mm256_andnot_si256(_mm256_cmpeq_epi16(bucket, zero), q);
        let rest = _mm256_sub_epi16(offset, _mm256_mullo_epi16(q, freq));
        let symbol = _mm256_add_epi16(_mm256_shuffle_epi8(symbols, bucket), q);
        // x / 2^16 * freq + rest, in halves. Slot 0 (in no valid stream) has
        // the rest -1: its upper half is all ones too.
        let product = _mm256_mullo_epi16(x1h, freq);
        let x2l = _mm256_add_epi16(product, rest);
        let no_carry = _mm256_cmpeq_epi16(_mm256_max_epu16(x2l, product), x2l);
        let x2h = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mulhi_epu16(x1h, freq), _mm256_add_epi16(no_carry, one)),
            _mm256_cmpeq_epi16(slot, zero),
        );
        // A fragment's end keeps the state from before this step, or none.
        let kept = _mm256_andnot_si256(reset, ends);
        xl = _mm256_blendv_epi8(_mm256_andnot_si256(_mm256_andnot_si256(kept, ends), _mm256_blendv_epi8(x1l, xl, kept)), x2l, decodes);
        xh = _mm256_blendv_epi8(_mm256_andnot_si256(_mm256_andnot_si256(kept, ends), _mm256_blendv_epi8(x1h, xh, kept)), x2h, decodes);
        payload = _mm256_andnot_si256(ends, payload);
        need = _mm256_or_si256(need, _mm256_and_si256(ends, empty));
        out = _mm256_blendv_epi8(out, symbol, decodes);
        has_out = _mm256_or_si256(has_out, decodes);

        // The round's bytes, to the lanes that ask, in order. A lane whose
        // symbol waits for the others' does not ask.
        let waiting = _mm256_and_si256(has_out, done);
        let asking = _mm256_andnot_si256(waiting, need);
        let asking_bytes = bytes(asking, true);
        let which = _mm_movemask_epi8(asking_bytes) as u32;
        let mut granted = zero;
        if which != 0 {
            let half = (which & 0xff).count_ones();
            let before = |mask: u32| i64::from_le_bytes(BEFORE[(mask & 0xff) as usize]);
            let index = _mm_add_epi8(
                _mm_set_epi64x(before(which >> 8), before(which)),
                _mm_set_epi64x(i64::from(half) * 0x0101_0101_0101_0101, 0),
            );
            // SAFETY: the loop's condition leaves eight bytes at `used`.
            let next = unsafe { _mm_loadl_epi64(src.as_ptr().add(used).cast()) };
            granted = _mm256_cvtepi8_epi16(_mm_and_si128(asking_bytes, _mm_cmpgt_epi8(round_bytes, index)));
            latch = _mm256_blendv_epi8(latch, _mm256_cvtepu8_epi16(_mm_shuffle_epi8(next, index)), granted);
            latched = _mm256_or_si256(latched, granted);
            used += (which.count_ones() as usize).min(ROUND_BYTES);
        }
        stalled = _mm256_or_si256(_mm256_andnot_si256(granted, asking), waiting);
        let delivers = _mm256_andnot_si256(stalled, has_out);
        row = _mm256_blendv_epi8(row, out, delivers);
        has_out = _mm256_and_si256(has_out, stalled);
        done = _mm256_or_si256(done, delivers);
        if _mm256_testc_si256(done, ones) != 0 {
            let symbols = bytes(row, false);
            if per == 1 {
                write_record(records, pos * stride, stride, symbols, None);
            } else if pos.is_multiple_of(2) {
                first = symbols;
            } else {
                write_record(records, pos / 2 * stride, stride, first, Some(symbols));
            }
            pos += 1;
            done = dead;
        }
        idle = if which == 0 && none(delivers) { idle + 1 } else { 0 };
        if idle > STUCK_AFTER {
            return Err(STUCK);
        }
    }

    // As the scalar loop has it here.
    let at = pos / per * stride + pos % per;
    if pos < total {
        let mut half = [0u8; 16];
        // SAFETY: 16 bytes.
        unsafe { _mm_storeu_si128(half.as_mut_ptr().cast(), first) };
        let row = save(row);
        let here = bits(_mm256_andnot_si256(dead, done));
        for j in 0..n {
            if pos % per == 1 {
                records[at - 1 + j * per] = half[j];
            }
            if here >> j & 1 != 0 {
                records[at + j * per] = row.0[j] as u8;
            }
        }
    }
    let (xl, xh, l, latch, out) = (save(xl), save(xh), save(left), save(latch), save(out));
    let (payload, latched, has_out, stalled, need) =
        (save(payload), save(latched), save(has_out), save(stalled), save(need));
    for (j, lane) in lanes.iter_mut().enumerate() {
        let in_payload = payload.0[j] != 0;
        *lane = Lane {
            phase: if in_payload { 3 } else { lane.phase },
            need: need.0[j] != 0,
            latch: (latched.0[j] != 0).then_some(latch.0[j] as u8),
            out: (has_out.0[j] != 0).then_some(out.0[j] as u8),
            stalled: stalled.0[j] != 0,
            x: u32::from(xh.0[j]) << 16 | u32::from(xl.0[j]),
            left: if in_payload { u32::from(l.0[j]) + u32::from(more[j]) } else { lane.left },
            ..*lane
        };
    }
    (run.pos, run.at, run.idle) = (pos, at, idle);
    run.done = bits(_mm256_andnot_si256(dead, done));
    Ok(used)
}
