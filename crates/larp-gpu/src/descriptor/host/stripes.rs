//! LARP_DESCRIPTOR_STRIPES selects the mapping once per heap. The default keeps the
//! original 64 low-bit locks. Modes 1 and 2 hash the slot into at most 1024 and
//! 16384 cache-line-sized locks respectively (64 KiB and 1 MiB per large heap).

// Adapted from Darner 710852a (descriptor/host.rs), based on ReVIctory
// 74ff043. The mapping is fixed for each heap's entire lifetime. Every
// reader, writer, eviction check and try-lock must choose the same stripe.
use std::sync::atomic::{AtomicU8, AtomicU64, Ordering::Relaxed};
use std::sync::{Mutex, MutexGuard, TryLockError};

/// Waits for a made lock another thread held, since the last window line,
/// when timing: how many, their microseconds, the longest. Whether the
/// stripes contend at all decides whether more of them can help.
static WAITS: [AtomicU64; 3] = [const { AtomicU64::new(0) }; 3];
/// The mapping mode the heaps were made with (`LARP_DESCRIPTOR_STRIPES`).
static MODE: AtomicU8 = AtomicU8::new(0);

pub(super) fn set_mode(mode: u8) {
    MODE.store(mode, Relaxed);
}

/// A wait of `us` microseconds for a made lock another thread held.
pub(super) fn waited(us: u64) {
    crate::host::tex_sample::waited(us);
    WAITS[0].fetch_add(1, Relaxed);
    WAITS[1].fetch_add(us, Relaxed);
    WAITS[2].fetch_max(us, Relaxed);
}

/// Locks `lock`; when another thread holds it, the wait is timed and counted.
#[inline]
pub(super) fn lock_made<T>(lock: &Mutex<()>, on_wait: impl FnOnce() -> T) -> MutexGuard<'_, ()> {
    lock_with_timing(lock, crate::host::texture_timing(), on_wait)
}

#[inline]
fn lock_with_timing<T>(lock: &Mutex<()>, timed: bool, on_wait: impl FnOnce() -> T) -> MutexGuard<'_, ()> {
    if !timed {
        return lock.lock().unwrap_or_else(|e| e.into_inner());
    }
    match lock.try_lock() {
        Ok(guard) => guard,
        Err(TryLockError::Poisoned(e)) => e.into_inner(),
        Err(TryLockError::WouldBlock) => {
            let _span = on_wait();
            let began = std::time::Instant::now();
            let guard = lock.lock().unwrap_or_else(|e| e.into_inner());
            waited(began.elapsed().as_micros() as u64);
            guard
        }
    }
}

/// The mode and, since the last call, the waits: count, microseconds, the longest.
pub(crate) fn take_waits() -> (u8, [u64; 3]) {
    (MODE.load(Relaxed), WAITS.each_ref().map(|c| c.swap(0, Relaxed)))
}

pub(super) struct Stripes {
    bits: u32,
    hash: bool,
}
impl Stripes {
    pub(super) fn new(count: usize, mode: u8) -> Self {
        let cap = match mode {
            1 => 10,
            2 => 14,
            _ => 6,
        };
        let bits = count
            .min(1 << cap)
            .next_power_of_two()
            .trailing_zeros()
            .clamp(6, cap);
        Self {
            bits,
            hash: cap != 6,
        }
    }
    pub(super) fn len(&self) -> usize {
        1usize << self.bits
    }
    #[inline]
    pub(super) fn at(&self, index: u32) -> usize {
        if self.hash {
            (index.wrapping_mul(0x9e37_79b1) >> (32 - self.bits)) as usize
        } else {
            index as usize & 63
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn descriptor_stripes_are_bounded_and_spread_regular_strides() {
        for size in [0, 1, 63, 128, 4096, 1000000, u32::MAX as usize] {
            for mode in [0, 1, 2] {
                let map = Stripes::new(size, mode);
                assert!((64..=16384).contains(&map.len()));
                for i in 0..10000 {
                    assert!(map.at(i) < map.len());
                }
                if mode == 0 {
                    assert_eq!(map.at(128), 0);
                }
            }
        }
        let m = Stripes::new(1 << 20, 2);
        assert!(
            (0..256)
                .map(|i| m.at(i * 64))
                .collect::<std::collections::HashSet<_>>()
                .len()
                > 200
        );
    }

    #[test]
    fn a_lock_held_elsewhere_is_waited_for_and_counted() {
        let lock = std::sync::Arc::new(Mutex::new(()));
        let held = lock.lock().unwrap();
        let other = std::sync::Arc::clone(&lock);
        let (tx, rx) = std::sync::mpsc::channel();
        let t = std::thread::spawn(move || {
            drop(lock_with_timing(&other, true, || tx.send(()).unwrap()));
        });
        rx.recv().unwrap();
        std::thread::sleep(std::time::Duration::from_millis(30));
        drop(held);
        t.join().unwrap();
        let free = lock_with_timing(&lock, true, || panic!("already free"));
        drop(free);
        let (_, [n, us, longest]) = take_waits();
        assert!(n >= 1, "the blocked lock is counted");
        assert!(us >= 20_000 && longest >= 20_000, "{us} {longest}");
        assert_eq!(take_waits().1, [0, 0, 0], "taken and reset");
    }

    #[test]
    fn untimed_made_lock_still_holds_the_slot_and_recovers_poison() {
        let lock = Mutex::new(());
        let _ = std::panic::catch_unwind(|| {
            let _guard = lock.lock().unwrap();
            panic!("poison");
        });
        let guard = lock_with_timing(&lock, false, || panic!("unexpected timing"));
        assert!(matches!(lock.try_lock(), Err(TryLockError::WouldBlock)));
        drop(guard);
        assert!(matches!(lock.try_lock(), Err(TryLockError::Poisoned(_))));
    }

    #[test]
    fn default_and_unknown_modes_keep_the_original_mapping() {
        for mode in [0, 3, 255] {
            let m = Stripes::new(1_000_000, mode);
            assert_eq!(m.len(), 64);
            for i in [0, 1, 63, 64, 999_999, u32::MAX] {
                assert_eq!(m.at(i), i as usize & 63);
            }
        }
        assert_eq!(Stripes::new(1_000_000, 1).len(), 1024);
        assert_eq!(Stripes::new(1_000_000, 2).len(), 16384);
    }
}
