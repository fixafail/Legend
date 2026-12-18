//! Host D3D12 checks for emitted shaders: pipeline creation.

use std::ffi::CString;

use windows::Win32::Graphics::Direct3D::*;
use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;
use windows::Win32::Graphics::Dxgi::*;
use windows::core::{Interface, PCSTR};

use super::HostShader;
use super::container::SigElement;
use crate::dxbc::{Container, FourCC};

pub struct Host {
    pub device: ID3D12Device,
}

/// Serialises GPU/WARP shader tests across modules (concurrent WARP devices
/// can crash the test process).
#[cfg(test)]
pub(crate) static GPU_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

/// What the stage declares that a pipeline must match.
fn sig(dxil: &[u8], fourcc: FourCC) -> Result<Vec<SigElement>, String> {
    let c = Container::parse(dxil).map_err(|e| e.to_string())?;
    match c.part(fourcc) {
        Some(p) => super::signature(p.data).map_err(|e| e.to_string()),
        None => Ok(Vec::new()),
    }
}

fn format(e: &SigElement) -> DXGI_FORMAT {
    let i = usize::from(e.cols.clamp(1, 4)) - 1;
    match e.comp {
        9 => [
            DXGI_FORMAT_R32_FLOAT,
            DXGI_FORMAT_R32G32_FLOAT,
            DXGI_FORMAT_R32G32B32_FLOAT,
            DXGI_FORMAT_R32G32B32A32_FLOAT,
        ][i],
        4 => [
            DXGI_FORMAT_R32_SINT,
            DXGI_FORMAT_R32G32_SINT,
            DXGI_FORMAT_R32G32B32_SINT,
            DXGI_FORMAT_R32G32B32A32_SINT,
        ][i],
        _ => [
            DXGI_FORMAT_R32_UINT,
            DXGI_FORMAT_R32G32_UINT,
            DXGI_FORMAT_R32G32B32_UINT,
            DXGI_FORMAT_R32G32B32A32_UINT,
        ][i],
    }
}

fn target_format(e: &SigElement) -> DXGI_FORMAT {
    match e.comp {
        9 => DXGI_FORMAT_R32G32B32A32_FLOAT,
        4 => DXGI_FORMAT_R32G32B32A32_SINT,
        _ => DXGI_FORMAT_R32G32B32A32_UINT,
    }
}

fn err(e: windows::core::Error) -> String {
    e.message().to_string()
}

impl Host {
    /// The default adapter, or WARP with `LARP_WARP=1`.
    pub fn new() -> Result<Self, String> {
        let warp = std::env::var("LARP_WARP").is_ok_and(|v| v == "1");
        // SAFETY: plain D3D12/DXGI calls with valid out pointers.
        unsafe {
            // `LARP_D3D12_DEBUG`: the debug layer, whose messages a
            // refused pipeline's error then carries.
            if std::env::var_os("LARP_D3D12_DEBUG").is_some() {
                let mut debug: Option<ID3D12Debug> = None;
                if D3D12GetDebugInterface(&mut debug).is_ok()
                    && let Some(debug) = debug
                {
                    debug.EnableDebugLayer();
                }
            }
            let mut device: Option<ID3D12Device> = None;
            if warp {
                let factory: IDXGIFactory4 =
                    CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).map_err(err)?;
                let adapter: IDXGIAdapter = factory.EnumWarpAdapter().map_err(err)?;
                D3D12CreateDevice(&adapter, D3D_FEATURE_LEVEL_12_0, &mut device).map_err(err)?;
            } else {
                D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).map_err(err)?;
                // A machine without a graphics card gives the software
                // adapter as its default device: that is no hardware
                // device, and is refused as where there is none.
                if let Some(made) = &device {
                    let factory: IDXGIFactory4 =
                        CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).map_err(err)?;
                    if let Ok(adapter) = factory.EnumAdapterByLuid::<IDXGIAdapter1>(made.GetAdapterLuid())
                        && let Ok(desc) = adapter.GetDesc1()
                        && (desc.Flags & 2 != 0 || (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c))
                    {
                        return Err("the default device is the software adapter".to_owned());
                    }
                }
            }
            let device = device.ok_or("no device")?;
            let mut sm = D3D12_FEATURE_DATA_SHADER_MODEL {
                HighestShaderModel: D3D_SHADER_MODEL_6_6,
            };
            device
                .CheckFeatureSupport(
                    D3D12_FEATURE_SHADER_MODEL,
                    (&raw mut sm).cast(),
                    size_of_val(&sm) as u32,
                )
                .map_err(err)?;
            if sm.HighestShaderModel.0 < D3D_SHADER_MODEL_6_6.0 {
                return Err(format!(
                    "the device supports SM {:#x} only",
                    sm.HighestShaderModel.0
                ));
            }
            Ok(Host { device })
        }
    }

    /// The root signature translated shaders expect: user data per stage
    /// at `b0`, immediate samplers per stage at `s<n>`, heaps directly
    /// indexed.
    pub fn root_signature(
        &self,
        vs: &HostShader,
        ps: &HostShader,
    ) -> Result<ID3D12RootSignature, String> {
        self.root_signature_for(&[
            (vs, D3D12_SHADER_VISIBILITY_VERTEX),
            (ps, D3D12_SHADER_VISIBILITY_PIXEL),
        ])
    }

    /// The root signature for these stages: user data of stage k is root
    /// parameter k, root views follow.
    pub fn root_signature_for(
        &self,
        stages: &[(&HostShader, D3D12_SHADER_VISIBILITY)],
    ) -> Result<ID3D12RootSignature, String> {
        let mut params: Vec<D3D12_ROOT_PARAMETER1> = stages
            .iter()
            .map(|&(s, vis)| D3D12_ROOT_PARAMETER1 {
                ParameterType: D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
                Anonymous: D3D12_ROOT_PARAMETER1_0 {
                    Constants: D3D12_ROOT_CONSTANTS {
                        ShaderRegister: 0,
                        RegisterSpace: super::USER_DATA_SPACE,
                        Num32BitValues: s.user_data_dwords().max(1),
                    },
                },
                ShaderVisibility: vis,
            })
            .collect();
        // By slot, then kind: 0 CBV, 1 SRV, 2 UAV.
        let mut views: Vec<(u8, u8)> = stages
            .iter()
            .flat_map(|(s, _)| {
                let cbvs = s.root_cbvs.iter().map(|&r| (r, 0));
                let srvs = s.root_srvs.iter().map(|&r| (r, 1));
                cbvs.chain(srvs).chain(s.root_uavs.iter().map(|&r| (r, 2)))
            })
            .collect();
        views.sort_unstable();
        views.dedup();
        for (slot, kind) in views {
            params.push(D3D12_ROOT_PARAMETER1 {
                ParameterType: match kind {
                    1 => D3D12_ROOT_PARAMETER_TYPE_SRV,
                    2 => D3D12_ROOT_PARAMETER_TYPE_UAV,
                    _ => D3D12_ROOT_PARAMETER_TYPE_CBV,
                },
                Anonymous: D3D12_ROOT_PARAMETER1_0 {
                    Descriptor: D3D12_ROOT_DESCRIPTOR1 {
                        ShaderRegister: u32::from(slot),
                        RegisterSpace: super::ROOT_CBV_SPACE,
                        Flags: D3D12_ROOT_DESCRIPTOR_FLAG_NONE,
                    },
                },
                ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
            });
        }
        let mut samplers = Vec::new();
        for &(s, vis) in stages {
            for (n, d) in s.static_samplers.iter().enumerate() {
                let [u, v, w] = d.address.map(|a| D3D12_TEXTURE_ADDRESS_MODE(a as i32));
                samplers.push(D3D12_STATIC_SAMPLER_DESC {
                    Filter: D3D12_FILTER(d.filter as i32),
                    AddressU: u,
                    AddressV: v,
                    AddressW: w,
                    MipLODBias: d.mip_lod_bias,
                    MaxAnisotropy: d.max_anisotropy,
                    ComparisonFunc: D3D12_COMPARISON_FUNC(d.comparison as i32),
                    BorderColor: D3D12_STATIC_BORDER_COLOR(d.border as i32),
                    MinLOD: d.min_lod,
                    MaxLOD: d.max_lod,
                    ShaderRegister: n as u32,
                    RegisterSpace: super::SAMPLER_SPACE,
                    ShaderVisibility: vis,
                });
            }
        }
        let desc = D3D12_VERSIONED_ROOT_SIGNATURE_DESC {
            Version: D3D_ROOT_SIGNATURE_VERSION_1_1,
            Anonymous: D3D12_VERSIONED_ROOT_SIGNATURE_DESC_0 {
                Desc_1_1: D3D12_ROOT_SIGNATURE_DESC1 {
                    NumParameters: params.len() as u32,
                    pParameters: params.as_ptr(),
                    NumStaticSamplers: samplers.len() as u32,
                    pStaticSamplers: samplers.as_ptr(),
                    Flags: D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                        | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
                        | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED,
                },
            },
        };
        // SAFETY: the description points at live arrays.
        unsafe {
            let mut blob = None;
            let mut error = None;
            D3D12SerializeVersionedRootSignature(&desc, &mut blob, Some(&mut error))
                .map_err(err)?;
            let blob: ID3DBlob = blob.ok_or("no root signature blob")?;
            let bytes = std::slice::from_raw_parts(
                blob.GetBufferPointer().cast::<u8>(),
                blob.GetBufferSize(),
            );
            let root: ID3D12RootSignature = self.device.CreateRootSignature(0, bytes).map_err(err)?;
            Ok(root)
        }
    }

    /// A compute pipeline; user data is root parameter 0.
    pub fn compute_pipeline(
        &self,
        cs: &HostShader,
    ) -> Result<(ID3D12RootSignature, ID3D12PipelineState), String> {
        let root = self.root_signature_for(&[(cs, D3D12_SHADER_VISIBILITY_ALL)])?;
        let pso = self.compute_pipeline_with(&root, &cs.dxil)?;
        Ok((root, pso))
    }

    pub fn compute_pipeline_with(
        &self,
        root: &ID3D12RootSignature,
        cs: &[u8],
    ) -> Result<ID3D12PipelineState, String> {
        let desc = D3D12_COMPUTE_PIPELINE_STATE_DESC {
            // SAFETY: a borrowed pointer the descriptor never releases.
            pRootSignature: unsafe { std::mem::transmute_copy(root) },
            CS: D3D12_SHADER_BYTECODE {
                pShaderBytecode: cs.as_ptr().cast(),
                BytecodeLength: cs.len(),
            },
            ..Default::default()
        };
        let _zone = larp_tracy::zone!("pipeline: create (compute)");
        // SAFETY: the description points at live data.
        unsafe { self.device.CreateComputePipelineState(&desc) }.map_err(|e| self.explained(e))
    }

    /// The error with the debug layer's messages since the last call, if
    /// the layer is on (`LARP_D3D12_DEBUG`).
    fn explained(&self, e: windows::core::Error) -> String {
        let mut text = err(e);
        let Ok(queue) = self.device.cast::<ID3D12InfoQueue>() else {
            return text;
        };
        // SAFETY: each message is read into a buffer of the size the queue
        // asks for, aligned for the message header.
        unsafe {
            for i in 0..queue.GetNumStoredMessages() {
                let mut len = 0usize;
                let _ = queue.GetMessage(i, None, &mut len);
                let mut buffer = vec![0u64; len.div_ceil(8)];
                let message = buffer.as_mut_ptr().cast::<D3D12_MESSAGE>();
                if queue.GetMessage(i, Some(message), &mut len).is_ok() {
                    let m = &*message;
                    let bytes = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength.saturating_sub(1));
                    text.push_str(" | ");
                    text.push_str(&String::from_utf8_lossy(bytes));
                }
            }
            queue.ClearStoredMessages();
        }
        text
    }

    /// A graphics pipeline from a vertex and a pixel shader, with float or
    /// integer 32-bit targets as the pixel shader writes them.
    pub fn pipeline(
        &self,
        vs: &HostShader,
        ps: &HostShader,
    ) -> Result<(ID3D12RootSignature, ID3D12PipelineState), String> {
        let root = self.root_signature(vs, ps)?;
        let pso = self.pipeline_with(&root, &vs.dxil, &ps.dxil)?;
        Ok((root, pso))
    }

    /// A graphics pipeline with the given root signature; vertex inputs
    /// packed in register order.
    pub fn pipeline_with(
        &self,
        root: &ID3D12RootSignature,
        vs: &[u8],
        ps: &[u8],
    ) -> Result<ID3D12PipelineState, String> {
        let inputs = sig(vs, FourCC::ISG1)?;
        let names: Vec<CString> = inputs
            .iter()
            .map(|e| CString::new(e.name.clone()).unwrap())
            .collect();
        let layout: Vec<D3D12_INPUT_ELEMENT_DESC> = inputs
            .iter()
            .zip(&names)
            .filter(|(e, _)| e.kind == 0)
            .map(|(e, n)| D3D12_INPUT_ELEMENT_DESC {
                SemanticName: PCSTR(n.as_ptr().cast()),
                SemanticIndex: e.index,
                Format: format(e),
                InputSlot: 0,
                AlignedByteOffset: D3D12_APPEND_ALIGNED_ELEMENT,
                InputSlotClass: D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
                InstanceDataStepRate: 0,
            })
            .collect();
        let outputs = sig(ps, FourCC::OSG1)?;
        let mut desc = D3D12_GRAPHICS_PIPELINE_STATE_DESC {
            // SAFETY: a borrowed pointer the descriptor never releases.
            pRootSignature: unsafe { std::mem::transmute_copy(root) },
            VS: D3D12_SHADER_BYTECODE {
                pShaderBytecode: vs.as_ptr().cast(),
                BytecodeLength: vs.len(),
            },
            PS: D3D12_SHADER_BYTECODE {
                pShaderBytecode: ps.as_ptr().cast(),
                BytecodeLength: ps.len(),
            },
            SampleMask: u32::MAX,
            RasterizerState: D3D12_RASTERIZER_DESC {
                FillMode: D3D12_FILL_MODE_SOLID,
                CullMode: D3D12_CULL_MODE_NONE,
                DepthClipEnable: true.into(),
                ..Default::default()
            },
            InputLayout: D3D12_INPUT_LAYOUT_DESC {
                pInputElementDescs: layout.as_ptr(),
                NumElements: layout.len() as u32,
            },
            PrimitiveTopologyType: D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
            SampleDesc: DXGI_SAMPLE_DESC {
                Count: 1,
                Quality: 0,
            },
            ..Default::default()
        };
        for rt in &mut desc.BlendState.RenderTarget {
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL.0 as u8;
        }
        for o in outputs.iter().filter(|o| o.kind == 16) {
            let n = o.row.unwrap_or(0) as usize;
            desc.RTVFormats[n] = target_format(o);
            desc.NumRenderTargets = desc.NumRenderTargets.max(n as u32 + 1);
        }
        if outputs.iter().any(|o| matches!(o.kind, 17..=19)) {
            desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
            desc.DepthStencilState.DepthEnable = true.into();
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        if outputs.iter().any(|o| o.kind == 20) {
            desc.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            desc.DepthStencilState.StencilEnable = true.into();
        }
        let _zone = larp_tracy::zone!("pipeline: create (graphics)");
        // SAFETY: the description points at live data.
        let pso = unsafe { self.device.CreateGraphicsPipelineState(&desc) };
        pso.map_err(err)
    }

    /// A mesh pipeline from a mesh and a pixel shader (user data of the mesh
    /// stage is root parameter 0, the pixel stage's 1).
    pub fn mesh_pipeline(
        &self,
        ms: &HostShader,
        ps: &HostShader,
    ) -> Result<(ID3D12RootSignature, ID3D12PipelineState), String> {
        let root = self.root_signature_for(&[
            (ms, D3D12_SHADER_VISIBILITY_MESH),
            (ps, D3D12_SHADER_VISIBILITY_PIXEL),
        ])?;
        let pso = self.mesh_pipeline_with(&root, &ms.dxil, &ps.dxil)?;
        Ok((root, pso))
    }

    /// A mesh pipeline with the given root signature: the pipeline-state
    /// stream form, with the targets [`Host::pipeline_with`] would use.
    pub fn mesh_pipeline_with(
        &self,
        root: &ID3D12RootSignature,
        ms: &[u8],
        ps: &[u8],
    ) -> Result<ID3D12PipelineState, String> {
        /// A stream subobject: its type, then its description, pointer-aligned.
        #[repr(C, align(8))]
        struct Sub<T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE, T);
        #[repr(C)]
        struct Stream {
            root: Sub<*mut std::ffi::c_void>,
            ms: Sub<D3D12_SHADER_BYTECODE>,
            ps: Sub<D3D12_SHADER_BYTECODE>,
            blend: Sub<D3D12_BLEND_DESC>,
            mask: Sub<u32>,
            raster: Sub<D3D12_RASTERIZER_DESC>,
            depth: Sub<D3D12_DEPTH_STENCIL_DESC>,
            targets: Sub<D3D12_RT_FORMAT_ARRAY>,
            dsv: Sub<DXGI_FORMAT>,
            samples: Sub<DXGI_SAMPLE_DESC>,
        }
        let outputs = sig(ps, FourCC::OSG1)?;
        let mut blend = D3D12_BLEND_DESC::default();
        for rt in &mut blend.RenderTarget {
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL.0 as u8;
        }
        let mut targets = D3D12_RT_FORMAT_ARRAY::default();
        for o in outputs.iter().filter(|o| o.kind == 16) {
            let n = o.row.unwrap_or(0) as usize;
            targets.RTFormats[n] = target_format(o);
            targets.NumRenderTargets = targets.NumRenderTargets.max(n as u32 + 1);
        }
        let mut depth = D3D12_DEPTH_STENCIL_DESC::default();
        let mut dsv = DXGI_FORMAT_UNKNOWN;
        if outputs.iter().any(|o| matches!(o.kind, 17..=19)) {
            dsv = DXGI_FORMAT_D32_FLOAT;
            depth.DepthEnable = true.into();
            depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        if outputs.iter().any(|o| o.kind == 20) {
            dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            depth.StencilEnable = true.into();
        }
        let code = |b: &[u8]| D3D12_SHADER_BYTECODE {
            pShaderBytecode: b.as_ptr().cast(),
            BytecodeLength: b.len(),
        };
        let mut stream = Stream {
            root: Sub(
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE,
                root.as_raw(),
            ),
            ms: Sub(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, code(ms)),
            ps: Sub(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, code(ps)),
            blend: Sub(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend),
            mask: Sub(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, u32::MAX),
            raster: Sub(
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER,
                D3D12_RASTERIZER_DESC {
                    FillMode: D3D12_FILL_MODE_SOLID,
                    CullMode: D3D12_CULL_MODE_NONE,
                    DepthClipEnable: true.into(),
                    ..Default::default()
                },
            ),
            depth: Sub(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth),
            targets: Sub(
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
                targets,
            ),
            dsv: Sub(
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT,
                dsv,
            ),
            samples: Sub(
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC,
                DXGI_SAMPLE_DESC {
                    Count: 1,
                    Quality: 0,
                },
            ),
        };
        let desc = D3D12_PIPELINE_STATE_STREAM_DESC {
            SizeInBytes: size_of::<Stream>(),
            pPipelineStateSubobjectStream: (&raw mut stream).cast(),
        };
        let device: ID3D12Device2 = self.device.cast().map_err(err)?;
        let _zone = larp_tracy::zone!("pipeline: create (mesh)");
        // SAFETY: the stream points at live data and outlives the call.
        unsafe { device.CreatePipelineState(&desc) }.map_err(err)
    }
}

/// A vertex shader that feeds `ps`'s inputs (zeros) and a position.
pub fn stub_vs(ps: &HostShader) -> Result<HostShader, String> {
    let inputs = sig(&ps.dxil, FourCC::ISG1)?;
    let mut outputs: Vec<SigElement> = inputs
        .into_iter()
        .filter(|e| matches!(e.kind, 0 | 3 | 6 | 7))
        .collect();
    if !outputs.iter().any(|e| e.kind == 3) {
        let row = outputs
            .iter()
            .filter_map(|e| e.row)
            .map(|r| r + 1)
            .max()
            .unwrap_or(0);
        outputs.push(SigElement {
            name: "SV_Position".into(),
            index: 0,
            kind: 3,
            comp: 9,
            interp: 4,
            row: Some(row),
            col: 0,
            cols: 4,
            usage: 0,
            half: false,
        });
    }
    Ok(stub(false, outputs))
}

/// A pixel shader that reads nothing and writes target 0.
pub fn stub_ps() -> HostShader {
    let target = SigElement {
        name: "SV_Target".into(),
        index: 0,
        kind: 16,
        comp: 9,
        interp: 0,
        row: Some(0),
        col: 0,
        cols: 4,
        usage: 0,
        half: false,
    };
    stub(true, vec![target])
}

fn stub(pixel: bool, outputs: Vec<SigElement>) -> HostShader {
    use super::bitcode::{Attr, Term};
    let mut s = super::shader::Shader::new(pixel);
    let b = s.entry;
    for (id, e) in outputs.iter().enumerate() {
        for col in 0..e.cols {
            let (suffix, zero) = if e.comp == 9 {
                (".f32", s.m.f32(0))
            } else {
                (".i32", s.m.i32(0))
            };
            let args = [s.m.i32(id as u32), s.m.i32(0), s.m.i8(col), zero];
            s.op(
                b,
                &format!("storeOutput{suffix}"),
                Attr::NoUnwind,
                s.t.void,
                5,
                &args,
            );
        }
    }
    s.outputs = outputs
        .into_iter()
        .map(|mut e| {
            e.usage = (1 << e.cols) - 1;
            e
        })
        .collect();
    s.m.terminate(b, Term::Ret);
    HostShader {
        stage: if pixel {
            crate::native::HwStage::Ps
        } else {
            crate::native::HwStage::Vs
        },
        dxil: s.finish(),
        user_data: Vec::new(),
        samplers: Vec::new(),
        static_samplers: Vec::new(),
        root_cbvs: Vec::new(),
        root_srvs: Vec::new(),
        root_uavs: Vec::new(),
        root_indexed_views: Vec::new(),
        half_views: Vec::new(),
        half_accesses: 0,
        lds_meetings: [0; 2],
        constant_reads: Vec::new(),
        slot_views: Vec::new(),
        direct_views: Vec::new(),
    }
}

/// Runs [`super::probe_dxil`] on `device`, on a compute queue of its own,
/// and reads its words back ([`super::NativeNarrow::from_probe`] says what
/// they allow). Past `patience` the probe failed; its objects are then left
/// alive, as the GPU may still use them.
pub fn native_narrow_probe(
    device: &ID3D12Device,
    patience: std::time::Duration,
) -> Result<[u32; super::PROBE_WORDS], String> {
    probe_words(device, &super::probe_dxil(), patience)
}

/// What a look at the probe's fence says.
#[derive(Debug, PartialEq, Eq)]
enum ProbeWait {
    Done,
    /// A removed device's fences all read `u64::MAX`: not a result.
    Removed,
    Late,
    Again,
}

fn probe_wait(completed: u64, waited: std::time::Duration, patience: std::time::Duration) -> ProbeWait {
    match completed {
        u64::MAX => ProbeWait::Removed,
        0 if waited > patience => ProbeWait::Late,
        0 => ProbeWait::Again,
        _ => ProbeWait::Done,
    }
}

#[cfg(test)]
#[test]
fn a_removed_device_is_not_a_probe_result() {
    let (none, patience) = (std::time::Duration::ZERO, std::time::Duration::from_millis(5));
    assert_eq!(probe_wait(u64::MAX, none, patience), ProbeWait::Removed);
    assert_eq!(probe_wait(1, patience * 2, patience), ProbeWait::Done);
    assert_eq!(probe_wait(0, patience, patience), ProbeWait::Again);
    assert_eq!(probe_wait(0, patience * 2, patience), ProbeWait::Late);
}

/// [`native_narrow_probe`] of the probe program `dxil`.
pub(super) fn probe_words(
    device: &ID3D12Device,
    dxil: &[u8],
    patience: std::time::Duration,
) -> Result<[u32; super::PROBE_WORDS], String> {
    const BYTES: u64 = (super::PROBE_WORDS * 4) as u64;
    let param = D3D12_ROOT_PARAMETER1 {
        ParameterType: D3D12_ROOT_PARAMETER_TYPE_UAV,
        Anonymous: D3D12_ROOT_PARAMETER1_0 {
            Descriptor: D3D12_ROOT_DESCRIPTOR1 {
                ShaderRegister: 0,
                RegisterSpace: super::ROOT_CBV_SPACE,
                Flags: D3D12_ROOT_DESCRIPTOR_FLAG_NONE,
            },
        },
        ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
    };
    let desc = D3D12_VERSIONED_ROOT_SIGNATURE_DESC {
        Version: D3D_ROOT_SIGNATURE_VERSION_1_1,
        Anonymous: D3D12_VERSIONED_ROOT_SIGNATURE_DESC_0 {
            Desc_1_1: D3D12_ROOT_SIGNATURE_DESC1 {
                NumParameters: 1,
                pParameters: &param,
                NumStaticSamplers: 0,
                pStaticSamplers: std::ptr::null(),
                Flags: D3D12_ROOT_SIGNATURE_FLAG_NONE,
            },
        },
    };
    let buffer = |heap: D3D12_HEAP_TYPE, flags: D3D12_RESOURCE_FLAGS, state: D3D12_RESOURCE_STATES| {
        let props = D3D12_HEAP_PROPERTIES { Type: heap, ..Default::default() };
        let desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
            Width: BYTES,
            Height: 1,
            DepthOrArraySize: 1,
            MipLevels: 1,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            Flags: flags,
            ..Default::default()
        };
        let mut r: Option<ID3D12Resource> = None;
        // SAFETY: valid descriptions and out pointer. A committed resource
        // of a default heap starts zeroed (no `CREATE_NOT_ZEROED`).
        unsafe { device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut r) }
            .map_err(err)?;
        r.ok_or_else(|| "no buffer".to_owned())
    };
    // SAFETY: plain D3D12 calls on live objects; the barrier borrows the
    // buffer without releasing it; the mapped range is read within the
    // readback buffer's size.
    unsafe {
        let mut blob = None;
        let mut error = None;
        D3D12SerializeVersionedRootSignature(&desc, &mut blob, Some(&mut error)).map_err(err)?;
        let blob: ID3DBlob = blob.ok_or("no root signature blob")?;
        let bytes = std::slice::from_raw_parts(blob.GetBufferPointer().cast::<u8>(), blob.GetBufferSize());
        let root: ID3D12RootSignature = device.CreateRootSignature(0, bytes).map_err(err)?;
        let host = Host { device: device.clone() };
        let pso = host.compute_pipeline_with(&root, dxil)?;
        let words = buffer(
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON,
        )?;
        let back = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST)?;
        let queue: ID3D12CommandQueue = device
            .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: D3D12_COMMAND_LIST_TYPE_COMPUTE,
                ..Default::default()
            })
            .map_err(err)?;
        let allocator: ID3D12CommandAllocator =
            device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE).map_err(err)?;
        let list: ID3D12GraphicsCommandList = device
            .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, &allocator, &pso)
            .map_err(err)?;
        list.SetComputeRootSignature(&root);
        list.SetComputeRootUnorderedAccessView(0, words.GetGPUVirtualAddress());
        let [x, y, z] = super::PROBE_DISPATCH;
        list.Dispatch(x, y, z);
        list.ResourceBarrier(&[D3D12_RESOURCE_BARRIER {
            Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
            Anonymous: D3D12_RESOURCE_BARRIER_0 {
                Transition: std::mem::ManuallyDrop::new(D3D12_RESOURCE_TRANSITION_BARRIER {
                    pResource: std::mem::transmute_copy(&words),
                    Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    StateBefore: D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    StateAfter: D3D12_RESOURCE_STATE_COPY_SOURCE,
                }),
            },
        }]);
        list.CopyBufferRegion(&back, 0, &words, 0, BYTES);
        list.Close().map_err(err)?;
        // Nothing may fail between the submission and the wait for it but the signal.
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).map_err(err)?;
        let submitted = Some(list.cast().map_err(err)?);
        queue.ExecuteCommandLists(&[submitted]);
        let start = std::time::Instant::now();
        let failed = match queue.Signal(&fence, 1) {
            Err(e) => Some(format!("no signal after the probe: {}", err(e))),
            Ok(()) => loop {
                match probe_wait(fence.GetCompletedValue(), start.elapsed(), patience) {
                    ProbeWait::Done => break None,
                    ProbeWait::Removed => {
                        let why = device.GetDeviceRemovedReason().err().map(err).unwrap_or_default();
                        break Some(format!("device removed: {why}"));
                    }
                    ProbeWait::Late => {
                        break Some(format!("no result within {} ms", patience.as_millis()));
                    }
                    ProbeWait::Again => std::thread::sleep(std::time::Duration::from_millis(1)),
                }
            },
        };
        if let Some(why) = failed {
            // The GPU may still use them.
            std::mem::forget((root, pso, words, back, queue, allocator, list, fence));
            return Err(why);
        }
        let mut p = std::ptr::null_mut();
        let range = D3D12_RANGE { Begin: 0, End: BYTES as usize };
        back.Map(0, Some(&range), Some(&mut p)).map_err(err)?;
        let mut out = [0u32; super::PROBE_WORDS];
        std::ptr::copy_nonoverlapping(p.cast::<u32>(), out.as_mut_ptr(), super::PROBE_WORDS);
        back.Unmap(0, Some(&D3D12_RANGE { Begin: 0, End: 0 }));
        Ok(out)
    }
}

/// Microsoft Agility SDK exports for the `larp-shader` unit-test binary on
/// Windows MSVC.
///
/// Windows 10's inbox `System32\D3D12Core.dll` caps Shader Model at 6.5
/// (hardware) / 6.2 (WARP), whereas translated shaders target SM 6.6.
/// `build.rs` delay-loads `d3d12.dll` for tests, `.drectve` exports
/// `D3D12SDKVersion` and `D3D12SDKPath` only from the unit-test executable
/// (never from the `larp-shader` rlib or integration tests), and `.CRT$XCU`
/// selects the runtime before `main` runs:
///
/// - If `D3D12\D3D12Core.dll` is staged beside the test binary (and
///   `LARP_AGILITY` is not `0`/`off`/`system`), load its Agility SDK version.
/// - Otherwise fall back to the version exported by `System32\D3D12Core.dll`
///   (or `1`) so Windows 11 hosts without a staged `D3D12\` directory keep
///   using the OS runtime cleanly.
#[cfg(all(test, windows, target_env = "msvc"))]
mod test_agility {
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

    /// The Agility SDK version of a `D3D12Core.dll` (`1.<sdk>.<patch>.0`) from
    /// its `VS_FIXEDFILEINFO`.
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

    /// Reads the `D3D12SDKVersion` PE32+ data export from a `D3D12Core.dll`.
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

    #[test]
    fn agility_version_parses_sdk_and_rejects_system_runtime() {
        let mut fixed = vec![0u8; 32];
        fixed.extend_from_slice(&0xFEEF_04BD_u32.to_le_bytes());
        fixed.extend_from_slice(&0x0001_0000_u32.to_le_bytes());
        fixed.extend_from_slice(&((1u32 << 16) | 620).to_le_bytes());
        fixed.extend_from_slice(&0x0002_0000_u32.to_le_bytes());
        assert_eq!(agility_version(&fixed), Some(620));

        let mut system = vec![0u8; 32];
        system.extend_from_slice(&0xFEEF_04BD_u32.to_le_bytes());
        system.extend_from_slice(&0x0001_0000_u32.to_le_bytes());
        system.extend_from_slice(&(10u32 << 16).to_le_bytes());
        system.extend_from_slice(&0u32.to_le_bytes());
        assert_eq!(agility_version(&system), None);
    }

    #[test]
    fn test_binary_exports_agility_sdk_version() {
        let exe = std::env::current_exe().expect("current_exe");
        let bytes = std::fs::read(&exe).expect("read test exe");
        assert_eq!(exported_sdk_version(&bytes), Some(620));
    }

    #[test]
    fn os_runtime_reports_valid_system_sdk_version() {
        let v = os_runtime();
        assert!((1..10_000).contains(&v), "unexpected OS D3D12SDKVersion: {v}");
    }
}
