// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Sets the player down once at the route's `spawn` and leaves the title alone.
use super::{FlightRoute, Vec3, WORLD_SETTLE_SECS, observation, player_flight};
use std::time::Instant;

/// How far from its place the held player may be seen (it is placed after
/// the script update and read at the camera commit).
const HELD_WITHIN_M: f32 = 1.0;

#[derive(Debug, PartialEq)]
enum Step {
    /// The title is not in play yet.
    Waiting,
    /// The player is held, without collision, until the world around it is
    /// loaded and has run for the route's warmup.
    Holding,
    LettingGo,
    /// The title is the player's; their view is noted for a later still route.
    Free,
    Done,
}

pub(super) struct Run {
    step: Step,
    steady: Option<Instant>,
    noted: Option<(Instant, Vec3, Vec3)>,
}

impl Default for Run {
    fn default() -> Self {
        Self { step: Step::Waiting, steady: None, noted: None }
    }
}

impl Run {
    /// Whether `on` has held without a break for `seconds`.
    fn steady_for(&mut self, on: bool, now: Instant, seconds: f64) -> bool {
        if !on {
            self.steady = None;
            return false;
        }
        let since = *self.steady.get_or_insert(now);
        now.duration_since(since).as_secs_f64() >= seconds
    }

    /// Whether a view is worth a line: another one than the last, a second after it at the least.
    fn note(&mut self, now: Instant, pos: Vec3, forward: Vec3) -> bool {
        let new = self.noted.is_none_or(|(at, p, f)| {
            now.duration_since(at).as_secs_f64() >= 1.0 && (p.dist(pos) > 0.02 || f.dist(forward) > 0.002)
        });
        if new {
            self.noted = Some((now, pos, forward));
        }
        new
    }

    pub(super) fn tick(
        &mut self,
        route: &FlightRoute,
        now: Instant,
        base: usize,
        live: bool,
        (pos, forward, fov): (Vec3, Vec3, f32),
    ) {
        let Some(place) = route.spawn else { return };
        match self.step {
            Step::Waiting => {
                let gameplay = live && observation::director(base) == "gameplay";
                if self.steady_for(gameplay, now, WORLD_SETTLE_SECS) {
                    tracing::info!("[bench-flight] PLAY_HOLD route={} place={place:?}", route.name);
                    player_flight::hold(place);
                    (self.step, self.steady) = (Step::Holding, None);
                }
            }
            Step::Holding => {
                if player_flight::ended().is_some() {
                    tracing::error!("[bench-flight] play start failed, the player is back where it was");
                    self.step = Step::Done;
                    return;
                }
                // The title holds game time while the ground around the
                // player is loading, so `live` covers that.
                let there = observation::player(base).is_some_and(|p| held(p, place));
                if self.steady_for(live && there, now, route.warmup_s) {
                    player_flight::let_go();
                    self.step = Step::LettingGo;
                }
            }
            Step::LettingGo => {
                if let Some(valid) = player_flight::ended() {
                    tracing::info!("[bench-flight] PLAY_START route={} valid={valid}", route.name);
                    self.step = Step::Free;
                }
            }
            Step::Free => {
                if live && pos.is_finite() && forward.is_finite() && self.note(now, pos, forward) {
                    let yaw = (-forward.x).atan2(forward.y).to_degrees();
                    let pitch = forward.z.clamp(-1.0, 1.0).asin().to_degrees();
                    tracing::info!(
                        "[bench-flight] PLAY_VIEW {:.3} {:.3} {:.3} {yaw:.2} {pitch:.2} fov={fov:.2}",
                        pos.x, pos.y, pos.z
                    );
                }
            }
            Step::Done => {}
        }
    }
}

fn held(player: Vec3, place: Vec3) -> bool {
    player.is_finite() && player.dist(place) <= HELD_WITHIN_M
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;

    #[test]
    fn a_break_starts_the_wait_again() {
        let mut run = Run::default();
        let t = Instant::now();
        let at = |s: u64| t + Duration::from_secs(s);
        assert!(!run.steady_for(true, at(0), 5.0));
        assert!(!run.steady_for(true, at(4), 5.0));
        assert!(!run.steady_for(false, at(5), 5.0));
        assert!(!run.steady_for(true, at(6), 5.0));
        assert!(!run.steady_for(true, at(10), 5.0));
        assert!(run.steady_for(true, at(11), 5.0));
    }

    #[test]
    fn a_view_is_noted_once_and_again_when_it_moves() {
        let mut run = Run::default();
        let t = Instant::now();
        let at = |ms: u64| t + Duration::from_millis(ms);
        let (p, f) = (Vec3::new(-410.0, 311.0, 4.0), Vec3::new(0.0, 1.0, 0.0));
        let moved = Vec3::new(-409.0, 311.0, 4.0);
        assert!(run.note(at(0), p, f));
        assert!(!run.note(at(5000), p, f));
        assert!(run.note(at(6000), moved, f));
        assert!(!run.note(at(6500), p, f));
        assert!(run.note(at(7000), p, f));
    }

    #[test]
    fn a_player_elsewhere_or_unread_is_not_held() {
        let place = Vec3::new(-410.0, 311.0, 4.0);
        assert!(held(Vec3::new(-410.0, 311.5, 4.2), place));
        assert!(!held(Vec3::new(-1739.3, -4256.4, 2.5), place));
        assert!(!held(Vec3::new(f32::NAN, 311.0, 4.0), place));
    }
}
