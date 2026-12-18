// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Round-trip the real export rewriter, GPU-created DRAW_INDEXED records,
//! index buffer and generated VS. Stream output captures all lanes before
//! rasterisation without a pixel shader or floating-point comparisons.
use super::*;
use crate::emit::{
    bitcode::pred,
    buffer_tests::gpu::{buffer, transition},
    host::{GPU_TEST_LOCK, Host},
    shader::Mesh,
};
use windows::{
    Win32::Graphics::{
        Direct3D::{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, ID3DBlob},
        Direct3D12::*,
        Dxgi::Common::*,
    },
    core::{Interface, PCSTR},
};
const COUNTS: [u32; 7] = [0, 1, 95, 96, 97, 127, 128];
const GROUPS: u32 = COUNTS.len() as u32;

fn seed(j: u32) -> u32 {
    match j {
        0..=2 => 0,
        3 => 1f32.to_bits(),
        4 => 0x80000000,
        5 => 0x7fc01234,
        6 => 0x00000001,
        7 => 0xff800000,
        _ => j.wrapping_mul(0x9e3779b9),
    }
}

fn fixture(words: u32, edge: Option<u32>) -> Pair {
    let mut s = Shader::new(false);
    s.threads = Some([LANES, 1, 1]);
    s.mesh = Some(Mesh {
        max_vertices: LANES,
        max_primitives: LANES,
        topology: 2,
    });
    let b = s.entry;
    let zero = s.m.i32(0);
    let g = s.op(b, "groupId.i32", Attr::ReadNone, s.t.i32, 94, &[zero]);
    let lane = s.op(
        b,
        "flattenedThreadIdInGroup.i32",
        Attr::ReadNone,
        s.t.i32,
        96,
        &[],
    );
    let mut v = zero;
    for (i, &n) in COUNTS.iter().enumerate() {
        let index = s.m.i32(i as u32);
        let c = s.m.cmp(b, pred::EQ, g, index);
        let n = s.m.i32(n);
        v = s.m.select(b, c, n, v);
    }
    let one = s.m.i32(1);
    let nonempty = s.m.cmp(b, pred::IUGT, v, one);
    let p = s.m.select(b, nonempty, v, zero);
    s.op(
        b,
        "setMeshOutputCounts",
        Attr::NoUnwind,
        s.t.void,
        168,
        &[v, p],
    );
    let write = s.m.new_block();
    let primitive = s.m.new_block();
    let done = s.m.new_block();
    let active = s.m.cmp(b, pred::IULT, lane, v);
    s.m.terminate(b, Term::CondBr(active, write, done));
    let idx = affine(&mut s, write, lane, g, LANES);
    for id in 0..words.div_ceil(4) {
        let cols = (words - 4 * id).min(4) as u8;
        let float = id <= 1 || id % 2 == 1;
        s.outputs.push(SigElement {
            name: if id == 0 { "SV_Position" } else { "TEXCOORD" }.into(),
            index: id.saturating_sub(1),
            kind: if id == 0 { 3 } else { 0 },
            comp: if float { 9 } else { 5 },
            interp: if id == 0 {
                4
            } else if float {
                2
            } else {
                1
            },
            row: Some(id),
            col: 0,
            cols,
            usage: (1 << cols) - 1,
            half: false,
        });
        for k in 0..cols {
            let j = id * 4 + u32::from(k);
            let mut x = s.m.i32(seed(j));
            if j >= 8 {
                x = s.m.bin(write, Bin::Xor, x, idx);
            }
            let op = if float {
                x = s.m.cast(write, Cast::Bitcast, x, s.t.f32);
                "storeVertexOutput.f32"
            } else {
                "storeVertexOutput.i32"
            };
            let field = s.m.i32(id);
            let col = s.m.i8(k);
            s.op(
                write,
                op,
                Attr::NoUnwind,
                s.t.void,
                171,
                &[field, zero, col, x, lane],
            );
        }
    }
    s.m.terminate(write, Term::CondBr(nonempty, primitive, done));
    let ix = [2, 1].map(|i| {
        let n = add(&mut s, primitive, lane, i);
        s.m.bin(primitive, Bin::URem, n, v)
    });
    let [a, b, c] = if let Some(flag) = edge {
        let mut packed = s.m.i32(1 << flag);
        for (index, shift) in [(lane, 0), (ix[0], 10), (ix[1], 20)] {
            let shift = s.m.i32(shift);
            let field = s.m.bin(primitive, Bin::Shl, index, shift);
            packed = s.m.bin(primitive, Bin::Or, packed, field);
        }
        s.mesh_indices(primitive, packed, Some(v))
    } else {
        [lane, ix[0], ix[1]]
    };
    s.op(
        primitive,
        "emitIndices",
        Attr::NoUnwind,
        s.t.void,
        169,
        &[lane, a, b, c],
    );
    s.m.terminate(primitive, Term::Br(done));
    s.m.terminate(done, Term::Ret);
    let capture = Capture::default();
    let dxil = mesh_link::with_compute(capture.clone(), || s.finish_stage()).unwrap();
    let (vertex, layout) = capture.take().unwrap();
    let mut compute = vertex.clone();
    compute.stage = HwStage::Cs;
    compute.dxil = dxil;
    compute.root_srvs.clear();
    compute.root_uavs.push(SCRATCH);
    Pair {
        compute,
        vertex,
        layout,
    }
}

fn replay_pso(
    device: &ID3D12Device,
    vs: &HostShader,
    words: u32,
) -> (ID3D12RootSignature, ID3D12PipelineState) {
    let param = D3D12_ROOT_PARAMETER {
        ParameterType: D3D12_ROOT_PARAMETER_TYPE_SRV,
        Anonymous: D3D12_ROOT_PARAMETER_0 {
            Descriptor: D3D12_ROOT_DESCRIPTOR {
                ShaderRegister: SCRATCH.into(),
                RegisterSpace: crate::emit::ROOT_CBV_SPACE,
            },
        },
        ShaderVisibility: D3D12_SHADER_VISIBILITY_VERTEX,
    };
    let desc = D3D12_ROOT_SIGNATURE_DESC {
        NumParameters: 1,
        pParameters: &param,
        Flags: D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT,
        ..Default::default()
    };
    // SAFETY: the blob and parameter storage outlive the D3D12 calls.
    let root: ID3D12RootSignature = unsafe {
        let mut blob: Option<ID3DBlob> = None;
        D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &mut blob, None).unwrap();
        let blob = blob.unwrap();
        device
            .CreateRootSignature(
                0,
                std::slice::from_raw_parts(blob.GetBufferPointer().cast(), blob.GetBufferSize()),
            )
            .unwrap()
    };
    let entries: Vec<_> = (0..words.div_ceil(4))
        .map(|i| D3D12_SO_DECLARATION_ENTRY {
            SemanticName: PCSTR(
                if i == 0 { c"SV_Position" } else { c"TEXCOORD" }
                    .as_ptr()
                    .cast(),
            ),
            SemanticIndex: i.saturating_sub(1),
            ComponentCount: (words - 4 * i).min(4) as u8,
            ..Default::default()
        })
        .collect();
    let stride = words * 4;
    let desc = D3D12_GRAPHICS_PIPELINE_STATE_DESC {
        pRootSignature: std::mem::ManuallyDrop::new(Some(root.clone())),
        VS: D3D12_SHADER_BYTECODE {
            pShaderBytecode: vs.dxil.as_ptr().cast(),
            BytecodeLength: vs.dxil.len(),
        },
        StreamOutput: D3D12_STREAM_OUTPUT_DESC {
            pSODeclaration: entries.as_ptr(),
            NumEntries: entries.len() as u32,
            pBufferStrides: &stride,
            NumStrides: 1,
            RasterizedStream: D3D12_SO_NO_RASTERIZED_STREAM,
        },
        RasterizerState: D3D12_RASTERIZER_DESC {
            FillMode: D3D12_FILL_MODE_SOLID,
            CullMode: D3D12_CULL_MODE_NONE,
            DepthClipEnable: true.into(),
            ..Default::default()
        },
        SampleMask: u32::MAX,
        SampleDesc: DXGI_SAMPLE_DESC {
            Count: 1,
            Quality: 0,
        },
        PrimitiveTopologyType: D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
        ..Default::default()
    };
    // SAFETY: the descriptors and DXIL are live through PSO creation.
    let mut desc = desc;
    let pso = unsafe { device.CreateGraphicsPipelineState(&desc) };
    // SAFETY: release exactly the clone put into the descriptor.
    unsafe {
        std::mem::ManuallyDrop::drop(&mut desc.pRootSignature);
    }
    (root, pso.unwrap())
}

fn execute(host: &Host, pair: &Pair, words: u32) -> Vec<u32> {
    let d = &host.device;
    let layout = pair.layout;
    let size = u64::from(layout.bytes_for_groups(GROUPS).unwrap());
    let so_size = 8 + u64::from(GROUPS * 3 * LANES * words * 4);
    let total = size + so_size;
    let (cr, cs) = host.compute_pipeline(&pair.compute).unwrap();
    let (vr, vs) = replay_pso(d, &pair.vertex, words);
    let scratch = buffer(
        d,
        size,
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON,
    );
    let stream = buffer(
        d,
        so_size,
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON,
    );
    let upload = buffer(
        d,
        total,
        D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ,
    );
    let readback = buffer(
        d,
        total,
        D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST,
    );
    let argument = D3D12_INDIRECT_ARGUMENT_DESC {
        Type: D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED,
        ..Default::default()
    };
    let desc = D3D12_COMMAND_SIGNATURE_DESC {
        ByteStride: layout.group_bytes(),
        NumArgumentDescs: 1,
        pArgumentDescs: &argument,
        NodeMask: 0,
    };
    let read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        | D3D12_RESOURCE_STATE_INDEX_BUFFER
        | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    // SAFETY: all objects live through completion. The SO counter and every
    // consumed byte are initialized, both copies stay within the allocations.
    unsafe {
        let mut signature: Option<ID3D12CommandSignature> = None;
        d.CreateCommandSignature(&desc, None::<&ID3D12RootSignature>, &mut signature)
            .unwrap();
        let sig = signature.unwrap();
        let q: ID3D12CommandQueue = d
            .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC::default())
            .unwrap();
        let alloc: ID3D12CommandAllocator = d
            .CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT)
            .unwrap();
        let list: ID3D12GraphicsCommandList = d
            .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None)
            .unwrap();
        let mut data = std::ptr::null_mut();
        upload.Map(0, None, Some(&mut data)).unwrap();
        std::ptr::write_bytes(data.cast::<u8>(), 0xcd, total as usize);
        std::ptr::write_bytes(data.cast::<u8>().add(size as usize), 0, 8);
        upload.Unmap(0, None);
        list.ResourceBarrier(&[
            transition(
                &scratch,
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_DEST,
            ),
            transition(
                &stream,
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_DEST,
            ),
        ]);
        list.CopyBufferRegion(&scratch, 0, &upload, 0, size);
        list.CopyBufferRegion(&stream, 0, &upload, size, so_size);
        list.ResourceBarrier(&[
            transition(
                &scratch,
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            ),
            transition(
                &stream,
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_STREAM_OUT,
            ),
        ]);
        list.SetPipelineState(&cs);
        let heaps = [
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
            D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
        ]
        .map(|ty| {
            Some(
                d.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                    Type: ty,
                    NumDescriptors: 1,
                    Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                    NodeMask: 0,
                })
                .unwrap(),
            )
        });
        list.SetDescriptorHeaps(&heaps);
        list.SetComputeRootSignature(&cr);
        list.SetComputeRoot32BitConstant(0, 0, 0);
        list.SetComputeRootUnorderedAccessView(1, scratch.GetGPUVirtualAddress());
        list.Dispatch(GROUPS, 1, 1);
        list.ResourceBarrier(&[transition(
            &scratch,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            read,
        )]);
        list.SetPipelineState(&vs);
        list.SetGraphicsRootSignature(&vr);
        list.SetGraphicsRootShaderResourceView(0, scratch.GetGPUVirtualAddress());
        list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list.IASetIndexBuffer(Some(&D3D12_INDEX_BUFFER_VIEW {
            BufferLocation: scratch.GetGPUVirtualAddress(),
            SizeInBytes: size as u32,
            Format: DXGI_FORMAT_R32_UINT,
        }));
        list.SOSetTargets(
            0,
            Some(&[D3D12_STREAM_OUTPUT_BUFFER_VIEW {
                BufferLocation: stream.GetGPUVirtualAddress() + 8,
                SizeInBytes: so_size - 8,
                BufferFilledSizeLocation: stream.GetGPUVirtualAddress(),
            }]),
        );
        list.ExecuteIndirect(&sig, GROUPS, &scratch, 0, None, 0);
        list.SOSetTargets(0, None);
        list.ResourceBarrier(&[
            transition(&scratch, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(
                &stream,
                D3D12_RESOURCE_STATE_STREAM_OUT,
                D3D12_RESOURCE_STATE_COPY_SOURCE,
            ),
        ]);
        list.CopyBufferRegion(&readback, 0, &scratch, 0, size);
        list.CopyBufferRegion(&readback, size, &stream, 0, so_size);
        list.Close().unwrap();
        q.ExecuteCommandLists(&[Some(list.cast().unwrap())]);
        let fence: ID3D12Fence = d.CreateFence(0, D3D12_FENCE_FLAG_NONE).unwrap();
        q.Signal(&fence, 1).unwrap();
        let start = std::time::Instant::now();
        while fence.GetCompletedValue() < 1 {
            d.GetDeviceRemovedReason().unwrap();
            assert!(start.elapsed().as_secs() < 60, "mesh replay timeout");
            std::thread::yield_now();
        }
        d.GetDeviceRemovedReason().unwrap();
        readback.Map(0, None, Some(&mut data)).unwrap();
        let out = std::slice::from_raw_parts(data.cast::<u32>(), total as usize / 4).to_vec();
        readback.Unmap(0, None);
        out
    }
}

fn expected(layout: Layout, words: u32, culled: bool) -> Vec<u32> {
    let size = layout.bytes_for_groups(GROUPS).unwrap() / 4;
    let mut out = vec![0xcdcdcdcd; (size + 2 + GROUPS * 3 * LANES * words) as usize];
    let mut cursor = size + 2;
    for (g, n) in COUNTS.into_iter().enumerate() {
        let g = g as u32;
        let p = if n > 1 { n } else { 0 };
        let base = layout.group_bytes() / 4 * g;
        let vertex = base + VERTICES / 4;
        let index = vertex + LANES * words;
        let word = |lane: u32, j: u32| {
            if j < 8 {
                seed(j)
            } else {
                seed(j) ^ (g * LANES + lane)
            }
        };
        for lane in 0..LANES {
            let at = (base + lane * 6) as usize;
            out[at..at + 6].copy_from_slice(&[p * 3, 1, index, 0, 0, n]);
        }
        for lane in 0..n {
            for j in 0..words {
                out[(vertex + lane * words + j) as usize] = word(lane, j);
            }
        }
        for prim in 0..p {
            for (i, lane) in [prim, (prim + 2) % n, (prim + 1) % n]
                .into_iter()
                .enumerate()
            {
                let lane = if culled { 0 } else { lane };
                out[(index + 3 * prim) as usize + i] = g * LANES + lane;
                for j in 0..words {
                    out[cursor as usize] = word(lane, j);
                    cursor += 1;
                }
            }
        }
    }
    out[size as usize] = (cursor - size - 2) * 4;
    out[size as usize + 1] = 0;
    out
}

#[test]
#[ignore = "requires D3D12 hardware and the debug layer"]
fn indexed_mesh_round_trip() {
    let _lock = GPU_TEST_LOCK.lock().unwrap();
    let host = Host::new().unwrap();
    let q = host
        .device
        .cast::<ID3D12InfoQueue>()
        .expect("run with LARP_D3D12_DEBUG=1");
    let controls = [65, 66, 67, 68, 69, 71].map(|words| (words, None));
    // The three edge flags must leave the triangle intact. Bit 8
    // gives an index >= 256 and bit 31 marks a null primitive.
    let flagged = [9, 19, 29, 8, 31].map(|bit| (65, Some(bit)));
    for (words, edge) in controls.into_iter().chain(flagged) {
        let pair = fixture(words, edge);
        let got = execute(&host, &pair, words);
        let want = expected(pair.layout, words, matches!(edge, Some(8 | 31)));
        assert_eq!(got.len(), want.len());
        let mut errors = 0;
        // SAFETY: GetMessage supplies the size including the message text.
        unsafe {
            for i in 0..q.GetNumStoredMessages() {
                let mut len = 0;
                q.GetMessage(i, None, &mut len).unwrap();
                let mut buf = vec![0u64; len.div_ceil(8)];
                let ptr = buf.as_mut_ptr().cast::<D3D12_MESSAGE>();
                q.GetMessage(i, Some(ptr), &mut len).unwrap();
                let m = &*ptr;
                let msg = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength);
                eprintln!(
                    "debug {} {} {}",
                    m.Severity.0,
                    m.ID.0,
                    String::from_utf8_lossy(msg)
                );
                if m.Severity.0 <= 1 {
                    errors += 1;
                }
            }
            q.ClearStoredMessages();
        }
        assert_eq!(errors, 0);
        for (i, (a, b)) in got.iter().zip(&want).enumerate() {
            assert_eq!(a, b, "{words} components, bit {edge:?} at byte {}", i * 4);
        }
        eprintln!("{words} components, bit {edge:?}, {} bytes identical", got.len() * 4);
    }
}
