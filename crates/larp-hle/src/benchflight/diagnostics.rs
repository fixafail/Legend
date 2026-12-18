// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Optional camera and storage observations for diagnostics builds.

use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

use larp_loader::LoadedImage;

use super::{FRAME_BUILD, SYS_PAUSE, SYS_PAUSE_STREAMING, observation};
use crate::modules::dstorage;

/// Frames the camera hook saw lately ([`RECENT`]): when each came and the
/// time since the one before, for a line that explains an abort.
#[derive(Default)]
pub(super) struct RecentFrames {
    last: Option<Instant>,
    gaps: std::collections::VecDeque<(Instant, Duration)>,
}

/// How far back [`RecentFrames`] looks.
const RECENT: Duration = Duration::from_secs(2);

impl RecentFrames {
    pub(super) fn seen(&mut self, now: Instant) {
        if let Some(last) = self.last.replace(now) {
            self.gaps
                .push_back((now, now.saturating_duration_since(last)));
        }
        while self
            .gaps
            .front()
            .is_some_and(|&(at, _)| now.saturating_duration_since(at) > RECENT)
        {
            self.gaps.pop_front();
        }
    }

    pub(super) fn longest(&self) -> Option<Duration> {
        self.gaps.iter().map(|&(_, gap)| gap).max()
    }
}

pub(super) fn with_details(
    mut cause: String,
    longest_frame: Option<Duration>,
    backlog: Option<dstorage::Backlog>,
) -> String {
    match longest_frame {
        Some(frame) => cause.push_str(&format!(
            "; longest frame of the last 2 s {} ms",
            frame.as_millis()
        )),
        None => cause.push_str("; no frame timed yet"),
    }
    match backlog {
        Some(backlog) => cause.push_str(&format!("; {backlog}")),
        None => cause.push_str("; DirectStorage not started"),
    }
    cause
}

/// Interval between samples of the title pause flag.
const PAUSE_POLL: Duration = Duration::from_millis(20);
/// Streaming pauses shorter than this are not logged.
const PAUSE_LOGGED: Duration = Duration::from_millis(100);

/// One streaming pause at a time, as polls see it.
#[derive(Default)]
struct PauseWatch {
    since: Option<Instant>,
    reached: bool,
}

#[derive(Debug, PartialEq)]
enum PauseEvent {
    /// The pause has lasted [`PAUSE_LOGGED`]: the moment to look at what
    /// holds it.
    Reached(Instant),
    /// A pause that reached [`PAUSE_LOGGED`] ended, after this long.
    Ended(Duration),
}

impl PauseWatch {
    fn step(&mut self, now: Instant, held: bool) -> Option<PauseEvent> {
        match (self.since, held) {
            (None, true) => {
                self.since = Some(now);
                self.reached = false;
                None
            }
            (Some(since), true)
                if !self.reached && now.saturating_duration_since(since) >= PAUSE_LOGGED =>
            {
                self.reached = true;
                Some(PauseEvent::Reached(since))
            }
            (Some(since), false) => {
                self.since = None;
                std::mem::take(&mut self.reached)
                    .then(|| PauseEvent::Ended(now.saturating_duration_since(since)))
            }
            _ => None,
        }
    }
}

/// Keeps sampling scoped to the lifetime of the mapped image.
#[must_use]
pub struct PauseObserver<'a> {
    _image: &'a LoadedImage,
    stop: mpsc::Sender<()>,
    worker: Option<thread::JoinHandle<()>>,
}

impl Drop for PauseObserver<'_> {
    fn drop(&mut self) {
        let _ = self.stop.send(());
        if let Some(worker) = self.worker.take() {
            if worker.join().is_err() {
                tracing::warn!("streaming pause watch: worker panicked");
            }
        }
    }
}

/// Observe streaming in diagnostics builds, including outside a scripted flight.
pub fn watch_streaming_pauses<'a>(hash: &str, image: &'a LoadedImage) -> Option<PauseObserver<'a>> {
    if !hash.eq_ignore_ascii_case(FRAME_BUILD) {
        return None;
    }
    let address = image.base().checked_add(SYS_PAUSE)?;
    let (stop, receiver) = mpsc::channel();
    match thread::Builder::new()
        .name("larp-pause-watch".into())
        .spawn(move || poll_pauses(address, receiver))
    {
        Ok(worker) => Some(PauseObserver {
            _image: image,
            stop,
            worker: Some(worker),
        }),
        Err(e) => {
            tracing::warn!(error = %e, "streaming pause watch: thread not started");
            None
        }
    }
}

fn poll_pauses(address: usize, stop: mpsc::Receiver<()>) {
    let mut watch = PauseWatch::default();
    let mut snapshot = None;
    let mut pauses = 0u64;
    while let Err(mpsc::RecvTimeoutError::Timeout) = stop.recv_timeout(PAUSE_POLL) {
        // Copy a sample through the OS without borrowing memory the title writes.
        let Some([flags]) = observation::copy::<1>(address) else {
            tracing::warn!("streaming pause watch: cannot read the pause flag, stopping");
            break;
        };
        let now = Instant::now();
        match watch.step(now, flags & SYS_PAUSE_STREAMING != 0) {
            Some(PauseEvent::Reached(since)) => {
                let backlog = dstorage::backlog();
                let age = Instant::now().saturating_duration_since(since);
                snapshot = Some((age, backlog));
            }
            Some(PauseEvent::Ended(held)) => {
                pauses += 1;
                let Some((age, backlog)) = snapshot.take() else {
                    continue;
                };
                if pauses <= 64 || pauses.is_power_of_two() {
                    let then = backlog.map_or_else(
                        || "DirectStorage not started".to_owned(),
                        |b| b.to_string(),
                    );
                    tracing::info!(
                        "streaming pause {pauses}: the title held game time for {} ms until \
                         the static collision (StaticBounds) around the player was loaded; \
                         {} ms into it: {then}",
                        held.as_millis(),
                        age.as_millis(),
                    );
                }
            }
            None => {}
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn recent_frames_keep_the_longest_gap_of_the_last_two_seconds() {
        let mut frames = RecentFrames::default();
        let t0 = Instant::now();
        assert_eq!(frames.longest(), None);
        frames.seen(t0);
        assert_eq!(frames.longest(), None);
        frames.seen(t0 + Duration::from_millis(330));
        frames.seen(t0 + Duration::from_millis(400));
        assert_eq!(frames.longest(), Some(Duration::from_millis(330)));
        // 2 s after the long one, only the shorter gaps remain.
        for ms in (500..=2500).step_by(100) {
            frames.seen(t0 + Duration::from_millis(ms));
        }
        assert_eq!(frames.longest(), Some(Duration::from_millis(100)));
    }

    #[test]
    fn the_pause_watch_reports_only_pauses_that_reach_the_threshold() {
        let mut watch = PauseWatch::default();
        let t0 = Instant::now();
        let at = |ms: u64| t0 + Duration::from_millis(ms);
        // A pause shorter than the threshold says nothing.
        assert_eq!(watch.step(at(0), true), None);
        assert_eq!(watch.step(at(80), true), None);
        assert_eq!(watch.step(at(99), false), None);
        assert_eq!(watch.step(at(120), false), None);
        // A longer one: reached once, then its whole length when it ends.
        assert_eq!(watch.step(at(200), true), None);
        assert_eq!(watch.step(at(300), true), Some(PauseEvent::Reached(at(200))));
        assert_eq!(watch.step(at(400), true), None);
        assert_eq!(
            watch.step(at(1_900), false),
            Some(PauseEvent::Ended(Duration::from_millis(1_700)))
        );
        assert_eq!(watch.step(at(2_000), false), None);
    }
}
