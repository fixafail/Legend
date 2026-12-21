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
    if let Ok(mut rows) = ROWS.lock()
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

// R4E diagnostics. The draw counter is timestamped in 250 us bins.
// Exchange only the count and tag together, including during a report.
const NB: usize = 32768;
static DRAWS: [AtomicU64; NB] = [const { AtomicU64::new(0) }; NB];
pub(crate) fn draw() {
    let bin = stamp(Instant::now()) / 250_000;
    let slot = &DRAWS[bin as usize % NB];
    let mut old = slot.load(Relaxed);
    loop {
        if old != 0 && (old >> 20 != bin || old & 0xfffff == 0xfffff) {
            LOST.fetch_add(1, Relaxed);
            return;
        }
        let new = (bin << 20) | ((old & 0xfffff) + 1);
        match slot.compare_exchange_weak(old, new, Relaxed, Relaxed) {
            Ok(_) => return,
            Err(x) => old = x,
        }
    }
}

pub(crate) fn call(id: usize, since: Instant) {
    let until = Instant::now();
    if id != 3 && id != 0 {
        return;
    }
    let mut points = [(0, 0); 13];
    points[0] = (stamp(since), stamp(until));
    emit(Row {
        tag: "call",
        id: id as u64,
        points,
        n: 1,
    });
}

const K: usize = 12;
struct SampleState {
    last: Instant,
    phase: usize,
    times: [u64; K],
    steps: u64,
}

thread_local! {
    static RAND: Cell<u32> = Cell::new((stamp(Instant::now()) as u32)|1);
    static ACTIVE: Cell<bool> = const { Cell::new(false) };
    static STATE: std::cell::RefCell<SampleState> = std::cell::RefCell::new(SampleState{
        last:Instant::now(),phase:0,times:[0;K],steps:0,
    });
}

fn switch(next: usize) -> usize {
    STATE.with_borrow_mut(|s| {
        let t = Instant::now();
        let old = s.phase;
        s.times[old] += t.saturating_duration_since(s.last).as_nanos() as u64;
        s.last = t;
        s.phase = next;
        s.steps += 1;
        old
    })
}

pub(crate) struct Phase(usize);

#[inline]
pub(crate) fn phase(next: usize) -> Option<Phase> {
    ACTIVE.get().then(|| Phase(switch(next)))
}
impl Drop for Phase {
    fn drop(&mut self) {
        switch(self.0);
    }
}

pub(crate) struct Outer(u64, Instant);
pub(crate) fn indirect() -> Option<Outer> {
    if ACTIVE.get() {
        return None;
    }
    let selected = RAND.with(|s| {
        let mut x = s.get();
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s.set(x);
        x & 255 == 0
    });
    if !selected {
        return None;
    }
    STATE.with_borrow_mut(|s| {
        s.times.fill(0);
        s.steps = 0;
        s.phase = 0;
        ACTIVE.set(true);
        let c = crate::host::thread_cycles();
        s.last = Instant::now();
        Some(Outer(c, s.last))
    })
}
impl Drop for Outer {
    fn drop(&mut self) {
        switch(0);
        ACTIVE.set(false);
        let after = crate::host::thread_cycles();
        let blank = crate::host::thread_cycles().saturating_sub(after);
        let (steps, end, times) = STATE.with_borrow(|s| (s.steps, s.last, s.times));
        let mut points = [(0, 0); 13];
        points[0] = (stamp(self.1), stamp(end));
        points[1] = (after.saturating_sub(self.0), blank);
        for (i, pair) in times.chunks_exact(2).enumerate() {
            points[2 + i] = (pair[0], pair[1]);
        }
        emit(Row {
            tag: "cost",
            id: steps,
            points,
            n: 2 + K / 2,
        });
    }
}
pub(crate) fn report(frames: f64) {
    use std::fmt::Write;
    let mut rows = Vec::with_capacity(MAX);
    if let Ok(mut buf) = ROWS.lock() {
        std::mem::swap(&mut rows, &mut *buf);
    }
    let mut s = String::new();
    tracing::info!(
        "R4S f={frames} lost={} n={} samples",
        LOST.swap(0, Relaxed),
        rows.len()
    );
    for block in DRAWS.chunks(128) {
        s.clear();
        for entry in block {
            let item = entry.swap(0, Relaxed);
            if item != 0 {
                let _ = write!(s, " {}:{}", item >> 20, item & 0xfffff);
            }
        }
        if !s.is_empty() {
            tracing::info!("R4D{s}");
        }
    }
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
