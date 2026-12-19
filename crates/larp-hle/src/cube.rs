// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Looks from `.cube` files: the ones that come along in the folder `luts`
//! beside the program and any of one's own, there or elsewhere.
//!
//! A look is kept by its name in that folder, or by its whole path if it lies
//! elsewhere. The folder is read and a file is taken in by a thread of its
//! own ([`list_again`], [`choose`]); neither the title nor the menu waits for
//! a disk. With no look chosen no file is opened and no thread runs.

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError};

use larp_gpu::lut::Look;

/// The looks that come along, by their files' names, as the menu calls them.
pub(crate) const OURS: [(&str, &str); 10] = [
    ("01-Blockbuster-40", "Blockbuster"),
    ("02-Teal_Orange-30", "Teal & Orange"),
    ("03-Stock_250D-65", "Stock 250D"),
    ("04-Forest-45", "Forest"),
    ("05-Desert-40", "Desert"),
    ("06-Stock_500T-40", "Stock 500T"),
    ("07-Moody-40", "Moody"),
    ("08-Nordic-35", "Nordic"),
    ("09-Bleach_Bypass-25", "Bleach Bypass"),
    ("10-Golden_Hour-40", "Golden Hour"),
];

/// Entries along each axis, at least and at most. (129 are 2 million entries, 25 MB on the card.)
const EDGES: std::ops::RangeInclusive<u32> = 2..=129;
/// A larger file is no look of at most that many entries.
const MAX_BYTES: u64 = 128 << 20;
/// More files than this in the folder are not listed.
const MOST: usize = 500;

/// What the settings file says for no look.
pub const NONE: &str = "default";

/// Whether the settings file's value is no look.
pub fn is_none(value: &str) -> bool {
    value.is_empty() || value.eq_ignore_ascii_case(NONE) || value.eq_ignore_ascii_case("off")
}

/// The folder of looks: `luts` beside the program, or the source tree's for a program built there.
pub fn folder() -> &'static Path {
    static FOLDER: OnceLock<PathBuf> = OnceLock::new();
    FOLDER.get_or_init(|| {
        let program = std::env::current_exe().unwrap_or_default();
        let beside = program.parent().unwrap_or(Path::new(".")).join("luts");
        let sources = program.ancestors().find(|a| a.file_name().is_some_and(|n| n == "target")).and_then(Path::parent).map(|tree| tree.join("luts"));
        match sources {
            Some(sources) if !beside.is_dir() && sources.is_dir() => sources,
            _ => beside,
        }
    })
}

/// A path on a drive of this PC: what a look elsewhere is kept as. (Not a network address: the
/// file a look is loaded from may be someone else's.)
fn on_a_drive(value: &str) -> bool {
    let b = value.as_bytes();
    b.len() > 3 && b[0].is_ascii_alphabetic() && &b[1..3] == b":\\"
}

/// Whether Windows keeps `name` for a device, whatever ending it has: opened, such a "file" may
/// never answer.
pub fn is_device(name: &str) -> bool {
    let stem = name.split('.').next().unwrap_or("").trim_end().to_ascii_uppercase();
    if matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$") {
        return true;
    }
    let port = stem.strip_prefix("COM").or_else(|| stem.strip_prefix("LPT"));
    port.is_some_and(|n| n.chars().count() == 1 && n.chars().all(|c| c.is_ascii_digit() || matches!(c, '\u{b9}' | '\u{b2}' | '\u{b3}')))
}

/// The file a kept value stands for, if it can be one.
fn file_of(folder: &Path, value: &str) -> Option<PathBuf> {
    if value.split(['\\', '/']).any(is_device) {
        return None;
    }
    if on_a_drive(value) {
        let file = PathBuf::from(value);
        return is_cube(&file).then_some(file);
    }
    (!is_none(value) && !value.contains(['\\', '/', ':'])).then(|| folder.join(format!("{value}.cube")))
}

/// What `file` is kept as; none if it cannot be.
fn kept_as(folder: &Path, file: &Path) -> Option<String> {
    let name = file.file_stem()?.to_str()?;
    if is_cube(file) && file.parent() == Some(folder) && !is_none(name) {
        return Some(name.to_owned());
    }
    let whole = file.to_str()?;
    (is_cube(file) && on_a_drive(whole)).then(|| whole.to_owned())
}

/// What `file` is kept as in the settings; none if it cannot be.
pub fn value_of(file: &Path) -> Option<String> {
    kept_as(folder(), file)
}

/// Whether a kept value can stand for a file at all.
pub fn can_be(value: &str) -> bool {
    file_of(Path::new(""), value).is_some()
}

/// Whether the value names a file outside the folder, which is on this PC only.
pub fn is_elsewhere(value: &str) -> bool {
    on_a_drive(value)
}

/// What the menu calls a look.
pub fn name_of(value: &str) -> String {
    if let Some(ours) = OURS.iter().find(|o| o.0.eq_ignore_ascii_case(value)) {
        return ours.1.to_owned();
    }
    if on_a_drive(value) {
        return Path::new(value).file_stem().unwrap_or_default().to_string_lossy().into_owned();
    }
    value.to_owned()
}

fn is_cube(file: &Path) -> bool {
    file.extension().is_some_and(|e| e.eq_ignore_ascii_case("cube"))
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

// ---------------------------------------------------------------- the folder

static LISTED: Mutex<Option<Arc<[String]>>> = Mutex::new(None);
/// Something the menu shows has changed since it last asked.
static NEWS: AtomicBool = AtomicBool::new(false);

/// The looks in the folder as last read, as they are kept, by their names.
pub fn listed() -> Arc<[String]> {
    lock(&LISTED).clone().unwrap_or_default()
}

#[cfg(test)]
pub(crate) fn these_are_listed(looks: &[&str]) {
    *lock(&LISTED) = Some(looks.iter().map(|l| (*l).to_owned()).collect());
}

/// Reads the folder again, on a thread of its own.
pub fn list_again() {
    let read = || {
        let now: Arc<[String]> = list(folder()).into();
        let mut listed = lock(&LISTED);
        if listed.as_ref() != Some(&now) {
            *listed = Some(now);
            NEWS.store(true, Relaxed);
        }
    };
    if let Err(e) = std::thread::Builder::new().name("legend-looks".into()).spawn(read) {
        tracing::warn!("look: the folder of looks is not read ({e})");
    }
}

/// Whether the list or the look chosen changed since this was last asked.
pub fn news() -> bool {
    NEWS.load(Relaxed) && NEWS.swap(false, Relaxed)
}

fn list(folder: &Path) -> Vec<String> {
    let files = std::fs::read_dir(folder).into_iter().flatten().flatten().map(|f| f.path());
    let mut looks: Vec<String> = files.filter(|f| f.is_file()).filter_map(|f| kept_as(folder, &f)).filter(|v| !on_a_drive(v)).collect();
    looks.sort_by_key(|v| v.to_lowercase());
    looks.truncate(MOST);
    looks
}

// ------------------------------------------------------------ the one chosen

#[derive(Default)]
struct Work {
    asked: Option<String>,
    /// Counts the choices; the last one done.
    turn: u64,
    done: u64,
    /// A thread is at it.
    running: bool,
    failed: Option<String>,
}

static WORK: Mutex<Work> = Mutex::new(Work { asked: None, turn: 0, done: 0, running: false, failed: None });

/// The look from now on, as it is kept; none for the title's own picture. Its file is read by a
/// thread of its own, the look before it stays until then.
pub fn choose(value: Option<&str>) {
    let mut work = lock(&WORK);
    work.turn += 1;
    work.failed = None;
    work.asked = value.map(str::to_owned);
    crate::picture::look_chosen(value.is_some());
    if value.is_none() {
        work.done = work.turn;
        larp_gpu::lut::show(None);
    } else if !work.running {
        work.running = true;
        if let Err(e) = std::thread::Builder::new().name("legend-cube".into()).spawn(take_in) {
            work.running = false;
            work.failed = Some(e.to_string());
        }
    }
}

/// Why the look chosen is not shown, if its file could not be taken in.
pub fn failed() -> Option<String> {
    lock(&WORK).failed.clone()
}

/// Takes in the look asked, until none is asked any more.
fn take_in() {
    loop {
        let (value, turn) = {
            let mut work = lock(&WORK);
            match &work.asked {
                Some(value) if work.done != work.turn => (value.clone(), work.turn),
                _ => {
                    work.running = false;
                    return;
                }
            }
        };
        let began = std::time::Instant::now();
        let read = file_of(folder(), &value).ok_or_else(|| "not a .cube file".to_owned()).and_then(|file| read(&file));
        let mut work = lock(&WORK);
        if work.turn != turn {
            continue; // (Another one since.)
        }
        work.done = turn;
        match read {
            Ok(look) => {
                println!("look           {}: {} entries a side, read in {:.1} ms", name_of(&value), look.edge, began.elapsed().as_secs_f64() * 1e3);
                larp_gpu::lut::show(Some(look));
            }
            Err(e) => {
                tracing::warn!("look: {value} not shown ({e}), the picture is the title's own");
                crate::picture::look_chosen(false);
                larp_gpu::lut::show(None);
                work.failed = Some(e);
            }
        }
        NEWS.store(true, Relaxed);
    }
}

/// The look in `file`, or why there is none.
pub fn read(file: &Path) -> Result<Look, String> {
    use std::io::Read;
    let opened = std::fs::File::open(file).map_err(|e| e.to_string())?;
    let mut bytes = Vec::with_capacity(opened.metadata().map_or(0, |m| m.len().min(MAX_BYTES)) as usize + 1);
    opened.take(MAX_BYTES + 1).read_to_end(&mut bytes).map_err(|e| e.to_string())?;
    if bytes.len() as u64 > MAX_BYTES {
        return Err("too large for a look".to_owned());
    }
    let mut look = parse(&bytes)?;
    if look.name.is_empty() {
        look.name = file.file_stem().unwrap_or_default().to_string_lossy().into_owned();
    }
    Ok(look)
}

/// The text of a `.cube` file (Adobe's Cube LUT Specification 1.0, and the input range as DaVinci
/// Resolve writes it) taken apart: a table of three dimensions, red running fastest.
pub fn parse(bytes: &[u8]) -> Result<Look, String> {
    if bytes.contains(&0) {
        return Err("not a text file".to_owned());
    }
    let mut look = Look { name: String::new(), edge: 0, low: [0.0; 3], high: [1.0; 3], entries: Vec::new() };
    let mut all = 0;
    for (i, line) in bytes.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(bytes).split(|&b| b == b'\n').enumerate() {
        let line = line.trim_ascii();
        let Some(&first) = line.first() else { continue };
        if first == b'#' {
            continue;
        }
        let wrong = |what: &str| Err(format!("line {}: {what}", i + 1));
        if first.is_ascii_digit() || matches!(first, b'-' | b'+' | b'.') {
            if look.edge == 0 {
                return wrong("entries before LUT_3D_SIZE");
            }
            let Some(entry) = numbers(line) else { return wrong("not three numbers") };
            if look.entries.len() == all {
                return wrong("more entries than LUT_3D_SIZE says");
            }
            look.entries.push(entry);
            continue;
        }
        let word = line.split(|b| b.is_ascii_whitespace()).next().unwrap_or(line);
        let rest = line[word.len()..].trim_ascii();
        match word.to_ascii_uppercase().as_slice() {
            b"TITLE" => {
                let title = String::from_utf8_lossy(rest);
                look.name = title.trim_matches('"').chars().filter(|c| !c.is_control()).take(100).collect();
            }
            b"LUT_3D_SIZE" => {
                let edge = std::str::from_utf8(rest).ok().and_then(|s| s.parse().ok()).filter(|e| EDGES.contains(e));
                let Some(edge) = edge else {
                    return wrong(&format!("a size of {} to {} is read", EDGES.start(), EDGES.end()));
                };
                if look.edge != 0 {
                    return wrong("a second LUT_3D_SIZE");
                }
                look.edge = edge;
                all = (edge as usize).pow(3);
                look.entries.reserve_exact(all);
            }
            b"LUT_1D_SIZE" => return wrong("a one-dimensional table, only LUT_3D_SIZE is read"),
            domain @ (b"DOMAIN_MIN" | b"DOMAIN_MAX") => {
                let Some(ends) = numbers(rest) else { return wrong("not three numbers") };
                *(if domain == b"DOMAIN_MIN" { &mut look.low } else { &mut look.high }) = ends;
            }
            b"LUT_3D_INPUT_RANGE" => {
                let ends: Option<Vec<f32>> = rest.split(|b| b.is_ascii_whitespace()).filter(|t| !t.is_empty()).map(number).collect();
                let Some([low, high]) = ends.as_deref() else { return wrong("not two numbers") };
                (look.low, look.high) = ([*low; 3], [*high; 3]);
            }
            b"NAN" | b"INF" | b"INFINITY" => return wrong("not three numbers"),
            // (A word of some program's own.)
            _ => {}
        }
    }
    if look.edge == 0 {
        return Err("no LUT_3D_SIZE in it".to_owned());
    }
    if look.entries.len() != all {
        return Err(format!("{} entries of {all}", look.entries.len()));
    }
    if (0..3).any(|i| look.high[i] - look.low[i] < 1e-5) {
        return Err("DOMAIN_MAX is not above DOMAIN_MIN".to_owned());
    }
    Ok(look)
}

fn number(text: &[u8]) -> Option<f32> {
    std::str::from_utf8(text).ok()?.parse().ok().filter(|v: &f32| v.is_finite())
}

/// Exactly three numbers.
fn numbers(line: &[u8]) -> Option<[f32; 3]> {
    let mut parts = line.split(|b| b.is_ascii_whitespace()).filter(|t| !t.is_empty());
    let three = [number(parts.next()?)?, number(parts.next()?)?, number(parts.next()?)?];
    parts.next().is_none().then_some(three)
}

#[cfg(test)]
mod tests;
