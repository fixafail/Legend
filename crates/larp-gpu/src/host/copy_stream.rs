//! Bypass the copy-span planner when uploads are already disjoint.

use super::{CopySpan, copy_spans};

pub(super) struct Upload {
    pub(super) to: usize,
    pub(super) from: usize,
    pub(super) at: u64,
    pub(super) offset: u64,
    pub(super) len: u64,
    pub(super) class: usize,
}

/// Avoid an extra list for small updates. Count the staged payload, not the
/// size of the underlying resources, and stop scanning once the batch is large.
pub(super) fn bulk_upload(lengths: impl IntoIterator<Item = u64>) -> bool {
    let mut remaining = 16 << 20;
    for len in lengths {
        if len >= remaining {
            return true;
        }
        remaining -= len;
    }
    false
}

pub(super) enum Plan {
    Direct(usize),
    Spans(Vec<CopySpan>),
}

/// The common case is grouped by destination, with strictly disjoint ascending
/// destination offsets (source buffers may change freely).
fn linear(n: usize, upload: &impl Fn(usize) -> Upload) -> bool {
    let mut previous = None;
    for index in 0..n {
        let c = upload(index);
        let Some(end) = c.at.checked_add(c.len) else { return false };
        if c.len == 0 || previous.is_some_and(|(to, end)| c.to < to || (c.to == to && c.at < end)) {
            return false;
        }
        previous = Some((c.to, end));
    }
    true
}

/// Also accept interleaved uploads across up to 8 destinations when each
/// destination is strictly ordered and disjoint on its own.
fn interleaved(n: usize, upload: &impl Fn(usize) -> Upload) -> bool {
    let mut ends = [(0usize, 0u64); 8];
    let mut used = 0;
    for index in 0..n {
        let c = upload(index);
        let Some(end) = c.at.checked_add(c.len) else { return false };
        if c.len == 0 {
            return false;
        }
        if let Some((_, last)) = ends[..used].iter_mut().find(|(to, _)| *to == c.to) {
            if c.at < *last {
                return false;
            }
            *last = end;
        } else {
            if used == ends.len() {
                return false;
            }
            ends[used] = (c.to, end);
            used += 1;
        }
    }
    true
}

pub(super) fn prepare(n: usize, upload: impl Fn(usize) -> Upload) -> Plan {
    if linear(n, &upload) || (n >= 16 && interleaved(n, &upload)) {
        Plan::Direct(n)
    } else {
        Plan::Spans(copy_spans((0..n).map(|i| {
            let c = upload(i);
            (c.to, c.at, c.len)
        })))
    }
}

impl Plan {
    pub(super) fn is_empty(&self) -> bool {
        match self {
            Self::Direct(n) => *n == 0,
            Self::Spans(spans) => spans.is_empty(),
        }
    }

    /// Emit `(upload index, destination offset, source offset, length)`.
    pub(super) fn emit(
        &self,
        upload: impl Fn(usize) -> Upload,
        batch: bool,
        copy: impl FnMut(usize, u64, u64, u64),
    ) {
        match self {
            Self::Direct(n) => emit((0..*n).map(|i| (i, upload(i))), batch, copy),
            Self::Spans(spans) => emit(
                spans.iter().map(|span| {
                    let mut c = upload(span.copy);
                    c.offset += span.from - c.at;
                    c.at = span.from;
                    c.len = span.to - span.from;
                    (span.copy, c)
                }),
                batch,
                copy,
            ),
        }
    }
}

fn emit(
    mut uploads: impl Iterator<Item = (usize, Upload)>,
    batch: bool,
    mut copy: impl FnMut(usize, u64, u64, u64),
) {
    if !batch {
        for (index, c) in uploads {
            copy(index, c.at, c.offset, c.len);
        }
        return;
    }
    let Some((mut first, mut current)) = uploads.next() else { return };
    for (index, next) in uploads {
        if (current.to, current.from, current.class) == (next.to, next.from, next.class)
            && current.at.checked_add(current.len) == Some(next.at)
            && current.offset.checked_add(current.len) == Some(next.offset)
            && let Some(length) = current.len.checked_add(next.len)
        {
            current.len = length;
        } else {
            copy(first, current.at, current.offset, current.len);
            first = index;
            current = next;
        }
    }
    copy(first, current.at, current.offset, current.len);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bulk_upload_is_bounded_and_stops_at_the_threshold() {
        let limit = 16 << 20;
        assert!(!bulk_upload([]));
        assert!(!bulk_upload([0, limit - 1]));
        assert!(bulk_upload([1, limit - 1]));
        assert!(bulk_upload([u64::MAX]));
        assert!(bulk_upload([limit].into_iter().chain(std::iter::once_with(|| panic!("read past threshold")))));
    }

    #[test]
    fn owned_prefix_preserves_each_source_byte_and_last_writer() {
        let mut seed = 0x7d57_2ad1_42c9_7654u64;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed
        };
        // Classes 1 and 2 can alias within the prefix. Only the fed heap (0)
        // has a destination separate from every prefix resource.
        for _ in 0..256 {
            let prefix = (next() % 80) as usize;
            let heap = (next() % 384) as usize;
            let mut uploads = Vec::new();
            for i in 0..prefix + heap {
                let owned = i < prefix;
                uploads.push(Upload {
                    to: if owned { 1 + (next() % 7) as usize } else { 0 },
                    from: (next() % 4) as usize,
                    at: if owned { 0 } else { next() % 224 },
                    offset: (i * 32) as u64,
                    len: next() % 33,
                    class: if owned { 1 + (next() % 2) as usize } else { 0 },
                });
            }
            let replay = |parts: &[&[Upload]]| {
                let mut bytes = vec![[None; 256]; 8];
                for part in parts {
                    let info = |i: usize| Upload { ..part[i] };
                    prepare(part.len(), info).emit(info, true, |i, at, offset, len| {
                        let u = &part[i];
                        for n in 0..len {
                            let byte = &mut bytes[u.to][(at + n) as usize];
                            assert!(byte.replace((u.from, offset + n, u.class)).is_none());
                        }
                    });
                }
                bytes
            };
            let mut expected = vec![[None; 256]; 8];
            for u in &uploads {
                for n in 0..u.len {
                    expected[u.to][(u.at + n) as usize] = Some((u.from, u.offset + n, u.class));
                }
            }
            assert_eq!(replay(&[&uploads]), expected);
            assert_eq!(replay(&[&uploads[..prefix], &uploads[prefix..]]), expected);
        }
    }

    #[test]
    fn direct_uploads_fold_only_matching_adjacent_ranges() {
        let info = |index| Upload {
            to: 0,
            from: 1,
            at: (index * 4) as u64,
            offset: (index * 4) as u64,
            len: 4,
            class: usize::from(index == 2),
        };
        let plan = prepare(3, info);
        assert!(matches!(plan, Plan::Direct(3)));
        let mut batched = Vec::new();
        plan.emit(info, true, |index, at, offset, len| batched.push((index, at, offset, len)));
        assert_eq!(batched, [(0, 0, 0, 8), (2, 8, 8, 4)]);

        let mut unbatched = Vec::new();
        plan.emit(info, false, |index, at, offset, len| unbatched.push((index, at, offset, len)));
        assert_eq!(unbatched, [(0, 0, 0, 4), (1, 4, 4, 4), (2, 8, 8, 4)]);
    }

    #[test]
    fn direct_accepts_source_buffer_changes_without_falling_back() {
        // Descending source buffer IDs on ascending disjoint destination offsets stay on the Direct fast path.
        let v = [
            Upload { to: 1, from: 9, at: 0, offset: 0, len: 4, class: 0 },
            Upload { to: 1, from: 2, at: 4, offset: 4, len: 4, class: 0 },
            Upload { to: 1, from: 2, at: 8, offset: 8, len: 4, class: 0 },
        ];
        let info = |i: usize| Upload { ..v[i] };
        let plan = prepare(v.len(), info);
        assert!(matches!(plan, Plan::Direct(3)));
        let mut sent = Vec::new();
        plan.emit(info, true, |index, at, offset, len| sent.push((index, at, offset, len)));
        assert_eq!(sent, [(0, 0, 0, 4), (1, 4, 4, 8)]);
    }

    #[test]
    fn interleaved_uploads_need_disjoint_preordered_destinations() {
        let info = |index: usize| Upload {
            to: index % 2,
            from: 2,
            at: (index / 2 * 4) as u64,
            offset: (index * 4) as u64,
            len: 4,
            class: 0,
        };
        assert!(matches!(prepare(16, info), Plan::Direct(16)));
        let overlapping = |index| {
            let mut c = info(index);
            if index == 14 {
                c.at -= 2;
            }
            c
        };
        let plan = prepare(16, overlapping);
        assert!(matches!(plan, Plan::Spans(_)));
        let mut sent = Vec::new();
        plan.emit(overlapping, true, |index, at, offset, len| {
            if index == 12 || index == 14 {
                sent.push((index, at, offset, len));
            }
        });
        assert_eq!(sent, [(12, 24, 48, 2), (14, 26, 56, 4)]);
    }

    #[test]
    fn direct_and_spans_emission_agree_on_random_workloads() {
        let mut seed = 0x517C_C1B7_2722_0A95u64;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed
        };
        for _ in 0..400 {
            let n = (next() % 48) as usize;
            let mut uploads = Vec::with_capacity(n);
            for i in 0..n {
                uploads.push(Upload {
                    to: (next() % 4) as usize,
                    from: (next() % 3) as usize,
                    at: next() % 40,
                    offset: (i as u64) * 64,
                    len: if next() % 16 == 0 { 0 } else { 1 + (next() % 12) },
                    class: (next() % 2) as usize,
                });
            }
            let info = |i: usize| Upload { ..uploads[i] };
            let mut expected = [[None; 64]; 4];
            for u in &uploads {
                for off in 0..u.len {
                    expected[u.to][(u.at + off) as usize] = Some((u.from, u.offset + off, u.class));
                }
            }
            for batch in [false, true] {
                let plan = prepare(uploads.len(), info);
                let mut actual = [[None; 64]; 4];
                plan.emit(info, batch, |index, at, offset, len| {
                    let u = &uploads[index];
                    for k in 0..len {
                        let prev = actual[u.to][(at + k) as usize]
                            .replace((u.from, offset + k, u.class));
                        assert!(prev.is_none(), "emitted spans must be strictly disjoint");
                    }
                });
                assert_eq!(actual, expected);
            }
        }
    }
}
