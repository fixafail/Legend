// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Who paints the settings menu: a thread of its own, so that neither the
//! title's frame nor its input waits for a picture. It paints when the menu
//! changed and only the last of what piled up meanwhile, sleeps in between,
//! and ends a while after the menu was closed.

use std::sync::{Arc, Condvar, Mutex, MutexGuard, OnceLock};
use std::time::Duration;

use larp_gpu::overlay::{self, Painted, canvas};

use super::{View, draw};

/// How long the thread waits for the menu to be opened again.
const LINGER: Duration = Duration::from_secs(20);

struct Wanted {
    /// The menu as it is to be shown; none while it is closed.
    view: Option<Arc<View>>,
    /// The output it is for, as the present last asked; none before that.
    output: Option<(u32, u32)>,
    /// One more at each change of either.
    number: u64,
    running: bool,
}

static WANTED: Mutex<Wanted> = Mutex::new(Wanted { view: None, output: None, number: 0, running: false });
static CHANGED: Condvar = Condvar::new();

fn lock() -> MutexGuard<'static, Wanted> {
    WANTED.lock().unwrap_or_else(|e| e.into_inner())
}

/// Shows `view` as soon as it is painted. False if it cannot be painted
/// here: no letters from Windows, or no thread.
pub(super) fn show(view: View) -> bool {
    static READY: OnceLock<bool> = OnceLock::new();
    if !*READY.get_or_init(|| std::thread::spawn(canvas::ready).join().unwrap_or(false)) {
        return false;
    }
    let mut wanted = lock();
    if !wanted.running {
        if let Err(e) = std::thread::Builder::new().name("larp-menu-panel".into()).spawn(paint_loop) {
            tracing::warn!(error = %e, "settings menu: no thread to paint it");
            return false;
        }
        wanted.running = true;
    }
    wanted.view = Some(Arc::new(view));
    wanted.number += 1;
    if wanted.output.is_none() {
        // The present says what it needs when it asks for a picture.
        overlay::show_painted(gives(None, (0, 0)));
    }
    CHANGED.notify_one();
    true
}

/// The menu is closed, or shown by the classic panel: nothing painted from
/// here on is shown.
pub(super) fn gone() {
    lock().view = None;
}

type Picture = (u32, u32, (u32, u32), Arc<Vec<[u8; 4]>>);

/// What the overlay asks at a present: the picture, if it was painted for
/// that output; else the thread is told which is.
fn gives(picture: Option<Picture>, painted_for: (u32, u32)) -> overlay::Painter {
    Arc::new(move |w, h| {
        if (w, h) != painted_for {
            let mut wanted = lock();
            if wanted.output != Some((w, h)) {
                wanted.output = Some((w, h));
                wanted.number += 1;
                CHANGED.notify_one();
            }
            return None;
        }
        let (width, height, at, pixels) = picture.as_ref()?;
        Some(Painted { width: *width, height: *height, at: Some(*at), pixels: pixels.clone() })
    })
}

fn paint_loop() {
    let mut painted = 0;
    loop {
        let (view, output, number) = {
            let mut wanted = lock();
            loop {
                if wanted.number != painted
                    && let (Some(view), Some(output)) = (&wanted.view, wanted.output)
                {
                    break (view.clone(), output, wanted.number);
                }
                let (woken, waited) = CHANGED.wait_timeout(wanted, LINGER).unwrap_or_else(|e| e.into_inner());
                wanted = woken;
                if waited.timed_out() && wanted.view.is_none() {
                    wanted.running = false;
                    return;
                }
            }
        };
        painted = number;
        let Some(drawn) = draw::paint(&view, output.0, output.1) else { continue };
        let picture = (drawn.canvas.w, drawn.canvas.h, drawn.at, Arc::new(drawn.canvas.pixels()));
        // (Held while it is shown: closed meanwhile, it must not come back.)
        let wanted = lock();
        if wanted.view.is_some() && wanted.output == Some(output) {
            overlay::show_painted(gives(Some(picture), output));
        }
    }
}
