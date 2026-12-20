//! Alignment of the custom guide pass. All jitter values are in render
//! pixels. Nothing here changes NGX camera matrices or its jitter inputs.

use std::sync::OnceLock;
use crate::dlssfg::RrCamera;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Jitter {
    Native,
    Off,
    Flip,
}

#[derive(Debug)]
pub(super) struct Options {
    pub jitter: Jitter,
    pub prev_depth: bool,
    pub phase: bool,
    pub audit: bool,
    pub strict: bool,
}

pub(super) fn options() -> &'static Options {
    static SETTINGS: OnceLock<Options> = OnceLock::new();
    SETTINGS.get_or_init(|| {
        let word = |name: &str| std::env::var(name).unwrap_or_default().trim().to_ascii_lowercase();
        let switch = |name: &str, default: bool| match word(name).as_str() {
            "" => default,
            "off" | "0" => false,
            "on" | "1" => true,
            _ => {
                tracing::warn!("RR: invalid {name}, using {default}");
                default
            }
        };
        let jitter = match word("LARP_RR_GUIDE_JITTER").as_str() {
            "" | "native" | "auto" => Jitter::Native,
            "off" => Jitter::Off,
            "flip" => Jitter::Flip,
            _ => {
                tracing::warn!("RR: invalid LARP_RR_GUIDE_JITTER, using native");
                Jitter::Native
            }
        };
        let opts = Options {
            jitter,
            prev_depth: switch("LARP_RR_PREV_DEPTH", true),
            phase: switch("LARP_RR_PHASE", false),
            audit: switch("LARP_RR_AUDIT", false),
            strict: switch("LARP_RR_STRICT", false),
        };
        tracing::info!(?opts, "RR guide options");
        opts
    })
}

/// Identity of a single dispatch's G-buffer and projection convention.
/// The caller also checks generation, frame continuity and render size.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(super) struct View {
    pub context: usize,
    pub targets: [usize; 2],
    pub output: [u32; 2],
    pub at_output: bool,
    pub jittered: bool,
    pub inverted: bool,
    pub shift: Option<u32>,
}

#[derive(Clone, Copy, Debug, Default)]
pub(super) struct Sample {
    pub view: View,
    pub native: [f32; 2],
}

impl Sample {
    pub fn usable(self) -> bool {
        self.native.into_iter().all(|j| j.is_finite() && j.abs() <= 1.0)
    }

    fn offset(self, mode: Jitter) -> [f32; 2] {
        match mode {
            Jitter::Native if self.usable() => self.native,
            Jitter::Flip if self.usable() => self.native.map(|j| -j),
            _ => [0.0; 2],
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub(super) struct Last {
    pub slot: (u64, u64, usize),
    pub sample: Sample,
    pub camera: Option<RrCamera>,
    pub usable: bool,
}

impl Last {
    pub fn matches(self, now: Sample) -> bool {
        self.usable && self.sample.view == now.view && self.sample.usable() && now.usable()
    }
}

#[derive(Clone, Copy, Default, Debug)]
pub(super) struct Alignment {
    pub current: [f32; 2],
    pub previous: [f32; 2],
    pub delta: [f32; 2],
    pub native_delta: [f32; 2],
    /// The last frame's camera, as rows from this frame's eye, wherever both
    /// frames have one: the specular motion vectors need it whatever
    /// `LARP_RR_PREV_DEPTH` says.
    pub projection: Option<[[f32; 4]; 3]>,
    pub tan_half: [f32; 2],
    /// The depth test uses `projection` (`LARP_RR_PREV_DEPTH`, and there is one).
    pub prev_depth: bool,
}

pub(super) fn align(
    now: Sample,
    camera: Option<RrCamera>,
    previous: Option<Last>,
    opts: &Options,
) -> Alignment {
    let mut a = Alignment { current: now.offset(opts.jitter), ..Default::default() };
    let Some(last) = previous.filter(|last| last.matches(now)) else { return a };
    a.previous = last.sample.offset(opts.jitter);
    a.native_delta = [0, 1].map(|i| last.sample.native[i] - now.native[i]);
    if !now.view.jittered {
        a.delta = [0, 1].map(|i| a.previous[i] - a.current[i]);
    }
    if let (Some(cur), Some(old)) = (camera, last.camera) {
        // Current eye relative to the previous one. Subtract in double
        // precision before converting to a camera-relative float vector.
        let eye = [0, 1, 2].map(|i| (cur.eye[i] - old.eye[i]) as f32);
        let rows = [old.right, old.up, old.back].map(|axis| {
            let bias = axis[0] * eye[0] + axis[1] * eye[1] + axis[2] * eye[2];
            [axis[0], axis[1], axis[2], bias]
        });
        if rows.iter().flatten().all(|x| x.is_finite()) && old.tan_half.iter().all(|&x| x.is_finite() && x > 0.0) {
            a.projection = Some(rows);
            a.tan_half = old.tan_half;
            a.prev_depth = opts.prev_depth;
        }
    }
    a
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pair() -> (Sample, Last, Options) {
        let sample = Sample { native: [-0.25, 0.5], ..Default::default() };
        let now = Sample { native: [0.5, 0.25], ..sample };
        let old = Last { slot: (1, 3, 1), sample, camera: None, usable: true };
        let opts = Options { jitter: Jitter::Native, prev_depth: true, phase: false, audit: false, strict: false };
        (now, old, opts)
    }

    #[test]
    fn dispatch_jitter_is_applied_once_in_render_pixels() {
        let (mut now, mut old, mut opts) = pair();
        let run = |n, o, cfg: &Options| align(n, None, o, cfg).delta;
        assert_eq!(run(now, Some(old), &opts), [-0.75, 0.25]);
        assert_eq!(run(now, None, &opts), [0.0; 2]);
        opts.jitter = Jitter::Off;
        assert_eq!(run(now, Some(old), &opts), [0.0; 2]);
        opts.jitter = Jitter::Flip;
        assert_eq!(run(now, Some(old), &opts), [0.75, -0.25]);
        now.view.jittered = true;
        old.sample.view.jittered = true;
        assert_eq!(run(now, Some(old), &opts), [0.0; 2]);
    }

    fn camera(eye: [f64; 3]) -> RrCamera {
        RrCamera {
            eye,
            world_to_view: [[0.0; 4]; 4],
            view_to_clip: [[0.0; 4]; 4],
            right: [1.0, 0.0, 0.0],
            up: [0.0, 1.0, 0.0],
            back: [0.0, 0.0, 1.0],
            tan_half: [0.9, 0.4],
            planes: [0.1, 1000.0],
        }
    }

    #[test]
    fn the_last_frames_camera_is_given_whatever_the_depth_test_says() {
        let (now, mut old, mut opts) = pair();
        old.camera = Some(camera([10.0, 0.0, 0.0]));
        let here = Some(camera([12.0, 0.0, 0.0]));
        let a = align(now, here, Some(old), &opts);
        // Rows from this frame's eye: the eye moved 2 m along the last frame's right.
        assert_eq!(a.projection.map(|rows| rows[0]), Some([1.0, 0.0, 0.0, 2.0]));
        assert_eq!(a.tan_half, [0.9, 0.4]);
        assert!(a.prev_depth);
        opts.prev_depth = false;
        let a = align(now, here, Some(old), &opts);
        assert!(a.projection.is_some(), "the specular motion vectors still have it");
        assert!(!a.prev_depth, "the depth test does not use it");
        // No last frame, or no camera in either: none.
        assert!(align(now, here, None, &opts).projection.is_none());
        assert!(align(now, None, Some(old), &opts).projection.is_none());
        old.camera = None;
        assert!(align(now, here, Some(old), &opts).projection.is_none());
    }

    #[test]
    fn a_matching_size_alone_does_not_validate_history() {
        let (mut now, old, _) = pair();
        assert!(old.matches(now));
        assert!(!Last { usable: false, ..old }.matches(now));
        now.view.context = 9;
        assert!(!old.matches(now));
        now.view = old.sample.view;
        now.view.targets[0] = 7;
        assert!(!old.matches(now));
        now.view = old.sample.view;
        now.native[0] = f32::NAN;
        assert!(!old.matches(now));
        assert_eq!(now.offset(Jitter::Native), [0.0; 2]);
    }
}
