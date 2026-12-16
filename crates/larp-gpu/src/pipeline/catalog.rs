// SPDX-License-Identifier: GPL-3.0-or-later
// Legend[FAC] adaptation of the read-only catalog idea in larp-more-better
// v0.6.0 (58cf4da, pipeline/catalog.rs, GPL-3.0-or-later).
// Only borrow during list parsing. Keep Legend's content fingerprint, owned
// shader objects and repair-on-save logic. A view never reaches a worker.

use std::fs::File;
use std::io::{self, Read};
use std::path::Path;

pub(super) enum Catalog {
    Bytes(Vec<u8>),
    #[cfg(windows)]
    Mapped { map: memmap2::Mmap, _reader: File },
}

impl std::ops::Deref for Catalog {
    type Target = [u8];

    fn deref(&self) -> &[u8] {
        match self {
            Self::Bytes(bytes) => bytes,
            #[cfg(windows)]
            Self::Mapped { map, .. } => map,
        }
    }
}

impl Catalog {
    pub(super) fn read(path: &Path) -> io::Result<Self> {
        let map = !crate::host::on_wine()
            && !std::env::var("LARP_CATALOG_MMAP")
                .is_ok_and(|v| matches!(v.trim().to_ascii_lowercase().as_str(), "0" | "false" | "off"));
        Self::open(path, map)
    }

    fn open(path: &Path, map: bool) -> io::Result<Self> {
        #[cfg(windows)]
        if map {
            use std::os::windows::fs::OpenOptionsExt;
            use windows::Win32::Storage::FileSystem::FILE_SHARE_READ;
            // Keep the handle alive until after unmapping. An existing writer
            // prevents the exclusive read and sends us to the copy fallback.
            if let Ok(file) = File::options().read(true).share_mode(FILE_SHARE_READ.0).open(path)
                && file.metadata().is_ok_and(|m| m.is_file() && m.len() > 0)
            {
                // SAFETY: this read-only open excludes write and delete sharing
                // for the lifetime of the mapping. We never modify the catalog.
                if let Ok(view) = unsafe { memmap2::Mmap::map(&file) } {
                    return Ok(Self::Mapped { map: view, _reader: file });
                }
            }
        }
        #[cfg(not(windows))]
        let _ = map;
        let mut file = File::open(path)?;
        let cap = file.metadata().ok().and_then(|m| usize::try_from(m.len()).ok()).unwrap_or(0);
        let mut bytes = Vec::with_capacity(cap);
        file.read_to_end(&mut bytes)?;
        Ok(Self::Bytes(bytes))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    #[test]
    fn catalog_reads_the_same_prefix_and_releases_the_file_for_repair() {
        let path = std::env::temp_dir().join(format!("legend-cat-{}-{:?}", std::process::id(), std::thread::current().id()));
        let mut output = File::options().write(true).create_new(true).open(&path).unwrap();
        assert_eq!(Catalog::open(&path, true).unwrap().len(), 0);
        let bytes = (0..8193u32).map(|n| n.wrapping_mul(89) as u8).collect::<Vec<_>>();
        output.write_all(&bytes).unwrap();
        assert!(matches!(Catalog::open(&path, true).unwrap(), Catalog::Bytes(_)));
        drop(output);
        {
            let owned = Catalog::open(&path, false).unwrap();
            let mapped = Catalog::open(&path, true).unwrap();
            assert_eq!(&*owned, &*mapped);
            assert_eq!(&*mapped, &bytes);
            #[cfg(windows)]
            assert!(matches!(mapped, Catalog::Mapped { .. }));
        }
        std::fs::write(&path, b"repair").unwrap();
        assert_eq!(&*Catalog::open(&path, true).unwrap(), b"repair");
        std::fs::remove_file(path).unwrap();
    }
}
