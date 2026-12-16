//! Exercise the production barriers on both queue types. Run in a separate
//! test process because enabling the debug layer must precede device creation.
use super::{
    card_copy_barriers_after, card_copy_barriers_before, prelude_copy_before, record_buffers,
};
use std::mem::ManuallyDrop;
use windows::Win32::Foundation::{CloseHandle, WAIT_OBJECT_0};
use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
use windows::Win32::Graphics::Dxgi::{
    CreateDXGIFactory2, DXGI_ADAPTER_FLAG_SOFTWARE, DXGI_CREATE_FACTORY_FLAGS, IDXGIAdapter3,
    IDXGIFactory4,
};
use windows::Win32::System::Threading::{CreateEventW, WaitForSingleObject};
use windows::core::{Interface, s};

use crate::host;

const WORDS: usize = 64;
const BYTES: u64 = size_of::<[u32; WORDS]>() as u64;

fn local(device: &ID3D12Device) -> ID3D12Resource {
    let device: ID3D12Device10 = device.cast().unwrap();
    let heap = D3D12_HEAP_PROPERTIES {
        Type: D3D12_HEAP_TYPE_DEFAULT,
        ..Default::default()
    };
    let desc = D3D12_RESOURCE_DESC1 {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: BYTES,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC {
            Count: 1,
            Quality: 0,
        },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        ..Default::default()
    };
    let mut buffer = None;
    // SAFETY: all input and output storage is live during resource creation.
    unsafe {
        device.CreateCommittedResource3(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_BARRIER_LAYOUT_UNDEFINED,
            None,
            None,
            None,
            &mut buffer,
        )
    }
    .unwrap();
    buffer.unwrap()
}

fn buffer(
    device: &ID3D12Device,
    heap: D3D12_HEAP_TYPE,
    flags: D3D12_RESOURCE_FLAGS,
    initial_state: D3D12_RESOURCE_STATES,
) -> ID3D12Resource {
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: BYTES,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC {
            Count: 1,
            Quality: 0,
        },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: flags,
        ..Default::default()
    };
    let heap = D3D12_HEAP_PROPERTIES {
        Type: heap,
        CreationNodeMask: 1,
        VisibleNodeMask: 1,
        ..Default::default()
    };
    let mut resource = None;
    // SAFETY: the descriptors and the out pointer are live through creation.
    unsafe {
        device.CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            initial_state,
            None,
            &mut resource,
        )
    }
    .unwrap();
    resource.unwrap()
}

fn run(device: &ID3D12Device, compute: bool) {
    let root = host::root_signature_from_params(
        device,
        &[
            host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_CBV, 0),
            host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_UAV, 0),
        ],
    )
    .unwrap();
    let code = host::compile(
        "
        cbuffer Input : register(b0) { uint4 words[16]; };
        RWByteAddressBuffer dest : register(u0);
        [numthreads(64,1,1)] void main(uint lane : SV_GroupIndex) {
            dest.Store(4*lane, words[lane/4][lane%4] + (0x1234abcd + lane));
        }",
        s!("main"),
        s!("cs_5_1"),
    )
    .unwrap();
    let desc = D3D12_COMPUTE_PIPELINE_STATE_DESC {
        pRootSignature: ManuallyDrop::new(Some(root.clone())),
        CS: D3D12_SHADER_BYTECODE {
            pShaderBytecode: code.as_ptr().cast(),
            BytecodeLength: code.len(),
        },
        ..Default::default()
    };
    // SAFETY: both root and code outlive creation.
    let result = unsafe { device.CreateComputePipelineState(&desc) };
    drop(ManuallyDrop::into_inner(desc.pRootSignature));
    let pipeline: ID3D12PipelineState = result.unwrap();
    let source = local(device);
    let slab = local(device);
    let upload = buffer(
        device,
        D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_GENERIC_READ,
    );
    let readback = buffer(
        device,
        D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COPY_DEST,
    );
    let seed: [u32; WORDS] = std::array::from_fn(|i| (i as u32).wrapping_mul(0x9e3779b9));
    let list_type = if compute {
        D3D12_COMMAND_LIST_TYPE_COMPUTE
    } else {
        D3D12_COMMAND_LIST_TYPE_DIRECT
    };
    // SAFETY: one live queue per call. The upload is filled before GPU access.
    // Every command references a live 256-byte buffer. All resources are held
    // through the fence and the readback is mapped only on completion.
    let words = unsafe {
        let mut mapped = std::ptr::null_mut();
        upload
            .Map(
                0,
                Some(&D3D12_RANGE { Begin: 0, End: 0 }),
                Some(&mut mapped),
            )
            .unwrap();
        mapped.cast::<[u32; WORDS]>().write_unaligned(seed);
        upload.Unmap(0, None);
        let queue: ID3D12CommandQueue = device
            .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: list_type,
                ..Default::default()
            })
            .unwrap();
        let allocator: ID3D12CommandAllocator = device.CreateCommandAllocator(list_type).unwrap();
        let list: ID3D12GraphicsCommandList = device
            .CreateCommandList(0, list_type, &allocator, &pipeline)
            .unwrap();
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).unwrap();

        let list7: ID3D12GraphicsCommandList7 = list.cast().unwrap();
        list.CopyBufferRegion(&source, 0, &upload, 0, BYTES);
        list.SetComputeRootSignature(&root);
        for pass in 0..3 {
            let (before, n) =
                card_copy_barriers_before(compute, Some(source.as_raw()), slab.as_raw(), pass != 0);
            record_buffers(&list7, &before[..n]);
            list.CopyBufferRegion(&slab, 0, &source, 0, BYTES);
            let (after, n) =
                card_copy_barriers_after(compute, Some(source.as_raw()), slab.as_raw());
            record_buffers(&list7, &after[..n]);
            list.SetComputeRootConstantBufferView(0, slab.GetGPUVirtualAddress());
            list.SetComputeRootUnorderedAccessView(1, source.GetGPUVirtualAddress());
            list.Dispatch(1, 1, 1);
        }
        prelude_copy_before(&list, compute, &[&source]);
        list.CopyBufferRegion(&readback, 0, &source, 0, BYTES);
        list.Close().unwrap();
        queue.ExecuteCommandLists(&[Some(list.cast().unwrap())]);
        queue.Signal(&fence, 1).unwrap();
        let event = CreateEventW(None, false, false, None).unwrap();
        let registered = fence.SetEventOnCompletion(1, event);
        let waited = registered.map(|()| WaitForSingleObject(event, 10_000));
        CloseHandle(event).unwrap();
        assert_eq!(
            waited.unwrap(),
            WAIT_OBJECT_0,
            "compute readback fence wait"
        );
        device.GetDeviceRemovedReason().unwrap();
        assert_eq!(fence.GetCompletedValue(), 1);

        let mut mapped = std::ptr::null_mut();
        readback
            .Map(
                0,
                Some(&D3D12_RANGE {
                    Begin: 0,
                    End: BYTES as usize,
                }),
                Some(&mut mapped),
            )
            .unwrap();
        let words = mapped.cast::<[u32; WORDS]>().read_unaligned();
        readback.Unmap(0, Some(&D3D12_RANGE { Begin: 0, End: 0 }));
        words
    };
    assert_eq!(
        words,
        std::array::from_fn(|i| seed[i].wrapping_add(3 * (0x1234abcd + i as u32)))
    );
    eprintln!("compute={compute}, {WORDS} words matched after 3 copies and dispatches");
}

#[test]
#[ignore = "requires an isolated native Windows D3D12 debug layer process"]
fn card_copies_across_dispatches_on_hardware() {
    // SAFETY: this test must be run alone to enable debug before device creation.
    unsafe {
        let mut layer: Option<ID3D12Debug> = None;
        D3D12GetDebugInterface(&mut layer).unwrap();
        layer.unwrap().EnableDebugLayer();
    }
    // SAFETY: the default adapter selection matches the host, and the DXGI
    // lookup uses the LUID of that device.
    let (device, _adapter, desc) = unsafe {
        let mut device: Option<ID3D12Device> = None;
        D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
        let device = device.unwrap();
        let factory: IDXGIFactory4 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).unwrap();
        let adapter: IDXGIAdapter3 = factory.EnumAdapterByLuid(device.GetAdapterLuid()).unwrap();
        let desc = adapter.GetDesc1().unwrap();
        (device, adapter, desc)
    };
    assert_eq!(
        desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32,
        0,
        "the selected adapter must be hardware"
    );
    let description = String::from_utf16_lossy(&desc.Description);
    eprintln!("D3D12 adapter: {}", description.trim_end_matches('\0'));

    let info: ID3D12InfoQueue = device.cast().unwrap();
    run(&device, false);
    run(&device, true);
    let mut errors = Vec::new();
    // SAFETY: snapshot reads into a sufficiently sized, aligned message buffer.
    unsafe {
        for i in 0..info.GetNumStoredMessages() {
            let mut size = 0;
            info.GetMessage(i, None, &mut size).unwrap();
            let mut buf = vec![0u64; size.div_ceil(8)];
            let ptr = buf.as_mut_ptr().cast::<D3D12_MESSAGE>();
            info.GetMessage(i, Some(ptr), &mut size).unwrap();
            let m = &*ptr;
            let bytes = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength);
            eprintln!(
                "severity={} id={} {}",
                m.Severity.0,
                m.ID.0,
                String::from_utf8_lossy(bytes)
            );
            if m.Severity.0 <= D3D12_MESSAGE_SEVERITY_ERROR.0 {
                errors.push(m.ID.0);
            }
        }
    }
    assert!(errors.is_empty(), "{errors:?}");
}
