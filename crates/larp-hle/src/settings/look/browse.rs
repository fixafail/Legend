// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Folders and files inside the settings menu: where a look of one's own is
//! saved to and loaded from, and where a `.cube` file is picked. A folder is
//! read once when it is opened, and a look is written or read ([`Work`]), by
//! threads of their own, so neither the title nor the menu waits for a disk;
//! closed, nothing of this is there.

use std::path::{Path, PathBuf};
use std::sync::{Arc, OnceLock};

use super::super::share::Line;

/// What the file is picked for.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(super) enum Purpose {
    SaveLook,
    LoadLook,
    /// A `.cube` file laid over the picture.
    PickLut,
}

impl Purpose {
    /// The files shown: by their ending, in small letters.
    fn ending(self) -> &'static str {
        match self {
            Purpose::SaveLook | Purpose::LoadLook => "ini",
            Purpose::PickLut => "cube",
        }
    }
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub(super) enum Entry {
    /// Saves here under the name in hand.
    Save,
    /// Writes another name.
    Name,
    /// The folder above, or the list of drives.
    Up,
    Folder(String),
    File(String),
}

/// What is in a folder: its folders and the files wanted, each by name; or why it was not read.
type Listing = Result<(Vec<String>, Vec<String>), String>;

/// More than this of either are not shown.
const MOST: usize = 2000;
/// The letters a look's name has at most.
const LONGEST: usize = 40;

pub(super) struct Browser {
    pub(super) purpose: Purpose,
    /// The folder shown; none: the drives.
    pub(super) folder: Option<PathBuf>,
    pub(super) entries: Vec<Entry>,
    /// What a thread is reading: set once it has.
    reading: Option<Arc<OnceLock<Listing>>>,
    /// Why the folder could not be read.
    pub(super) failed: Option<String>,
    pub(super) at: usize,
    pub(super) scroll: f32,
    /// The name a look is saved under.
    pub(super) name: String,
    /// Its letters come from the keyboard now; the keys down at the last look.
    pub(super) typing: bool,
    down: Vec<u8>,
    /// Enter was pressed on a look that is there already: once more writes over it.
    pub(super) sure: Option<String>,
}

/// What a press in the browser asks of the menu.
#[derive(PartialEq, Eq, Debug)]
pub(super) enum Asked {
    Nothing,
    Close,
    /// This file was picked; whether one that is there may be written over.
    Take(PathBuf, bool),
}

/// What came of a look's file.
#[derive(Clone, PartialEq, Eq, Debug)]
pub(super) enum Done {
    Saved,
    /// One of that name is there, and nobody said to write over it.
    There,
    /// The lines in it.
    Read(Vec<Line>),
}

/// A look on its way to or from its file.
pub(super) struct Work {
    pub(super) file: PathBuf,
    came: Arc<OnceLock<Result<Done, String>>>,
}

impl Work {
    pub(super) fn begin(file: PathBuf, work: impl FnOnce(&Path) -> Result<Done, String> + Send + 'static) -> Work {
        let came = Arc::new(OnceLock::new());
        let (to, at) = (came.clone(), file.clone());
        let run = move || {
            let _ = to.set(work(&at));
        };
        if let Err(e) = std::thread::Builder::new().name("legend-look-file".into()).spawn(run) {
            let _ = came.set(Err(e.to_string()));
        }
        Work { file, came }
    }

    /// What came of it, once something has.
    pub(super) fn done(&self) -> Option<Result<Done, String>> {
        self.came.get().cloned()
    }
}

impl Browser {
    pub(super) fn open(purpose: Purpose, folder: PathBuf) -> Browser {
        let mut b = Browser {
            purpose,
            folder: None,
            entries: Vec::new(),
            reading: None,
            failed: None,
            at: 0,
            scroll: 0.0,
            name: String::new(),
            typing: false,
            down: Vec::new(),
            sure: None,
        };
        b.go(Some(folder));
        b
    }

    pub(super) fn is_reading(&self) -> bool {
        self.reading.is_some()
    }

    /// Opens `folder` (none: the drives).
    fn go(&mut self, folder: Option<PathBuf>) {
        let to = Arc::new(OnceLock::new());
        let (from, ending, into) = (folder.clone(), self.purpose.ending(), to.clone());
        let read = move || {
            let _ = into.set(list(from.as_deref(), ending));
        };
        if let Err(e) = std::thread::Builder::new().name("larp-menu-folder".into()).spawn(read) {
            let _ = to.set(Err(e.to_string()));
        }
        self.folder = folder;
        self.reading = Some(to);
        self.failed = None;
        self.sure = None;
        (self.at, self.scroll) = (0, 0.0);
        self.entries = self.first_entries();
    }

    /// What is there before the folder is read.
    fn first_entries(&self) -> Vec<Entry> {
        let mut entries = Vec::new();
        if self.folder.is_some() {
            if self.purpose == Purpose::SaveLook {
                entries.extend([Entry::Save, Entry::Name]);
            }
            entries.push(Entry::Up);
        }
        entries
    }

    /// Takes over a folder that has been read; whether there was one.
    pub(super) fn arrived(&mut self) -> bool {
        let Some(listing) = self.reading.as_ref().and_then(|r| r.get()).cloned() else { return false };
        self.reading = None;
        self.entries = self.first_entries();
        match listing {
            Ok((folders, files)) => {
                if self.purpose == Purpose::SaveLook && self.name.is_empty() {
                    self.name = free_name(&files);
                }
                self.entries.extend(folders.into_iter().map(Entry::Folder));
                self.entries.extend(files.into_iter().map(Entry::File));
                // On the first file there is to load.
                if self.purpose != Purpose::SaveLook
                    && let Some(i) = self.entries.iter().position(|e| matches!(e, Entry::File(_)))
                {
                    self.at = i;
                }
            }
            Err(e) => self.failed = Some(e),
        }
        self.at = self.at.min(self.entries.len().saturating_sub(1));
        true
    }

    pub(super) fn step(&mut self, down: bool) {
        self.sure = None;
        let n = self.entries.len();
        if n > 0 {
            self.at = if down { (self.at + 1) % n } else { (self.at + n - 1) % n };
        }
    }

    /// The folder above; from a drive's own folder the drives.
    pub(super) fn up(&mut self) {
        if let Some(folder) = &self.folder {
            self.go(folder.parent().map(Path::to_path_buf));
        }
    }

    /// Enter on the entry picked.
    pub(super) fn enter(&mut self) -> Asked {
        let Some(entry) = self.entries.get(self.at).cloned() else { return Asked::Nothing };
        match (entry, &self.folder) {
            (Entry::Up, _) => self.up(),
            (Entry::Folder(name), None) => self.go(Some(PathBuf::from(name))),
            (Entry::Folder(name), Some(folder)) => self.go(Some(folder.join(name))),
            (Entry::Name, _) => {
                self.typing = true;
                self.sure = None;
            }
            (Entry::Save, Some(folder)) => {
                let name = self.name.trim();
                if name.is_empty() {
                    return Asked::Nothing;
                }
                let file = format!("{name}{}.{}", if crate::cube::is_device(name) { "_" } else { "" }, self.purpose.ending());
                // (One the list does not have, or not yet, is found when it is to be written.)
                let there = self.entries.iter().any(|e| matches!(e, Entry::File(f) if f.eq_ignore_ascii_case(&file)));
                return take(&mut self.sure, folder, file, there);
            }
            (Entry::File(file), Some(folder)) => {
                return take(&mut self.sure, folder, file, self.purpose == Purpose::SaveLook);
            }
            (Entry::Save | Entry::File(_), None) => {}
        }
        Asked::Nothing
    }

    /// The keys down now (`typing`): letters, digits, space, `-` and `_`, and what ends it.
    /// Whether anything changed.
    pub(super) fn keys(&mut self, down: &[u8]) -> bool {
        const BACKSPACE: u8 = 0x08;
        const ENTER: u8 = 0x0D;
        const ESCAPE: u8 = 0x1B;
        let shift = down.iter().any(|vk| matches!(vk, 0x10 | 0xA0 | 0xA1));
        let mut changed = false;
        for &vk in down.iter().filter(|vk| !self.down.contains(vk)) {
            let letter = match vk {
                BACKSPACE => {
                    changed |= self.name.pop().is_some();
                    continue;
                }
                ENTER | ESCAPE => {
                    self.named();
                    changed = true;
                    break;
                }
                0x41..=0x5A if shift => vk as char,
                0x41..=0x5A => vk.to_ascii_lowercase() as char,
                0x30..=0x39 if !shift => vk as char,
                0x60..=0x69 => (vk - 0x60 + b'0') as char,
                0x20 => ' ',
                0xBD | 0x6D => if shift { '_' } else { '-' },
                _ => continue,
            };
            if self.name.chars().count() < LONGEST && !(letter == ' ' && self.name.is_empty()) {
                self.name.push(letter);
                changed = true;
            }
        }
        self.down = down.to_vec();
        changed
    }

    /// The name is written (Enter, or A or B on a pad): on to the row that saves.
    pub(super) fn named(&mut self) {
        self.typing = false;
        self.at = 0;
    }

    /// Typing begins with `down` held (the Enter that asked for it): those are not letters.
    pub(super) fn held(&mut self, down: &[u8]) {
        self.down = down.to_vec();
    }
}

/// The file picked; one to write over only at the second press. (One that is there without being
/// in the list is asked about once it is to be written: `sure` then names it as well.)
fn take(sure: &mut Option<String>, folder: &Path, file: String, over: bool) -> Asked {
    let said_so = sure.take().is_some_and(|s| s == file);
    if over && !said_so {
        *sure = Some(file);
        return Asked::Nothing;
    }
    Asked::Take(folder.join(file), over || said_so)
}

/// "Look 1" or the next that is not there.
fn free_name(files: &[String]) -> String {
    (1..)
        .map(|n| format!("Look {n}"))
        .find(|name| !files.iter().any(|f| f.eq_ignore_ascii_case(&format!("{name}.ini"))))
        .unwrap_or_default()
}

/// What is in `folder` (none: the drives there are). A folder that is not there yet is empty.
fn list(folder: Option<&Path>, ending: &str) -> Listing {
    let Some(folder) = folder else {
        return Ok((drives(), Vec::new()));
    };
    let (mut folders, mut files) = (Vec::new(), Vec::new());
    let read = match std::fs::read_dir(folder) {
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok((folders, files)),
        read => read.map_err(|e| e.to_string())?,
    };
    for entry in read.flatten() {
        // (Follows a link, as opening it would.)
        let Ok(about) = std::fs::metadata(entry.path()) else { continue };
        let Ok(name) = entry.file_name().into_string() else { continue };
        if hidden(&about) {
            continue;
        }
        if about.is_dir() {
            folders.push(name);
        } else if Path::new(&name).extension().is_some_and(|e| e.eq_ignore_ascii_case(ending)) {
            files.push(name);
        }
    }
    for names in [&mut folders, &mut files] {
        names.sort_by_key(|n| n.to_lowercase());
        names.truncate(MOST);
    }
    Ok((folders, files))
}

/// Hidden and the system's own files are not shown, as Explorer does it.
#[cfg(windows)]
fn hidden(about: &std::fs::Metadata) -> bool {
    use std::os::windows::fs::MetadataExt;
    about.file_attributes() & 0x6 != 0
}

#[cfg(not(windows))]
fn hidden(_about: &std::fs::Metadata) -> bool {
    false
}

#[cfg(windows)]
fn drives() -> Vec<String> {
    // SAFETY: takes nothing.
    let there = unsafe { windows_sys::Win32::Storage::FileSystem::GetLogicalDrives() };
    (0..26).filter(|i| there & 1 << i != 0).map(|i| format!("{}:\\", (b'A' + i) as char)).collect()
}

#[cfg(not(windows))]
fn drives() -> Vec<String> {
    vec!["/".to_owned()]
}

#[cfg(test)]
mod tests {
    use super::*;

    fn read(b: &mut Browser) {
        let began = std::time::Instant::now();
        while !b.arrived() {
            assert!(began.elapsed().as_secs() < 10, "the folder is read");
            std::thread::sleep(std::time::Duration::from_millis(2));
        }
    }

    fn scratch(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("legend-browse-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("Older")).unwrap();
        for f in ["night.ini", "Beach.INI", "notes.txt", "Look 1.ini"] {
            std::fs::write(dir.join(f), "x").unwrap();
        }
        dir
    }

    fn folder(s: &str) -> Entry {
        Entry::Folder(s.into())
    }

    fn file(s: &str) -> Entry {
        Entry::File(s.into())
    }

    #[test]
    fn a_look_is_found_and_taken() {
        let dir = scratch("load");
        let mut b = Browser::open(Purpose::LoadLook, dir.clone());
        read(&mut b);
        assert_eq!(b.entries, [Entry::Up, folder("Older"), file("Beach.INI"), file("Look 1.ini"), file("night.ini")]);
        assert_eq!(b.at, 2, "on the first file");
        assert_eq!(b.enter(), Asked::Take(dir.join("Beach.INI"), false));
        // Into a folder and up again, round the list's end.
        b.step(false);
        assert_eq!(b.enter(), Asked::Nothing);
        assert_eq!(b.folder, Some(dir.join("Older")));
        read(&mut b);
        assert_eq!(b.entries, [Entry::Up]);
        b.up();
        read(&mut b);
        b.at = 0;
        b.step(false);
        assert_eq!(b.at, 4);
        // Above a drive are the drives.
        b.go(dir.ancestors().last().map(Path::to_path_buf));
        read(&mut b);
        b.up();
        read(&mut b);
        assert_eq!(b.folder, None);
        assert!(!b.entries.is_empty() && b.entries.iter().all(|e| matches!(e, Entry::Folder(_))));
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_look_is_saved_under_a_free_name_or_over_one_after_asking() {
        let dir = scratch("save");
        let mut b = Browser::open(Purpose::SaveLook, dir.clone());
        read(&mut b);
        assert_eq!(b.entries[..3], [Entry::Save, Entry::Name, Entry::Up]);
        assert_eq!(b.name, "Look 2", "Look 1 is there");
        assert_eq!(b.enter(), Asked::Take(dir.join("Look 2.ini"), false));
        b.name = "com7".into();
        assert_eq!(b.enter(), Asked::Take(dir.join("com7_.ini"), false), "a device's name");
        // A name that is there is asked for twice, and another row in between asks anew.
        b.name = "NIGHT".into();
        assert_eq!(b.enter(), Asked::Nothing);
        assert!(b.sure.is_some());
        b.step(true);
        b.step(false);
        assert_eq!(b.enter(), Asked::Nothing);
        assert_eq!(b.enter(), Asked::Take(dir.join("NIGHT.ini"), true));
        b.at = b.entries.iter().position(|e| *e == file("Beach.INI")).unwrap();
        assert_eq!(b.enter(), Asked::Nothing);
        assert_eq!(b.enter(), Asked::Take(dir.join("Beach.INI"), true));
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_name_is_typed_with_the_keyboard() {
        let mut b = Browser::open(Purpose::SaveLook, std::env::temp_dir().join("legend-browse-none"));
        read(&mut b);
        assert_eq!(b.failed, None, "a folder that is not there is empty");
        b.at = 1;
        assert_eq!(b.enter(), Asked::Nothing);
        assert!(b.typing);
        b.held(&[0x0D]);
        b.name.clear();
        assert!(!b.keys(&[0x0D]), "the Enter that began it");
        assert!(b.keys(&[0x10, 0x4E])); // Shift+N
        assert!(!b.keys(&[0x10, 0x4E]), "held, no second letter");
        for vk in [0x49, 0x20, 0x32, 0xBD] {
            b.keys(&[]);
            assert!(b.keys(&[vk]));
        }
        assert_eq!(b.name, "Ni 2-");
        b.keys(&[]);
        assert!(b.keys(&[0x08]));
        // Nothing a file's name cannot have: a dot, a slash, a colon.
        for vk in [0xBE, 0xBF, 0xBA, 0xDC, 0x6F] {
            b.keys(&[]);
            assert!(!b.keys(&[vk]));
        }
        assert_eq!(b.name, "Ni 2");
        for _ in 0..60 {
            b.keys(&[]);
            b.keys(&[0x41]);
        }
        assert_eq!(b.name.len(), LONGEST);
        assert!(b.keys(&[0x0D]));
        assert!(!b.typing && b.at == 0, "on the row that saves");
    }
}
