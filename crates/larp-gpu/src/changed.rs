// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Which pages of an upload differ from the upload before it.
//!
//! The title locks buffers of one and two megabytes every frame and writes
//! little of them: over the city flight 94 % of the pages that went up were
//! as the card had them. The graphics queue waits for those copies.
//!
//! [`Last`] keeps a checksum of every page the card has of one buffer. The
//! next upload is read in steps that stay in the near caches, and a page
//! whose checksum is the same is left out. That leaves the same bytes on the
//! card only where nothing but these uploads writes it: the caller answers
//! for that.
//!
//! The checksum ([`Sum`]) is two CRCs of different polynomials over the same
//! bytes. One changed word of eight bytes always changes it: both remainders
//! would have to be zero, and no polynomial below degree 64 but zero is
//! divisible by two coprime ones of degree 32. Of other changes it misses
//! about one in 2^64: with every page of the city's uploads changing every
//! frame, one page in a million years. (A kept copy of the bytes to compare
//! with was tried first. Reading it cost what the smaller uploads saved.)

use std::cell::RefCell;

const PAGE: usize = 4096;
/// Title memory is read this much at a time.
const STEP: usize = 4 * PAGE;

/// Parts of an upload, each its offset and length, ascending and apart.
pub(crate) type Parts = Vec<(u64, u64)>;

/// A page's checksum: the CRC-32 of its bytes (the polynomial zlib uses),
/// and the CRC-32C of every fourth of its 8-byte words, four times.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
struct Sum(u32, [u32; 4]);

impl Sum {
    /// `None` on a processor without the CRC-32C instruction (SSE 4.2).
    #[inline]
    fn of(page: &[u8]) -> Option<Sum> {
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("sse4.2") {
            // SAFETY: the processor has the instructions.
            return Some(Sum(zlib_rs::crc32::crc32(0, page), unsafe { lanes(page) }));
        }
        let _ = page;
        None
    }
}

/// Four CRC-32C side by side, as the instruction takes one word each cycle
/// and three cycles for its result. A rest that fills no word has zeros
/// behind it (a page's length does not change from one look to the next).
#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "sse4.2")]
fn lanes(page: &[u8]) -> [u32; 4] {
    use std::arch::x86_64::_mm_crc32_u64;
    let mut lanes = [u64::from(!0u32); 4];
    let (rounds, rest) = page.as_chunks::<32>();
    for round in rounds {
        for (lane, word) in lanes.iter_mut().zip(round.as_chunks::<8>().0) {
            *lane = _mm_crc32_u64(*lane, u64::from_le_bytes(*word));
        }
    }
    for (lane, part) in lanes.iter_mut().zip(rest.chunks(8)) {
        let mut word = [0; 8];
        word[..part.len()].copy_from_slice(part);
        *lane = _mm_crc32_u64(*lane, u64::from_le_bytes(word));
    }
    lanes.map(|lane| lane as u32)
}

/// What the card has of a buffer, kept from its second write on: most
/// buffers are written once, and of theirs nothing is kept.
#[derive(Default)]
pub(crate) struct Last {
    written: bool,
    /// Every upload is the whole buffer ([`Last::others_write`]).
    whole: bool,
    /// One per page, or none.
    sums: Vec<Sum>,
}

impl Last {
    /// Something else may write the buffer on the card from now on: what
    /// the sums say of it no longer holds, now or later, and every upload
    /// is the whole buffer again.
    pub(crate) fn others_write(&mut self) {
        *self = Last { whole: true, ..Last::default() };
    }

    /// Puts what `read` gives for the buffer (the bytes from an offset on,
    /// in order) into `into`, its upload memory, and answers which parts of
    /// it are filled and must go to the card: all of it, or the pages that
    /// changed. `into` is written only, in order.
    pub(crate) fn take(&mut self, into: &mut [u8], mut read: impl FnMut(usize, &mut [u8])) -> Parts {
        if self.whole || !std::mem::replace(&mut self.written, true) {
            read(0, into);
            return vec![(0, into.len() as u64)];
        }
        thread_local!(static NOW: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) });
        let len = into.len();
        // (Out of `self` until every page is looked at: if `read` panics,
        // nothing is kept and the next upload is the whole buffer.)
        let mut sums = std::mem::take(&mut self.sums);
        if sums.len() != len.div_ceil(PAGE) {
            sums.clear();
        }
        let known = !sums.is_empty();
        let mut all = true;
        let mut parts = Parts::new();
        NOW.with_borrow_mut(|now| {
            now.resize(STEP, 0);
            for at in (0..len).step_by(STEP) {
                let now = &mut now[..STEP.min(len - at)];
                read(at, now);
                for (i, page) in now.chunks(PAGE).enumerate() {
                    let (at, i) = (at + i * PAGE, at / PAGE + i);
                    let sum = Sum::of(page);
                    if known && sum == Some(sums[i]) {
                        continue;
                    }
                    match (sum, sums.get_mut(i)) {
                        (Some(sum), Some(kept)) => *kept = sum,
                        (Some(sum), None) => sums.push(sum),
                        (None, _) => all = false,
                    }
                    into[at..at + page.len()].copy_from_slice(page);
                    match parts.last_mut() {
                        Some((from, len)) if *from + *len == at as u64 => *len += page.len() as u64,
                        _ => parts.push((at as u64, page.len() as u64)),
                    }
                }
            }
        });
        if all {
            self.sums = sums;
        }
        parts
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Random(u64);
    impl Random {
        fn below(&mut self, n: usize) -> usize {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            (self.0 % n as u64) as usize
        }
    }

    /// `title` goes to `card` as an upload would, and which parts did.
    fn upload(last: &mut Last, title: &[u8], card: &mut [u8]) -> Parts {
        let mut staged = vec![0xeeu8; title.len()];
        let parts = last.take(&mut staged, |at, to| to.copy_from_slice(&title[at..at + to.len()]));
        for &(at, len) in &parts {
            let part = at as usize..(at + len) as usize;
            card[part.clone()].copy_from_slice(&staged[part]);
        }
        parts
    }

    #[test]
    fn the_card_has_the_titles_bytes_after_every_upload() {
        let mut random = Random(0x9e37_79b9_7f4a_7c15);
        for len in [1, 100, PAGE, PAGE + 1, STEP - 1, STEP, STEP + PAGE + 7, 5 * STEP + 33] {
            let (mut title, mut card, mut last) = (vec![7u8; len], vec![0u8; len], Last::default());
            for round in 0..200 {
                for _ in 0..random.below(4) {
                    let at = random.below(len);
                    let n = 1 + random.below((len - at).min(9000));
                    let byte = random.below(256) as u8;
                    title[at..at + n].fill(byte);
                }
                upload(&mut last, &title, &mut card);
                assert!(card == title, "{len} bytes, round {round}");
            }
        }
    }

    #[test]
    fn one_changed_byte_takes_its_page_up_and_no_other() {
        let len = 3 * STEP + PAGE + 100;
        let (mut title, mut card, mut last) = (vec![1u8; len], vec![0u8; len], Last::default());
        assert_eq!(upload(&mut last, &title, &mut card), [(0, len as u64)]);
        assert_eq!(upload(&mut last, &title, &mut card), [(0, len as u64)]);
        assert_eq!(upload(&mut last, &title, &mut card), []);
        for at in [0, PAGE - 1, PAGE, 2 * STEP + 5, len - 1] {
            title[at] ^= 0x80;
            let page = at / PAGE * PAGE;
            let parts = upload(&mut last, &title, &mut card);
            assert_eq!(parts, [(page as u64, (len - page).min(PAGE) as u64)], "byte {at}");
        }
        // Neighbours are one part, also over a step's end.
        for at in [STEP - 1, STEP, STEP + PAGE] {
            title[at] = 9;
        }
        assert_eq!(upload(&mut last, &title, &mut card), [((STEP - PAGE) as u64, 3 * PAGE as u64)]);
        assert!(card == title);
    }

    #[test]
    fn a_buffer_written_once_is_not_kept() {
        let (title, mut card, mut last) = (vec![3u8; 2 * STEP], vec![0u8; 2 * STEP], Last::default());
        upload(&mut last, &title, &mut card);
        assert!(last.sums.is_empty());
        upload(&mut last, &title, &mut card);
        assert_eq!(last.sums.len(), 2 * STEP / PAGE);
    }

    #[test]
    fn once_others_write_the_buffer_every_upload_is_whole() {
        let len = 2 * STEP + 100;
        let (title, mut card, mut last) = (vec![5u8; len], vec![0u8; len], Last::default());
        for _ in 0..3 {
            upload(&mut last, &title, &mut card);
        }
        last.others_write();
        for at in [0, PAGE, len - 1] {
            card[at] = 9; // a shader's store
            assert_eq!(upload(&mut last, &title, &mut card), [(0, len as u64)]);
            assert!(card == title, "byte {at}");
        }
    }

    #[test]
    fn a_changed_word_changes_the_sum_wherever_it_lies() {
        let mut random = Random(77);
        let mut page: Vec<u8> = (0..PAGE).map(|_| random.below(256) as u8).collect();
        let Some(was) = Sum::of(&page) else { return };
        // Every bit alone.
        for bit in 0..8 * PAGE {
            page[bit / 8] ^= 1 << (bit % 8);
            assert_ne!(Sum::of(&page), Some(was), "bit {bit}");
            page[bit / 8] ^= 1 << (bit % 8);
        }
        // Words the polynomial of either CRC divides: the other one tells.
        for (poly, at) in [(0x1_04c1_1db7u64, 0), (0x1_1edc_6f41, 1)] {
            for word in (0..PAGE).step_by(8) {
                for shift in 0..32 {
                    // (The first bit of a CRC's word is its lowest.)
                    let change = (poly << shift).reverse_bits().to_le_bytes();
                    for (b, c) in page[word..word + 8].iter_mut().zip(change) {
                        *b ^= c;
                    }
                    let now = Sum::of(&page).unwrap();
                    assert_ne!(now, was);
                    assert!(if at == 0 { now.0 == was.0 } else { now.1 == was.1 }, "word {word}, shift {shift}");
                    for (b, c) in page[word..word + 8].iter_mut().zip(change) {
                        *b ^= c;
                    }
                }
            }
        }
        assert_eq!(Sum::of(&page), Some(was));
    }
}
