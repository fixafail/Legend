// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Agility SDK exports for Windows MSVC integration test binaries.
//!
//! `crates/larp-shader/build.rs` delay-loads `d3d12.dll` for all `larp-shader`
//! test binaries; including this module in an integration test exports
//! `D3D12SDKVersion` and `D3D12SDKPath` and picks the staged Agility runtime
//! (`D3D12\D3D12Core.dll` beside the test binary) before `main` runs, falling
//! back cleanly to the Windows inbox runtime when no `D3D12\` folder is
//! present (e.g., Windows 11 CI).

#[cfg(all(windows, target_env = "msvc"))]
mod msvc {
    use std::sync::atomic::{AtomicU32, Ordering};

    #[unsafe(no_mangle)]
    #[used]
    pub static D3D12SDKVersion: AtomicU32 = AtomicU32::new(620);

    #[repr(transparent)]
    pub struct Path(*const u8);
    // SAFETY: points to a static null-terminated string literal.
    unsafe impl Sync for Path {}

    #[unsafe(no_mangle)]
    #[used]
    pub static D3D12SDKPath: Path = Path(c".\\D3D12\\".as_ptr().cast());

    #[used]
    #[unsafe(link_section = ".drectve")]
    static D3D12_AGILITY_EXPORTS: [u8; 56] =
        *b" /EXPORT:D3D12SDKVersion,DATA /EXPORT:D3D12SDKPath,DATA ";

    #[used]
    #[unsafe(link_section = ".CRT$XCU")]
    static CHOOSE_ON_START: extern "C" fn() = choose;

    extern "C" fn choose() {
        let off = std::env::var("LARP_AGILITY")
            .is_ok_and(|v| matches!(v.trim(), "0" | "off" | "system"));
        let core = std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(|d| d.join("D3D12").join("D3D12Core.dll")));
        let version = if off {
            os_runtime()
        } else {
            core.as_ref()
                .and_then(|c| std::fs::read(c).ok())
                .as_deref()
                .and_then(agility_version)
                .unwrap_or_else(os_runtime)
        };
        D3D12SDKVersion.store(version, Ordering::Relaxed);
    }

    fn agility_version(dll: &[u8]) -> Option<u32> {
        let signature = 0xFEEF_04BD_u32.to_le_bytes();
        let at = dll.windows(4).position(|w| w == signature)?;
        let most = u32::from_le_bytes(dll.get(at + 8..at + 12)?.try_into().ok()?);
        let (major, minor) = (most >> 16, most & 0xffff);
        (major == 1 && minor >= 600).then_some(minor)
    }

    fn os_runtime() -> u32 {
        let system = std::env::var_os("SystemRoot")
            .map(std::path::PathBuf::from)
            .unwrap_or_else(|| r"C:\Windows".into());
        std::fs::read(system.join("System32").join("D3D12Core.dll"))
            .ok()
            .and_then(|dll| exported_sdk_version(&dll))
            // Windows 10 22H2 inbox D3D12Core.dll exports 2; Wine exports code
            // bytes rather than a small SDK version number.
            .filter(|v| (1..10_000).contains(v))
            .unwrap_or(1)
    }

    fn exported_sdk_version(dll: &[u8]) -> Option<u32> {
        let u16_in = |bytes: &[u8], at: usize| {
            Some(u16::from_le_bytes(
                bytes.get(at..at.checked_add(2)?)?.try_into().ok()?,
            ))
        };
        let u32_in = |bytes: &[u8], at: usize| {
            Some(u32::from_le_bytes(
                bytes.get(at..at.checked_add(4)?)?.try_into().ok()?,
            ))
        };
        let pe = u32_in(dll, 0x3c)? as usize;
        (dll.get(pe..pe.checked_add(4)?)? == b"PE\0\0").then_some(())?;
        let sections = usize::from(u16_in(dll, pe.checked_add(6)?)?);
        let optional = pe.checked_add(24)?;
        (u16_in(dll, optional)? == 0x20b).then_some(())?;
        let header = usize::from(u16_in(dll, pe.checked_add(20)?)?);
        let table = optional.checked_add(header)?;
        (header >= 120).then_some(())?;
        (u32_in(dll, optional.checked_add(108)?)? >= 1).then_some(())?;
        let (exports_rva, exports_size) = (
            u32_in(dll, optional.checked_add(112)?)?,
            u32_in(dll, optional.checked_add(116)?)?,
        );
        (exports_rva != 0 && exports_size != 0).then_some(())?;
        let sections = sections.min(dll.len().saturating_sub(table) / 40);
        let slice_at = |rva: u32| -> Option<&[u8]> {
            (0..sections).find_map(|i| {
                let s = table + i * 40;
                let (size, va, raw_size, raw) = (
                    u32_in(dll, s + 8)?,
                    u32_in(dll, s + 12)?,
                    u32_in(dll, s + 16)?,
                    u32_in(dll, s + 20)?,
                );
                let _ = va.checked_add(size.max(raw_size))?;
                let backed = if size != 0 {
                    size.min(raw_size)
                } else {
                    raw_size
                };
                let delta = rva.checked_sub(va)?;
                if delta >= backed {
                    return None;
                }
                let start = usize::try_from(raw.checked_add(delta)?).ok()?;
                let len = usize::try_from(backed - delta).ok()?;
                dll.get(start..start.checked_add(len)?)
            })
        };
        let exports = slice_at(exports_rva)?;
        exports.get(..40)?;
        let functions = u32_in(exports, 20)? as usize;
        let raw_count = u32_in(exports, 24)? as usize;
        let functions_table = slice_at(u32_in(exports, 28)?)?;
        let names_table = slice_at(u32_in(exports, 32)?)?;
        let ordinals_table = slice_at(u32_in(exports, 36)?)?;
        let count = raw_count
            .min(names_table.len() / 4)
            .min(ordinals_table.len() / 2);
        let forwarders = exports_rva.checked_add(exports_size)?;
        let forwarded = |rva: u32| (exports_rva..forwarders).contains(&rva);
        (0..count).find_map(|i| {
            let name = slice_at(u32_in(names_table, 4 * i)?)?;
            if name.get(..16)? != b"D3D12SDKVersion\0" {
                return None;
            }
            let ordinal = usize::from(u16_in(ordinals_table, 2 * i)?);
            if ordinal >= functions {
                return None;
            }
            let target = u32_in(functions_table, ordinal.checked_mul(4)?)?;
            if forwarded(target) {
                return None;
            }
            u32_in(slice_at(target)?, 0)
        })
    }
}
