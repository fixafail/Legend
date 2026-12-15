//! Placed level availability and submission ordering. Adapted from
//! RicerBoy/DropItLikeItsHot 3cce948 and NoneNameDev/SomeRandomGame
//! 82d9a95 (GPL-3.0-or-later). See CREDITS.md.

use super::{
    Arc, AtomicU64, BTreeMap, Hosted, Late, Mutex, Pending, Relaxed, Shape, Upload, runs,
    with_queue, with_registry,
};
use std::sync::{LazyLock, Weak};

pub(super) const NEVER: u32 = u32::MAX;
const EMPTY: u32 = u32::MAX - 1;

fn enabled(name: &str) -> bool {
    std::env::var_os(name).is_none() || larp_core::switch::on(name)
}
pub(super) static ON: LazyLock<bool> = LazyLock::new(|| enabled("LARP_FILLED_LEVELS"));
static AFTER: LazyLock<bool> = LazyLock::new(|| enabled("LARP_LEVELS_AFTER_COPY"));
static PARTIAL: AtomicU64 = AtomicU64::new(0);
static RETRIED: AtomicU64 = AtomicU64::new(0);
static DEFERRED: AtomicU64 = AtomicU64::new(0);
static FINISHED: AtomicU64 = AtomicU64::new(0);
static REMADE: AtomicU64 = AtomicU64::new(0);

fn shown(held: u32, found: u32, end: u32) -> u32 {
    if found == EMPTY {
        end.saturating_sub(1).max(held)
    } else if found > held && found < end {
        found
    } else {
        held
    }
}

pub(super) fn first(h: &Hosted, shape: &Shape) -> u32 {
    if *ON {
        shown(
            shape.held,
            h.present.load(Relaxed),
            shape.base + shape.levels,
        )
    } else {
        shape.held
    }
}

// No successful bulk read for at least one piece. A residency query alone
// cannot prove what the upload contains. Require each slice of a candidate
// level and its entire tail to be read into this upload before detiling.
pub(super) fn verify(late: &Late, bytes: &mut [u8]) -> u32 {
    let shape = &late.shape;
    for level in shape.held..shape.base + shape.levels {
        let Some(parts) = runs(&shape.layout, level) else {
            continue;
        };
        if parts.iter().all(|&(at, n)| {
            let Some(end) = at.checked_add(n) else {
                return false;
            };
            let Some(dst) = bytes.get_mut(at as usize..end as usize) else {
                return false;
            };
            crate::host::read_title((late.address + at) as *const u8, dst)
        }) {
            return level;
        }
    }
    EMPTY
}

struct Change {
    address: u64,
    host: Weak<Hosted>,
    level: u32,
    submission: u64,
}

#[derive(Default)]
struct Levels {
    pending: BTreeMap<u64, Change>,
    watch: BTreeMap<u64, Weak<Hosted>>,
    cursor: u64,
}
static LEVELS: Mutex<Levels> = Mutex::new(Levels {
    pending: BTreeMap::new(),
    watch: BTreeMap::new(),
    cursor: 0,
});

fn delay(after: bool, before: u32, found: u32) -> bool {
    after && before != NEVER && found < before
}

impl Levels {
    fn apply(&mut self, c: Change, dirty: &mut Vec<u64>) {
        let Some(h) = c.host.upgrade() else { return };
        if h.left.load(Relaxed) {
            return;
        }
        let Some(shape) = with_registry(|r| {
            r.entries
                .get(&c.address)
                .filter(|e| Arc::ptr_eq(&e.hosted, &h))
                .map(|e| e.shape.clone())
        }) else {
            return;
        };
        let before = h.present.swap(c.level, Relaxed);
        if c.level != shape.held {
            self.watch.insert(c.address, c.host);
            PARTIAL.fetch_add(1, Relaxed);
        } else {
            self.watch.remove(&c.address);
        }
        let visible = |v| shown(shape.held, v, shape.base + shape.levels);
        if visible(before) != visible(c.level) {
            dirty.push(c.address);
        }
    }

    fn due(&mut self, finished: u64, dirty: &mut Vec<u64>) {
        let ready: Vec<_> = self
            .pending
            .iter()
            .filter_map(|(&a, c)| (c.submission <= finished).then_some(a))
            .collect();
        for address in ready {
            let Some(change) = self.pending.remove(&address) else {
                continue;
            };
            FINISHED.fetch_add(1, Relaxed);
            self.apply(change, dirty);
        }
    }

    // Rotate rather than letting 256 long-lived holes starve later ones.
    fn batch(&mut self) -> Vec<(u64, Weak<Hosted>)> {
        let mut batch = Vec::new();
        for (&a, h) in self
            .watch
            .range(self.cursor..)
            .chain(self.watch.range(..self.cursor))
            .take(256)
        {
            if !self.pending.contains_key(&a) {
                batch.push((a, h.clone()));
            }
            self.cursor = a.wrapping_add(1);
        }
        batch
    }
}

fn remake(mut dirty: Vec<u64>) {
    if dirty.is_empty() {
        return;
    }
    dirty.sort_unstable();
    dirty.dedup();
    for &a in &dirty {
        crate::descriptor::stage::left(a, a + 1);
    }
    let slots = super::slots_showing_batch(&dirty);
    REMADE.fetch_add(slots.len() as u64, Relaxed);
    for slot in slots {
        crate::descriptor::remake(slot, crate::descriptor::host::By::Drain);
    }
}

/// Called only after recording the copy, including the deferred-list path.
/// A newer copy supersedes an older pending promotion at this address.
pub(crate) fn sent(uploads: &[Upload], submission: u64) {
    if !*ON || uploads.is_empty() {
        return;
    }
    let mut dirty = Vec::new();
    let mut levels = LEVELS.lock().unwrap_or_else(|e| e.into_inner());
    for u in uploads {
        if u.from.is_none() || u.hosted.left.load(Relaxed) {
            continue;
        }
        let found = u.level;
        let before = u.hosted.present.load(Relaxed);
        if before == found && levels.pending.is_empty() {
            continue;
        }
        let c = Change {
            address: u.address,
            host: Arc::downgrade(&u.hosted),
            level: found,
            submission,
        };
        levels.pending.remove(&u.address);
        if delay(*AFTER, before, found) {
            levels.pending.insert(u.address, c);
            DEFERRED.fetch_add(1, Relaxed);
        } else {
            levels.apply(c, &mut dirty);
        }
    }
    drop(levels);
    remake(dirty);
}

fn retry(address: u64, weak: Weak<Hosted>, frame: u64) {
    let Some((host, shape)) = with_registry(|r| {
        let e = r.entries.get(&address)?;
        weak.ptr_eq(&Arc::downgrade(&e.hosted))
            .then(|| (e.hosted.clone(), e.shape.clone()))
    }) else {
        let mut levels = LEVELS.lock().unwrap_or_else(|e| e.into_inner());
        if levels.watch.get(&address).is_some_and(|v| weak.ptr_eq(v)) {
            levels.watch.remove(&address);
        }
        return;
    };
    let level = host.present.load(Relaxed);
    if host.queued.load(Relaxed) != 0 || level <= shape.held || level == NEVER {
        return;
    }
    let next = level.min(shape.base + shape.levels).saturating_sub(1);
    let Some(chunks) = runs(&shape.layout, next) else {
        return;
    };
    if !chunks
        .iter()
        .all(|&(at, n)| crate::texture::committed((address + at) as *const u8, n as usize))
    {
        return;
    }
    // Revalidate after the probes. Register the upload under the same lock
    // and in the same order as placed(), so release can still cancel it.
    let late = with_registry(|r| {
        let e = r.entries.get(&address)?;
        if !Arc::ptr_eq(&e.hosted, &host)
            || host.queued.load(Relaxed) != 0
            || host.present.load(Relaxed) != level
        {
            return None;
        }
        host.queued.fetch_add(1, Relaxed);
        let late = Late::new(host, shape, address);
        with_queue(|q| {
            q.uploads.push(Pending {
                late: late.clone(),
                frame,
            })
        });
        Some(late)
    });
    if let Some(late) = late {
        RETRIED.fetch_add(1, Relaxed);
        super::send_late(&late);
    }
}

pub(super) fn drain() {
    if !*ON {
        return;
    }
    static LAST: AtomicU64 = AtomicU64::new(0);
    let frame = crate::frame::current();
    let last = LAST.load(Relaxed);
    let tick = frame.saturating_sub(last) >= 8
        && LAST.compare_exchange(last, frame, Relaxed, Relaxed).is_ok();
    let mut dirty = Vec::new();
    let mut levels = LEVELS.lock().unwrap_or_else(|e| e.into_inner());
    if !levels.pending.is_empty() {
        levels.due(crate::host::finished(), &mut dirty);
    }
    let batch = if tick { levels.batch() } else { Vec::new() };
    if tick && frame / 512 != last / 512 {
        tracing::info!(
            filled_levels = *ON,
            after_copy = *AFTER,
            partial = PARTIAL.load(Relaxed),
            watching = levels.watch.len(),
            rereads = RETRIED.load(Relaxed),
            deferred = DEFERRED.load(Relaxed),
            completed = FINISHED.load(Relaxed),
            remade = REMADE.load(Relaxed),
            "textures: placed mip availability"
        );
    }
    drop(levels);
    remake(dirty);
    for (a, h) in batch {
        retry(a, h, frame);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn filled_levels_distinguish_initial_partial_whole_and_missing() {
        assert_eq!(shown(2, NEVER, 9), 2);
        assert_eq!(shown(2, EMPTY, 9), 8);
        assert_eq!(shown(2, 1, 9), 2);
        assert_eq!(shown(2, 6, 9), 6);
        assert_eq!(shown(0, 0, 9), 0);
        assert_eq!(shown(1, 2, 2), 1);
    }
    #[test]
    fn levels_after_copy_keeps_promotions_until_completion() {
        assert!(!delay(true, NEVER, 3));
        assert!(!delay(true, 2, 3));
        assert!(delay(true, 3, 2));
        assert!(delay(true, EMPTY, 4));
        assert!(!delay(false, 3, 2));
        let mut state = Levels::default();
        let change = |submission| Change {
            address: 7,
            host: Weak::new(),
            level: 0,
            submission,
        };
        state.pending.insert(7, change(3));
        state.pending.insert(7, change(4));
        let mut dirty = Vec::new();
        state.due(3, &mut dirty);
        assert_eq!(state.pending.len(), 1);
        state.due(4, &mut dirty);
        assert!(state.pending.is_empty());
        assert!(dirty.is_empty());
    }
    #[test]
    fn watch_rotates_beyond_first_batch() {
        let mut state = Levels::default();
        for i in 1..=600 {
            state.watch.insert(i, Weak::new());
        }
        assert_eq!(state.batch()[0].0, 1);
        assert_eq!(state.batch()[0].0, 257);
        assert_eq!(state.batch()[0].0, 513);
    }

    #[cfg(windows)]
    #[test]
    fn sparse_upload_checks_the_actual_prefix_then_promotes() {
        use windows_sys::Win32::System::Memory::{
            MEM_COMMIT, MEM_RELEASE, MEM_RESERVE, PAGE_READWRITE, VirtualAlloc, VirtualFree,
        };
        struct Region(*mut std::ffi::c_void);
        impl Drop for Region {
            fn drop(&mut self) {
                // SAFETY: sole owner of this reservation, released once.
                unsafe {
                    VirtualFree(self.0, 0, MEM_RELEASE);
                }
            }
        }
        let mut words = [0; 14];
        words[0] = 3; // 2D
        words[4] = 512;
        words[6] = 512;
        words[7] = 1 | (10 << 16);
        words[8] = 28; // RGBA8
        words[9] = 1;
        let shape = Arc::new(super::super::make_shape(&words, 0, false).unwrap());
        let host = Arc::new(Hosted::make(&shape, 0).unwrap());
        let size = shape.size;
        // SAFETY: fresh private reservation. Only committed prefixes are written.
        let region =
            Region(unsafe { VirtualAlloc(std::ptr::null(), size, MEM_RESERVE, PAGE_READWRITE) });
        assert!(!region.0.is_null());
        let late = Late::new(host, shape.clone(), region.0 as u64);
        let mut bytes = vec![0u8; size];
        assert_eq!(verify(&late, &mut bytes), EMPTY);
        for level in [2, 1, 0] {
            let prefix = shape.layout.bytes_from(level) as usize;
            assert!(prefix <= size);
            // SAFETY: inside region. Recommitting existing pages is allowed.
            let data = unsafe { VirtualAlloc(region.0, prefix, MEM_COMMIT, PAGE_READWRITE) };
            assert_eq!(data, region.0);
            let fill = 0x40 + level as u8;
            // SAFETY: data points at the writable prefix we just committed.
            unsafe {
                data.cast::<u8>().write_bytes(fill, prefix);
            }
            assert_eq!(verify(&late, &mut bytes), level);
            assert!(bytes[..prefix].iter().all(|&b| b == fill));
        }
    }
}
