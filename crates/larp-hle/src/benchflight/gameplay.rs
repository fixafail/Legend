// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Observe native walking or camera rotation without writing to the camera.
use super::{
    FINISH_FLUSH_SECS, FlightRoute, NativeMode, Vec3, WORLD_SETTLE_SECS, begin_measurement, capture_tick,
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
    orbit: Orbit,
    left_gameplay: bool,
}

// Unwrap heading across north using the signed angle between consecutive
// horizontal forward vectors. Backtracking cancels instead of counting as travel.
#[derive(Default)]
struct Orbit {
    previous_warmup: Option<Vec3>,
    last: Option<Vec3>,
    degrees: f64,
    invalid: bool,
}

impl Orbit {
    // The stick is already held during loading. Start on the first frame
    // crossing world +Y in the right-stick direction after the settle time.
    // Use the same yaw convention as the scout, without moving the camera.
    fn crossed_start(&mut self, fwd: Vec3) -> bool {
        let Some(prev) = self.previous_warmup.replace(fwd) else {
            return false;
        };
        prev.is_finite() && fwd.is_finite()
            && prev.y > 0.0 && fwd.y > 0.0 && prev.x < 0.0 && fwd.x >= 0.0
            && prev.x * fwd.x + prev.y * fwd.y > 0.0
    }

    fn observe(&mut self, fwd: Vec3) {
        if !fwd.is_finite() || fwd.x * fwd.x + fwd.y * fwd.y < 1e-6 {
            self.invalid = true;
            return;
        }
        if let Some(prev) = self.last.replace(fwd) {
            let dot = prev.x * fwd.x + prev.y * fwd.y;
            let cross = prev.x * fwd.y - prev.y * fwd.x;
            // A cut is not evidence of stick travel.
            self.invalid |= dot <= 0.0;
            self.degrees += f64::from(cross.atan2(dot).to_degrees());
        }
    }

    fn completed(&self, track: &Track) -> bool {
        !self.invalid && self.degrees.abs() >= 360.0 && !track.invalid && track.furthest <= 1.0
    }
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
        forward: Vec3,
    ) {
        let orbit = route.native == Some(NativeMode::Orbit);
        let mode = if orbit { "orbit" } else { "gameplay" };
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
                    self.orbit.previous_warmup = None;
                    return;
                }
                self.waiting_for = None;
                let ready = *self.ready.get_or_insert(now);
                if now.duration_since(ready).as_secs_f64() < WORLD_SETTLE_SECS + route.warmup_s {
                    return;
                }
                if orbit && !self.orbit.crossed_start(forward) {
                    return;
                }
                self.started = Some(now);
                tracing::info!(
                    "[bench-flight] BENCHMARK_START route={} mode={mode} duration_s={:.2} skip_cutscenes={}",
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
            if orbit {
                self.orbit.observe(forward);
            }
            self.last_sample = t;
        }
        if t >= self.next_progress || done {
            observation::log(base, t, camera, camera, director);
            if orbit {
                let yaw = (-forward.x).atan2(forward.y).to_degrees();
                // SAFETY: base is the same verified title image as in scout mode.
                let (h, m, s) = unsafe { super::read_clock(base) };
                tracing::info!(
                    "[bench-flight] ORBIT t={t:.3} yaw_deg={yaw:.3} turn_deg={:.3} clock={h:02}:{m:02}:{s:02}",
                    self.orbit.degrees
                );
            }
            self.next_progress += 1.0;
        }
        if !done {
            self.tick += 1;
            capture_tick(route, t, self.tick, &mut self.next_capture);
        }
        if done {
            let valid = !self.left_gameplay
                && if orbit {
                    self.orbit.completed(&self.track)
                } else {
                    self.track.moved(route.min_travel_m)
                };
            finish_measurement(&route.name);
            tracing::info!(
                "[bench-flight] BENCHMARK_END route={} mode={mode} elapsed_s={t:.3} dist_m={:.2} max_displacement_m={:.2} discontinuity={} left_gameplay={} valid={valid}{}",
                route.name,
                self.track.path,
                self.track.furthest,
                self.track.invalid || self.orbit.invalid,
                self.left_gameplay,
                if orbit { format!(" turn_deg={:.2}", self.orbit.degrees) } else { String::new() }
            );
            if !valid && orbit {
                tracing::error!(
                    "[bench-flight] orbit rejected: need a continuous native turn >= 360 degrees with player displacement <= 1 m"
                );
            } else if !valid {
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
