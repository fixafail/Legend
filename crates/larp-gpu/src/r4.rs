//! R4 diagnostic, only used for attribution, never for scoring.
use std::cell::Cell;
use std::sync::{
    Mutex, OnceLock,
    atomic::{AtomicU64, Ordering::Relaxed},
};
use std::time::Instant;

static START: OnceLock<Instant> = OnceLock::new();
fn origin() -> Instant {
    *START.get_or_init(Instant::now)
}

fn stamp(t: Instant) -> u64 {
    t.saturating_duration_since(origin()).as_nanos() as u64
}

static ROWS: Mutex<Vec<Row>> = Mutex::new(Vec::new());
static LOST: AtomicU64 = AtomicU64::new(0);
const MAX: usize = 4096;
struct Row {
    tag: &'static str,
    id: u64,
    points: [(u64, u64); 13],
    n: usize,
}

fn emit(r: Row) {
    if let Ok(mut rows) = ROWS.try_lock()
        && rows.len() < MAX
    {
        rows.push(r);
        return;
    }
    LOST.fetch_add(1, Relaxed);
}

pub(crate) fn idle(start: Instant) {
    let end = Instant::now();
    let mut points = [(0, 0); 13];
    points[0] = (stamp(start), stamp(end));
    emit(Row {
        tag: "idle",
        id: 0,
        points,
        n: 1,
    });
}

pub(crate) struct Track(Row);
impl Track {
    pub(crate) fn begin(tag: &'static str, id: u64) -> Self {
        let mut t = Self(Row {
            tag,
            id,
            points: [(0, 0); 13],
            n: 0,
        });
        t.lap();
        t
    }
    pub(crate) fn lap(&mut self) {
        if self.0.n >= self.0.points.len() {
            LOST.fetch_add(1, Relaxed);
            return;
        }
        self.0.points[self.0.n] = (stamp(Instant::now()), crate::host::thread_cycles());
        self.0.n += 1;
    }
    pub(crate) fn finish(mut self, id: u64) {
        self.lap();
        self.0.id = id;
        emit(self.0);
    }
}

thread_local! {
    static RAND: Cell<u32> = Cell::new((stamp(Instant::now()) as u32)|1);
}
const N: usize = 36;
static SAMPLE: [[AtomicU64; 4]; N] = [const { [const { AtomicU64::new(0) }; 4] }; N];
pub(crate) struct Sample(usize, Instant, u64);

#[inline]
pub(crate) fn sample(i: usize) -> Option<Sample> {
    let take = RAND.with(|s| {
        let mut x = s.get();
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s.set(x);
        x & 63 == 0
    });
    if take {
        Some(Sample(i, Instant::now(), crate::host::thread_cycles()))
    } else {
        None
    }
}

impl Drop for Sample {
    fn drop(&mut self) {
        let now = crate::host::thread_cycles();
        let ns = self.1.elapsed().as_nanos() as u64;
        let a = &SAMPLE[self.0];
        a[0].fetch_add(1, Relaxed);
        a[1].fetch_add(now.saturating_sub(self.2), Relaxed);
        a[2].fetch_add(ns, Relaxed);
        a[3].fetch_max(ns, Relaxed);
    }
}

pub(crate) fn report(frames: f64) {
    use std::fmt::Write;
    let mut rows = Vec::with_capacity(MAX);
    if let Ok(mut buf) = ROWS.lock() {
        std::mem::swap(&mut rows, &mut *buf);
    }
    let mut s = String::new();
    for (i, row) in SAMPLE.iter().enumerate() {
        let [n, c, ns, m] = row.each_ref().map(|x| x.swap(0, Relaxed));
        let _ = write!(s, " {i}:{n},{c},{ns},{m}");
    }
    tracing::info!(
        "R4S f={frames} lost={} n={} samples{}",
        LOST.swap(0, Relaxed),
        rows.len(),
        s
    );
    for chunk in rows.chunks(9) {
        s.clear();
        for r in chunk {
            let _ = write!(s, " {}:{}", r.tag, r.id);
            for (a, b) in &r.points[..r.n] {
                let _ = write!(s, ",{a},{b}");
            }
        }
        tracing::info!("R4T{s}");
    }
}
