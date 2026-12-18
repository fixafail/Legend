// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// AMD DRED default informed by Kosko4578/yotikz 08eba515 (GPL-3.0-or-later).
//! D3D12 startup checks shared by the launcher and the runtime.
//! Only the runtime publishes the chosen LUID or initializes the host.

use super::{
    WINE_SHADER_CAPS, barycentrics_supported, driver_text, on_wine, raytracing_tier, tier_text,
};
use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::*;
use windows::core::Interface;

pub const EXIT_UNSUPPORTED_GPU: i32 = 78;
pub const SUPPORT: &str = "https://github.com/fixafail/Legend  https://fluxer.fixafail.dev/";
pub const PROBE_FAILED: &str = "host device: D3D12 probe failed: ";
pub const REFUSAL: &str = "host device: unsupported GPU: ";

#[derive(Debug)]
struct Failure {
    detail: String,
    unsupported: bool,
}

impl Failure {
    fn probe(detail: impl Into<String>) -> Self {
        Self {
            detail: detail.into(),
            unsupported: false,
        }
    }

    fn exit_code(&self) -> i32 {
        if self.unsupported {
            EXIT_UNSUPPORTED_GPU
        } else {
            1
        }
    }
}

#[derive(Debug)]
pub struct Adapter {
    pub name: String,
    pub vendor: u32,
    pub vram_bytes: u64,
    driver: Option<u64>,
    luid: windows::Win32::Foundation::LUID,
}

impl Adapter {
    fn label(&self) -> String {
        format!(
            "{} ({} MiB VRAM, {})",
            self.name,
            self.vram_bytes >> 20,
            driver_text(self.vendor, self.driver)
        )
    }

    /// Whether Windows lets this adapter schedule its own work (HAGS), asked
    /// of the running graphics kernel; `None` where that does not answer.
    /// The registry's `HwSchMode` holds a choice made by hand only: Windows
    /// 11 turns it on for many cards by default and writes no value.
    pub fn hardware_scheduling(&self) -> Option<bool> {
        use windows_sys::Wdk::Graphics::Direct3D::*;
        if on_wine() {
            return None;
        }
        let mut open = D3DKMT_OPENADAPTERFROMLUID {
            AdapterLuid: windows_sys::Win32::Foundation::LUID {
                LowPart: self.luid.LowPart,
                HighPart: self.luid.HighPart,
            },
            hAdapter: 0,
        };
        // SAFETY: an initialized in-out struct of the documented type.
        if unsafe { D3DKMTOpenAdapterFromLuid(&mut open) } < 0 {
            return None;
        }
        let mut caps = 0u32;
        let mut query = D3DKMT_QUERYADAPTERINFO {
            hAdapter: open.hAdapter,
            Type: KMTQAITYPE_WDDM_2_7_CAPS,
            pPrivateDriverData: (&raw mut caps).cast(),
            PrivateDriverDataSize: size_of::<D3DKMT_WDDM_2_7_CAPS>() as u32,
        };
        // SAFETY: the adapter was opened above, and the buffer has the size
        // of the queried struct, whose only member is these 32 bits.
        let status = unsafe { D3DKMTQueryAdapterInfo(&mut query) };
        // SAFETY: the handle opened above, closed once.
        unsafe { D3DKMTCloseAdapter(&D3DKMT_CLOSEADAPTER { hAdapter: open.hAdapter }) };
        (status >= 0).then(|| scheduling_enabled(caps))
    }
}

/// `D3DKMT_WDDM_2_7_CAPS` (d3dkmdt.h): bit 0 the card can, bit 1 it does
/// now, bit 2 it does by the default of Windows.
fn scheduling_enabled(caps: u32) -> bool {
    caps & 0b10 != 0
}

fn mesh_tier(device: &ID3D12Device) -> Option<i32> {
    let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS7::default();
    // SAFETY: the feature, buffer type and size agree.
    unsafe {
        device.CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS7,
            (&raw mut options).cast(),
            size_of_val(&options) as u32,
        )
    }
    .ok()?;
    Some(options.MeshShaderTier.0)
}

fn shader_model(device: &ID3D12Device) -> Option<i32> {
    let mut model = D3D12_FEATURE_DATA_SHADER_MODEL {
        HighestShaderModel: D3D_SHADER_MODEL_6_6,
    };
    // SAFETY: initialized with the highest shader model required by the translator.
    unsafe {
        device.CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL,
            (&raw mut model).cast(),
            size_of_val(&model) as u32,
        )
    }
    .ok()?;
    Some(model.HighestShaderModel.0)
}

pub(super) fn mesh_shaders_supported(device: &ID3D12Device) -> bool {
    mesh_tier(device) >= Some(D3D12_MESH_SHADER_TIER_1.0)
        && shader_model(device) >= Some(D3D_SHADER_MODEL_6_6.0)
}

fn barriers(device: &ID3D12Device) -> Option<bool> {
    let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS12::default();
    // SAFETY: the feature, buffer type and size agree.
    unsafe {
        device.CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS12,
            (&raw mut options).cast(),
            size_of_val(&options) as u32,
        )
    }
    .ok()?;
    Some(options.EnhancedBarriersSupported.as_bool())
}

#[derive(Clone, Copy)]
struct Features {
    barycentrics: Option<bool>,
    dxr: Option<i32>,
    mesh: Option<i32>,
    model: Option<i32>,
    enhanced: Option<bool>,
}

impl Features {
    // A failed probe must not masquerade as either hardware support or a confirmed false.
    fn check(&self) -> Result<(), Failure> {
        let mut missing = Vec::new();
        let mut unknown = Vec::new();
        for (name, value) in [
            ("SV_Barycentrics", self.barycentrics),
            ("EnhancedBarriers", self.enhanced),
        ] {
            match value {
                Some(true) => {}
                Some(false) => missing.push(format!("{name}=false")),
                None => unknown.push(format!("{name} query failed")),
            }
        }
        match self.dxr {
            Some(t) if t >= D3D12_RAYTRACING_TIER_1_1.0 => {}
            Some(t) => missing.push(format!("DXR {} (requires 1.1)", tier_text(t))),
            None => unknown.push("DXR query failed".into()),
        }
        match self.mesh {
            Some(t) if t >= D3D12_MESH_SHADER_TIER_1.0 => {}
            Some(_) => missing.push("Mesh Shader Tier 1 unavailable".into()),
            None => unknown.push("Mesh Shader Tier 1 query failed".into()),
        }
        match self.model {
            Some(m) if m >= D3D_SHADER_MODEL_6_6.0 => {}
            Some(m) => missing.push(format!("SM {}.{} (requires 6.6)", m >> 4, m & 15)),
            None => unknown.push("SM 6.6 query failed".into()),
        }
        let unsupported = !missing.is_empty();
        missing.extend(unknown);
        if missing.is_empty() {
            Ok(())
        } else {
            Err(Failure {
                detail: missing.join(", "),
                unsupported,
            })
        }
    }
}

fn device_for(adapter: &IDXGIAdapter1) -> Result<ID3D12Device, Failure> {
    let mut device: Option<ID3D12Device> = None;
    // SAFETY: the enumerated adapter is live and the output has the requested interface type.
    unsafe { D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, &mut device) }.map_err(|e| {
        Failure {
            detail: format!("D3D12CreateDevice (FL 12.0) failed ({:?})", e.code()),
            unsupported: e.code() == DXGI_ERROR_UNSUPPORTED,
        }
    })?;
    let device = device.ok_or_else(|| Failure::probe("D3D12CreateDevice returned no device"))?;
    Features {
        barycentrics: barycentrics_supported(&device),
        dxr: raytracing_tier(&device),
        mesh: mesh_tier(&device),
        model: shader_model(&device),
        enhanced: barriers(&device),
    }
    .check()?;
    // Enhanced barriers also require texture creation by layout and Barrier on the actual list.
    device.cast::<ID3D12Device10>().map_err(|e| Failure {
        detail: format!("ID3D12Device10 unavailable ({:?})", e.code()),
        unsupported: e.code() == windows::Win32::Foundation::E_NOINTERFACE,
    })?;
    crate::allocators::closed_list(crate::allocators::DIRECT, &device)
        .and_then(|list| list.cast::<ID3D12GraphicsCommandList7>())
        .map_err(|e| Failure {
            detail: format!("ID3D12GraphicsCommandList7 unavailable ({:?})", e.code()),
            unsupported: e.code() == windows::Win32::Foundation::E_NOINTERFACE,
        })?;
    Ok(device)
}

fn enumerate() -> windows::core::Result<Vec<IDXGIAdapter1>> {
    // SAFETY: creates a process-local COM factory, without initializing the game host.
    let factory = unsafe { CreateDXGIFactory1::<IDXGIFactory1>() }?;
    let preferred = factory.cast::<IDXGIFactory6>().ok();
    let mut adapters = Vec::new();
    for index in 0.. {
        // SAFETY: sequential enumeration on the same live factory.
        let result = unsafe {
            match &preferred {
                Some(f) => f.EnumAdapterByGpuPreference::<IDXGIAdapter1>(
                    index,
                    DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                ),
                None => factory.EnumAdapters1(index),
            }
        };
        match result {
            Ok(adapter) => adapters.push(adapter),
            Err(e) if e.code() == DXGI_ERROR_NOT_FOUND => break,
            Err(e) => return Err(e),
        }
    }
    Ok(adapters)
}

fn native_amd(vendor: u32, name: &str, wine: bool) -> bool {
    !wine && super::amd_adapter(vendor, name)
}

// DRED affects subsequent D3D12CreateDevice calls. Scope the automatic
// opt-in to a single candidate so rejecting an AMD GPU cannot affect a
// later NVIDIA device in the same process. Never probe the host recursively.
struct AutoDred(ID3D12DeviceRemovedExtendedDataSettings);

impl AutoDred {
    fn begin() -> Option<Self> {
        let mut settings: Option<ID3D12DeviceRemovedExtendedDataSettings> = None;
        // SAFETY: process-local settings interface, before device creation.
        unsafe {
            D3D12GetDebugInterface(&mut settings).ok()?;
            let settings = settings?;
            settings.SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            settings.SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            Some(Self(settings))
        }
    }
}

impl Drop for AutoDred {
    fn drop(&mut self) {
        // SAFETY: the interface remains live. Already-created devices keep
        // their settings. An explicit switch never takes this path.
        unsafe {
            self.0.SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED);
            self.0.SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_SYSTEM_CONTROLLED);
        }
    }
}

fn auto_dred(runtime: bool, windows_amd: bool, override_present: bool) -> bool {
    runtime && windows_amd && !override_present
}

fn inspect(adapter: IDXGIAdapter1, runtime: bool) -> Option<Result<(Adapter, ID3D12Device), Failure>> {
    // SAFETY: the adapter remains live while DXGI returns its descriptor and optional driver version.
    let desc = match unsafe { adapter.GetDesc1() } {
        Ok(d) if d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32 != 0 => return None,
        Ok(d) => d,
        Err(e) => {
            return Some(Err(Failure::probe(format!(
                "DXGI adapter description unavailable ({:?})",
                e.code()
            ))));
        }
    };
    let end = desc
        .Description
        .iter()
        .position(|&c| c == 0)
        .unwrap_or(desc.Description.len());
    let info = Adapter {
        name: String::from_utf16_lossy(&desc.Description[..end])
            .trim()
            .to_owned(),
        vendor: desc.VendorId,
        luid: desc.AdapterLuid,
        vram_bytes: desc.DedicatedVideoMemory as u64,
        // SAFETY: the same driver query as in the runtime's card report.
        driver: unsafe { adapter.CheckInterfaceSupport(&IDXGIDevice::IID) }
            .ok()
            .map(|v| v as u64),
    };
    let automatic = auto_dred(
        runtime,
        native_amd(info.vendor, &info.name, on_wine()),
        std::env::var_os("LARP_D3D12_DRED").is_some(),
    );
    let scope = if automatic { AutoDred::begin() } else { None };
    let result = checked(info, device_for(&adapter));
    if result.is_ok() && automatic {
        if scope.is_some() {
            super::note_auto_dred();
            tracing::info!("device-removed data on (native Windows AMD): breadcrumbs and page faults");
        } else {
            tracing::warn!("native Windows AMD: DRED settings unavailable");
        }
    }
    Some(result)
}

fn checked<D>(info: Adapter, result: Result<D, Failure>) -> Result<(Adapter, D), Failure> {
    match result {
        Ok(dev) => Ok((info, dev)),
        Err(mut reason) => {
            reason.detail = format!("{} — {}", info.label(), reason.detail);
            Err(reason)
        }
    }
}

// DXGI defines the preference order and the set of visible adapters. Never retry
// D3D12CreateDevice(NULL) outside that set. A restricted set stays restricted.
fn select<D>(
    candidates: impl Iterator<Item = Result<(Adapter, D), Failure>>,
    inspect_all: bool,
) -> Result<(Adapter, D), Failure> {
    let mut selected = None;
    let mut rejected = Vec::new();
    let mut unsupported = true;
    for result in candidates {
        match result {
            Ok(pair) if !inspect_all => return Ok(pair),
            Ok(pair) if selected.is_none() => selected = Some(pair),
            Ok(_) => {}
            Err(reason) => {
                if !inspect_all {
                    tracing::info!("host device: skipping adapter: {}", reason.detail);
                }
                unsupported &= reason.unsupported;
                rejected.push(reason.detail);
            }
        }
    }
    selected.ok_or_else(|| Failure {
        unsupported,
        detail: if rejected.is_empty() {
            "DXGI found no hardware adapters".to_owned()
        } else {
            rejected.join(" | ")
        },
    })
}

fn choose(inspect_all: bool) -> Result<(Adapter, ID3D12Device), Failure> {
    let adapters = enumerate()
        .map_err(|e| Failure::probe(format!("DXGI enumeration failed ({:?})", e.code())))?;
    select(adapters.into_iter().filter_map(|a| inspect(a, !inspect_all)), inspect_all)
}

/// Query all visible hardware for the dashboard. Release the temporary devices
/// here. Do not initialize HOST, queues, PIX, MFG or any shader caches.
pub fn preflight() -> Result<Adapter, String> {
    choose(true)
        .map(|(adapter, _)| adapter)
        .map_err(|e| e.detail)
}

pub(super) fn create_host_device() -> windows::core::Result<ID3D12Device> {
    match choose(false) {
        Ok((adapter, device)) => {
            // The description belongs to the adapter passed to D3D12CreateDevice.
            crate::queues::configure_async(native_amd(adapter.vendor, &adapter.name, on_wine()));
            crate::mfg::set_device_adapter(adapter.luid);
            tracing::info!(adapter = %adapter.name, vendor = format_args!("{:#06x}", adapter.vendor),
                vram_mb = adapter.vram_bytes >> 20, "host device: selected high-performance adapter");
            Ok(device)
        }
        Err(failure) => {
            let detail = &failure.detail;
            let prefix = if failure.unsupported {
                REFUSAL
            } else {
                PROBE_FAILED
            };
            let wine = if on_wine() { WINE_SHADER_CAPS } else { "" };
            tracing::error!("{prefix}{detail}{wine} {SUPPORT}");
            if cfg!(test) {
                // Unit tests also run on hosts without D3D12, including in non-unwinding callbacks.
                return Err(windows::core::Error::new(DXGI_ERROR_UNSUPPORTED, detail));
            }
            std::process::exit(failure.exit_code());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const READY: Features = Features {
        barycentrics: Some(true),
        dxr: Some(D3D12_RAYTRACING_TIER_1_1.0),
        mesh: Some(D3D12_MESH_SHADER_TIER_1.0),
        model: Some(D3D_SHADER_MODEL_6_6.0),
        enhanced: Some(true),
    };

    fn gpu(name: &str, caps: Features) -> Result<(Adapter, ()), Failure> {
        let adapter = Adapter {
            name: name.into(),
            vendor: 0x8086,
            luid: Default::default(),
            vram_bytes: 4096 << 20,
            driver: Some(0x0001_0002_0003_0004),
        };
        checked(adapter, caps.check())
    }

    #[test]
    fn only_a_native_amd_runtime_without_an_override_enables_automatic_dred() {
        assert!(native_amd(0x1002, "AMD Radeon RX 9060 XT", false));
        assert!(!native_amd(0x1002, "AMD Radeon RX 9060 XT", true));
        assert!(!native_amd(0x1002, "NVIDIA GeForce RTX 4080", false));
        assert!(!native_amd(0x10de, "NVIDIA GeForce RTX 4080", false));
        assert!(!native_amd(0x8086, "Intel", false));
        assert!(auto_dred(true, true, false));
        assert!(!auto_dred(false, true, false));
        assert!(!auto_dred(true, false, false));
        assert!(!auto_dred(true, true, true));
    }

    #[test]
    fn launcher_and_host_prefer_the_first_fully_compatible_adapter() {
        for all in [true, false] {
            let cards = [
                gpu(
                    "Integrated",
                    Features {
                        barycentrics: Some(false),
                        ..READY
                    },
                ),
                gpu("Discrete", READY),
                gpu("Other", READY),
            ];
            let (card, ()) = select(cards.into_iter(), all).unwrap();
            assert_eq!(card.name, "Discrete");
        }
    }

    #[test]
    fn unsupported_hardware_reports_every_card_and_each_missing_feature() {
        for all in [true, false] {
            let cards = [
                gpu(
                    "Integrated",
                    Features {
                        barycentrics: Some(false),
                        enhanced: Some(false),
                        ..READY
                    },
                ),
                gpu(
                    "Discrete",
                    Features {
                        dxr: Some(D3D12_RAYTRACING_TIER_1_0.0),
                        mesh: Some(D3D12_MESH_SHADER_TIER_NOT_SUPPORTED.0),
                        model: Some(D3D_SHADER_MODEL_6_5.0),
                        ..READY
                    },
                ),
            ];
            let reason = select(cards.into_iter(), all).unwrap_err();
            assert_eq!(reason.exit_code(), 78);
            let (first, second) = reason.detail.split_once(" | ").unwrap();
            for text in [
                "Integrated",
                "4096 MiB VRAM",
                "driver 1.2.3.4",
                "SV_Barycentrics=false",
                "EnhancedBarriers=false",
            ] {
                assert!(first.contains(text), "{first}");
            }
            for text in [
                "Discrete",
                "DXR 1.0 (requires 1.1)",
                "Mesh Shader Tier 1",
                "SM 6.5 (requires 6.6)",
            ] {
                assert!(second.contains(text), "{second}");
            }
            assert!(!second.contains("SV_Barycentrics"));
        }
    }

    #[test]
    fn each_requirement_alone_is_mandatory_even_if_its_query_fails() {
        for caps in [
            Features {
                barycentrics: Some(false),
                ..READY
            },
            Features {
                dxr: Some(0),
                ..READY
            },
            Features {
                dxr: Some(10),
                ..READY
            },
            Features {
                mesh: Some(0),
                ..READY
            },
            Features {
                model: Some(0x65),
                ..READY
            },
            Features {
                enhanced: Some(false),
                ..READY
            },
            Features {
                barycentrics: None,
                ..READY
            },
            Features { dxr: None, ..READY },
            Features {
                mesh: None,
                ..READY
            },
            Features {
                model: None,
                ..READY
            },
            Features {
                enhanced: None,
                ..READY
            },
        ] {
            let only = std::iter::once(gpu("Only visible GPU", caps));
            assert!(
                select(only, false)
                    .unwrap_err()
                    .detail
                    .contains("Only visible GPU")
            );
        }
        let unknown = Features {
            barycentrics: None,
            ..READY
        }
        .check()
        .unwrap_err();
        assert_eq!(unknown.exit_code(), 1);
        assert_eq!(unknown.detail, "SV_Barycentrics query failed");
        assert!(
            Features {
                dxr: Some(12),
                model: Some(0x67),
                ..READY
            }
            .check()
            .is_ok()
        );
    }

    #[test]
    fn creation_errors_do_not_mask_a_compatible_device_or_cause_a_default_retry() {
        let cards = [
            Err(Failure::probe("adapter 0 creation failed")),
            gpu("Second", READY),
        ];
        assert_eq!(select(cards.into_iter(), false).unwrap().0.name, "Second");
        assert!(
            select::<()>(std::iter::empty(), true)
                .unwrap_err()
                .detail
                .contains("no hardware")
        );
        let mixed = [
            gpu(
                "No hardware DXR",
                Features {
                    dxr: Some(0),
                    ..READY
                },
            ),
            Err(Failure::probe("Other device creation failed")),
        ];
        assert_eq!(select(mixed.into_iter(), false).unwrap_err().exit_code(), 1);
        let mut count = 0;
        let choices = (0..3).map(|_| {
            count += 1;
            gpu("Ready", READY)
        });
        select(choices, false).unwrap();
        assert_eq!(count, 1);
    }

    #[test]
    fn scheduling_counts_as_on_only_while_it_runs() {
        for (caps, on) in [(0b000, false), (0b001, false), (0b101, false), (0b011, true), (0b111, true)] {
            assert_eq!(super::scheduling_enabled(caps), on, "{caps:#b}");
        }
    }

    #[test]
    #[ignore = "requires a compatible physical D3D12 adapter"]
    fn the_graphics_kernel_says_whether_the_card_schedules() {
        let card = preflight().expect("dashboard probe");
        let on = card.hardware_scheduling();
        println!("{}: hardware scheduling {on:?}", card.label());
        assert!(on.is_some(), "no answer from a WDDM 2.7 driver");
    }

    #[test]
    #[ignore = "requires a compatible physical D3D12 adapter"]
    fn preflight_and_runtime_choose_the_same_physical_gpu() {
        use std::time::Instant;
        let start = Instant::now();
        let card = preflight().expect("dashboard probe");
        let probe = start.elapsed();
        let start = Instant::now();
        let (selected, device) = choose(false).expect("runtime probe");
        assert_eq!(card.label(), selected.label());
        // SAFETY: query DXGI for the actual device selected by D3D12.
        let desc = unsafe {
            CreateDXGIFactory1::<IDXGIFactory4>()
                .unwrap()
                .EnumAdapterByLuid::<IDXGIAdapter1>(device.GetAdapterLuid())
                .unwrap()
                .GetDesc1()
                .unwrap()
        };
        assert_eq!(desc.AdapterLuid, card.luid);
        assert_eq!(desc.VendorId, card.vendor);
        assert_eq!(desc.DedicatedVideoMemory as u64, card.vram_bytes);
        println!(
            "{} / dashboard {:?}, runtime {:?}",
            card.label(),
            probe,
            start.elapsed()
        );
    }
}
