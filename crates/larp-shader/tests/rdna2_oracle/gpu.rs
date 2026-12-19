// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! SM 6.6 D3D12 compute runner for the Legend RDNA 2 differential oracle.
//!
//! Translates a [`NativeProgram`] through `larp-shader`'s public pipeline
//! (`ir::build` -> `structure` -> `resource` -> `io` -> `emit::emit`), validates
//! the emitted DXIL when `dxil.dll` is present, dispatches it on the host GPU
//! (configuring `set_host_max_wave` / `set_host_nvidia` from the live adapter),
//! and reads back all per-lane output dwords.

#![allow(dead_code)]

use std::sync::Mutex;

use larp_shader::dxbc::{Container, FourCC};
use larp_shader::emit::{self, HostShader, validator};
use larp_shader::native::{NativeProgram, RootType};
use larp_shader::{io, ir, resource, structure};

use super::asm::{OUTPUT_BASE_BYTES, RAW_BUFFER_BYTES, SHARED_VIEW};

/// Serializes GPU device/translation runs so global translator wave settings
/// (`set_host_max_wave`, `set_host_nvidia`) never race across test threads.
static ORACLE_GPU_LOCK: Mutex<()> = Mutex::new(());

/// Bytes of the table list bound for `s4`.
const TABLE_BYTES: u64 = 1 << 16;
/// The heap slot of the constant buffer that repeats the uniforms.
const SHARED_SLOT: u32 = 17;

#[derive(Debug, Clone)]
pub struct GpuRunOutput {
    pub adapter_name: String,
    pub vendor_id: u32,
    pub is_warp: bool,
    pub wave_lane_count_min: u32,
    pub wave_lane_count_max: u32,
    pub emitted_wave_size: Option<u32>,
    pub dxil_bytes: usize,
    /// `Some(outputs)` when executed on the GPU; `None` strictly when the open
    /// adapter is WARP and `emitted_wave_size` lies outside
    /// `[wave_lane_count_min..=wave_lane_count_max]`.
    pub outputs: Option<Vec<[u32; 4]>>,
}

/// Reads the required `[WaveSize(n)]` encoded in the DXIL container's `PSV0`
/// runtime-info header (`min_wave_lane_count` / `max_wave_lane_count` at bytes
/// `20..28`), returning `None` if unconstrained.
pub fn emitted_wave_size(dxil: &[u8]) -> Option<u32> {
    let container = Container::parse(dxil).ok()?;
    let psv = container.part(FourCC::PSV0)?;
    if psv.data.len() < 28 {
        return None;
    }
    let info_size = u32::from_le_bytes(psv.data[0..4].try_into().ok()?);
    if info_size < 24 {
        return None;
    }
    let min = u32::from_le_bytes(psv.data[20..24].try_into().ok()?);
    let max = u32::from_le_bytes(psv.data[24..28].try_into().ok()?);
    (min != 0 && min == max).then_some(min)
}

/// Translates `native` for the given host wave configuration and validates DXIL
/// whenever `dxil.dll` is available (or fails hard if `LARP_DXIL` is broken).
pub fn translate_and_validate(
    native: &NativeProgram,
    host_max_wave: u32,
    host_nvidia: bool,
) -> Result<HostShader, String> {
    emit::set_host_max_wave(host_max_wave);
    emit::set_host_nvidia(host_nvidia);

    let p = ir::build(&native.code, native.wave64, native.vgprs)
        .map_err(|e| format!("ir::build: {e}"))?;
    let st = structure::structure(&p).map_err(|e| format!("structure: {e}"))?;
    let res = resource::track(&p, &native.layout, native.stage, Some(&st))
        .map_err(|e| format!("resource::track: {e}"))?;
    let io_info = io::raise(&p, native).map_err(|e| format!("io::raise: {e}"))?;
    let empty = Container {
        digest: [0; 16],
        version: (0, 0),
        size: 0,
        parts: Vec::new(),
        raw: &[],
    };
    let shader = emit::emit(&empty, native, &p, &st, &io_info, &res)
        .map_err(|e| format!("emit::emit: {e}"))?;

    match validator::Validator::load(validator::Validator::default_path().as_deref()) {
        Ok(mut v) => {
            let mut copy = shader.dxil.clone();
            v.validate(&mut copy)
                .map_err(|e| format!("DXIL validation failed: {e}"))?;
        }
        Err(e) => {
            if std::env::var_os("LARP_DXIL").is_some() {
                return Err(format!("LARP_DXIL set but validator failed to load: {e}"));
            }
        }
    }
    Ok(shader)
}

#[cfg(windows)]
pub fn run_on_gpu(
    native: &NativeProgram,
    lanes: usize,
    output_dwords: usize,
    uniforms: [u32; 4],
    lane_inputs: &[[u32; 4]],
) -> Result<GpuRunOutput, String> {
    use windows::Win32::Graphics::Direct3D12::*;
    use windows::Win32::Graphics::Dxgi::Common::*;
    use windows::Win32::Graphics::Dxgi::*;
    use windows::core::Interface;

    let _guard = ORACLE_GPU_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    let err = |e: windows::core::Error| e.message().to_string();

    // SAFETY: valid D3D12/DXGI API calls; resources outlive command list execution.
    unsafe {
        let checked = std::env::var_os("LARP_D3D12_DEBUG").is_some();
        if checked {
            let mut debug: Option<ID3D12Debug> = None;
            D3D12GetDebugInterface(&mut debug).map_err(err)?;
            debug.ok_or("no D3D12 debug layer")?.EnableDebugLayer();
        }

        let factory: IDXGIFactory4 =
            CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).map_err(err)?;
        let dev = open_sm66_device(&factory)?;
        let device = &dev.device;

        let shader = translate_and_validate(native, dev.wave_lane_count_max, dev.vendor_id == 0x10DE)?;
        let required_wave = emitted_wave_size(&shader.dxil);

        // Strictly WARP-only guard: WARP supports narrow software waves (e.g.
        // 4..16) and rejects DXIL `[WaveSize(32/64)]` with E_INVALIDARG. On
        // any hardware adapter (`!dev.is_warp`), never skip — fail hard if
        // CreateComputePipelineState rejects the shader.
        if dev.is_warp
            && let Some(req) = required_wave
            && (req < dev.wave_lane_count_min || req > dev.wave_lane_count_max)
        {
            return Ok(GpuRunOutput {
                adapter_name: dev.adapter_name,
                vendor_id: dev.vendor_id,
                is_warp: true,
                wave_lane_count_min: dev.wave_lane_count_min,
                wave_lane_count_max: dev.wave_lane_count_max,
                emitted_wave_size: required_wave,
                dxil_bytes: shader.dxil.len(),
                outputs: None,
            });
        }

        let (root, pso) = create_compute_pipeline(device, &shader)?;

        let queue: ID3D12CommandQueue = device
            .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                ..Default::default()
            })
            .map_err(err)?;
        let alloc: ID3D12CommandAllocator = device
            .CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT)
            .map_err(err)?;
        let list: ID3D12GraphicsCommandList = device
            .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None)
            .map_err(err)?;

        let upload = make_buffer(
            device,
            RAW_BUFFER_BYTES as u64,
            D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ,
        )?;
        let target = make_buffer(
            device,
            RAW_BUFFER_BYTES as u64,
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_COPY_DEST,
        )?;
        let zeros = make_buffer(
            device,
            1 << 16,
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_COMMON,
        )?;
        let readback = make_buffer(
            device,
            RAW_BUFFER_BYTES as u64,
            D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST,
        )?;

        // Populate initial input buffer + 0xCDCD_CDCD output sentinels.
        let mut init_bytes = vec![0u8; RAW_BUFFER_BYTES];
        for (lane, words) in lane_inputs.iter().enumerate() {
            let base = lane * 16;
            for (k, &w) in words.iter().enumerate() {
                init_bytes[base + 4 * k..base + 4 * (k + 1)].copy_from_slice(&w.to_le_bytes());
            }
        }
        let out_base = usize::from(OUTPUT_BASE_BYTES);
        for off in (out_base..out_base + lanes * 16).step_by(4) {
            init_bytes[off..off + 4].copy_from_slice(&0xCDCD_CDCD_u32.to_le_bytes());
        }
        {
            let mut ptr = std::ptr::null_mut();
            upload.Map(0, None, Some(&mut ptr)).map_err(err)?;
            std::ptr::copy_nonoverlapping(init_bytes.as_ptr(), ptr.cast::<u8>(), RAW_BUFFER_BYTES);
            upload.Unmap(0, None);
        }

        // Our table list (`SLOT_TABLES`): a heap slot for each 32 bytes of the console's table,
        // 0 (the raw buffer) but for the constant buffer of `SHARED_VIEW`.
        let tables = make_buffer(
            device,
            TABLE_BYTES,
            D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ,
        )?;
        {
            let mut ptr = std::ptr::null_mut();
            tables.Map(0, None, Some(&mut ptr)).map_err(err)?;
            let ptr = ptr.cast::<u8>();
            std::ptr::write_bytes(ptr, 0, TABLE_BYTES as usize);
            ptr.add(SHARED_VIEW as usize / 8).cast::<u32>().write(SHARED_SLOT);
            tables.Unmap(0, None);
        }
        let shared = make_buffer(
            device,
            TABLE_BYTES,
            D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ,
        )?;
        {
            let mut ptr = std::ptr::null_mut();
            shared.Map(0, None, Some(&mut ptr)).map_err(err)?;
            ptr.cast::<[u32; 4]>().write(uniforms);
            shared.Unmap(0, None);
        }

        // Shader-visible CBV/SRV/UAV descriptor heap: slot 0..15 hold the raw UAV of `target`,
        // slot 16 the raw view of `tables`, slot 17 that of `shared` (the
        // translation reads a table's constant views as raw bytes).
        let heap: ID3D12DescriptorHeap = device
            .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                NumDescriptors: 18,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                NodeMask: 0,
            })
            .map_err(err)?;
        let uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
            Format: DXGI_FORMAT_R32_TYPELESS,
            ViewDimension: D3D12_UAV_DIMENSION_BUFFER,
            Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 {
                Buffer: D3D12_BUFFER_UAV {
                    FirstElement: 0,
                    NumElements: (RAW_BUFFER_BYTES / 4) as u32,
                    Flags: D3D12_BUFFER_UAV_FLAG_RAW,
                    ..Default::default()
                },
            },
        };
        let step =
            device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) as usize;
        let cpu = heap.GetCPUDescriptorHandleForHeapStart();
        for k in 0..16 {
            let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + k * step };
            device.CreateUnorderedAccessView(&target, None, Some(&uav), at);
        }
        let srv = D3D12_SHADER_RESOURCE_VIEW_DESC {
            Format: DXGI_FORMAT_R32_TYPELESS,
            ViewDimension: D3D12_SRV_DIMENSION_BUFFER,
            Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                Buffer: D3D12_BUFFER_SRV {
                    FirstElement: 0,
                    NumElements: (TABLE_BYTES / 4) as u32,
                    StructureByteStride: 0,
                    Flags: D3D12_BUFFER_SRV_FLAG_RAW,
                },
            },
        };
        let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + 16 * step };
        device.CreateShaderResourceView(&tables, Some(&srv), at);
        let at = D3D12_CPU_DESCRIPTOR_HANDLE { ptr: cpu.ptr + SHARED_SLOT as usize * step };
        device.CreateShaderResourceView(&shared, Some(&srv), at);
        let tables_view = D3D12_GPU_DESCRIPTOR_HANDLE {
            ptr: heap.GetGPUDescriptorHandleForHeapStart().ptr + 16 * step as u64,
        };

        // Upload initial raw buffer contents -> transition to UAV -> dispatch -> readback.
        list.CopyBufferRegion(&target, 0, &upload, 0, RAW_BUFFER_BYTES as u64);
        list.ResourceBarrier(&[transition(
            &target,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        )]);

        // The root signature requests both directly indexed heaps. Both
        // must be bound before SetComputeRootSignature, even for these
        // buffer-only kernels that never sample a texture.
        let samplers: ID3D12DescriptorHeap = device
            .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                NumDescriptors: 1,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                NodeMask: 0,
            })
            .map_err(err)?;
        list.SetDescriptorHeaps(&[Some(heap.clone()), Some(samplers.clone())]);
        list.SetComputeRootSignature(&root);
        list.SetPipelineState(&pso);

        // Bind root descriptors in sorted `(slot, kind)` order matching `create_compute_pipeline`.
        let mut views: Vec<(u8, u8)> = shader
            .root_cbvs
            .iter()
            .map(|&r| (r, 0))
            .chain(shader.root_srvs.iter().map(|&r| (r, 1)))
            .chain(shader.root_uavs.iter().map(|&r| (r, 2)))
            .collect();
        views.sort_unstable();
        views.dedup();
        let zero_va = zeros.GetGPUVirtualAddress();
        let mut scratch = Vec::new();
        for (k, &(slot, kind)) in views.iter().enumerate() {
            let param = 1 + k as u32;
            match kind {
                1 if slot == emit::SLOT_TABLES => list.SetComputeRootDescriptorTable(param, tables_view),
                0 => list.SetComputeRootConstantBufferView(param, zero_va),
                1 => list.SetComputeRootShaderResourceView(param, zero_va),
                _ => {
                    let b = make_buffer(
                        device,
                        1 << 16,
                        D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    )?;
                    list.SetComputeRootUnorderedAccessView(param, b.GetGPUVirtualAddress());
                    scratch.push(b);
                }
            }
        }

        let ud_len = shader.user_data_dwords().max(1) as usize;
        let mut ud = vec![0u32; ud_len];
        for u in &shader.user_data {
            ud[u.index as usize] = match (u.root, u.slot) {
                (RootType::Constants, 0) => uniforms[u.dword as usize],
                (RootType::Table, 1) => 0,
                (RootType::Other(emit::USER_ZERO), 0) => 0,
                other => return Err(format!("unexpected user data entry {other:?}")),
            };
        }
        list.SetComputeRoot32BitConstants(0, ud.len() as u32, ud.as_ptr().cast(), 0);
        list.Dispatch(1, 1, 1);

        list.ResourceBarrier(&[transition(
            &target,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
        )]);
        list.CopyBufferRegion(&readback, 0, &target, 0, RAW_BUFFER_BYTES as u64);
        list.Close().map_err(err)?;

        queue.ExecuteCommandLists(&[Some(list.cast().map_err(err)?)]);
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).map_err(err)?;
        queue.Signal(&fence, 1).map_err(err)?;
        let start = std::time::Instant::now();
        while fence.GetCompletedValue() < 1 {
            if let Err(e) = device.GetDeviceRemovedReason() {
                return Err(format!("D3D12 device removed: {e}"));
            }
            if start.elapsed().as_secs() > 30 {
                return Err("GPU dispatch timed out after 30s".to_owned());
            }
            std::thread::yield_now();
        }

        let mut ptr = std::ptr::null_mut();
        readback.Map(0, None, Some(&mut ptr)).map_err(err)?;
        let raw = std::slice::from_raw_parts(ptr.cast::<u8>(), RAW_BUFFER_BYTES).to_vec();
        readback.Unmap(0, None);

        // An explicitly requested debug run must actually have an info
        // queue. Include creation, recording and execution through readback.
        if checked {
            device.GetDeviceRemovedReason().map_err(err)?;
            let info: ID3D12InfoQueue = device.cast().map_err(err)?;
            if info.GetNumMessagesDiscardedByMessageCountLimit() != 0 {
                return Err("D3D12 message queue overflow".into());
            }
            let mut errors = Vec::new();
            for index in 0..info.GetNumStoredMessagesAllowedByRetrievalFilter() {
                let mut bytes = 0;
                info.GetMessage(index, None, &mut bytes).map_err(err)?;
                let stride = std::mem::size_of::<D3D12_MESSAGE>();
                if bytes < stride {
                    return Err("short D3D12 message".into());
                }
                let mut storage = vec![std::mem::MaybeUninit::<D3D12_MESSAGE>::uninit(); bytes.div_ceil(stride)];
                let msg = storage.as_mut_ptr().cast::<D3D12_MESSAGE>();
                info.GetMessage(index, Some(msg), &mut bytes).map_err(err)?;
                if (*msg).Severity.0 <= D3D12_MESSAGE_SEVERITY_ERROR.0 {
                    errors.push((*msg).ID.0);
                }
            }
            if !errors.is_empty() {
                return Err(format!("D3D12 error IDs: {errors:?}"));
            }
            eprintln!("oracle D3D12 info queue checked, 0 errors");
        }
        let mut outputs = vec![[0u32; 4]; lanes];
        for (lane, slot) in outputs.iter_mut().enumerate() {
            for k in 0..output_dwords {
                let off = out_base + lane * 16 + 4 * k;
                slot[k] = u32::from_le_bytes(raw[off..off + 4].try_into().unwrap());
            }
        }

        Ok(GpuRunOutput {
            adapter_name: dev.adapter_name,
            vendor_id: dev.vendor_id,
            is_warp: dev.is_warp,
            wave_lane_count_min: dev.wave_lane_count_min,
            wave_lane_count_max: dev.wave_lane_count_max,
            emitted_wave_size: required_wave,
            dxil_bytes: shader.dxil.len(),
            outputs: Some(outputs),
        })
    }
}

#[cfg(windows)]
struct OpenedDevice {
    device: windows::Win32::Graphics::Direct3D12::ID3D12Device,
    adapter_name: String,
    vendor_id: u32,
    is_warp: bool,
    wave_lane_count_min: u32,
    wave_lane_count_max: u32,
}

#[cfg(windows)]
unsafe fn open_sm66_device(
    factory: &windows::Win32::Graphics::Dxgi::IDXGIFactory4,
) -> Result<OpenedDevice, String> {
    use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
    use windows::Win32::Graphics::Direct3D12::*;
    use windows::Win32::Graphics::Dxgi::*;

    let err = |e: windows::core::Error| e.message().to_string();
    let mut reasons = Vec::new();

    for (label, warp) in [("hardware", false), ("warp", true)] {
        let mut device: Option<ID3D12Device> = None;
        let create_res = if warp {
            match unsafe { factory.EnumWarpAdapter::<IDXGIAdapter>() } {
                Ok(adapter) => unsafe {
                    D3D12CreateDevice(&adapter, D3D_FEATURE_LEVEL_12_0, &mut device)
                },
                Err(e) => {
                    reasons.push(format!("{label}: {}", err(e)));
                    continue;
                }
            }
        } else {
            unsafe { D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device) }
        };
        if let Err(e) = create_res {
            reasons.push(format!("{label}: {}", err(e)));
            continue;
        }
        let Some(device) = device else {
            reasons.push(format!("{label}: no device"));
            continue;
        };

        let desc = unsafe {
            factory
                .EnumAdapterByLuid::<IDXGIAdapter1>(device.GetAdapterLuid())
                .and_then(|a| a.GetDesc1())
                .ok()
        };
        let is_software = desc.as_ref().is_some_and(|d| {
            (d.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32) != 0)
                || (d.VendorId == 0x1414 && d.DeviceId == 0x8C)
        });
        if !warp && is_software {
            reasons.push("hardware: default adapter is software (WARP)".to_owned());
            continue;
        }

        let mut sm = D3D12_FEATURE_DATA_SHADER_MODEL {
            HighestShaderModel: D3D_SHADER_MODEL_6_6,
        };
        if let Err(e) = unsafe {
            device.CheckFeatureSupport(
                D3D12_FEATURE_SHADER_MODEL,
                (&raw mut sm).cast(),
                size_of_val(&sm) as u32,
            )
        } {
            reasons.push(format!("{label}: {}", err(e)));
            continue;
        }
        if sm.HighestShaderModel.0 < D3D_SHADER_MODEL_6_6.0 {
            reasons.push(format!("{label}: SM {:#x} only", sm.HighestShaderModel.0));
            continue;
        }

        // Read WaveLaneCountMin/Max faithfully without clamping `< 32` to 32.
        let mut opts1 = D3D12_FEATURE_DATA_D3D12_OPTIONS1::default();
        if let Err(e) = unsafe {
            device.CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS1,
                (&raw mut opts1).cast(),
                size_of_val(&opts1) as u32,
            )
        } {
            reasons.push(format!("{label}: D3D12_OPTIONS1 failed ({})", err(e)));
            continue;
        }

        let (adapter_name, vendor_id) = desc
            .map(|d| {
                let end = d
                    .Description
                    .iter()
                    .position(|&c| c == 0)
                    .unwrap_or(d.Description.len());
                (String::from_utf16_lossy(&d.Description[..end]), d.VendorId)
            })
            .unwrap_or_else(|| (label.to_owned(), 0));

        return Ok(OpenedDevice {
            device,
            adapter_name,
            vendor_id,
            is_warp: warp || is_software,
            wave_lane_count_min: opts1.WaveLaneCountMin,
            wave_lane_count_max: opts1.WaveLaneCountMax,
        });
    }

    Err(format!(
        "no SM 6.6 D3D12 device available ({})",
        reasons.join("; ")
    ))
}

#[cfg(windows)]
unsafe fn create_compute_pipeline(
    device: &windows::Win32::Graphics::Direct3D12::ID3D12Device,
    shader: &HostShader,
) -> Result<
    (
        windows::Win32::Graphics::Direct3D12::ID3D12RootSignature,
        windows::Win32::Graphics::Direct3D12::ID3D12PipelineState,
    ),
    String,
> {
    use windows::Win32::Graphics::Direct3D::*;
    use windows::Win32::Graphics::Direct3D12::*;

    let err = |e: windows::core::Error| e.message().to_string();

    let mut params = vec![D3D12_ROOT_PARAMETER1 {
        ParameterType: D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
        Anonymous: D3D12_ROOT_PARAMETER1_0 {
            Constants: D3D12_ROOT_CONSTANTS {
                ShaderRegister: 0,
                RegisterSpace: emit::USER_DATA_SPACE,
                Num32BitValues: shader.user_data_dwords().max(1),
            },
        },
        ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
    }];

    let mut views: Vec<(u8, u8)> = shader
        .root_cbvs
        .iter()
        .map(|&r| (r, 0))
        .chain(shader.root_srvs.iter().map(|&r| (r, 1)))
        .chain(shader.root_uavs.iter().map(|&r| (r, 2)))
        .collect();
    views.sort_unstable();
    views.dedup();
    // As the layer binds it (`larp-gpu`, pipeline/host.rs): a one-view table, not a root
    // descriptor. NVIDIA's compiler treats values read through the two differently.
    let table = D3D12_DESCRIPTOR_RANGE1 {
        RangeType: D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
        NumDescriptors: 1,
        BaseShaderRegister: u32::from(emit::SLOT_TABLES),
        RegisterSpace: emit::ROOT_CBV_SPACE,
        Flags: D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
            | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
        OffsetInDescriptorsFromTableStart: 0,
    };
    for (slot, kind) in views {
        if (slot, kind) == (emit::SLOT_TABLES, 1) {
            params.push(D3D12_ROOT_PARAMETER1 {
                ParameterType: D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                Anonymous: D3D12_ROOT_PARAMETER1_0 {
                    DescriptorTable: D3D12_ROOT_DESCRIPTOR_TABLE1 {
                        NumDescriptorRanges: 1,
                        pDescriptorRanges: &table,
                    },
                },
                ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
            });
            continue;
        }
        params.push(D3D12_ROOT_PARAMETER1 {
            ParameterType: match kind {
                1 => D3D12_ROOT_PARAMETER_TYPE_SRV,
                2 => D3D12_ROOT_PARAMETER_TYPE_UAV,
                _ => D3D12_ROOT_PARAMETER_TYPE_CBV,
            },
            Anonymous: D3D12_ROOT_PARAMETER1_0 {
                Descriptor: D3D12_ROOT_DESCRIPTOR1 {
                    ShaderRegister: u32::from(slot),
                    RegisterSpace: emit::ROOT_CBV_SPACE,
                    Flags: D3D12_ROOT_DESCRIPTOR_FLAG_NONE,
                },
            },
            ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
        });
    }

    let desc = D3D12_VERSIONED_ROOT_SIGNATURE_DESC {
        Version: D3D_ROOT_SIGNATURE_VERSION_1_1,
        Anonymous: D3D12_VERSIONED_ROOT_SIGNATURE_DESC_0 {
            Desc_1_1: D3D12_ROOT_SIGNATURE_DESC1 {
                NumParameters: params.len() as u32,
                pParameters: params.as_ptr(),
                NumStaticSamplers: 0,
                pStaticSamplers: std::ptr::null(),
                Flags: D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
                    | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED,
            },
        },
    };
    let mut blob = None;
    let mut error = None;
    unsafe { D3D12SerializeVersionedRootSignature(&desc, &mut blob, Some(&mut error)) }
        .map_err(err)?;
    let blob: ID3DBlob = blob.ok_or("no serialized root signature blob")?;
    let bytes = unsafe {
        std::slice::from_raw_parts(blob.GetBufferPointer().cast::<u8>(), blob.GetBufferSize())
    };
    let root: ID3D12RootSignature = unsafe { device.CreateRootSignature(0, bytes) }.map_err(err)?;

    let pso_desc = D3D12_COMPUTE_PIPELINE_STATE_DESC {
        // SAFETY: borrowed pointer not released by descriptor.
        pRootSignature: unsafe { std::mem::transmute_copy(&root) },
        CS: D3D12_SHADER_BYTECODE {
            pShaderBytecode: shader.dxil.as_ptr().cast(),
            BytecodeLength: shader.dxil.len(),
        },
        ..Default::default()
    };
    let pso = unsafe { device.CreateComputePipelineState(&pso_desc) }.map_err(err)?;
    Ok((root, pso))
}

#[cfg(windows)]
unsafe fn make_buffer(
    device: &windows::Win32::Graphics::Direct3D12::ID3D12Device,
    bytes: u64,
    heap: windows::Win32::Graphics::Direct3D12::D3D12_HEAP_TYPE,
    state: windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_STATES,
) -> Result<windows::Win32::Graphics::Direct3D12::ID3D12Resource, String> {
    use windows::Win32::Graphics::Direct3D12::*;
    use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;

    let props = D3D12_HEAP_PROPERTIES { Type: heap, ..Default::default() };
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: bytes,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: if heap == D3D12_HEAP_TYPE_DEFAULT {
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
        } else {
            D3D12_RESOURCE_FLAG_NONE
        },
        ..Default::default()
    };
    let mut r: Option<ID3D12Resource> = None;
    unsafe { device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut r) }
        .map_err(|e| e.message().to_string())?;
    r.ok_or_else(|| "CreateCommittedResource returned None".to_owned())
}

#[cfg(windows)]
fn transition(
    r: &windows::Win32::Graphics::Direct3D12::ID3D12Resource,
    from: windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_STATES,
    to: windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_STATES,
) -> windows::Win32::Graphics::Direct3D12::D3D12_RESOURCE_BARRIER {
    use windows::Win32::Graphics::Direct3D12::*;

    D3D12_RESOURCE_BARRIER {
        Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
        Anonymous: D3D12_RESOURCE_BARRIER_0 {
            Transition: std::mem::ManuallyDrop::new(D3D12_RESOURCE_TRANSITION_BARRIER {
                // SAFETY: borrowed pointer outlived by command list execution.
                pResource: unsafe { std::mem::transmute_copy(r) },
                Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                StateBefore: from,
                StateAfter: to,
            }),
        },
    }
}
