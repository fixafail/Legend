// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! The look pass: what asks for it, its program against the same sums done
//! here, and, on a device of their own, the passes with the debug layer.

use super::*;
use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory2, DXGI_CREATE_FACTORY_FLAGS, IDXGIAdapter, IDXGIFactory4};
use windows::core::Interface;

const SIDE: usize = 64;

/// A look that changes nothing, or whose entries `f` changes.
fn look(edge: u32, f: impl Fn([f32; 3]) -> [f32; 3]) -> Look {
    let n = (edge - 1) as f32;
    let mut entries = Vec::new();
    for b in 0..edge {
        for g in 0..edge {
            for r in 0..edge {
                entries.push(f([r as f32 / n, g as f32 / n, b as f32 / n]));
            }
        }
    }
    Look { name: "test".to_owned(), edge, low: [0.0; 3], high: [1.0; 3], entries }
}

/// One that bends every channel another way and mixes them.
fn bent(edge: u32) -> Look {
    look(edge, |[r, g, b]| [0.05 + 0.9 * r * r, g.sqrt() * 0.95, 0.2 + 0.5 * b + 0.2 * r])
}

/// `looked_up` of the shader, its tetrahedra written out.
fn looked_up(look: &Look, colour: [f32; 3]) -> [f32; 3] {
    let n = look.edge as usize;
    let mut from = [0usize; 3];
    let mut part = [(0.0f32, 0usize); 3];
    for i in 0..3 {
        let at = ((colour[i] - look.low[i]) / (look.high[i] - look.low[i])).clamp(0.0, 1.0) * (n - 1) as f32;
        from[i] = (at as usize).min(n - 2);
        part[i] = (at - from[i] as f32, i);
    }
    part.sort_by(|a, b| b.0.total_cmp(&a.0));
    let entry = |at: [usize; 3]| look.entries[at[0] + n * (at[1] + n * at[2])];
    let mut at = from;
    let mut out = entry(at).map(|v| v * (1.0 - part[0].0));
    for (k, &(_, axis)) in part.iter().enumerate() {
        at[axis] += 1;
        let weight = part[k].0 - part.get(k + 1).map_or(0.0, |p| p.0);
        let e = entry(at);
        out = std::array::from_fn(|c| out[c] + e[c] * weight);
    }
    out
}

fn mix(a: [f32; 3], b: [f32; 3], part: f32) -> [f32; 3] {
    std::array::from_fn(|i| a[i] + (b[i] - a[i]) * part)
}

/// As the title's settings come.
const AS_IT_COMES: Holds = Holds::Screen { gamma: 2.4 };

/// What the program makes of a table's entry.
fn expected(look: &Look, strength: f32, holds: Holds, white: f32, colour: [f32; 3]) -> [f32; 3] {
    match holds {
        Holds::Screen { gamma } => {
            let screen = colour.map(|v| v.clamp(0.0, 1.0));
            let made_for = screen.map(|v| v.powf(gamma / 2.4));
            let mixed = mix(made_for, looked_up(look, made_for), strength);
            std::array::from_fn(|i| mixed[i].max(0.0).powf(2.4 / gamma) + colour[i] - screen[i])
        }
        Holds::Light => {
            let shown = colour.map(|v| v.max(0.0));
            let full = shown.iter().fold(white, |a, &b| a.max(b));
            let screen = shown.map(|v| (v / full).powf(1.0 / 2.4));
            let mixed = mix(screen, looked_up(look, screen), strength);
            std::array::from_fn(|i| mixed[i].max(0.0).powf(2.4) * full + colour[i] - shown[i])
        }
    }
}

#[test]
fn nothing_is_asked_until_a_strength_is() {
    strength(0.0);
    assert!(!wanted());
    for nothing in [-0.0, -1.0, f32::NAN, f32::NEG_INFINITY] {
        strength(nothing);
        assert!(!wanted(), "{nothing}");
    }
    strength(0.4);
    assert!(wanted());
    strength(0.0);
    assert!(!wanted() && !making());
    next_is_the_table(Holds::Light);
    assert!(making());
    std::thread::spawn(|| assert!(!making(), "another thread's dispatches are not the table's")).join().unwrap();
    table_done();
    assert!(!making());
}

#[test]
fn the_look_before_stays_until_the_next_is_on_the_card() {
    let sent = std::cell::RefCell::new(Vec::new());
    let ask = || on_the_card(|c| sent.borrow_mut().push(c)).map(|c| c.look.edge);
    assert_eq!(ask(), None);
    show(Some(look(2, |c| c)));
    assert_eq!((ask(), ask(), sent.borrow().len()), (None, None, 1), "sent for once");
    // Not a whole table: as if none were chosen.
    show(Some(Look { entries: vec![[0.0; 3]; 7], ..look(2, |c| c) }));
    assert_eq!((ask(), sent.borrow().len()), (None, 1));
    show(None);
    assert_eq!((ask(), sent.borrow().len()), (None, 1));
}

#[test]
fn the_program_gets_the_look_as_it_is() {
    let mut l = look(33, |c| c);
    l.low = [-0.5, 0.0, 0.0];
    l.high = [1.5, 1.0, 4.0];
    let a = Asked::of(&l, 0.25, Holds::Light, 64);
    assert_eq!((a.strength, a.light, a.side, a.edge), (0.25, 1, 64, 33));
    assert_eq!((a.low, a.per), ([-0.5, 0.0, 0.0], [0.5, 1.0, 0.25]));
    let screen = |gamma: f32| Asked::of(&l, 1.0, Holds::Screen { gamma }, 64);
    assert_eq!((screen(2.4).light, screen(2.4).to_look, a.to_look), (0, 1.0, 1.0), "nothing to take there and back");
    assert_eq!((screen(1.6).to_look, screen(3.2).to_look), (1.6 / 2.4, 3.2 / 2.4));
    for no_gamma in [0.0, -1.0, f32::NAN, f32::INFINITY] {
        assert_eq!(screen(no_gamma).to_look, 1.0, "{no_gamma}");
    }
    // The shader's own layout: three rows of 16 bytes.
    assert_eq!((std::mem::offset_of!(Asked, low), std::mem::offset_of!(Asked, per)), (16, 32));
}

#[test]
fn the_program_compiles() {
    assert!(!crate::host::compile(include_str!("lut.hlsl"), s!("main"), s!("cs_5_1")).unwrap().is_empty());
}

#[test]
fn a_look_that_changes_nothing_changes_nothing() {
    let same = look(33, |c| c);
    for holds in [AS_IT_COMES, Holds::Screen { gamma: 1.8 }, Holds::Light] {
        for colour in [[0.0; 3], [0.2, 0.5, 0.9], [1.0; 3], [4.0, 0.1, 0.0], [-0.1, 0.3, 1.2]] {
            let out = expected(&same, 1.0, holds, 1.5, colour);
            assert!((0..3).all(|i| (out[i] - colour[i]).abs() < 2e-5 * colour[i].abs().max(1.0)), "{holds:?} {colour:?} {out:?}");
        }
    }
}

/// The look is the same light on the screen with any gamma of the title's settings.
#[test]
fn a_look_does_not_hang_on_the_titles_gamma() {
    let l = bent(33);
    let light = [0.03f32, 0.2, 0.7];
    let shown = |gamma: f32| expected(&l, 0.7, Holds::Screen { gamma }, 0.0, light.map(|v| v.powf(1.0 / gamma))).map(|v| v.powf(gamma));
    let as_it_comes = shown(2.4);
    for gamma in [1.6, 2.0, 2.8, 3.2] {
        let other = shown(gamma);
        assert!((0..3).all(|i| (other[i] - as_it_comes[i]).abs() < 1e-4), "{gamma}: {other:?} {as_it_comes:?}");
    }
}

/// Entries that do not reach the card are sent for again, a few times; then it is said why.
#[test]
fn a_look_lost_on_its_way_is_sent_again_and_then_given_up() {
    let c = Chosen::new(look(2, |c| c));
    for n in 1..=TRIES {
        assert!(c.lost.get().is_none());
        c.asked.store(true, Relaxed);
        c.failed(format!("no memory {n}"));
        assert_eq!(c.asked.load(Relaxed), n == TRIES, "{n}");
    }
    assert_eq!(c.lost.get().unwrap(), "no memory 3");
}

/// Only a cube of entries is taken for the tone table.
#[test]
fn another_texture_is_let_by() {
    let cube = |w: u64, h: u32, d: u16| D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE3D,
        Width: w,
        Height: h,
        DepthOrArraySize: d,
        ..Default::default()
    };
    assert!(a_table(&cube(64, 64, 64)) && a_table(&cube(33, 33, 33)));
    let flat = D3D12_RESOURCE_DESC { Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D, ..cube(64, 64, 64) };
    for other in [cube(160, 90, 64), cube(64, 64, 1), cube(1, 1, 1), cube(512, 512, 512), flat] {
        assert!(!a_table(&other));
    }
}

/// In linear light the look goes on evenly past white: no edge where the highlights begin.
#[test]
fn highlights_join_without_an_edge() {
    let l = bent(33);
    let white = 1.5f32;
    let at = |v: f32| expected(&l, 1.0, Holds::Light, white, [v, v * 0.8, v * 0.6]);
    let (under, over) = (at(white * 0.9999), at(white * 1.0001));
    assert!((0..3).all(|i| (under[i] - over[i]).abs() < 1e-3), "{under:?} {over:?}");
}

fn half(v: u16) -> f32 {
    let (sign, exp, part) = (if v >> 15 == 1 { -1.0 } else { 1.0 }, i32::from(v >> 10 & 31), f32::from(v & 1023));
    sign * if exp == 0 { part * 2f32.powi(-24) } else { (1.0 + part / 1024.0) * 2f32.powi(exp - 15) }
}

/// The program the test writes the table with, as the title does: unordered access, then no
/// barrier of its own.
const BAKE: &str = "
    ByteAddressBuffer from : register(t0);
    RWTexture3D<float4> table : register(u0);
    [numthreads(8,8,1)] void main(uint3 at : SV_DispatchThreadID) {
        table[at] = asfloat(from.Load4(16 * (at.x + 64 * (at.y + 64 * at.z))));
    }";

/// Lays `look` over a table of `values` on `device` and gives what is there afterwards; `passes`
/// tables are made and changed one after another in one list.
fn on_a_device(device: &ID3D12Device, look: &Look, part: f32, holds: Holds, values: &[[f32; 4]], passes: usize) -> Vec<[f32; 4]> {
    let pass = Pass::new(device).unwrap();
    // SAFETY: the test's own device; everything lives until the fence is reached.
    unsafe {
        let entries = to_card(device, look).unwrap();
        let from = buffer(device, D3D12_HEAP_TYPE_UPLOAD, size_of_val(values) as u64).unwrap();
        let mut at = std::ptr::null_mut();
        from.Map(0, None, Some(&mut at)).unwrap();
        std::ptr::copy_nonoverlapping(values.as_ptr(), at.cast(), values.len());
        from.Unmap(0, None);
        let desc = D3D12_RESOURCE_DESC1 {
            Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE3D,
            Width: SIDE as u64,
            Height: SIDE as u32,
            DepthOrArraySize: SIDE as u16,
            MipLevels: 1,
            Format: DXGI_FORMAT_R16G16B16A16_FLOAT,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            ..Default::default()
        };
        let mut table: Option<ID3D12Resource> = None;
        device
            .cast::<ID3D12Device10>()
            .unwrap()
            .CreateCommittedResource3(
                &heap_of(D3D12_HEAP_TYPE_DEFAULT),
                D3D12_HEAP_FLAG_NONE,
                &desc,
                D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                None,
                None,
                None,
                &mut table,
            )
            .unwrap();
        let table = table.unwrap();
        let row = SIDE * 8;
        let bytes = row * SIDE * SIDE;
        let back_desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
            Width: bytes as u64,
            Height: 1,
            DepthOrArraySize: 1,
            MipLevels: 1,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            ..Default::default()
        };
        let mut back: Option<ID3D12Resource> = None;
        device
            .CreateCommittedResource(
                &heap_of(D3D12_HEAP_TYPE_READBACK),
                D3D12_HEAP_FLAG_NONE,
                &back_desc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                None,
                &mut back,
            )
            .unwrap();
        let back = back.unwrap();

        // The bake's own root signature, program and view.
        let range = D3D12_DESCRIPTOR_RANGE { RangeType: D3D12_DESCRIPTOR_RANGE_TYPE_UAV, NumDescriptors: 1, ..Default::default() };
        let view = D3D12_ROOT_PARAMETER {
            ParameterType: D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            Anonymous: D3D12_ROOT_PARAMETER_0 {
                DescriptorTable: D3D12_ROOT_DESCRIPTOR_TABLE { NumDescriptorRanges: 1, pDescriptorRanges: &range },
            },
            ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
        };
        let source = crate::host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_SRV, 0);
        let root = crate::host::root_signature_from_params(device, &[source, view]).unwrap();
        let code = crate::host::compile(BAKE, s!("main"), s!("cs_5_1")).unwrap();
        let bake: ID3D12PipelineState = device
            .CreateComputePipelineState(&D3D12_COMPUTE_PIPELINE_STATE_DESC {
                pRootSignature: std::mem::transmute_copy(&root),
                CS: D3D12_SHADER_BYTECODE { pShaderBytecode: code.as_ptr().cast(), BytecodeLength: code.len() },
                ..Default::default()
            })
            .unwrap();
        let views: ID3D12DescriptorHeap = device
            .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                NumDescriptors: 1,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                NodeMask: 0,
            })
            .unwrap();
        device.CreateUnorderedAccessView(&table, None::<&ID3D12Resource>, None, views.GetCPUDescriptorHandleForHeapStart());

        let direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
        let queue: ID3D12CommandQueue = device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC { Type: direct, ..Default::default() }).unwrap();
        let memory: ID3D12CommandAllocator = device.CreateCommandAllocator(direct).unwrap();
        let list: ID3D12GraphicsCommandList = device.CreateCommandList(0, direct, &memory, None).unwrap();
        strength(part);
        let mut copies = Vec::new();
        for n in 0..passes {
            if n > 0 {
                // The title's own barriers between two tables.
                let [there, again] = crate::barriers::around(&table, FIRST, LAYOUT_UNORDERED_ACCESS, crate::barriers::ACCESS_SHADER_RESOURCE);
                crate::barriers::record_textures(&list, &[there]);
                crate::barriers::record_textures(&list, &[again]);
            }
            list.SetDescriptorHeaps(&[Some(views.clone())]);
            list.SetComputeRootSignature(&root);
            list.SetPipelineState(&bake);
            list.SetComputeRootShaderResourceView(0, from.GetGPUVirtualAddress());
            list.SetComputeRootDescriptorTable(1, views.GetGPUDescriptorHandleForHeapStart());
            list.Dispatch(8, 8, 64);
            copies.push(pass.record(device, &list, &table, &entries, look, holds).unwrap());
        }
        strength(0.0);
        assert!(copies.iter().all(|c| c == &copies[0]), "one copy for tables that are alike");
        let [out, _] = crate::barriers::around(&table, FIRST, LAYOUT_UNORDERED_ACCESS, ACCESS_COPY_SOURCE);
        crate::barriers::record_textures(&list, &[out]);
        let to = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(&back),
            Type: D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 {
                PlacedFootprint: D3D12_PLACED_SUBRESOURCE_FOOTPRINT {
                    Offset: 0,
                    Footprint: D3D12_SUBRESOURCE_FOOTPRINT {
                        Format: DXGI_FORMAT_R16G16B16A16_FLOAT,
                        Width: SIDE as u32,
                        Height: SIDE as u32,
                        Depth: SIDE as u32,
                        RowPitch: row as u32,
                    },
                },
            },
        };
        let what = D3D12_TEXTURE_COPY_LOCATION {
            pResource: std::mem::transmute_copy(&table),
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        list.CopyTextureRegion(&to, 0, 0, 0, &what, None);
        list.Close().unwrap();
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).unwrap();
        queue.ExecuteCommandLists(&[Some(list.cast().unwrap())]);
        queue.Signal(&fence, 1).unwrap();
        let event = CreateEventW(None, false, false, None).unwrap();
        fence.SetEventOnCompletion(1, event).unwrap();
        assert_eq!(WaitForSingleObject(event, 20_000), WAIT_OBJECT_0);
        CloseHandle(event).unwrap();
        device.GetDeviceRemovedReason().unwrap();
        let mut at = std::ptr::null_mut();
        back.Map(0, None, Some(&mut at)).unwrap();
        let texels = std::slice::from_raw_parts(at.cast::<[u16; 4]>(), SIDE * SIDE * SIDE);
        let texels = texels.iter().map(|t| t.map(half)).collect();
        back.Unmap(0, None);
        texels
    }
}

/// The whole pass on the PC's card and on Windows' software device, with the debug layer: every
/// entry is the one worked out here, and the layer has nothing to say.
#[test]
#[ignore = "needs a process and a D3D12 device with the debug layer of its own"]
fn a_look_is_laid_over_a_table_on_a_device() {
    // A film curve as the title's: the entries are 14 stops about middle grey.
    let curve = |i: usize| {
        let light = 0.18 * ((i as f32 / 63.0 - 0.41838) * 14.0).exp2();
        light * (light * 0.9 + 0.12) / (light * (light * 0.85 + 0.6) + 0.1)
    };
    let table = |f: &dyn Fn([f32; 3]) -> [f32; 3]| -> Vec<[f32; 4]> {
        let at = |i: usize| [i % SIDE, i / SIDE % SIDE, i / SIDE / SIDE];
        (0..SIDE * SIDE * SIDE).map(|i| f(at(i).map(curve))).map(|[r, g, b]| [r, g, b, 1.0]).collect()
    };
    let screen = table(&|c| c.map(|v| v.clamp(0.0, 1.0).powf(1.0 / 2.4)));
    // Brighter than white, and some of it outside Rec.709.
    let light = table(&|[r, g, b]| [(1.2 * r - 0.1 * g - 0.1 * b) * 9.0, g * 9.0, b * 9.0]);
    let grey = |i: usize| light[i * (1 + SIDE + SIDE * SIDE)];
    let part = 0.41838 * 63.0 - 26.0;
    let white = (0..3).map(|c| grey(26)[c] + (grey(27)[c] - grey(26)[c]) * part).sum::<f32>() / 3.0 / 0.0996;

    // SAFETY: the layer is asked for before any device of this process is made.
    unsafe {
        let mut layer: Option<ID3D12Debug> = None;
        D3D12GetDebugInterface(&mut layer).unwrap();
        let layer = layer.unwrap();
        layer.EnableDebugLayer();
        if let Ok(more) = layer.cast::<ID3D12Debug1>() {
            more.SetEnableSynchronizedCommandQueueValidation(true);
        }
    }
    for software in [false, true] {
        // SAFETY: a device of the test's own.
        let device = unsafe {
            let factory: IDXGIFactory4 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).unwrap();
            let adapter: Option<IDXGIAdapter> = software.then(|| factory.EnumWarpAdapter().unwrap());
            let mut device: Option<ID3D12Device> = None;
            match &adapter {
                Some(adapter) => D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, &mut device),
                None => D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device),
            }
            .unwrap();
            device.unwrap()
        };
        // The layer orders all its work by enhanced barriers; a device without them (Windows 10's
        // own software device) is none it runs on.
        let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS12::default();
        let size = size_of_val(&options) as u32;
        // SAFETY: a question answered into a structure of its size.
        let asked = unsafe { device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, (&raw mut options).cast(), size) };
        if asked.is_err() || !options.EnhancedBarriersSupported.as_bool() {
            assert!(software, "the PC's card has no enhanced barriers");
            eprintln!("software device: no enhanced barriers, left out");
            continue;
        }
        for (what, look, part, holds, values, passes) in [
            ("a look, SDR", bent(33), 1.0, AS_IT_COMES, &screen, 1),
            ("half a look, SDR, twice", bent(17), 0.5, AS_IT_COMES, &screen, 2),
            ("a look, SDR, gamma 1.8", bent(33), 1.0, Holds::Screen { gamma: 1.8 }, &screen, 1),
            ("half a look, SDR, gamma 3", bent(17), 0.5, Holds::Screen { gamma: 3.0 }, &screen, 2),
            ("no change, SDR, gamma 2", look(33, |c| c), 1.0, Holds::Screen { gamma: 2.0 }, &screen, 1),
            ("a look, HDR10", bent(33), 1.0, Holds::Light, &light, 1),
            ("half a look, HDR10, three times", bent(65), 0.5, Holds::Light, &light, 3),
            ("no change, SDR", look(33, |c| c), 1.0, AS_IT_COMES, &screen, 1),
            ("no change, HDR10", look(33, |c| c), 1.0, Holds::Light, &light, 1),
        ] {
            let got = on_a_device(&device, &look, part, holds, values, passes);
            let mut worst = 0f32;
            for (was, is) in values.iter().zip(&got) {
                let want = expected(&look, part, holds, white, [was[0], was[1], was[2]]);
                for c in 0..3 {
                    worst = worst.max((want[c] - is[c]).abs() / want[c].abs().max(0.25));
                }
                assert_eq!(is[3], 1.0);
            }
            eprintln!("software {software}: {what}: the entry furthest off by {worst:.6}");
            assert!(worst < 2.5e-3, "{what}: {worst}");
        }
        let info: ID3D12InfoQueue = device.cast().unwrap();
        let mut said = Vec::new();
        // SAFETY: each message is read into memory of the size it says it has.
        unsafe {
            for i in 0..info.GetNumStoredMessages() {
                let mut size = 0;
                info.GetMessage(i, None, &mut size).unwrap();
                let mut room = vec![0u64; size.div_ceil(8)];
                let message = room.as_mut_ptr().cast::<D3D12_MESSAGE>();
                info.GetMessage(i, Some(message), &mut size).unwrap();
                let text = std::slice::from_raw_parts((*message).pDescription, (*message).DescriptionByteLength);
                let text = String::from_utf8_lossy(text).into_owned();
                // (Advice to ask for features by a newer call, as for every device here.)
                let advice = text.contains("CheckFeatureSupport is superseded");
                eprintln!("  layer, severity {}: {text}", (*message).Severity.0);
                if (*message).Severity.0 <= D3D12_MESSAGE_SEVERITY_WARNING.0 && !advice {
                    said.push(text);
                }
            }
        }
        assert!(said.is_empty(), "software {software}: {said:#?}");
    }
}
