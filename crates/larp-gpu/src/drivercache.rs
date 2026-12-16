// SPDX-License-Identifier: GPL-3.0-or-later
// One-shot trim inspired by larp-more-better 58cf4da, drivercache.rs.
// Only during the idle part of the loading hold. No driver cache files
// opened or changed here. A query is a snapshot, not a pin of the view.

use std::time::{Duration, Instant};

use windows_sys::Win32::Foundation::{ERROR_NOT_LOCKED, GetLastError};
use windows_sys::Win32::System::Memory::{
    MEM_COMMIT, MEM_MAPPED, MEMORY_BASIC_INFORMATION, PAGE_READONLY, PAGE_READWRITE, VirtualQuery,
    VirtualUnlock,
};
use windows_sys::Win32::System::ProcessStatus::{
    K32GetMappedFileNameW, K32QueryWorkingSetEx, PSAPI_WORKING_SET_EX_INFORMATION,
};
use windows_sys::Win32::System::SystemInformation::{GetSystemInfo, SYSTEM_INFO};
use windows_sys::Win32::System::Threading::GetCurrentProcess;

const PIECE: usize = 64 << 20;

fn enabled(setting: Option<&str>) -> bool {
    setting.is_none_or(|s| {
        matches!(
            s.trim().to_ascii_lowercase().as_str(),
            "once" | "1" | "true" | "yes" | "on"
        )
    })
}

fn scope(path: &str) -> bool {
    let Some((folder, file)) = path.rsplit_once('\\') else {
        return false;
    };
    folder.to_ascii_lowercase().ends_with(r"\nvidia\dxcache")
        && file.len() > 5
        && file.to_ascii_lowercase().ends_with(".nvph")
}

fn view(at: usize) -> Option<MEMORY_BASIC_INFORMATION> {
    // SAFETY: the OS fills an owned, correctly sized output structure.
    let mut m: MEMORY_BASIC_INFORMATION = unsafe { std::mem::zeroed() };
    let n = unsafe { VirtualQuery(at as *const _, &mut m, size_of_val(&m)) };
    (n == size_of_val(&m)).then_some(m)
}

fn mapped_name(at: usize) -> Option<String> {
    let mut buffer = [0u16; 1024];
    // SAFETY: current process only and an owned mutable UTF-16 output buffer.
    let n = unsafe {
        K32GetMappedFileNameW(
            GetCurrentProcess(),
            at as *const _,
            buffer.as_mut_ptr(),
            buffer.len() as u32,
        )
    } as usize;
    if n == 0 || n >= buffer.len() {
        return None;
    }
    String::from_utf16(&buffer[..n]).ok()
}

fn eligible(view: &MEMORY_BASIC_INFORMATION) -> bool {
    view.Type == MEM_MAPPED
        && view.State == MEM_COMMIT
        && matches!(view.Protect, PAGE_READONLY | PAGE_READWRITE)
}

// PSAPI_WORKING_SET_EX_BLOCK.Valid, Locked, LargePage, Bad (psapi.h).
fn resident(flags: usize) -> Option<usize> {
    if flags & 1 == 0 {
        return Some(0);
    }
    (flags & ((1 << 22) | (1 << 23) | (1 << 31)) == 0).then_some(1)
}

fn pages(
    at: usize,
    len: usize,
    page: usize,
    buf: &mut Vec<PSAPI_WORKING_SET_EX_INFORMATION>,
) -> Option<usize> {
    buf.clear();
    for offset in (0..len).step_by(page) {
        buf.push(PSAPI_WORKING_SET_EX_INFORMATION {
            VirtualAddress: at.checked_add(offset)? as *mut _,
            ..Default::default()
        });
    }
    let size = u32::try_from(size_of_val(buf.as_slice())).ok()?;
    // SAFETY: the OS probes virtual addresses and fills only our initialized array.
    if unsafe { K32QueryWorkingSetEx(GetCurrentProcess(), buf.as_mut_ptr().cast(), size) } == 0 {
        return None;
    }
    buf.iter().try_fold(0, |sum, p| {
        // SAFETY: the query initialized Flags for each requested address.
        resident(unsafe { p.VirtualAttributes.Flags }).map(|count| sum + count)
    })
}

/// Called just once from the progress thread. Only use its existing idle
/// window. Never continue in the background after the title regains input.
pub(crate) fn once(idle: impl Fn() -> bool) {
    if crate::host::on_wine()
        || !crate::host::host().is_some_and(|h| h.is_discrete_nvidia())
        || !enabled(std::env::var("LARP_DXCACHE_WS_TRIM").ok().as_deref())
    {
        return;
    }
    // SAFETY: GetSystemInfo initializes the output structure.
    let mut info: SYSTEM_INFO = unsafe { std::mem::zeroed() };
    unsafe { GetSystemInfo(&mut info) };
    let page = info.dwPageSize as usize;
    if !page.is_power_of_two() || !(4096..=PIECE).contains(&page) {
        return;
    }
    let began = Instant::now();
    let allowed = || idle() && began.elapsed() < Duration::from_secs(2);
    let mut at = 0usize;
    let mut buf = Vec::new();
    let (mut targets, mut checked, mut before, mut after, mut failures) = (0, 0, 0usize, 0usize, 0);
    'scan: while allowed() {
        let Some(m) = view(at) else { break };
        let base = m.BaseAddress as usize;
        let Some(end) = base.checked_add(m.RegionSize).filter(|end| *end > at) else {
            break;
        };
        at = end;
        if !eligible(&m) {
            continue;
        }
        let Some(path) = mapped_name(base).filter(|p| scope(p)) else {
            continue;
        };
        targets += 1;
        for start in (base..end).step_by(PIECE) {
            if !allowed() {
                break 'scan;
            }
            let len = (end - start).min(PIECE);
            let Some(n) = pages(start, len, page, &mut buf) else {
                continue;
            };
            if n == 0 {
                continue;
            }
            // Foreign mappings can disappear. Recheck type, range, name and
            // allocation immediately before the call. Skip any uncertainty.
            let same = view(start).is_some_and(|now| {
                eligible(&now)
                    && now.AllocationBase == m.AllocationBase
                    && now.BaseAddress == m.BaseAddress
                    && now.RegionSize == m.RegionSize
                    && now.Protect == m.Protect
            });
            if !same || mapped_name(start).as_ref() != Some(&path) || !allowed() {
                break 'scan;
            }
            // SAFETY: No address is dereferenced in Rust. VirtualUnlock checks
            // the caller's range. On *unlocked* memory ERROR_NOT_LOCKED is
            // expected. Do not equate the requested size with pages released.
            let result = unsafe { VirtualUnlock(start as *const _, len) };
            if result != 0 || unsafe { GetLastError() } != ERROR_NOT_LOCKED {
                failures += 1;
                break 'scan;
            }
            if let Some(left) = pages(start, len, page, &mut buf) {
                checked += 1;
                before += n;
                after += left;
            }
        }
    }
    tracing::info!(
        targets,
        checked,
        failures,
        resident_before_mib = (before * page) >> 20,
        resident_after_mib = (after * page) >> 20,
        elapsed_ms = began.elapsed().as_millis() as u64,
        "pipeline hold: one NVIDIA DXCache residency pass"
    );
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_exact_native_cache_paths_and_once_are_eligible() {
        assert!(enabled(None) && enabled(Some(" ONCE ")));
        for setting in ["0", "off", "periodic", "10", ""] {
            assert!(!enabled(Some(setting)));
        }
        assert!(scope(
            r"\Device\Volume\User\AppData\Local\NVIDIA\DXCache\a.NVPH"
        ));
        for path in [
            r"\DXCache\foo.nvph",
            r"\nvidia\DXCache\foo.bin",
            r"\NV_Cache\x.nvph",
            r"\nvidia\DXCache\sub\x.nvph",
            r"\nvidia\DXCache\.nvph",
            r"\nvidia\DXCache\x.nvph.old",
        ] {
            assert!(!scope(path));
        }
    }

    #[test]
    fn resident_check_skips_a_real_locked_page_without_changing_it() {
        use windows_sys::Win32::System::Memory::VirtualLock;
        let mut map = memmap2::MmapMut::map_anon(65536).unwrap();
        map[0] = 0xa5;
        let start = map.as_ptr() as usize;
        // An anonymous section can also report MEM_MAPPED on Windows.
        assert!(!(eligible(&view(start).unwrap()) && mapped_name(start).is_some_and(|p| scope(&p))));
        let mut buffer = vec![];
        assert_eq!(pages(start, 4096, 4096, &mut buffer), Some(1));
        // SAFETY: pin one page of our own live, page-aligned test allocation.
        if unsafe { VirtualLock(map.as_ptr().cast(), 4096) } != 0 {
            let count = pages(start, 4096, 4096, &mut buffer);
            // SAFETY: release exactly the range locked above.
            assert_ne!(unsafe { VirtualUnlock(map.as_ptr().cast(), 4096) }, 0);
            assert_eq!(count, None);
        }
        assert_eq!(map[0], 0xa5);
    }

    #[test]
    fn locked_or_large_or_bad_pages_exclude_the_entire_slice() {
        for bit in [22, 23, 31] {
            assert_eq!(resident(1 | (1 << bit)), None);
            assert_eq!(resident(1 << bit), Some(0));
        }
        assert_eq!(resident(0), Some(0));
        assert_eq!(resident(1), Some(1));
    }
}
