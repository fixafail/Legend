// Exposure readback design after RicerBoy/DropItLikeItsHot@3cce94856fcf598fb5650cbaab9a08458ea77ba6 (GPL-3.0-or-later).
//! Small float read Maps. Observation keeps the original destination and pointer.
//! Sync modes reserve the first footprint for the CPU, then eight aligned GPU slots.
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};
use windows::Win32::Graphics::Direct3D12::{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, ID3D12Fence};

const N: usize = 8;
const WAIT: Duration = Duration::from_millis(4);

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Mode {
    Observe,
    Wait,
    Hold,
}

fn parse(s: Option<&str>, log: bool) -> Option<Mode> {
    match s.map(str::trim).map(str::to_ascii_lowercase).as_deref() {
        Some("1" | "on" | "true" | "wait") => Some(Mode::Wait),
        Some("hold") => Some(Mode::Hold),
        _ => log.then_some(Mode::Observe),
    }
}

fn mode() -> Option<Mode> {
    static MODE: OnceLock<Option<Mode>> = OnceLock::new();
    *MODE.get_or_init(|| {
        parse(
            std::env::var("LARP_EXPOSURE_READ_SYNC").ok().as_deref(),
            larp_core::switch::on("LARP_EXPOSURE_READ_LOG"),
        )
    })
}

pub(super) fn tracked() -> bool {
    mode().is_some()
}

// Float colour targets and the corresponding typeless families. No integer, depth or array reads.
fn target(format: i32, width: u64, height: u32, slices: u16) -> bool {
    matches!(
        format,
        1 | 2 | 9 | 10 | 15 | 16 | 26 | 33 | 34 | 39 | 41 | 53 | 54
    ) && slices == 1
        && (1..=16).contains(&width.saturating_mul(u64::from(height)))
}

#[derive(Default)]
struct Slot {
    submission: u64,
    seq: u64,
    mark: Option<(ID3D12Fence, u64)>,
    done: bool,
}

impl Slot {
    fn ready(&self) -> bool {
        self.done
            || self.mark.as_ref().is_some_and(|(f, mark)| {
                // SAFETY: this slot owns its queue fence. UINT64_MAX signals device removal.
                let value = unsafe { f.GetCompletedValue() };
                value != u64::MAX && value >= *mark
            })
    }
}

#[derive(Default)]
struct History {
    slots: [Slot; N],
    latest: u64,
    given: u64,
    holds: u8,
}

impl History {
    fn completed(&self) -> u64 {
        self.slots
            .iter()
            .filter(|s| s.seq != 0 && s.ready())
            .map(|s| s.seq)
            .max()
            .unwrap_or(0)
    }

    fn select(&mut self, mode: Mode, completed: u64) -> (u64, bool) {
        let hold =
            mode == Mode::Hold && completed < self.latest && self.given != 0 && self.holds < 2;
        if hold {
            self.holds += 1;
        } else {
            // With a full ring the last CPU snapshot remains valid, even if all slots are pending.
            self.given = self.given.max(completed);
            self.holds = 0;
        }
        (self.given, hold)
    }
}

pub(super) struct Tracker {
    history: Mutex<History>,
    mode: Mode,
    pub(super) len: usize,
    stride: u64,
}

impl Tracker {
    pub(super) fn new(
        format: i32,
        width: u64,
        height: u32,
        slices: u16,
        len: u64,
    ) -> Option<Box<Self>> {
        let mode = mode()?;
        if !target(format, width, height, slices) {
            return None;
        }
        let stride =
            len.checked_next_multiple_of(u64::from(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT))?;
        stride.checked_mul(N as u64 + 1)?;
        tracing::info!(
            format,
            width,
            height,
            ?mode,
            "exposure reads: small float target"
        );
        Some(Box::new(Self {
            mode,
            len: len.try_into().ok()?,
            stride,
            history: Mutex::default(),
        }))
    }

    pub(super) fn bytes(&self) -> u64 {
        if self.mode == Mode::Observe {
            self.len as u64
        } else {
            (N as u64 + 1) * self.stride
        }
    }

    pub(super) fn record(&self, submission: u64) -> u64 {
        let mut h = self.history.lock().unwrap_or_else(|e| e.into_inner());
        h.latest += 1;
        let seq = h.latest;
        let index = seq as usize % N;
        h.slots[index] = Slot {
            submission,
            seq,
            ..Slot::default()
        };
        if self.mode == Mode::Observe {
            0
        } else {
            (index as u64 + 1) * self.stride
        }
    }

    pub(super) fn signal(&self, number: u64, fence: &ID3D12Fence, value: u64) {
        let mut h = self.history.lock().unwrap_or_else(|e| e.into_inner());
        for slot in &mut h.slots {
            if slot.seq != 0 && slot.submission == number {
                slot.mark = Some((fence.clone(), value));
            }
        }
    }

    pub(super) fn ran(&self, number: u64) {
        let mut h = self.history.lock().unwrap_or_else(|e| e.into_inner());
        for slot in &mut h.slots {
            if slot.seq != 0 && slot.submission == number {
                slot.done = true;
            }
        }
    }

    /// The caller keeps this target's mapped block alive for the entire read.
    pub(super) fn read(&self, data: usize) {
        let mut h = self.history.lock().unwrap_or_else(|e| e.into_inner());
        let mut waited = false;
        let mut capped = false;
        if self.mode == Mode::Wait && h.latest > 0 {
            let slot = &h.slots[h.latest as usize % N];
            if !slot.ready()
                && let Some((fence, value)) = slot.mark.clone()
            {
                // A submission must remain free to signal/retire while we wait.
                drop(h);
                waited = true;
                let start = Instant::now();
                loop {
                    // SAFETY: the clone keeps this fence alive outside the history lock.
                    let done = unsafe { fence.GetCompletedValue() };
                    if done >= value {
                        break;
                    }
                    if start.elapsed() >= WAIT {
                        capped = true;
                        break;
                    }
                    std::thread::yield_now();
                }
                h = self.history.lock().unwrap_or_else(|e| e.into_inner());
            }
        }
        let completed = h.completed();
        let before = h.given;
        let (got, held) = h.select(self.mode, completed);
        if self.mode != Mode::Observe && got > before {
            let offset = (got as usize % N + 1) * self.stride as usize;
            // SAFETY: the completed slot cannot be reassigned under the history lock.
            // Only the CPU writes the first footprint. All GPU offsets are at least one stride.
            unsafe {
                std::ptr::copy_nonoverlapping(
                    (data as *const u8).add(offset),
                    data as *mut u8,
                    self.len,
                )
            };
        }
        let newest = h.latest;
        drop(h);
        let mut counts = COUNTS.lock().unwrap_or_else(|e| e.into_inner());
        counts.add(newest, got, held, waited, capped);
        if counts.total() == 1 || counts.total().is_multiple_of(120) {
            counts.log();
        }
    }
}

#[derive(Default)]
struct Counts {
    ages: [u64; 4],
    held: u64,
    waited: u64,
    capped: u64,
}

static COUNTS: Mutex<Counts> = Mutex::new(Counts {
    ages: [0; 4],
    held: 0,
    waited: 0,
    capped: 0,
});

impl Counts {
    fn add(&mut self, newest: u64, got: u64, held: bool, waited: bool, capped: bool) {
        let i = if got == 0 {
            3
        } else {
            (newest - got).min(2) as usize
        };
        self.ages[i] += 1;
        self.held += u64::from(held);
        self.waited += u64::from(waited);
        self.capped += u64::from(capped);
    }
    fn total(&self) -> u64 {
        self.ages.iter().sum()
    }
    fn log(&self) {
        let [newest, older1, older2plus, no_completion] = self.ages;
        tracing::info!(
            newest,
            older1,
            older2plus,
            no_completion,
            held = self.held,
            waited = self.waited,
            capped = self.capped,
            "exposure reads: cumulative"
        );
    }
}

pub(crate) fn report() {
    if tracked() {
        COUNTS.lock().unwrap_or_else(|e| e.into_inner()).log();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn snapshots_ignore_unsignalled_and_recycled_slots() {
        for mode in [Mode::Observe, Mode::Wait, Mode::Hold] {
            let tracker = Tracker {
                mode,
                len: 7,
                stride: 512,
                history: Mutex::default(),
            };
            let mut buf = vec![0u8; tracker.bytes() as usize + 1];
            let base = buf.as_mut_ptr() as usize;
            for number in 1..=19_u64 {
                let offset = tracker.record(number) as usize;
                assert_eq!(offset % 512, 0);
                assert_eq!(offset == 0, mode == Mode::Observe);
                let old = buf[0..7].to_vec();
                buf[offset..offset + 7].fill(number as u8);
                if number > N as u64 {
                    tracker.ran(number - N as u64);
                }
                tracker.read(base);
                if mode != Mode::Observe {
                    assert_eq!(&buf[..7], old.as_slice());
                }
                tracker.ran(number);
                tracker.read(base);
                assert_eq!(&buf[..7], &[number as u8; 7]);
                assert_eq!(buf[7], 0);
                assert_eq!(buf[tracker.bytes() as usize], 0);
            }
        }
    }

    #[test]
    fn small_float_maps_only() {
        assert!(target(41, 4, 4, 1) && target(54, 16, 1, 1));
        assert!(!target(42, 1, 1, 1) && !target(41, 1, 1, 2) && !target(41, 0, 1, 1));
        assert!(!target(41, 17, 1, 1) && !target(41, u64::MAX, 4, 1));
        assert_eq!(parse(None, false), None);
        assert_eq!(parse(None, true), Some(Mode::Observe));
        assert_eq!(parse(Some("1"), false), Some(Mode::Wait));
        assert_eq!(parse(Some("hold"), false), Some(Mode::Hold));
    }
    #[test]
    fn no_more_than_two_intentional_holds() {
        let mut h = History {
            latest: 4,
            ..History::default()
        };
        assert_eq!(h.select(Mode::Hold, 1), (1, false));
        assert_eq!(h.select(Mode::Hold, 2), (1, true));
        assert_eq!(h.select(Mode::Hold, 3), (1, true));
        assert_eq!(h.select(Mode::Hold, 3), (3, false));
        assert_eq!(h.select(Mode::Hold, 4), (4, false));
        assert_eq!(h.select(Mode::Wait, 0), (4, false));
    }
    #[test]
    fn count_lag_and_missing_separately() {
        let mut c = Counts::default();
        for n in [5, 4, 3, 1, 0] {
            c.add(5, n, n == 4, n == 3, n == 3);
        }
        assert_eq!(c.ages, [1, 1, 2, 1]);
        assert_eq!((c.held, c.waited, c.capped), (1, 1, 1));
    }
}
