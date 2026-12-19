// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Opt-in city flight. The camera publishes a target. Only the script thread
//! calls the title's Ped methods, after the script scheduler has returned.
use super::{Vec3, observation, read_bytes};
use crate::vehicle;
use std::sync::{Mutex, OnceLock};

const BEHIND_M: f32 = 3.0;
const COLLISION: usize = 0x0208_33e0;
const MOVE_PED: usize = 0x059b_f440;
const COLLISION_ENTRY: &[u8] = &[
    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x28, 0x48, 0x85, 0xc9, 0x0f, 0x84, 0xe6, 0, 0, 0,
];
const MOVE_ENTRY: &[u8] = &[
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xec, 0xe8,
    0, 0, 0,
];

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
struct Ped(usize, u32);

#[derive(Copy, Clone, Debug)]
struct Snapshot {
    ped: Ped,
    position: Vec3,
    disabled: u32,
}

trait World {
    fn snapshot(&self) -> Option<Snapshot>;
    fn collide(&self, ped: Ped, enabled: bool);
    fn place(&self, ped: Ped, position: Vec3);
}

struct Title {
    base: usize,
    collision: unsafe extern "C" fn(usize, u8, u8, u8),
    move_ped: unsafe extern "C" fn(usize, f32, f32, f32, u32, u8, u8, f32),
}

impl World for Title {
    fn snapshot(&self) -> Option<Snapshot> {
        let (address, handle, disabled) = vehicle::flight_ped(self.base)?;
        let position = observation::player(self.base)?;
        if vehicle::flight_ped(self.base)? != (address, handle, disabled) {
            return None;
        }
        Some(Snapshot {
            ped: Ped(address, handle),
            position,
            disabled,
        })
    }

    fn collide(&self, ped: Ped, enabled: bool) {
        // SAFETY: script-thread-only, checked on-foot Ped. Same dispatch as
        // 0x143c27b50 after GUID resolution. No invented script handles.
        unsafe { (self.collision)(ped.0, enabled as u8, 1, 1) };
    }

    fn place(&self, ped: Ped, p: Vec3) {
        // SAFETY: the Ped arm of 0x141b74440 passes XYZ in XMM1..3 and
        // the four trailing arguments on the stack. No area clear, vehicle
        // move, height offset or heading override (0x145fc6f50 = FLT_MAX).
        unsafe { (self.move_ped)(ped.0, p.x, p.y, p.z, 0, 0, 1, f32::MAX) };
    }
}

#[derive(Default)]
struct Run {
    saved: Option<Snapshot>,
    moved: bool,
    updates: u64,
}

impl Run {
    fn follow(&mut self, world: &impl World, target: Vec3) -> Result<(), &'static str> {
        if !target.is_finite() {
            return Err("invalid camera target");
        }
        let current = world.snapshot().ok_or("no verified local on-foot Ped")?;
        if let Some(saved) = self.saved {
            if current.ped != saved.ped || current.disabled != 3 {
                return Err("player identity or collision changed");
            }
        } else {
            // The complete toggle can only reproduce 00 and 11. Never change
            // a mixed state or re-enable a Ped that started disabled.
            if !matches!(current.disabled, 0 | 3) {
                return Err("ambiguous initial collision state");
            }
            self.saved = Some(current);
            if current.disabled == 0 {
                world.collide(current.ped, false);
                let check = world.snapshot().ok_or("player lost on collision change")?;
                if check.ped != current.ped || check.disabled != 3 {
                    return Err("collision disable not acknowledged");
                }
            }
            tracing::info!(
                "[bench-flight] PLAYER_BOUND origin={:?} original_bits={} disabled_bits=3 behind_m={BEHIND_M}",
                current.position,
                current.disabled
            );
        }
        // Avoid repeated teleports while the title loads the initial spot.
        if self.moved && current.position.dist(target) < 0.02 {
            return Ok(());
        }
        self.moved = true;
        world.place(current.ped, target);
        self.updates += 1;
        Ok(())
    }

    /// Leaves the Ped where it is, its collision as it began.
    fn release(&mut self, world: &impl World) -> bool {
        let Some(saved) = self.saved.take() else {
            return false;
        };
        let same = || world.snapshot().filter(|s| s.ped == saved.ped);
        if same().is_none() {
            return false;
        }
        if saved.disabled == 0 {
            world.collide(saved.ped, true);
        }
        same().is_some_and(|s| s.disabled == saved.disabled)
    }

    fn restore(&mut self, world: &impl World) -> bool {
        let Some(saved) = self.saved.take() else {
            return false;
        };
        let same = || world.snapshot().filter(|s| s.ped == saved.ped);
        if same().is_none() {
            return false;
        }
        if self.moved {
            world.place(saved.ped, saved.position);
        }
        let Some(after) = same() else { return false };
        if saved.disabled == 0 && after.disabled != 0 {
            world.collide(saved.ped, true);
        }
        let Some(restored) = same() else { return false };
        let error = restored.position.dist(saved.position);
        tracing::info!(
            "[bench-flight] player return error_m={error:.4} original_bits={} final_bits={} updates={}",
            saved.disabled,
            restored.disabled,
            self.updates
        );
        restored.disabled == saved.disabled && error <= 0.1
    }
}

#[derive(Default)]
struct Commands {
    next: Option<Vec3>,
    stop: bool,
    /// Stop where the Ped is instead of taking it back.
    stay: bool,
    failed: bool,
    result: Option<bool>,
    samples: u64,
    min_behind: Option<f32>,
    max_distance: f32,
}

struct Control {
    title: Title,
    commands: Mutex<Commands>,
    run: Mutex<Run>,
}

static CONTROL: OnceLock<Control> = OnceLock::new();

pub(super) fn configure(base: usize) -> bool {
    if !vehicle::verified_base(base)
        || read_bytes(base, COLLISION, COLLISION_ENTRY.len()) != COLLISION_ENTRY
        || read_bytes(base, MOVE_PED, MOVE_ENTRY.len()) != MOVE_ENTRY
    {
        return false;
    }
    // SAFETY: verified title hash, image base, entry bytes and 1.0.2.1 ABI.
    let title = unsafe {
        Title {
            base,
            collision: std::mem::transmute::<usize, unsafe extern "C" fn(usize, u8, u8, u8)>(
                base + COLLISION,
            ),
            move_ped: std::mem::transmute::<
                usize,
                unsafe extern "C" fn(usize, f32, f32, f32, u32, u8, u8, f32),
            >(base + MOVE_PED),
        }
    };
    CONTROL
        .set(Control {
            title,
            commands: Mutex::default(),
            run: Mutex::default(),
        })
        .is_ok()
}

impl Commands {
    fn aim(&mut self, camera: Vec3, forward: Vec3, measured: Option<Vec3>) -> bool {
        let Some(direction) = forward.normalize() else {
            return false;
        };
        let target = camera.sub(direction.scale(BEHIND_M));
        if self.failed || self.stop || !target.is_finite() {
            return false;
        }
        if let Some(player) = measured {
            let separation = camera.sub(player);
            let behind = separation.dot(direction);
            let distance = separation.len();
            // The script scheduler can trail the current camera commit.
            if !(behind >= 1.0 && distance <= 12.0) {
                return false;
            }
            self.samples += 1;
            self.min_behind = Some(self.min_behind.map_or(behind, |v| v.min(behind)));
            self.max_distance = self.max_distance.max(distance);
        }
        self.next = Some(target);
        true
    }
}

pub(super) fn aim(camera: Vec3, forward: Vec3, measure: bool) -> bool {
    let Some(c) = CONTROL.get() else { return false };
    let player = if measure {
        let Some(player) = observation::player(c.title.base) else {
            return false;
        };
        Some(player)
    } else {
        None
    };
    let mut cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
    if !cmd.aim(camera, forward, player) {
        tracing::error!(
            "[bench-flight] player follow rejected camera={camera:?} player={player:?}"
        );
        return false;
    }
    true
}

/// Holds the Ped at `place`, without collision, until [`let_go`] or [`stop`].
pub(super) fn hold(place: Vec3) {
    if let Some(c) = CONTROL.get() {
        c.commands.lock().unwrap_or_else(|e| e.into_inner()).next = Some(place);
    }
}

/// Ends [`hold`] with the Ped left where it is.
pub(super) fn let_go() {
    if let Some(c) = CONTROL.get() {
        let mut cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
        cmd.stay = true;
        cmd.stop = true;
    }
}

/// How a run ended: the Ped's collision is as it began, or is not.
pub(super) fn ended() -> Option<bool> {
    let cmd = CONTROL.get()?.commands.lock().unwrap_or_else(|e| e.into_inner());
    cmd.result.map(|ok| ok && !cmd.failed)
}

pub(super) fn stop(failed: bool) {
    if let Some(c) = CONTROL.get() {
        let mut cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
        cmd.failed |= failed;
        cmd.stop = true;
    }
}

pub(super) fn restored() -> bool {
    CONTROL.get().is_some_and(|c| {
        let cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
        cmd.result == Some(true) && !cmd.failed
    })
}

pub(super) fn script_tick() {
    let Some(c) = CONTROL.get() else { return };
    // Only the script thread takes this guard. Never hold the camera's
    // command lock when entering the title, even during rollback.
    let Ok(mut run) = c.run.try_lock() else {
        return;
    };
    let target = {
        let cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
        if cmd.result.is_some() {
            return;
        }
        if cmd.stop { None } else { cmd.next }
    };
    if let Some(target) = target {
        match run.follow(&c.title, target) {
            Ok(()) => return,
            Err(reason) => {
                tracing::error!("[bench-flight] player follow failed: {reason}");
                stop(true);
            }
        }
    } else if !c.commands.lock().unwrap_or_else(|e| e.into_inner()).stop {
        return;
    }
    let stay = {
        let cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
        cmd.stay && !cmd.failed
    };
    if stay {
        let released = run.release(&c.title);
        c.commands.lock().unwrap_or_else(|e| e.into_inner()).result = Some(released);
        tracing::info!("[bench-flight] PLAYER_RELEASED valid={released} updates={}", run.updates);
        return;
    }
    let restored = run.restore(&c.title);
    let mut cmd = c.commands.lock().unwrap_or_else(|e| e.into_inner());
    cmd.failed |= !restored || cmd.samples == 0 || run.updates == 0;
    cmd.result = Some(restored);
    tracing::info!(
        "[bench-flight] PLAYER_RESTORED valid={} restored={} samples={} min_behind_m={:.3} max_distance_m={:.3}",
        !cmd.failed,
        restored,
        cmd.samples,
        cmd.min_behind.unwrap_or_default(),
        cmd.max_distance
    );
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::benchflight::{ArcSpline, FlightRoute};
    use std::cell::Cell;

    struct TestWorld {
        state: Cell<Snapshot>,
        ignore_collision: bool,
    }

    impl TestWorld {
        fn at_start(bits: u32) -> Self {
            Self {
                state: Cell::new(Snapshot {
                    ped: Ped(0x10000, 0x60001),
                    position: Vec3::new(-1739.3, -4256.4, 2.50),
                    disabled: bits,
                }),
                ignore_collision: false,
            }
        }
    }

    impl World for TestWorld {
        fn snapshot(&self) -> Option<Snapshot> {
            Some(self.state.get())
        }
        fn collide(&self, ped: Ped, enabled: bool) {
            assert_eq!(self.state.get().ped, ped);
            if !self.ignore_collision {
                self.state.set(Snapshot {
                    disabled: if enabled { 0 } else { 3 },
                    ..self.state.get()
                });
            }
        }
        fn place(&self, ped: Ped, position: Vec3) {
            assert_eq!(self.state.get().ped, ped);
            assert_eq!(self.state.get().disabled, 3);
            self.state.set(Snapshot {
                position,
                ..self.state.get()
            });
        }
    }

    #[test]
    fn original_collision_and_position_return_after_flight_or_early_stop() {
        for bits in [0, 3] {
            let world = TestWorld::at_start(bits);
            let start = world.state.get();
            let mut run = Run::default();
            run.follow(&world, Vec3::new(1.0, 2.0, 3.0)).unwrap();
            assert!(run.follow(&world, Vec3::new(f32::NAN, 0.0, 0.0)).is_err());
            assert!(run.restore(&world));
            assert_eq!(world.state.get().position, start.position);
            assert_eq!(world.state.get().disabled, bits);
        }
    }

    #[test]
    fn a_released_player_stays_where_it_was_set_down_with_its_collision() {
        for bits in [0, 3] {
            let world = TestWorld::at_start(bits);
            let mut run = Run::default();
            let place = Vec3::new(-410.0, 311.0, 4.0);
            run.follow(&world, place).unwrap();
            assert_eq!(world.state.get().disabled, 3);
            assert!(run.release(&world));
            assert_eq!(world.state.get().position, place);
            assert_eq!(world.state.get().disabled, bits);
            assert!(!run.release(&world));
        }
        let world = TestWorld::at_start(0);
        let mut run = Run::default();
        run.follow(&world, Vec3::new(1.0, 2.0, 3.0)).unwrap();
        world.state.set(Snapshot { ped: Ped(0x10000, 0x460001), ..world.state.get() });
        assert!(!run.release(&world));
    }

    #[test]
    fn mixed_or_unacknowledged_collision_never_moves_the_ped() {
        for bits in [0, 1, 2] {
            let mut world = TestWorld::at_start(bits);
            world.ignore_collision = true;
            let mut run = Run::default();
            assert!(run.follow(&world, Vec3::new(1.0, 2.0, 3.0)).is_err());
            assert!(!run.moved);
            assert_eq!(world.state.get().disabled, bits);
        }
    }

    #[test]
    fn same_address_with_replaced_handle_blocks_restore() {
        let world = TestWorld::at_start(0);
        let mut run = Run::default();
        let p = Vec3::new(1.0, 2.0, 3.0);
        run.follow(&world, p).unwrap();
        world.state.set(Snapshot {
            ped: Ped(0x10000, 0x460001),
            ..world.state.get()
        });
        assert!(run.follow(&world, p).is_err());
        assert!(!run.restore(&world));
        assert_eq!(world.state.get().position, p);
    }

    #[test]
    fn projection_stays_behind_in_every_city_curve() {
        let city = include_str!("../../../../tools/bench/routes/vice_city_player_60s.flight");
        let control = include_str!("../../../../tools/bench/routes/vice_city_100kmh_60s.flight");
        let a = FlightRoute::parse(city).unwrap();
        let b = FlightRoute::parse(control).unwrap();
        assert!(a.player_flight && !b.player_flight);
        assert_eq!(a.duration_s, b.duration_s);
        assert_eq!(a.speed_kmh, b.speed_kmh);
        let sp = ArcSpline::build(&a.waypoints).unwrap();
        let reference = ArcSpline::build(&b.waypoints).unwrap();
        let mut commands = Commands::default();
        for tick in 0..=3600 {
            let d = tick as f64 / 60.0 * a.speed_kmh / 3.6;
            let p = sp.sample_pos(d);
            let dir = sp.sample_forward(d, a.look_ahead_m, a.pitch_deg);
            assert_eq!(p, reference.sample_pos(d));
            assert_eq!(
                dir,
                reference.sample_forward(d, b.look_ahead_m, b.pitch_deg)
            );
            assert!(commands.aim(p, dir, commands.next));
            let offset = commands.next.unwrap().sub(p);
            assert!((offset.dot(dir) + BEHIND_M).abs() < 0.001);
        }
        let p = Vec3::new(0.0, 0.0, 0.0);
        let dir = Vec3::new(1.0, 0.0, 0.0);
        assert!(!commands.aim(p, dir, Some(dir)));
        assert!(!commands.aim(p, dir, Some(dir.scale(-20.0))));
        for setting in [
            "mode gameplay",
            "auto_exit false",
            "skip_cutscenes false",
            "warmup_s 0",
            "hover still 1 1 1 1 1 1",
        ] {
            assert!(FlightRoute::parse(&format!("{city}\n{setting}")).is_err());
        }
    }
}
