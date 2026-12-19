//! BCPack: lossless packing of BC1-BC7 block streams, as the console's
//! DirectStorage hardware unpacks them. Decode only; BC2 is left out (no
//! title data uses it).
//!
//! A packed stream has no header. It is 12 or 16 interleaved rANS *lanes*;
//! each lane is a run of fragments (header byte, length, payload) coded with
//! one of 128 static models, and a fixed schedule decides which lane takes
//! the next input byte. The lanes' symbols form one record per block: two
//! back references (to one of the last 256 blocks, or to a per-format
//! dictionary that stands in for blocks -1 to -255) and the residuals of the
//! endpoints and indices against them. The models, the index rank tables,
//! the BC7 control codes and the dictionaries are constants of the format,
//! kept in `bcpack-tables.bin` beside this file ([`Tables::builtin`]).

use std::cell::RefCell;
use std::fmt;

/// The decoder as it was before its lanes stepped side by side, byte for
/// byte the file of v0.3.3: the tests hold this one to its results.
#[cfg(test)]
#[allow(dead_code)]
#[path = "bcpack-reference.rs"]
mod reference;
#[cfg(target_arch = "x86_64")]
#[path = "bcpack/wide.rs"]
mod wide;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Error(pub &'static str);

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "BCPack: {}", self.0)
    }
}

impl std::error::Error for Error {}

const MODELS: usize = 128;
const BUCKETS: usize = 9;
const HISTORY: usize = 256;
const DICTIONARY: usize = 255;
/// rANS: decode while the state is above this, read while below.
const LOW: u32 = 1 << 24;
/// Input bytes per schedule round.
const ROUND_BYTES: usize = 8;

/// The tables larp ships with (see [`Tables::parse`]).
const BUILTIN: &[u8] = include_bytes!("bcpack-tables.bin");

/// What decides this decoder's output: the source of the decoder whose
/// output is the rule (`bcpack-reference.rs`, built in tests only) and the
/// tables. The storage module's store of decoded results is valid only for
/// one such rule, and is emptied when either changes. This file is made to
/// give the same bytes and may change without emptying it; a change that
/// means other bytes goes into the reference too.
pub const IDENTITY: [&[u8]; 2] = [include_bytes!("bcpack-reference.rs"), BUILTIN];

/// Bytes of the table file (see [`Tables::parse`]).
pub const TABLES_SIZE: usize = MODELS * BUCKETS * 2
    + 256
    + 64
    + 256
    + 64
    + 64
    + 512 * 2
    + DICTIONARY * (6 + 16 + 8 + 32 + 2 + 16 + 4 + 32 + 25 + 33 + 50 + 66);

/// Endpoints and indices of BC1, BC3, BC4 and BC5: small unsigned values,
/// summed per element modulo the element's width.
#[derive(Clone, Copy, Default)]
struct Plain {
    ep: [u8; 8],
    ix: [u8; 32],
}

#[derive(Clone, Copy, Default)]
struct Bc6Ep {
    /// Endpoint 0 R G B, then endpoints 1-3, left-aligned and biased.
    e: [[u16; 3]; 4],
}

#[derive(Clone, Copy, Default)]
struct Bc6Ix {
    mode: u8,
    ix: [i16; 16],
}

#[derive(Clone, Copy, Default)]
struct Bc7Ep {
    ctrl: u16,
    /// Per subset: R0 R1 G0 G1 B0 B1 A0 A1, left-aligned.
    rows: [[u16; 8]; 3],
}

#[derive(Clone, Copy, Default)]
struct Bc7Ix {
    bits: [u8; 2],
    ix: [[i16; 16]; 2],
}

/// The format's constant tables.
pub struct Tables {
    freq: [[u32; BUCKETS]; MODELS],
    /// Each bucket's first slot; 65536 past the model's last, and one more
    /// 65536 at the end so a bucket always has a next start.
    start: [[u32; BUCKETS + 1]; MODELS],
    /// Per model, the bucket of the first slot of each 256-slot window: the
    /// search for a slot's bucket starts there and seldom moves on.
    bucket: Box<[[u8; 256]; MODELS]>,
    /// ceil(2^32 / freq): exact division for the offsets inside a bucket.
    recip: [[u64; BUCKETS]; MODELS],
    /// The models as the side-by-side loop reads them.
    #[cfg(target_arch = "x86_64")]
    wide: Box<[wide::Model]>,
    rank1: [u8; 256],
    rank3a: [u8; 64],
    rank3c: [u8; 256],
    rank4: [u8; 64],
    rank5: [u8; 64],
    ctrl7: [u16; 512],
    bc1: Vec<Plain>,
    bc3: Vec<Plain>,
    bc4: Vec<Plain>,
    bc5: Vec<Plain>,
    bc6: Vec<(Bc6Ep, Bc6Ix)>,
    bc7: Vec<(Bc7Ep, Bc7Ix)>,
}

struct Reader<'a>(&'a [u8]);

impl Reader<'_> {
    fn bytes<const N: usize>(&mut self) -> Result<[u8; N], Error> {
        let (head, rest) = self
            .0
            .split_first_chunk::<N>()
            .ok_or(Error("table file ends early"))?;
        self.0 = rest;
        Ok(*head)
    }
    fn u8(&mut self) -> Result<u8, Error> {
        Ok(self.bytes::<1>()?[0])
    }
    fn u16(&mut self) -> Result<u16, Error> {
        Ok(u16::from_le_bytes(self.bytes()?))
    }
}

impl Tables {
    /// The tables larp ships with.
    pub fn builtin() -> Result<Tables, Error> {
        Tables::parse(BUILTIN)
    }

    /// Reads the table file: 128 x 9 u16 model frequencies (per bucket, the
    /// frequency of each of its symbols), the rank tables (BC1 256 B, BC3
    /// alpha 64 B and colour 256 B, BC4 64 B, BC5 64 B), 512 u16 BC7 control
    /// words, then 255 dictionary entries per format in format order: BC1
    /// 6 + 16 B, BC3 8 + 32 B, BC4 2 + 16 B, BC5 4 + 32 B, BC6H (u8 mode,
    /// 12 u16, u8 mode, 16 i16), BC7 (u16 control, 24 u16, 2 u8, 32 i16).
    /// Little-endian, no padding. Every model must tile 65536.
    pub fn parse(bytes: &[u8]) -> Result<Tables, Error> {
        Tables::parse_with(bytes, old_bc7_reading())
    }

    /// [`Tables::parse`], with the BC7 dictionary's indices read as before
    /// the fix when `old_bc7` is set (see [`old_bc7_reading`]).
    pub fn parse_with(bytes: &[u8], old_bc7: bool) -> Result<Tables, Error> {
        if bytes.len() != TABLES_SIZE {
            return Err(Error("table file has the wrong size"));
        }
        let mut r = Reader(bytes);
        let mut freq = [[0u32; BUCKETS]; MODELS];
        let mut start = [[0u32; BUCKETS + 1]; MODELS];
        let mut bucket = Box::new([[0u8; 256]; MODELS]);
        let mut recip = [[0u64; BUCKETS]; MODELS];
        for m in 0..MODELS {
            for f in &mut freq[m] {
                *f = u32::from(r.u16()?);
            }
            // Model 16 g + shape has g + 2 buckets; bucket b > 0 holds 2^(b-1) symbols.
            let used = m / 16 + 2;
            let mut at = 0u32;
            for b in 0..used {
                if freq[m][b] == 0 {
                    return Err(Error("a model has an empty bucket"));
                }
                start[m][b] = at;
                recip[m][b] = (1u64 << 32).div_ceil(u64::from(freq[m][b]));
                at += freq[m][b] << b.saturating_sub(1);
            }
            if at != 1 << 16 {
                return Err(Error("a model does not tile 65536"));
            }
            start[m][used..].fill(1 << 16);
            for (window, b) in bucket[m].iter_mut().enumerate() {
                let first = (window as u32) << 8;
                *b = start[m][1..].iter().filter(|&&s| s <= first).count() as u8;
            }
        }
        #[cfg(target_arch = "x86_64")]
        let wide = freq.iter().zip(&start).map(|(f, s)| wide::Model::new(f, s)).collect();
        let rank1 = r.bytes()?;
        let rank3a = r.bytes()?;
        let rank3c = r.bytes()?;
        let rank4 = r.bytes()?;
        let rank5 = r.bytes()?;
        let mut ctrl7 = [0u16; 512];
        for c in &mut ctrl7 {
            *c = r.u16()?;
        }
        let mut plain = |ep: usize, ix: usize| -> Result<Vec<Plain>, Error> {
            (0..DICTIONARY)
                .map(|_| -> Result<Plain, Error> {
                    let mut p = Plain::default();
                    for v in &mut p.ep[..ep] {
                        *v = r.u8()?;
                    }
                    for v in &mut p.ix[..ix] {
                        *v = r.u8()?;
                    }
                    Ok(p)
                })
                .collect()
        };
        let bc1 = plain(6, 16)?;
        let bc3 = plain(8, 32)?;
        let bc4 = plain(2, 16)?;
        let bc5 = plain(4, 32)?;
        let bc6 = (0..DICTIONARY)
            .map(|_| -> Result<(Bc6Ep, Bc6Ix), Error> {
                // The endpoint entry's mode byte plays no part in decoding.
                let _ = r.u8()?;
                let mut ep = Bc6Ep::default();
                for v in ep.e.as_flattened_mut() {
                    *v = r.u16()?;
                }
                let mut ix = Bc6Ix {
                    mode: r.u8()?,
                    ..Default::default()
                };
                for v in &mut ix.ix {
                    *v = r.u16()? as i16;
                }
                Ok((ep, ix))
            })
            .collect::<Result<Vec<_>, Error>>()?;
        let bc7 = (0..DICTIONARY)
            .map(|_| -> Result<(Bc7Ep, Bc7Ix), Error> {
                let mut ep = Bc7Ep {
                    ctrl: r.u16()?,
                    ..Default::default()
                };
                for v in ep.rows.as_flattened_mut() {
                    *v = r.u16()?;
                }
                let mut ix = Bc7Ix {
                    bits: [r.u8()?, r.u8()?],
                    ..Default::default()
                };
                // The 32 index slots follow the widths. The first word holds
                // the widths again in all entries but the first, yet the
                // console's decoder (GDK BCPack.dll, compared byte for byte on
                // the title's streams) takes it as pixel 0's index: read the
                // old way, the stored indices land one pixel early and BC7
                // blocks built from the dictionary come out wrong. The last
                // word spills into set 1, which no entry uses (0 bits).
                if old_bc7 {
                    // The reading before the fix: skip the word, 31 indices.
                    let _ = r.u16()?;
                    for v in &mut ix.ix.as_flattened_mut()[..31] {
                        *v = r.u16()? as i16;
                    }
                } else {
                    for v in ix.ix.as_flattened_mut() {
                        *v = r.u16()? as i16;
                    }
                }
                Ok((ep, ix))
            })
            .collect::<Result<Vec<_>, Error>>()?;
        Ok(Tables {
            freq,
            start,
            bucket,
            recip,
            #[cfg(target_arch = "x86_64")]
            wide,
            rank1,
            rank3a,
            rank3c,
            rank4,
            rank5,
            ctrl7,
            bc1,
            bc3,
            bc4,
            bc5,
            bc6,
            bc7,
        })
    }
}

/// `LARP_BCPACK_OLD_BC7=1`: read the BC7 dictionary's indices as before the
/// fix (skip the word after the widths, 31 indices), for an A/B. Off by
/// default: that reading differs from the console's decoder.
pub fn old_bc7_reading() -> bool {
    std::env::var_os("LARP_BCPACK_OLD_BC7").is_some_and(|v| v == "1")
}

const MAX_RETAINED_RECORDS: usize = 8 << 20;

thread_local! {
    static RECORDS: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
}

/// Unpacks `src` (BC number `bc`, 1 and 3-7) into `dst`, whose length gives
/// the block count. The stream carries no size: bytes after the last one the
/// lanes need are ignored, a stream that runs out is an error.
pub fn decode(bc: u8, src: &[u8], dst: &mut [u8], tables: &Tables) -> Result<(), Error> {
    let block = match bc {
        1 | 4 => 8,
        3 | 5 | 6 | 7 => 16,
        _ => return Err(Error("unsupported BC format")),
    };
    if dst.is_empty() || !dst.len().is_multiple_of(block) {
        return Err(Error("destination is not a whole number of blocks"));
    }
    let blocks = dst.len() / block;
    let (widths, per): (&[u8], usize) = match bc {
        1 => (&[7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7], 1),
        3 => (&[3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7], 2),
        4 => (&[7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5], 1),
        5 => (&[3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5], 2),
        6 => (&[3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4], 2),
        _ => (&[3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4], 2),
    };
    let stride = widths.len() * per;
    RECORDS.with(|scratch| {
        let mut records = scratch.borrow_mut();
        records.clear();
        records.resize(blocks * stride, 0);
        let res = (|| {
            lanes(tables, widths, per, blocks, src, &mut records)?;
            let records = records.chunks_exact(stride);
            let out = dst.chunks_exact_mut(block);
            let t = tables;
            match bc {
                1 => plain(records, out, &t.bc1, &BC1, |s| bc1_residual(t, s), bc1_pack),
                3 => plain(records, out, &t.bc3, &BC3, |s| bc3_residual(t, s), bc3_pack),
                4 => plain(records, out, &t.bc4, &BC4, |s| bc4_residual(t, s), bc4_pack),
                5 => plain(records, out, &t.bc5, &BC5, |s| bc5_residual(t, s), bc5_pack),
                6 => bc6(records, out, &t.bc6),
                _ => bc7(records, out, t),
            }
        })();
        if records.capacity() > MAX_RETAINED_RECORDS {
            records.clear();
            records.shrink_to(MAX_RETAINED_RECORDS);
        }
        res
    })
}

// Lanes.

#[derive(Clone, Copy, Default)]
struct Lane {
    /// Symbol bits - 1 at the full alphabet.
    width: u8,
    /// 0 header, 1 length (low byte), 2 length high byte, 3 payload.
    phase: u8,
    long: bool,
    reset: bool,
    model: u8,
    need: bool,
    latch: Option<u8>,
    out: Option<u8>,
    stalled: bool,
    x: u32,
    left: u32,
}

impl Lane {
    /// The byte `b` of a fragment's head: its header or its length.
    fn header(&mut self, b: u8) {
        self.need = true;
        match self.phase {
            0 => {
                // The top two bits shrink the alphabet; width >= 3.
                let group = self.width - (b >> 6);
                self.model = group * 16 + (b & 15);
                self.reset = b & 0x10 != 0;
                self.long = b & 0x20 != 0;
                self.left = 0;
                self.phase = 1;
            }
            1 if self.long => {
                self.left = b.into();
                self.phase = 2;
            }
            1 => {
                self.left = u32::from(b) + 1;
                self.phase = 3;
            }
            _ => {
                self.left = (u32::from(b) << 8 | self.left) + 257;
                self.phase = 3;
            }
        }
    }

    /// One step: take the latched byte (header, length or payload) and
    /// decode at most one symbol.
    fn step(&mut self, t: &Tables) {
        if self.phase != 3 {
            if let Some(b) = self.latch.take() {
                self.header(b);
            }
            return;
        }
        let mut x = self.x;
        if x < LOW
            && let Some(b) = self.latch.take()
        {
            self.left = self.left.wrapping_sub(1);
            x = x << 8 | u32::from(b);
        }
        self.need = self.left != 0 && self.latch.is_none();
        if x > LOW {
            let freq = &t.freq[usize::from(self.model)];
            let start = &t.start[usize::from(self.model)];
            let slot = x & 0xffff;
            // The bucket: starts are ascending, and 65536 past the model's last.
            let b = bucket_of(t, self.model, slot);
            // Bucket 0 holds symbol 0, which owns slots 1 .. f[0] - 1 (slot 0
            // is never used). Bucket b > 0 holds 2^(b-1) symbols of frequency
            // f[b] from start[b] on; offset and frequency are below 2^16, where
            // the reciprocal divides exactly.
            let (sym, f, rem) = if b == 0 {
                (0, freq[0] - 1, slot.wrapping_sub(1))
            } else {
                let offset = slot - start[b];
                let q = ((u64::from(offset) * t.recip[usize::from(self.model)][b]) >> 32) as u32;
                ((1u32 << (b - 1)) + q, freq[b], offset - q * freq[b])
            };
            self.x = (x >> 16).wrapping_mul(f).wrapping_add(rem);
            self.out = Some(sym as u8);
        } else if self.left != 0 {
            // At exactly 2^24 the lane neither reads nor decodes again; only a
            // lane that has delivered its symbols may end up there.
            self.x = x;
        } else {
            // The fragment ends; a byte read in this step does not reach the carried state.
            self.phase = 0;
            self.need = self.latch.is_none();
            if self.reset {
                self.x = 0;
            }
        }
    }
}

/// The bucket holding `slot` (below 65536): the last whose start is at or
/// below it. The window table gives the bucket of the window's first slot;
/// later buckets that start inside the window are stepped over.
#[inline]
fn bucket_of(t: &Tables, model: u8, slot: u32) -> usize {
    let start = &t.start[usize::from(model)];
    let mut b = usize::from(t.bucket[usize::from(model)][(slot >> 8) as usize]);
    while start[b + 1] <= slot {
        b += 1;
    }
    b
}

/// The lanes in the middle of a stream, between two rounds.
struct Schedule {
    lanes: [Lane; 16],
    /// How many of them the format has.
    count: usize,
    /// The symbol every lane is at, and where lane 0's goes; lane j's is
    /// `per * j` further on.
    pos: usize,
    at: usize,
    /// The lanes that have delivered it.
    done: u32,
    /// Rounds in a row that read and delivered nothing.
    idle: u32,
}

impl Schedule {
    fn new(widths: &[u8]) -> Schedule {
        let mut lanes = [Lane::default(); 16];
        for (lane, &width) in lanes.iter_mut().zip(widths) {
            lane.width = width;
            lane.need = true;
        }
        Schedule { lanes, count: widths.len(), pos: 0, at: 0, done: 0, idle: 0 }
    }

    #[cfg(target_arch = "x86_64")]
    fn lanes(&self) -> &[Lane] {
        &self.lanes[..self.count]
    }

    fn lanes_mut(&mut self) -> &mut [Lane] {
        &mut self.lanes[..self.count]
    }
}

/// Rounds that read and deliver nothing before the stream is given up: no
/// lane can go on.
const STUCK_AFTER: u32 = 3;
const STUCK: Error = Error("the stream ends early or is corrupt");

/// Decodes `per` symbols per block on every lane into `records` (one record
/// of `widths.len() * per` symbols per block), taking the bytes of `src` in
/// the order of the schedule: each round the lanes step in order and take
/// at most 8 bytes between them.
fn lanes(
    t: &Tables,
    widths: &[u8],
    per: usize,
    blocks: usize,
    src: &[u8],
    records: &mut [u8],
) -> Result<(), Error> {
    let mut run = Schedule::new(widths);
    #[cfg(target_arch = "x86_64")]
    if wide::usable() {
        // SAFETY: the processor has what it asks for.
        let used = unsafe { wide::rounds(t, per, blocks, src, records, &mut run) }?;
        return finish(t, per, blocks, &src[used..], records, &mut run);
    }
    finish(t, per, blocks, src, records, &mut run)
}

/// [`lanes`] from the state `run` on, one lane's step after another.
fn finish(
    t: &Tables,
    per: usize,
    blocks: usize,
    src: &[u8],
    records: &mut [u8],
    run: &mut Schedule,
) -> Result<(), Error> {
    let mut next = src.iter().copied();
    let stride = run.count * per;
    let full = (1u32 << run.count) - 1;
    let (mut pos, mut at, mut done, mut idle) = (run.pos, run.at, run.done, run.idle);
    let lanes = run.lanes_mut();
    while pos < blocks * per {
        let (mut taken, mut moved) = (0, false);
        for (j, lane) in lanes.iter_mut().enumerate() {
            let bit = 1 << j;
            let before = taken;
            if !lane.stalled {
                lane.step(t);
            }
            let waiting = lane.out.is_some() && done & bit != 0;
            if lane.need && !waiting && taken < ROUND_BYTES {
                // Past the end nothing arrives; in a valid stream only finished lanes ask there.
                if let Some(b) = next.next() {
                    lane.latch = Some(b);
                    taken += 1;
                }
            }
            lane.stalled = (lane.need && before >= ROUND_BYTES) || waiting;
            if !lane.stalled
                && let Some(sym) = lane.out.take()
            {
                records[at + j * per] = sym;
                done |= bit;
                moved = true;
            }
        }
        if done == full {
            pos += 1;
            at += if pos.is_multiple_of(per) {
                stride - per + 1
            } else {
                1
            };
            done = 0;
            moved = true;
        }
        idle = if taken > 0 || moved { 0 } else { idle + 1 };
        if idle > STUCK_AFTER {
            return Err(STUCK);
        }
    }
    Ok(())
}

// Blocks.

/// The record's endpoint and index references.
fn references(s: &[u8], paired: bool) -> (usize, usize) {
    let (d, ix) = if paired {
        (interleave(s[0], s[1]), interleave(s[2], s[3]))
    } else {
        (s[0], s[1])
    };
    let delta = (d >> 1) ^ (d & 1).wrapping_neg();
    (usize::from(ix.wrapping_add(delta)), usize::from(ix))
}

/// Two 4-bit symbols, the first on the even bits.
fn interleave(a: u8, b: u8) -> u8 {
    (SPREAD[usize::from(a & 15)] | SPREAD[usize::from(b & 15)] << 1) as u8
}

/// A byte's bits on the even bits of 16.
const SPREAD: [u16; 256] = {
    let mut all = [0; 256];
    let mut v = 0;
    while v < 256 {
        let mut k = 0;
        while k < 8 {
            all[v] |= ((v >> k & 1) as u16) << (2 * k);
            k += 1;
        }
        v += 1;
    }
    all
};

/// Block `i`'s reference `r`: 0 none, else `r` blocks back, before the first
/// block into the dictionary. `None` when `r` reaches past the dictionary.
fn pick<'a, T>(
    i: usize,
    r: usize,
    history: &'a [T],
    dictionary: &'a [T],
    zero: &'a T,
) -> Option<&'a T> {
    match r {
        0 => Some(zero),
        r if r <= i => Some(&history[(i - r) % HISTORY]),
        r => dictionary.get(r - i - 1),
    }
}

/// Zigzag residual (0, -1, 1, -2, ...) modulo 2^bits.
fn zz(v: u8, bits: u32) -> u8 {
    let mask = ((1u32 << bits) - 1) as u8;
    ((v >> 1) ^ if v & 1 != 0 { mask } else { 0 }) & mask
}

/// The bits the plain formats' endpoints and indices have, as masks.
struct Widths {
    ep: [u8; 8],
    ix: [u8; 32],
    paired: bool,
}

/// From the endpoints' widths and how many 3-bit, then 2-bit indices.
const fn widths(mut ep: [u8; 8], ix3: usize, ix2: usize, paired: bool) -> Widths {
    let mut k = 0;
    while k < 8 {
        ep[k] = ((1u16 << ep[k]) - 1) as u8;
        k += 1;
    }
    let mut ix = [0; 32];
    k = 0;
    while k < ix3 + ix2 {
        ix[k] = if k < ix3 { 7 } else { 3 };
        k += 1;
    }
    Widths { ep, ix, paired }
}

const BC1: Widths = widths([5, 6, 5, 5, 6, 5, 0, 0], 0, 16, false);
const BC3: Widths = widths([5, 6, 5, 5, 6, 5, 8, 8], 16, 16, true);
const BC4: Widths = widths([8, 8, 0, 0, 0, 0, 0, 0], 16, 0, false);
const BC5: Widths = widths([8, 8, 8, 8, 0, 0, 0, 0], 32, 0, true);

fn plain<'a>(
    records: impl Iterator<Item = &'a [u8]>,
    out: impl Iterator<Item = &'a mut [u8]>,
    dictionary: &[Plain],
    w: &Widths,
    residual: impl Fn(&[u8]) -> Plain,
    pack: fn(&Plain, &mut [u8]),
) -> Result<(), Error> {
    let mut history = vec![Plain::default(); HISTORY];
    let zero = Plain::default();
    for (i, (s, block)) in records.zip(out).enumerate() {
        let (ep_ref, ix_ref) = references(s, w.paired);
        let ep_ref = &pick(i, ep_ref, &history, dictionary, &zero)
            .ok_or(Error("endpoint reference past the dictionary"))?
            .ep;
        let ix_ref = &pick(i, ix_ref, &history, dictionary, &zero)
            .ok_or(Error("index reference past the dictionary"))?
            .ix;
        let mut v = residual(s);
        for ((v, r), mask) in v.ep.iter_mut().zip(ep_ref).zip(w.ep) {
            *v = v.wrapping_add(*r) & mask;
        }
        for ((v, r), mask) in v.ix.iter_mut().zip(ix_ref).zip(w.ix) {
            *v = v.wrapping_add(*r) & mask;
        }
        history[i % HISTORY] = v;
        pack(&v, block);
    }
    Ok(())
}

/// 2-bit index residuals: one symbol per 2x2 quad.
fn quads(rank: &[u8; 256], s: &[u8], ix: &mut [u8]) {
    for (q, &sym) in s.iter().enumerate() {
        let v = rank[usize::from(sym)];
        let base = (q >> 1) * 8 + (q & 1) * 2;
        for (k, p) in [0, 1, 4, 5].into_iter().enumerate() {
            ix[base + p] = v >> (2 * k) & 3;
        }
    }
}

/// 3-bit index residuals: one symbol per two pixels in raster order.
fn pairs(rank: &[u8; 64], s: &[u8], ix: &mut [u8]) {
    for (k, &sym) in s.iter().enumerate() {
        let v = rank[usize::from(sym & 63)];
        ix[2 * k] = v & 7;
        ix[2 * k + 1] = v >> 4 & 7;
    }
}

fn bc1_residual(t: &Tables, s: &[u8]) -> Plain {
    let mut v = Plain::default();
    for (k, bits) in [5, 6, 5, 5, 6, 5].into_iter().enumerate() {
        v.ep[k] = zz(s[2 + k], bits);
    }
    quads(&t.rank1, &s[8..12], &mut v.ix);
    v
}

fn bc3_residual(t: &Tables, s: &[u8]) -> Plain {
    // Colour lanes carry each channel's two endpoints together.
    let mut v = Plain {
        ep: [
            zz(s[14], 5),
            zz(s[16], 6),
            zz(s[18], 5),
            zz(s[15], 5),
            zz(s[17], 6),
            zz(s[19], 5),
            zz(s[4], 8),
            zz(s[5], 8),
        ],
        ..Default::default()
    };
    pairs(&t.rank3a, &s[6..14], &mut v.ix[..16]);
    quads(&t.rank3c, &s[20..24], &mut v.ix[16..]);
    v
}

fn bc4_residual(t: &Tables, s: &[u8]) -> Plain {
    let mut v = Plain::default();
    v.ep[..2].copy_from_slice(&[zz(s[2], 8), zz(s[3], 8)]);
    pairs(&t.rank4, &s[4..12], &mut v.ix[..16]);
    v
}

fn bc5_residual(t: &Tables, s: &[u8]) -> Plain {
    let mut v = Plain::default();
    for k in 0..4 {
        v.ep[k] = zz(s[4 + k], 8);
    }
    pairs(&t.rank5, &s[8..24], &mut v.ix);
    v
}

/// Indices along the endpoint line -> BC1 and BC4 codes.
const BC1_CODE: [u32; 4] = [0, 2, 3, 1];
const BC4_CODE: [u64; 8] = [0, 2, 3, 4, 5, 6, 7, 1];

fn bc1_color(ep: &[u8], ix: &[u8], out: &mut [u8]) {
    let c0 = u16::from(ep[0]) << 11 | u16::from(ep[1]) << 5 | u16::from(ep[2]);
    let c1 = u16::from(ep[3]) << 11 | u16::from(ep[4]) << 5 | u16::from(ep[5]);
    let bits = (0..16).fold(0, |acc, p| {
        acc | BC1_CODE[usize::from(ix[p] & 3)] << (2 * p)
    });
    out[..2].copy_from_slice(&c0.to_le_bytes());
    out[2..4].copy_from_slice(&c1.to_le_bytes());
    out[4..8].copy_from_slice(&bits.to_le_bytes());
}

/// BC4 half: endpoints are kept 128 below their stored value.
fn bc4_alpha(e0: u8, e1: u8, ix: &[u8], out: &mut [u8]) {
    let bits = (0..16).fold(0u64, |acc, p| {
        acc | BC4_CODE[usize::from(ix[p] & 7)] << (16 + 3 * p)
    });
    let v = u64::from(e0 ^ 0x80) | u64::from(e1 ^ 0x80) << 8 | bits;
    out[..8].copy_from_slice(&v.to_le_bytes());
}

fn bc1_pack(v: &Plain, out: &mut [u8]) {
    bc1_color(&v.ep, &v.ix, out);
}

fn bc3_pack(v: &Plain, out: &mut [u8]) {
    bc4_alpha(v.ep[6], v.ep[7], &v.ix[..16], &mut out[..8]);
    bc1_color(&v.ep, &v.ix[16..], &mut out[8..]);
}

fn bc4_pack(v: &Plain, out: &mut [u8]) {
    bc4_alpha(v.ep[0], v.ep[1], &v.ix, out);
}

fn bc5_pack(v: &Plain, out: &mut [u8]) {
    bc4_alpha(v.ep[0], v.ep[1], &v.ix[..16], &mut out[..8]);
    bc4_alpha(v.ep[2], v.ep[3], &v.ix[16..], &mut out[8..]);
}

/// A byte's even and its odd bits as two zigzag-coded 4-bit residuals.
const NIBBLES: [[i16; 2]; 256] = {
    let mut all = [[0; 2]; 256];
    let mut v = 0;
    while v < 256 {
        let mut k = 0;
        while k < 2 {
            let b = v >> k;
            let u = (b & 1 | b >> 1 & 2 | b >> 2 & 4 | b >> 3 & 8) as i16;
            all[v][k] = (u >> 1) ^ -(u & 1);
            k += 1;
        }
        v += 1;
    }
    all
};

/// The residuals of 16 indices from 8 bytes: the odd bits' first, in the
/// last two bytes the even bits'.
fn index_residuals(s: [u8; 8]) -> [i16; 16] {
    let mut all = [0; 16];
    for (k, (pair, byte)) in all.chunks_exact_mut(2).zip(s).enumerate() {
        let [even, odd] = NIBBLES[usize::from(byte)];
        pair.copy_from_slice(&if k < 6 { [odd, even] } else { [even, odd] });
    }
    all
}

/// Index residuals plus reference, both left-aligned to 16 bits at their own
/// widths, back to `bits` bits (signed; `bits` is 1 to 16).
fn add_indices(cur: [i16; 16], bits: u8, refs: &[i16; 16], ref_bits: u8) -> [i16; 16] {
    let up = 16 - u32::from(bits);
    let (ref_up, has) = if ref_bits == 0 || ref_bits > 16 { (0, 0) } else { (16 - u32::from(ref_bits), !0) };
    std::array::from_fn(|p| ((cur[p] << up).wrapping_add((refs[p] & has) << ref_up)) >> up)
}

/// 16 indices of `bits` bits each, first pixel lowest; the pixels of
/// `anchors` without their top bit. With the number of bits.
fn pack_indices(ix: impl Fn(usize) -> u16, bits: u8, anchors: u16) -> (u64, u32) {
    let (b, mask) = (u32::from(bits), (1u64 << bits) - 1);
    let mut packed = (0..16).fold(0, |acc, p| acc | (u64::from(ix(p)) & mask) << (b * p as u32));
    let mut left = anchors;
    while left != 0 {
        // From the last pixel down, so that the ones below stay in place.
        let p = left.ilog2();
        left ^= 1 << p;
        let below = (1u64 << (b * p + b - 1)) - 1;
        packed = packed & below | packed >> 1 & !below;
    }
    (packed, 16 * b - anchors.count_ones())
}

/// Little-endian bit writer for one 128-bit block.
#[derive(Default)]
struct Bits {
    v: u128,
    at: u32,
}

impl Bits {
    fn put(&mut self, value: u64, n: u32) {
        if n > 0 && self.at < 128 {
            self.v |= (u128::from(value) & ((1u128 << n) - 1)) << self.at;
        }
        self.at += n;
    }
}

// BC7.

/// Public BC7 anchor indices: second subset of two; second and third of three.
const ANCHOR2: [u8; 64] = [
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8,
    2, 2, 8, 8, 2, 2, 15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2,
    2, 15, 15, 15, 15, 15, 2, 2, 15,
];
const ANCHOR3A: [u8; 64] = [
    3, 3, 15, 15, 8, 3, 15, 15, 8, 8, 6, 6, 6, 5, 3, 3, 3, 3, 8, 15, 3, 3, 6, 10, 5, 8, 8, 6, 8, 5,
    15, 15, 8, 15, 3, 5, 6, 10, 8, 15, 15, 3, 15, 5, 15, 15, 15, 15, 3, 15, 5, 5, 5, 8, 5, 10, 5,
    10, 8, 13, 15, 12, 3, 3,
];
const ANCHOR3B: [u8; 64] = [
    15, 8, 8, 3, 15, 15, 3, 8, 15, 15, 15, 15, 15, 15, 15, 8, 15, 8, 15, 3, 15, 8, 15, 8, 3, 15, 6,
    10, 15, 15, 10, 8, 15, 3, 15, 10, 10, 8, 9, 10, 6, 15, 8, 15, 3, 6, 6, 8, 15, 3, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 3, 15, 15, 8,
];

/// Endpoint bits of R G B A per mode (public), before p-bits and rotation.
const BC7_BITS: [[u8; 4]; 8] = [
    [4, 4, 4, 0],
    [6, 6, 6, 0],
    [5, 5, 5, 0],
    [7, 7, 7, 0],
    [5, 5, 5, 6],
    [7, 7, 7, 8],
    [7, 7, 7, 7],
    [5, 5, 5, 5],
];
/// Index bits of the primary and secondary sets per mode.
const BC7_INDEX: [[u8; 2]; 8] = [
    [3, 0],
    [3, 0],
    [2, 0],
    [2, 0],
    [3, 2],
    [2, 2],
    [4, 0],
    [2, 0],
];

fn pbits(mode: u16) -> bool {
    matches!(mode, 0 | 1 | 3 | 6 | 7)
}

/// Channel precisions: the p-bit is red's lowest bit; rotation swaps alpha
/// with the rotated channel.
fn bc7_precision(ctrl: u16) -> [u8; 4] {
    let (mode, rot) = (ctrl & 7, usize::from(ctrl >> 3 & 3));
    let mut p = BC7_BITS[usize::from(mode)];
    if rot != 0 {
        p.swap(3, rot - 1);
    } else if pbits(mode) {
        p[0] += 1;
    }
    p
}

fn bc7<'a>(
    records: impl Iterator<Item = &'a [u8]>,
    out: impl Iterator<Item = &'a mut [u8]>,
    t: &Tables,
) -> Result<(), Error> {
    let mut history = vec![(Bc7Ep::default(), Bc7Ix::default()); HISTORY];
    let zero = (Bc7Ep::default(), Bc7Ix::default());
    for (i, (s, block)) in records.zip(out).enumerate() {
        let (ep_ref, ix_ref) = references(s, true);
        let ctrl = t.ctrl7[usize::from(s[31] & 15) << 5 | usize::from(s[30] & 31)];
        if ctrl == 0 {
            return Err(Error("unused BC7 control code"));
        }
        let mode = usize::from(ctrl & 7);
        let subsets = usize::from((ctrl & 0xff) >> 6);
        let prec = bc7_precision(ctrl);
        let three = subsets == 3;
        let or0 = |v: u8| if three { 0 } else { v };
        let if3 = |v: u8| if three { v } else { 0 };
        let stored = [
            [s[4], s[5], s[6], s[7], s[8], s[9], or0(s[10]), or0(s[11])],
            [
                s[12],
                s[13],
                s[14],
                s[15],
                s[16],
                s[17],
                or0(s[18]),
                or0(s[19]),
            ],
            [
                s[20],
                s[21],
                if3(s[10]),
                if3(s[11]),
                if3(s[18]),
                if3(s[19]),
                0,
                0,
            ],
        ];
        let r = &pick(i, ep_ref, &history, &t.bc7, &zero)
            .ok_or(Error("endpoint reference past the dictionary"))?
            .0;
        let mut ep = Bc7Ep {
            ctrl,
            ..Default::default()
        };
        // Rows the reference lacks build on its first row.
        let common = subsets.min(usize::from((r.ctrl & 0xff) >> 6));
        // Per column the lowest bit of its precision (none: no such channel)
        // and the bits from it up.
        let unit: [u16; 8] = std::array::from_fn(|c| ((1u32 << (16 - prec[c / 2])) & 0xffff) as u16);
        for (row, (to, st)) in ep.rows.iter_mut().zip(&stored).enumerate().take(subsets) {
            let base = &r.rows[if row < common { row } else { 0 }];
            for c in 0..8 {
                let v = u16::from(st[c]);
                let residual = (v >> 1 ^ (v & 1).wrapping_neg()).wrapping_mul(unit[c]);
                to[c] = (base[c] & unit[c].wrapping_neg()).wrapping_add(residual);
            }
        }
        let bits = BC7_INDEX[mode];
        let rx = &pick(i, ix_ref, &history, &t.bc7, &zero)
            .ok_or(Error("index reference past the dictionary"))?
            .1;
        let mut ix = Bc7Ix {
            bits,
            ..Default::default()
        };
        for (set, offsets) in [[22, 24, 26, 28], [12, 14, 16, 20]].into_iter().enumerate() {
            if bits[set] == 0 {
                continue;
            }
            let cur = index_residuals(std::array::from_fn(|k| s[offsets[k / 2] + k % 2]));
            ix.ix[set] = add_indices(cur, bits[set], &rx.ix[set], rx.bits[set]);
        }
        history[i % HISTORY] = (ep, ix);
        bc7_pack(&ep, &ix, prec, block);
    }
    Ok(())
}

fn bc7_pack(ep: &Bc7Ep, ix: &Bc7Ix, prec: [u8; 4], out: &mut [u8]) {
    let ctrl = ep.ctrl;
    let mode = ctrl & 7;
    let subsets = usize::from((ctrl & 0xff) >> 6);
    let part = usize::from(ctrl >> 8 & 63);
    let rot = usize::from(ctrl >> 3 & 3);
    let mut w = Bits::default();
    w.put(1 << mode, u32::from(mode) + 1);
    match mode {
        0 => w.put(part as u64, 4),
        1 | 2 | 3 | 7 => w.put(part as u64, 6),
        4 => {
            w.put(rot as u64, 2);
            w.put(u64::from(ctrl >> 5 & 1), 1);
        }
        5 => w.put(rot as u64, 2),
        _ => {}
    }
    let ends = 2 * subsets;
    let field = |row: usize, col: usize, p: u8| u64::from(ep.rows[row][col] >> (16 - p));
    let mut order = [0, 1, 2, 3];
    if rot != 0 {
        order.swap(3, rot - 1);
    }
    for ch in order {
        let p = prec[ch];
        if p == 0 {
            continue;
        }
        let drop = u32::from(ch == 0 && pbits(mode));
        for e in 0..ends {
            w.put(field(e / 2, 2 * ch + e % 2, p) >> drop, u32::from(p) - drop);
        }
    }
    match mode {
        1 => (0..subsets).for_each(|row| w.put(field(row, 0, prec[0]) & 1, 1)),
        m if pbits(m) => (0..ends).for_each(|e| w.put(field(e / 2, e % 2, prec[0]) & 1, 1)),
        _ => {}
    }
    let anchors = 1 | match subsets {
        2 => 1 << ANCHOR2[part],
        3 => 1 << ANCHOR3A[part] | 1 << ANCHOR3B[part],
        _ => 0,
    };
    let mut indices = |set: usize| {
        let (packed, n) = pack_indices(|p| ix.ix[set][p] as u16, ix.bits[set], anchors);
        w.put(packed, n);
    };
    match mode {
        4 => {
            indices(1);
            indices(0);
        }
        5 => {
            indices(0);
            indices(1);
        }
        _ => indices(0),
    }
    out.copy_from_slice(&w.v.to_le_bytes());
}

// BC6H.

/// Bits of endpoint 0, then of the other endpoints' R, G, B, per mode 1-14.
const BC6_BITS: [[u8; 4]; 15] = [
    [0; 4],
    [10, 5, 5, 5],
    [7, 6, 6, 6],
    [11, 5, 4, 4],
    [11, 4, 5, 4],
    [11, 4, 4, 5],
    [9, 5, 5, 5],
    [8, 6, 5, 5],
    [8, 5, 6, 5],
    [8, 5, 5, 6],
    [6, 6, 6, 6],
    [10, 10, 10, 10],
    [11, 9, 9, 9],
    [12, 8, 8, 8],
    [16, 4, 4, 4],
];
/// Mode code and its width, modes 1-14.
const BC6_CODE: [(u64, u32); 15] = [
    (0, 0),
    (0, 2),
    (1, 2),
    (2, 5),
    (6, 5),
    (10, 5),
    (14, 5),
    (18, 5),
    (22, 5),
    (26, 5),
    (30, 5),
    (3, 5),
    (7, 5),
    (11, 5),
    (15, 5),
];

/// A run of the public BC6H layout: `len` bits of channel `ch` (0-2; 3 is
/// the partition) of endpoint `ep`, from bit `first` up.
#[derive(Clone, Copy)]
struct Run {
    ch: u8,
    ep: u8,
    first: u8,
    len: u8,
}

const fn r(ch: u8, ep: u8, first: u8, len: u8) -> Run {
    Run { ch, ep, first, len }
}

const R: u8 = 0;
const G: u8 = 1;
const B: u8 = 2;
const D: Run = r(3, 0, 0, 5);

/// The header after the mode bits, per mode 1-14. Modes 13 and 14 write the
/// high base bits in ascending order (what the console's packer does).
#[rustfmt::skip]
const BC6_LAYOUT: [&[Run]; 15] = [
    &[],
    &[
        r(G, 2, 4, 1), r(B, 2, 4, 1), r(B, 3, 4, 1), r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10),
        r(R, 1, 0, 5), r(G, 3, 4, 1), r(G, 2, 0, 4), r(G, 1, 0, 5), r(B, 3, 0, 1), r(G, 3, 0, 4),
        r(B, 1, 0, 5), r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 5), r(B, 3, 2, 1), r(R, 3, 0, 5),
        r(B, 3, 3, 1), D,
    ],
    &[
        r(G, 2, 5, 1), r(G, 3, 4, 1), r(G, 3, 5, 1), r(R, 0, 0, 7), r(B, 3, 0, 1), r(B, 3, 1, 1),
        r(B, 2, 4, 1), r(G, 0, 0, 7), r(B, 2, 5, 1), r(B, 3, 2, 1), r(G, 2, 4, 1), r(B, 0, 0, 7),
        r(B, 3, 3, 1), r(B, 3, 5, 1), r(B, 3, 4, 1), r(R, 1, 0, 6), r(G, 2, 0, 4), r(G, 1, 0, 6),
        r(G, 3, 0, 4), r(B, 1, 0, 6), r(B, 2, 0, 4), r(R, 2, 0, 6), r(R, 3, 0, 6), D,
    ],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 5), r(R, 0, 10, 1), r(G, 2, 0, 4),
        r(G, 1, 0, 4), r(G, 0, 10, 1), r(B, 3, 0, 1), r(G, 3, 0, 4), r(B, 1, 0, 4), r(B, 0, 10, 1),
        r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 5), r(B, 3, 2, 1), r(R, 3, 0, 5), r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 4), r(R, 0, 10, 1), r(G, 3, 4, 1),
        r(G, 2, 0, 4), r(G, 1, 0, 5), r(G, 0, 10, 1), r(G, 3, 0, 4), r(B, 1, 0, 4), r(B, 0, 10, 1),
        r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 4), r(B, 3, 0, 1), r(B, 3, 2, 1), r(R, 3, 0, 4),
        r(G, 2, 4, 1), r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 4), r(R, 0, 10, 1), r(B, 2, 4, 1),
        r(G, 2, 0, 4), r(G, 1, 0, 4), r(G, 0, 10, 1), r(B, 3, 0, 1), r(G, 3, 0, 4), r(B, 1, 0, 5),
        r(B, 0, 10, 1), r(B, 2, 0, 4), r(R, 2, 0, 4), r(B, 3, 1, 1), r(B, 3, 2, 1), r(R, 3, 0, 4),
        r(B, 3, 4, 1), r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 9), r(B, 2, 4, 1), r(G, 0, 0, 9), r(G, 2, 4, 1), r(B, 0, 0, 9), r(B, 3, 4, 1),
        r(R, 1, 0, 5), r(G, 3, 4, 1), r(G, 2, 0, 4), r(G, 1, 0, 5), r(B, 3, 0, 1), r(G, 3, 0, 4),
        r(B, 1, 0, 5), r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 5), r(B, 3, 2, 1), r(R, 3, 0, 5),
        r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 8), r(G, 3, 4, 1), r(B, 2, 4, 1), r(G, 0, 0, 8), r(B, 3, 2, 1), r(G, 2, 4, 1),
        r(B, 0, 0, 8), r(B, 3, 3, 1), r(B, 3, 4, 1), r(R, 1, 0, 6), r(G, 2, 0, 4), r(G, 1, 0, 5),
        r(B, 3, 0, 1), r(G, 3, 0, 4), r(B, 1, 0, 5), r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 6),
        r(R, 3, 0, 6), D,
    ],
    &[
        r(R, 0, 0, 8), r(B, 3, 0, 1), r(B, 2, 4, 1), r(G, 0, 0, 8), r(G, 2, 5, 1), r(G, 2, 4, 1),
        r(B, 0, 0, 8), r(G, 3, 5, 1), r(B, 3, 4, 1), r(R, 1, 0, 5), r(G, 3, 4, 1), r(G, 2, 0, 4),
        r(G, 1, 0, 6), r(G, 3, 0, 4), r(B, 1, 0, 5), r(B, 3, 1, 1), r(B, 2, 0, 4), r(R, 2, 0, 5),
        r(B, 3, 2, 1), r(R, 3, 0, 5), r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 8), r(B, 3, 1, 1), r(B, 2, 4, 1), r(G, 0, 0, 8), r(B, 2, 5, 1), r(G, 2, 4, 1),
        r(B, 0, 0, 8), r(B, 3, 5, 1), r(B, 3, 4, 1), r(R, 1, 0, 5), r(G, 3, 4, 1), r(G, 2, 0, 4),
        r(G, 1, 0, 5), r(B, 3, 0, 1), r(G, 3, 0, 4), r(B, 1, 0, 6), r(B, 2, 0, 4), r(R, 2, 0, 5),
        r(B, 3, 2, 1), r(R, 3, 0, 5), r(B, 3, 3, 1), D,
    ],
    &[
        r(R, 0, 0, 6), r(G, 3, 4, 1), r(B, 3, 0, 1), r(B, 3, 1, 1), r(B, 2, 4, 1), r(G, 0, 0, 6),
        r(G, 2, 5, 1), r(B, 2, 5, 1), r(B, 3, 2, 1), r(G, 2, 4, 1), r(B, 0, 0, 6), r(G, 3, 5, 1),
        r(B, 3, 3, 1), r(B, 3, 5, 1), r(B, 3, 4, 1), r(R, 1, 0, 6), r(G, 2, 0, 4), r(G, 1, 0, 6),
        r(G, 3, 0, 4), r(B, 1, 0, 6), r(B, 2, 0, 4), r(R, 2, 0, 6), r(R, 3, 0, 6), D,
    ],
    &[r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 10), r(G, 1, 0, 10), r(B, 1, 0, 10)],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 9), r(R, 0, 10, 1), r(G, 1, 0, 9),
        r(G, 0, 10, 1), r(B, 1, 0, 9), r(B, 0, 10, 1),
    ],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 8), r(R, 0, 10, 2), r(G, 1, 0, 8),
        r(G, 0, 10, 2), r(B, 1, 0, 8), r(B, 0, 10, 2),
    ],
    &[
        r(R, 0, 0, 10), r(G, 0, 0, 10), r(B, 0, 0, 10), r(R, 1, 0, 4), r(R, 0, 10, 6), r(G, 1, 0, 4),
        r(G, 0, 10, 6), r(B, 1, 0, 4), r(B, 0, 10, 6),
    ],
];

fn bc6_index_bits(mode: u8) -> u8 {
    match mode {
        1..=10 => 3,
        11..=14 => 4,
        _ => 0,
    }
}

fn bc6<'a>(
    records: impl Iterator<Item = &'a [u8]>,
    out: impl Iterator<Item = &'a mut [u8]>,
    dictionary: &[(Bc6Ep, Bc6Ix)],
) -> Result<(), Error> {
    let mut history = vec![(Bc6Ep::default(), Bc6Ix::default()); HISTORY];
    let zero = (
        Bc6Ep::default(),
        Bc6Ix {
            mode: 11,
            ..Default::default()
        },
    );
    let z = |v: u16| (v >> 1) ^ (v & 1).wrapping_neg();
    let wide = |a: u8, b: u8| SPREAD[usize::from(a)] | SPREAD[usize::from(b)] << 1;
    for (i, (s, block)) in records.zip(out).enumerate() {
        let (ep_ref, ix_ref) = references(s, true);
        let mode = s[30].wrapping_add(1);
        if !(1..=14).contains(&mode) {
            return Err(Error("BC6H mode out of range"));
        }
        let two = mode < 11;
        let shift = BC6_BITS[usize::from(mode)].map(|b| 16 - u32::from(b));
        let e0 = [wide(s[4], s[5]), wide(s[6], s[7]), wide(s[8], s[9])].map(z);
        let e1 = [wide(s[10], s[11]), wide(s[12], s[13]), wide(s[14], s[15])].map(z);
        let (e2, e3) = if two {
            (
                [s[16], s[18], s[20]].map(|v| z(v.into())),
                [s[17], s[19], s[21]].map(|v| z(v.into())),
            )
        } else {
            (e0, e1)
        };
        let r = &pick(i, ep_ref, &history, dictionary, &zero)
            .ok_or(Error("endpoint reference past the dictionary"))?
            .0;
        let mut ep = Bc6Ep::default();
        // Endpoint 0 at the base precision, the others per channel; the
        // reference is cut by the mask after the sum.
        let mask = |sh: u32| 0xffffu16 << sh;
        for ((e, &r), res) in ep.e[0].iter_mut().zip(&r.e[0]).zip(e0) {
            *e = r.wrapping_add(res << shift[0]) & mask(shift[0]);
        }
        for (k, res) in [e1, e2, e3]
            .iter()
            .enumerate()
            .take(if two { 3 } else { 1 })
        {
            for c in 0..3 {
                ep.e[k + 1][c] =
                    r.e[k + 1][c].wrapping_add(res[c] << shift[1 + c]) & mask(shift[1 + c]);
            }
        }
        if !two {
            for c in 0..3 {
                ep.e[2][c] = (ep.e[0][c] >> shift[0]) << shift[1];
            }
            ep.e[3] = ep.e[1];
        }
        let rx = &pick(i, ix_ref, &history, dictionary, &zero)
            .ok_or(Error("index reference past the dictionary"))?
            .1;
        let bits = bc6_index_bits(mode);
        let cur = index_residuals(std::array::from_fn(|k| s[22 + k]));
        let ix = Bc6Ix {
            mode,
            ix: add_indices(cur, bits, &rx.ix, bc6_index_bits(rx.mode)),
        };
        history[i % HISTORY] = (ep, ix);
        // Fields: the working value has its top bit flipped.
        let field = |k: usize, c: usize| {
            let sh = if k == 0 { shift[0] } else { shift[1 + c] };
            u64::from((ep.e[k][c] ^ 0x8000) >> sh)
        };
        let mut w = Bits::default();
        let (code, n) = BC6_CODE[usize::from(mode)];
        w.put(code, n);
        let part = s[31] & 31;
        for run in BC6_LAYOUT[usize::from(mode)] {
            if run.ch == 3 {
                w.put(part.into(), 5);
            } else {
                w.put(
                    field(run.ep.into(), run.ch.into()) >> run.first,
                    run.len.into(),
                );
            }
        }
        let anchor = if two { ANCHOR2[usize::from(part)] } else { 0 };
        let (packed, n) = pack_indices(|p| (ix.ix[p] as u16).wrapping_add(1 << (bits - 1)), bits, 1 | 1 << anchor);
        w.put(packed, n);
        block.copy_from_slice(&w.v.to_le_bytes());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The BC7 dictionary as the console's decoder reads it: the word after
    /// the widths is pixel 0's index (the widths again in all entries but the
    /// first), so set 1 holds only the spilled 32nd word. The old reading
    /// (`LARP_BCPACK_OLD_BC7=1`) is the same words one pixel earlier.
    #[test]
    fn bc7_dictionary_indices_line_up() {
        let (new, old) = (
            Tables::parse_with(BUILTIN, false).unwrap(),
            Tables::parse_with(BUILTIN, true).unwrap(),
        );
        for (k, ((_, ix), (_, was))) in new.bc7.iter().zip(&old.bc7).enumerate() {
            assert!(ix.bits[1] != 0 || ix.ix[1][1..] == [0; 15], "entry {k}: {:?}", ix.ix);
            if k > 0 {
                let widths = i16::from(ix.bits[0]) | i16::from(ix.bits[1]) << 8;
                assert_eq!(ix.ix[0][0], widths, "entry {k}");
            }
            assert_eq!(ix.ix.as_flattened()[1..], was.ix.as_flattened()[..31], "entry {k}");
        }
    }

    /// Pins the reference contract for in-range references: `r == 0` is the
    /// zero block, `r <= i` is `history[(i - r) % HISTORY]`, and
    /// `r - i - 1 < 255` is `dictionary[r - i - 1]`. The out-of-range fix
    /// must not change any of these.
    #[test]
    fn pick_returns_same_reference_for_valid_refs() {
        let dictionary: Vec<usize> = (0..DICTIONARY).collect();
        let history: Vec<usize> = (0..HISTORY).collect();
        let zero = usize::MAX;
        for i in 0..HISTORY {
            assert_eq!(pick(i, 0, &history, &dictionary, &zero), Some(&zero));
            for r in 1..=i.min(HISTORY) {
                assert_eq!(
                    pick(i, r, &history, &dictionary, &zero),
                    Some(&history[(i - r) % HISTORY])
                );
            }
            for k in 0..DICTIONARY {
                let r = i + 1 + k;
                assert_eq!(
                    pick(i, r, &history, &dictionary, &zero),
                    Some(&dictionary[k])
                );
            }
        }
    }

    /// A reference past the 255-entry dictionary is corrupt: `pick` must
    /// return `None` (the decode loops turn it into `Err(Error)`) instead of
    /// indexing out of bounds and panicking.
    #[test]
    fn pick_rejects_reference_past_dictionary() {
        let dictionary: Vec<usize> = (0..DICTIONARY).collect();
        let history: Vec<usize> = (0..HISTORY).collect();
        let zero = usize::MAX;
        assert_eq!(pick(0, 300, &history, &dictionary, &zero), None);
        // The last in-range dictionary reference still resolves.
        assert_eq!(
            pick(0, DICTIONARY, &history, &dictionary, &zero),
            Some(&dictionary[DICTIONARY - 1])
        );
    }

    #[test]
    fn table_parser_rejects_a_model_that_does_not_tile_65536() {
        let mut bytes = BUILTIN.to_vec();
        let first = u16::from_le_bytes([bytes[0], bytes[1]]);
        bytes[..2].copy_from_slice(&(first + 1).to_le_bytes());

        assert!(matches!(
            Tables::parse_with(&bytes, false),
            Err(Error("a model does not tile 65536"))
        ));
    }

    #[test]
    fn decode_reuses_thread_local_scratch() {
        let tables = Tables::parse_with(BUILTIN, false).unwrap();
        let src = [0u8; 4096];
        let mut dst = vec![0u8; 16 * 16];
        // Valid-sized empty/short calls or error recovery both exercise scratch resize/reuse cleanly.
        let _ = decode(7, &src, &mut dst, &tables);
        let cap_first = RECORDS.with(|s| s.borrow().capacity());
        assert!(cap_first >= 16 * 32);
        let _ = decode(1, &src, &mut dst[..8 * 8], &tables);
        let cap_second = RECORDS.with(|s| s.borrow().capacity());
        assert_eq!(cap_second, cap_first);
    }

    #[test]
    fn reader_past_end_is_error_not_panic() {
        let mut r = Reader(&[1, 2, 3]);
        assert_eq!(r.bytes::<2>().unwrap(), [1, 2]);
        // Only one byte left: reading two used to panic in split_at.
        assert!(r.bytes::<2>().is_err());
        // The failed read consumed nothing.
        assert_eq!(r.u8().unwrap(), 3);
        assert!(r.u8().is_err());
        assert!(r.u16().is_err());
    }

    /// Pins the size gate in `parse_with` that keeps every slice reaching
    /// the `Reader` exactly `TABLES_SIZE` long (this passed before the
    /// `Reader` became fallible too).
    #[test]
    fn parse_with_rejects_wrong_size() {
        assert!(Tables::parse_with(&BUILTIN[..BUILTIN.len() - 1], false).is_err());
        let mut oversized = BUILTIN.to_vec();
        oversized.push(0);
        assert!(Tables::parse_with(&oversized, false).is_err());
        assert!(Tables::parse_with(&[], true).is_err());
    }

    struct Rng(u64);

    impl Rng {
        fn next(&mut self) -> u64 {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            self.0
        }

        fn below(&mut self, n: u64) -> usize {
            (self.next() % n) as usize
        }

        fn bytes(&mut self, n: usize) -> Vec<u8> {
            (0..n).map(|_| self.next() as u8).collect()
        }
    }

    /// The formats' lanes as `decode` has them: widths, symbols per block.
    const FORMATS: [(u8, usize, &[u8], usize); 6] = [
        (1, 8, &[7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7], 1),
        (3, 16, &[3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7], 2),
        (4, 8, &[7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5], 1),
        (5, 16, &[3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5], 2),
        (6, 16, &[3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4], 2),
        (7, 16, &[3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4], 2),
    ];

    /// The lanes stepping one after another, from the start of the stream.
    fn one_by_one(t: &Tables, widths: &[u8], per: usize, blocks: usize, src: &[u8], records: &mut [u8]) -> Result<(), Error> {
        finish(t, per, blocks, src, records, &mut Schedule::new(widths))
    }

    /// Any bytes are a stream until they run out: the lanes side by side
    /// deliver the symbols, or the error, of the lanes one after another.
    /// Fragments of every length and model, kept and reset states; streams
    /// that end in every round, also before the first is whole.
    #[test]
    fn lanes_side_by_side_are_the_lanes_one_by_one() {
        let t = Tables::builtin().unwrap();
        let mut rng = Rng(0x9e37_79b9_7f4a_7c15);
        for round in 0..6000 {
            let (_, _, widths, per) = FORMATS[round % FORMATS.len()];
            let len = if round < 1800 { round / 6 } else { rng.below(4000) };
            let mut src = rng.bytes(len);
            // Long runs of small and of large bytes as well: few and many
            // bytes per symbol.
            if round % 5 == 0 {
                let keep = 0xff >> rng.below(8);
                src.iter_mut().for_each(|b| *b &= keep);
            }
            let blocks = 1 + rng.below(300);
            let size = blocks * per * widths.len();
            let (mut one, mut side) = (vec![0; size], vec![0; size]);
            let want = one_by_one(&t, widths, per, blocks, &src, &mut one);
            let got = lanes(&t, widths, per, blocks, &src, &mut side);
            assert_eq!(want, got, "stream {round}");
            if want.is_ok() {
                assert_eq!(one, side, "stream {round}");
            }
        }
    }

    /// Fragments longer than a 16-bit count: the first lanes' headers name
    /// the longest there are.
    #[test]
    fn the_longest_fragments_end_where_they_do_one_by_one() {
        let t = Tables::builtin().unwrap();
        let mut rng = Rng(0x2545_f491_4f6c_dd1d);
        let mut ended = 0;
        for (model, reset) in [(0x00, 0), (0x07, 0x10), (0x4f, 0), (0x8a, 0x10)] {
            for (_, _, widths, per) in FORMATS {
                let mut src = rng.bytes(6 << 20);
                // Eight lanes take the first round's bytes: their headers,
                // then, as each comes to them, both length bytes.
                src[..8].fill(0x20 | model | reset);
                src[8..40].fill(0xff);
                let blocks = 160_000 / per;
                let size = blocks * per * widths.len();
                let (mut one, mut side) = (vec![0; size], vec![0; size]);
                let mut run = Schedule::new(widths);
                finish(&t, per, blocks, &src, &mut one, &mut run).unwrap();
                lanes(&t, widths, per, blocks, &src, &mut side).unwrap();
                assert!(one == side);
                // A lane at another model has left its first fragment.
                let first = |lane: &Lane| (lane.width - (model >> 6)) * 16 + (model & 15);
                ended += run.lanes[..8].iter().filter(|lane| lane.model != first(lane)).count();
            }
        }
        assert!(ended > 50, "{ended} of the longest fragments ended");
    }

    /// Whole decodes against the reference: the same blocks or the same
    /// error.
    #[test]
    fn decodes_what_the_reference_decodes() {
        let (t, was) = (Tables::builtin().unwrap(), reference::Tables::builtin().unwrap());
        let mut rng = Rng(0xd1b5_4a32_d192_ed03);
        let mut decoded = [0; 8];
        for round in 0..12_000 {
            let (bc, block, ..) = FORMATS[round % FORMATS.len()];
            let len = rng.below(1500);
            let src = rng.bytes(len);
            let blocks = 1 + rng.below(if round % 2 == 0 { 4 } else { 80 });
            let (mut old, mut new) = (vec![0; blocks * block], vec![0; blocks * block]);
            let want = reference::decode(bc, &src, &mut old, &was);
            let got = decode(bc, &src, &mut new, &t);
            assert_eq!(want.map_err(|e| e.0), got.map_err(|e| e.0), "BC{bc}, stream {round}");
            if got.is_ok() {
                assert_eq!(old, new, "BC{bc}, stream {round}");
                decoded[usize::from(bc)] += 1;
            }
        }
        for (bc, ..) in FORMATS {
            assert!(decoded[usize::from(bc)] > 50, "BC{bc}: {decoded:?}");
        }
    }

    /// The reference stands for the bytes in the players' stores: an edit
    /// empties them. (Line ends are the checkout's.)
    #[test]
    fn the_reference_is_the_source_of_v0_3_3() {
        let source = IDENTITY[0].iter().filter(|&&b| b != b'\r');
        let (len, hash) = source.fold((0, 0xcbf2_9ce4_8422_2325u64), |(len, hash), &b| {
            (len + 1, (hash ^ u64::from(b)).wrapping_mul(0x100_0000_01b3))
        });
        assert_eq!((len, hash), (47736, 0x8392ad5bce99fe07));
    }
}
