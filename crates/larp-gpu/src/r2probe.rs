//! Cumulative snapshots at the two benchmark markers in the R2 diagnostic build.
//! Atomic fields are individually sampled. No frame or cross-thread synchronisation.
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

pub(crate) struct Counts<const N: usize>([AtomicU64; N]);

impl<const N: usize> Counts<N> {
    pub(crate) const fn new() -> Self {
        Self([const { AtomicU64::new(0) }; N])
    }
    pub(crate) fn add(&self, n: usize, value: u64) {
        self.0[n].fetch_add(value, Relaxed);
    }
    pub fn read(&self) -> [u64; N] {
        self.0.each_ref().map(|n| n.load(Relaxed))
    }
}

pub(crate) static PAGES: Counts<5> = Counts::new(); // start, attempts, ready, budget stop, alloc failure
pub(crate) static THROUGH: Counts<6> = Counts::new(); // requests, waits ns, misses, footprints ns, allocation ns, inserts
pub(crate) static STAGING: Counts<5> = Counts::new(); // discarded, own bytes, arena bytes, tail, tail bytes (aligned)
static SAMPLERS: [Counts<8>; 3] = [const { Counts::new() }; 3];

pub(crate) fn sampler(source: usize, filter: i32, aniso: u32) {
    if !crate::cardzones::times() {
        return;
    }
    let bin = match (filter, aniso) {
        (0x55, 1) => 0,
        (0x55, 2) => 1,
        (0x55, 4) => 2,
        (0x55, 8) => 3,
        (0x55, 16) => 4,
        (0x55, _) => 5,
        (0xd5, _) => 6,
        _ => 7,
    };
    SAMPLERS[source].add(bin, 1);
}

/// Snapshot cumulative work since launch. Samplers count descriptor definitions, not draw calls.
pub fn snapshot() {
    if crate::cardzones::times() {
        tracing::info!(
            "R2 inventory pages={:?} through={:?} staging={:?} console={:?} native={:?} static={:?}",
            PAGES.read(), THROUGH.read(), STAGING.read(), SAMPLERS[0].read(), SAMPLERS[1].read(), SAMPLERS[2].read(),
        );
    }
}
