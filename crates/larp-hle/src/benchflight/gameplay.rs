// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Measure player movement through the native camera without writing to it.
use super::{
    FINISH_FLUSH_SECS, FlightRoute, Vec3, WORLD_SETTLE_SECS, begin_measurement, capture_tick,
    clean_process_exit, finish_measurement, observation,
};
use std::time::Instant;

#[derive(Default)]
pub(super) struct Run {
    ready: Option<Instant>,
    waiting_for: Option<&'static str>,
    started: Option<Instant>,
    finished: Option<Instant>,
    last_sample: f64,
    next_capture: f64,
    tick: u64,
    next_progress: f64,
    track: Track,
    left_gameplay: bool,
}

#[derive(Default)]
struct Track {
    start: Option<Vec3>,
    previous: Option<Vec3>,
    path: f32,
    furthest: f32,
    invalid: bool,
}

impl Track {
    fn observe(&mut self, pos: Option<Vec3>, dt: f64) {
        let Some(p) = pos.filter(|p| p.is_finite()) else {
            self.invalid = true;
            return;
        };
        let start = *self.start.get_or_insert(p);
        if let Some(last) = self.previous.replace(p) {
            let step = last.dist(p);
            // Reject discontinuities and long gaps in the movement control.
            if dt > 1.0 || step > 2.0 + 12.0 * dt as f32 {
                self.invalid = true;
            }
            self.path += step;
        }
        self.furthest = self.furthest.max(start.dist(p));
    }

    fn moved(&self, minimum: f32) -> bool {
        !self.invalid && self.furthest >= minimum
    }
}

impl Run {
    pub(super) fn tick(
        &mut self,
        route: &FlightRoute,
        now: Instant,
        base: usize,
        live: bool,
        camera: Vec3,
    ) {
        if let Some(done) = self.finished {
            if route.auto_exit && now.duration_since(done).as_secs_f64() >= FINISH_FLUSH_SECS {
                tracing::info!(
                    "[bench-flight] AUTO_EXIT flushing logs and exiting cleanly (code 0)"
                );
                clean_process_exit();
            }
            return;
        }
        let director = if live {
            observation::director(base)
        } else {
            "loading"
        };
        let start = match self.started {
            Some(start) => start,
            None => {
                if director != "gameplay" {
                    if self.waiting_for != Some(director) {
                        tracing::info!("[bench-flight] waiting for gameplay director={director}");
                        self.waiting_for = Some(director);
                    }
                    self.ready = None;
                    return;
                }
                self.waiting_for = None;
                let ready = *self.ready.get_or_insert(now);
                if now.duration_since(ready).as_secs_f64() < WORLD_SETTLE_SECS + route.warmup_s {
                    return;
                }
                self.started = Some(now);
                tracing::info!(
                    "[bench-flight] BENCHMARK_START route={} mode=gameplay duration_s={:.2} skip_cutscenes={}",
                    route.name,
                    route.duration_s,
                    route.skip_cutscenes
                );
                begin_measurement(now, false);
                now
            }
        };
        let t = now.duration_since(start).as_secs_f64();
        let done = t >= route.duration_s;
        if !live {
            self.track.invalid = true;
        }
        self.left_gameplay |= director != "gameplay";
        if self.track.previous.is_none() || t - self.last_sample >= 0.1 || done {
            self.track
                .observe(observation::player(base), t - self.last_sample);
            self.last_sample = t;
        }
        if t >= self.next_progress || done {
            observation::log(base, t, camera, camera, director);
            self.next_progress += 1.0;
        }
        if !done {
            self.tick += 1;
            capture_tick(route, t, self.tick, &mut self.next_capture);
        }
        if done {
            let valid = !self.left_gameplay && self.track.moved(route.min_travel_m);
            finish_measurement(&route.name);
            tracing::info!(
                "[bench-flight] BENCHMARK_END route={} mode=gameplay elapsed_s={t:.3} dist_m={:.2} max_displacement_m={:.2} discontinuity={} left_gameplay={} valid={valid}",
                route.name,
                self.track.path,
                self.track.furthest,
                self.track.invalid,
                self.left_gameplay
            );
            if !valid {
                tracing::error!(
                    "[bench-flight] gameplay rejected: gameplay camera and continuous player movement of at least {} m required",
                    route.min_travel_m
                );
            }
            if route.capture_interval_s > 0.0 {
                larp_gpu::capture::request_named("bench-end");
            }
            self.finished = Some(now);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn walking_requires_continuous_displacement_not_jitter_or_camera_travel() {
        let p = |x| Some(Vec3::new(x, 100.0, 3.0));
        let mut track = Track::default();
        for _ in 0..100 {
            track.observe(p(0.1), 0.1);
            track.observe(p(0.0), 0.1);
        }
        assert!(!track.moved(5.0));
        for n in 1..=60 {
            track.observe(p(n as f32 * 0.1), 0.1);
        }
        assert!(track.moved(5.0));
        track.observe(None, 0.1);
        assert!(!track.moved(5.0));
        for (next, dt) in [(p(2000.0), 0.1), (p(6.0), 2.0), (p(f32::NAN), 0.1)] {
            let mut t = Track::default();
            t.observe(p(0.0), 0.0);
            t.observe(next, dt);
            assert!(t.invalid && !t.moved(5.0));
        }
    }
}
