// SPDX-License-Identifier: GPL-3.0-or-later
// VICROOT1 format and replay concept from larp-more-better 58cf4da
// pipeline/roots.rs (GPL-3.0-or-later). Keep Legend's per-device cache.
// No driver calls under a file lock. Append in batches outside gameplay.
use std::collections::HashSet;
use std::fs::OpenOptions;
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::Path;
use std::sync::Mutex;

const TAG: &[u8; 8] = b"VICROOT1";
const FILE: &str = "root-signatures.bin";
const LIMIT: u64 = 16 << 20;
static NEW: Mutex<Vec<Vec<u8>>> = Mutex::new(Vec::new());

fn word(b: &[u8], at: usize) -> Option<usize> {
    Some(u32::from_le_bytes(b.get(at..at.checked_add(4)?)?.try_into().ok()?) as usize)
}

// Only replay a whole, single-part RTS0 container from the local serializer.
// The driver validates the actual signature. No borrowed data survives it.
pub(super) fn whole(b: &[u8]) -> bool {
    b.starts_with(b"DXBC")
        && word(b, 24) == Some(b.len())
        && word(b, 28) == Some(1)
        && word(b, 32) == Some(36)
        && b.get(36..40) == Some(b"RTS0")
        && word(b, 40).is_some_and(|n| n >= 24 && n.checked_add(44) == Some(b.len()))
}

fn parse(bytes: &[u8]) -> io::Result<(Vec<&[u8]>, usize)> {
    if !bytes.starts_with(TAG) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "unknown root list",
        ));
    }
    let mut at = TAG.len();
    let mut roots = vec![];
    while let Some(n) = word(bytes, at) {
        let Some(end) = (at + 4).checked_add(n) else {
            break;
        };
        let Some(root) = bytes.get(at + 4..end) else {
            break;
        };
        if !whole(root) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "bad root record",
            ));
        }
        roots.push(root);
        at = end;
    }
    Ok((roots, at))
}

fn locked<T>(dir: &Path, f: impl FnOnce(&[u8]) -> io::Result<T>) -> io::Result<T> {
    std::fs::create_dir_all(dir)?;
    let guard = OpenOptions::new()
        .create(true)
        .truncate(false)
        .write(true)
        .open(dir.join("root-signatures.lock"))?;
    fs2::FileExt::lock_exclusive(&guard)?;
    let mut data = Vec::new();
    match std::fs::File::open(dir.join(FILE)) {
        Ok(file) => {
            file.take(LIMIT + 1).read_to_end(&mut data)?;
        }
        Err(e) if e.kind() == io::ErrorKind::NotFound => (),
        Err(e) => return Err(e),
    }
    if data.len() as u64 > LIMIT {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "root list too large",
        ));
    }
    if data.is_empty() {
        data.extend_from_slice(TAG);
    }
    f(&data)
}

pub(super) fn load() -> Vec<Vec<u8>> {
    let Some(dir) = super::blobs::entries_dir() else {
        return vec![];
    };
    locked(dir, |data| {
        Ok(parse(data)?.0.into_iter().map(<[u8]>::to_vec).collect())
    })
    .unwrap_or_else(|error| {
        tracing::warn!(%error, "root list not replayed");
        vec![]
    })
}

pub(super) fn remember(bytes: &[u8]) {
    if whole(bytes) && super::blobs::entries_dir().is_some() {
        NEW.lock()
            .unwrap_or_else(|e| e.into_inner())
            .push(bytes.to_vec());
    }
}

fn append(dir: &Path, batch: &[Vec<u8>]) -> io::Result<()> {
    locked(dir, |data| {
        let (old, whole_len) = parse(data)?;
        let mut seen: HashSet<_> = old.into_iter().collect();
        let mut extra = vec![];
        for root in batch {
            if !whole(root) || !seen.insert(root.as_slice()) {
                continue;
            }
            if whole_len + extra.len() + 4 + root.len() > LIMIT as usize {
                return Err(io::Error::new(io::ErrorKind::InvalidData, "root list full"));
            }
            extra.extend_from_slice(&(root.len() as u32).to_le_bytes());
            extra.extend_from_slice(root);
        }
        if extra.is_empty() {
            return Ok(());
        }
        let mut file = OpenOptions::new()
            .create(true)
            .truncate(false)
            .write(true)
            .open(dir.join(FILE))?;
        if file.metadata()?.len() == 0 {
            file.write_all(TAG)?;
        }
        file.set_len(whole_len as u64)?;
        file.seek(SeekFrom::Start(whole_len as u64))?;
        file.write_all(&extra)?;
        file.sync_data()
    })
}

pub(super) fn save() {
    let batch = std::mem::take(&mut *NEW.lock().unwrap_or_else(|e| e.into_inner()));
    if !batch.is_empty()
        && let Some(dir) = super::blobs::entries_dir()
        && let Err(error) = append(dir, &batch)
    {
        tracing::warn!(%error, "new root signatures not persisted");
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn roots_preserve_order_ignore_duplicates_and_cut_only_torn_tails() {
        let dir = std::env::temp_dir().join(format!(
            "legend-vicroot-{}-{:?}",
            std::process::id(),
            std::thread::current().id()
        ));
        std::fs::create_dir(&dir).unwrap();
        let sample = |seed| {
            let mut b = vec![seed; 68];
            b[..4].copy_from_slice(b"DXBC");
            for (at, w) in [(24, 68u32), (28, 1), (32, 36), (40, 24)] {
                b[at..at + 4].copy_from_slice(&w.to_le_bytes());
            }
            b[36..40].copy_from_slice(b"RTS0");
            b
        };
        let path = dir.join(FILE);
        append(&dir, &[sample(1), sample(1)]).unwrap();
        let prefix = std::fs::read(&path).unwrap();
        for n in 1..72 {
            let mut torn = prefix.clone();
            torn.extend_from_slice(&prefix[8..8 + n]);
            assert_eq!(parse(&torn).unwrap().1, prefix.len());
        }
        OpenOptions::new()
            .append(true)
            .open(&path)
            .unwrap()
            .write_all(&[1, 2, 3])
            .unwrap();
        append(&dir, &[sample(1), sample(2)]).unwrap();
        let data = std::fs::read(&path).unwrap();
        assert_eq!(parse(&data).unwrap().0, [sample(1), sample(2)]);
        std::fs::write(&path, b"unknown!").unwrap();
        assert!(append(&dir, &[sample(3)]).is_err());
        assert_eq!(std::fs::read(&path).unwrap(), b"unknown!");
        std::fs::remove_file(path).unwrap();
        std::fs::remove_file(dir.join("root-signatures.lock")).unwrap();
        std::fs::remove_dir(dir).unwrap();
    }
}
