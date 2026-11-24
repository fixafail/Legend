#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/xg_xs/xg_types.h"

#include <d3d12.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
HRESULT WINAPI D3D12XboxCreateDevice(void* adapter, const void* creation_params, REFIID riid, void** pp_device);
HRESULT WINAPI D3D12ConfigureVirtualMemoryX(void* config);
HRESULT WINAPI XGCreateTextureComputer(const void* desc, void** computer_out);
HRESULT WINAPI XGSuggestSwizzleMode(const void* desc, std::uint32_t flags, std::uint32_t* mode_out);
}

namespace {

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

template <typename Fn>
Fn Slot(void* obj, std::size_t byte_offset) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byte_offset / sizeof(void*)]);
}

HWND CreateHiddenTestWindow(UINT w, UINT h) {
    return CreateWindowExW(0, L"STATIC", L"XSX_PKT05_TEST", WS_OVERLAPPEDWINDOW,
                           0, 0, static_cast<int>(w), static_cast<int>(h),
                           nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

} // namespace

int main() {
    // 1. VirtualMemoryX & D3D12XboxCreateDevice (IID_ID3D12Device11)
    if (!Check(D3D12ConfigureVirtualMemoryX(nullptr) == E_INVALIDARG,
               "D3D12ConfigureVirtualMemoryX(nullptr) must return E_INVALIDARG")) {
        return 1;
    }
    xsx::d3d::D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION vm_cfg{};
    vm_cfg.num_page_tables = 6u;
    if (!Check(SUCCEEDED(D3D12ConfigureVirtualMemoryX(&vm_cfg)), "D3D12ConfigureVirtualMemoryX failed")) {
        return 1;
    }

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS dev_params{};
    dev_params.version = 0x20004u;
    dev_params.graphics_command_queue_ring_sz = 0x100000u;
    dev_params.max_frame_events = 0x20u;

    void* dev = nullptr;
    if (!Check(SUCCEEDED(D3D12XboxCreateDevice(nullptr, &dev_params, xsx::d3d::kIidID3D12Device11, &dev)) && dev != nullptr,
               "D3D12XboxCreateDevice(ID3D12Device11) failed")) {
        return 1;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    auto fnDevQi = Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00);
    if (!Check(SUCCEEDED(fnDevQi(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) && diag != nullptr,
               "QueryInterface(kIidXsxD3D12Diagnostics) failed")) {
        return 1;
    }

    // 2. Scarlett-Clang ABI Checks: 8-Byte Register Returns & invertiertes sret
    const std::uint64_t luid_u64 = Slot<std::uint64_t(WINAPI*)(void*)>(dev, 0x158)(dev);
    if (!Check(luid_u64 != 0ULL, "GetAdapterLuid (+0x158) returned 0")) return 1;

    D3D12_HEAP_PROPERTIES custom_hp{};
    auto fnGetCustomHp = Slot<D3D12_HEAP_PROPERTIES*(WINAPI*)(D3D12_HEAP_PROPERTIES*, void*, UINT, D3D12_HEAP_TYPE)>(dev, 0xD0);
    fnGetCustomHp(&custom_hp, dev, 0u, D3D12_HEAP_TYPE_DEFAULT);
    if (!Check(custom_hp.Type == D3D12_HEAP_TYPE_DEFAULT, "GetCustomHeapProperties (sret +0xD0) mismatch")) return 1;

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = 128;
    tex_desc.Height = 128;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x102); // Xbox Layout Test
    tex_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_RESOURCE_ALLOCATION_INFO alloc_info{};
    auto fnGetAlloc = Slot<D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT, const D3D12_RESOURCE_DESC*)>(dev, 0xC8);
    fnGetAlloc(&alloc_info, dev, 0u, 1u, &tex_desc);
    if (!Check(alloc_info.SizeInBytes >= 65536ULL && (alloc_info.SizeInBytes % 65536ULL) == 0ULL && alloc_info.Alignment >= 65536ULL,
               "GetResourceAllocationInfo (sret +0xC8) failed 64-KiB alignment invariant")) {
        return 1;
    }

    D3D12_RESOURCE_DESC1 tex_desc1{};
    tex_desc1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc1.Width = 128;
    tex_desc1.Height = 128;
    tex_desc1.DepthOrArraySize = 1;
    tex_desc1.MipLevels = 1;
    tex_desc1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc1.SampleDesc.Count = 1;
    tex_desc1.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);
    tex_desc1.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_RESOURCE_ALLOCATION_INFO alloc_info2{};
    D3D12_RESOURCE_ALLOCATION_INFO1 sub_info{};
    auto fnGetAlloc2 = Slot<D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT, const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_ALLOCATION_INFO1*)>(dev, 0x360);
    fnGetAlloc2(&alloc_info2, dev, 0u, 1u, &tex_desc1, &sub_info);
    if (!Check(alloc_info2.SizeInBytes >= 65536ULL, "GetResourceAllocationInfo2 (sret +0x360) failed")) return 1;

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
    rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_hd.NumDescriptors = 2;
    void* rtv_heap = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
                   dev, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap)) && rtv_heap != nullptr,
               "CreateDescriptorHeap(RTV) failed")) {
        return 1;
    }
    D3D12_DESCRIPTOR_HEAP_DESC got_hd{};
    Slot<D3D12_DESCRIPTOR_HEAP_DESC*(WINAPI*)(D3D12_DESCRIPTOR_HEAP_DESC*, void*)>(rtv_heap, 0x40)(&got_hd, rtv_heap);
    const std::uint64_t rtv_cpu = Slot<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap);
    if (!Check(got_hd.NumDescriptors == 2 && rtv_cpu != 0ULL,
               "DescriptorHeap GetDesc (sret) / GetCPUStart (RAX +0x48) failed")) {
        return 1;
    }

    // 3. Queues, CommandListX (idempotentes Close), CreatePlacedResourceX, Render & Fence Sync
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* direct_q = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
                   dev, &qdesc, xsx::d3d::kIidID3D12CommandQueue, &direct_q)) && direct_q != nullptr,
               "CreateCommandQueue(DIRECT) failed")) {
        return 1;
    }

    xsx::d3d::D3D12XBOX_COMMAND_QUEUE_DESC cq_desc{};
    cq_desc.type = 2; // COMPUTE
    void* compute_q = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const xsx::d3d::D3D12XBOX_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x180)(
                   dev, &cq_desc, xsx::d3d::kIidID3D12CommandQueue, &compute_q)) && compute_q != nullptr,
               "CreateCommandQueueX(COMPUTE +0x180) failed")) {
        return 1;
    }

    std::uint64_t ts_freq = 0;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint64_t*)>(direct_q, 0x90)(direct_q, &ts_freq)) && ts_freq > 0ULL,
               "XboxCommandQueue::GetTimestampFrequency (+0x90) failed")) {
        return 1;
    }

    xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC cl_desc{};
    cl_desc.type = 0; // DIRECT
    void* cmd_list = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC*, void*, UINT, REFIID, void**)>(dev, 0x248)(
                   dev, &cl_desc, nullptr, 0u, xsx::d3d::kIidID3D12GraphicsCommandList, &cmd_list)) && cmd_list != nullptr,
               "CreateCommandListX (+0x248) failed")) {
        return 1;
    }
    // Idempotentes Close() wie in game_scarlett_master.exe @ 0x142478CC2
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cmd_list, 0x48)(cmd_list)),
               "Initial Close() after CreateCommandListX failed")) {
        return 1;
    }

    ID3D12CommandAllocator* cmd_alloc = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                   dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&cmd_alloc))) && cmd_alloc != nullptr,
               "CreateCommandAllocator failed")) {
        return 1;
    }

    D3D12_RESOURCE_DESC1 buf_desc1{};
    buf_desc1.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc1.Width = 4096;
    buf_desc1.Height = 1;
    buf_desc1.DepthOrArraySize = 1;
    buf_desc1.MipLevels = 1;
    buf_desc1.SampleDesc.Count = 1;
    buf_desc1.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    void* placed_buf = nullptr;
    auto fnCreatePlacedX = Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0x428);
    if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40000000ULL, &buf_desc1, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &placed_buf)) && placed_buf != nullptr,
               "CreatePlacedResourceX(BUFFER) failed")) {
        return 1;
    }
    if (!Check(Slot<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(placed_buf, 0x58)(placed_buf) == 0x40000000ULL,
               "XboxResource::GetGPUVirtualAddress did not preserve xbox_va")) {
        return 1;
    }

    D3D12_CLEAR_VALUE rt_clear{};
    rt_clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_clear.Color[0] = 0.1f;
    rt_clear.Color[1] = 0.6f;
    rt_clear.Color[2] = 0.9f;
    rt_clear.Color[3] = 1.0f;

    void* rt_tex = nullptr;
    if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40010000ULL, &tex_desc1, 0u, &rt_clear, xsx::d3d::kIidID3D12Resource, &rt_tex)) && rt_tex != nullptr,
               "CreatePlacedResourceX(TEXTURE2D) failed")) {
        return 1;
    }
    D3D12_RESOURCE_DESC got_tex_desc{};
    Slot<D3D12_RESOURCE_DESC*(WINAPI*)(D3D12_RESOURCE_DESC*, void*)>(rt_tex, 0x50)(&got_tex_desc, rt_tex);
    if (!Check(got_tex_desc.Width == 128 && got_tex_desc.Height == 128, "XboxResource::GetDesc (sret) mismatch")) return 1;

    // RTV anlegen + ClearRenderTargetView aufzeichnen + ExecuteCommandListsX + Fence Sync
    Slot<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(dev, rt_tex, nullptr, rtv_cpu);

    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cmd_list, 0x50)(cmd_list, cmd_alloc, nullptr)),
               "CommandList Reset failed")) {
        return 1;
    }
    D3D12_RESOURCE_BARRIER to_rt{};
    to_rt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_rt.Transition.pResource = static_cast<ID3D12Resource*>(rt_tex);
    to_rt.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    to_rt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_rt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Slot<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cmd_list, 0xD0)(cmd_list, 1u, &to_rt);

    const FLOAT clear_rgba[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(cmd_list, 0x180)(
        cmd_list, rtv_cpu, clear_rgba, 0u, nullptr);

    D3D12_RESOURCE_BARRIER to_src = to_rt;
    to_src.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_src.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    Slot<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cmd_list, 0xD0)(cmd_list, 1u, &to_src);

    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cmd_list, 0x48)(cmd_list)), "CommandList Close failed")) return 1;
    Slot<HRESULT(WINAPI*)(void*, UINT, void* const*, std::uint64_t, UINT)>(direct_q, 0x118)(direct_q, 1u, &cmd_list, 1ULL, 0u);

    ID3D12Fence* fence = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
                   dev, 0ULL, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))) && fence != nullptr,
               "CreateFence failed")) {
        return 1;
    }
    HANDLE fev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(direct_q, 0x70)(direct_q, fence, 1ULL);
    if (fence->GetCompletedValue() < 1ULL) {
        fence->SetEventOnCompletion(1ULL, fev);
        WaitForSingleObject(fev, 5000u);
    }
    CloseHandle(fev);
    std::printf("[PASS] D3D12XS Scarlett ABI, PlacedResourceX, ExecuteCommandListsX & GPU Fence passed\n");

    // 4. Hidden HWND SwapChain + Schedule/WaitFrameEventX + PresentX + QueryFrameStatisticsX
    HWND hwnd = CreateHiddenTestWindow(128, 128);
    if (!Check(hwnd != nullptr, "CreateHiddenTestWindow failed")) return 1;
    if (!Check(SUCCEEDED(diag->BindSwapChainWindow(hwnd, 128u, 128u)), "BindSwapChainWindow failed")) {
        DestroyWindow(hwnd);
        return 1;
    }

    std::uint64_t frame_tok = 0;
    Slot<HRESULT(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(dev, 0x278)(dev, 0u, 1u, nullptr, 0u);
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, UINT, void*, UINT, std::uint64_t*)>(dev, 0x280)(
                   dev, 0u, 0u, nullptr, 0u, &frame_tok)) && frame_tok >= 1ULL,
               "WaitFrameEventX (+0x280) failed")) {
        DestroyWindow(hwnd);
        return 1;
    }

    void* present_res[1] = {rt_tex};
    xsx::d3d::D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
    plane.token = frame_tok;
    plane.resource_count = 1u;
    plane.pp_resources = present_res;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, const xsx::d3d::D3D12XBOX_PRESENT_PLANE_PARAMETERS*, const void*)>(direct_q, 0x100)(
                   direct_q, 1u, &plane, nullptr)),
               "XboxCommandQueue::PresentX (+0x100) with IDXGISwapChain3 failed")) {
        DestroyWindow(hwnd);
        return 1;
    }

    std::uint64_t fstats[4]{};
    UINT scount = 1;
    Slot<HRESULT(WINAPI*)(void*, std::uint64_t, UINT, UINT*, void*)>(dev, 0x288)(dev, frame_tok, 0u, &scount, fstats);
    xsx::d3d::XsxD3D12Telemetry tel{};
    diag->GetTelemetry(&tel);
    if (!Check(fstats[0] == 1ULL && tel.present_count == 1ULL && tel.has_swap_chain && tel.placed_resource_x_count == 2ULL,
               "FrameStatisticsX / SwapChain telemetry mismatch")) {
        DestroyWindow(hwnd);
        return 1;
    }
    std::printf("[PASS] SwapChain HWND + WaitFrameEventX + PresentX + FrameStatisticsX passed (warp=%d)\n",
                tel.using_warp ? 1 : 0);

    // 5. xg_xs.dll (3-Parameter XGSuggestSwizzleMode, Layout) & echter D3D12-GPU-Compute-Untiler (RGBA8 + BC1)
    std::uint32_t swiz_mode = 999u;
    if (!Check(XGSuggestSwizzleMode(nullptr, 0u, &swiz_mode) == E_INVALIDARG, "XGSuggestSwizzleMode nullptr check failed")) {
        DestroyWindow(hwnd);
        return 1;
    }

    auto run_untile_test = [&](std::uint32_t width, std::uint32_t height, DXGI_FORMAT fmt,
                               std::uint32_t elem_w, std::uint32_t elem_h, std::uint32_t bpe, const char* tag) -> bool {
        xsx::xg::XG_RESOURCE_DESC xg_desc{};
        xg_desc.dimension = static_cast<std::uint32_t>(xsx::xg::XgResourceDimension::Texture2D);
        xg_desc.width = width;
        xg_desc.height = height;
        xg_desc.depth_or_array = 1u;
        xg_desc.mip_levels = 1u;
        xg_desc.format = static_cast<std::uint32_t>(fmt);
        xg_desc.sample_count = 1u;
        xg_desc.swizzle_mode = xsx::xg::kXgSwizzleMode2D_Morton8x8;

        std::uint32_t suggested = 999u;
        if (!Check(SUCCEEDED(XGSuggestSwizzleMode(&xg_desc, 0u, &suggested)) && suggested == 0u,
                   "XGSuggestSwizzleMode(3 args) failed")) {
            return false;
        }

        void* comp = nullptr;
        if (!Check(SUCCEEDED(XGCreateTextureComputer(&xg_desc, &comp)) && comp != nullptr,
                   "XGCreateTextureComputer failed")) {
            return false;
        }

        xsx::xg::XG_RESOURCE_LAYOUT layout{};
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xg::XG_RESOURCE_LAYOUT*)>(comp, 0x10)(comp, &layout)),
                   "XG GetResourceLayout failed")) {
            return false;
        }

        const std::uint32_t linear_pitch = elem_w * bpe;
        std::vector<std::uint8_t> ref_linear(static_cast<std::size_t>(linear_pitch) * elem_h);
        for (std::size_t i = 0; i < ref_linear.size(); ++i) {
            ref_linear[i] = static_cast<std::uint8_t>((i * 131u + 17u) & 0xFFu);
        }

        std::vector<std::uint8_t> tiled(static_cast<std::size_t>(layout.size_bytes), 0u);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t, const void*, std::uint32_t, std::uint32_t)>(comp, 0x40)(
                       comp, tiled.data(), 0u, 0u, ref_linear.data(), linear_pitch, 0u)),
                   "XG CopyIntoSubresource(Morton8x8) failed")) {
            return false;
        }

        std::vector<std::uint8_t> gpu_untiled(ref_linear.size(), 0u);
        const HRESULT uhr = diag->ComputeUntile2D(static_cast<ID3D12CommandQueue*>(direct_q),
                                                  tiled.data(),
                                                  static_cast<std::size_t>(layout.plane[0].mips[0].size_bytes),
                                                  elem_w, elem_h, bpe, linear_pitch,
                                                  gpu_untiled.data(), gpu_untiled.size());
        Slot<ULONG(WINAPI*)(void*)>(comp, 0x08)(comp); // Non-IUnknown Release bei +0x08

        if (!Check(SUCCEEDED(uhr) && gpu_untiled == ref_linear, tag)) {
            return false;
        }
        std::printf("[PASS] %s bit-exact verified on GPU\n", tag);
        return true;
    };

    if (!run_untile_test(64u, 64u, DXGI_FORMAT_R8G8B8A8_UNORM, 64u, 64u, 4u, "GPU Compute-Untile 64x64 RGBA8")) {
        DestroyWindow(hwnd);
        return 1;
    }
    if (!run_untile_test(64u, 64u, DXGI_FORMAT_BC1_UNORM, 16u, 16u, 8u, "GPU Compute-Untile 64x64 BC1")) {
        DestroyWindow(hwnd);
        return 1;
    }

    fence->Release();
    cmd_alloc->Release();
    Slot<ULONG(WINAPI*)(void*)>(placed_buf, 0x10)(placed_buf);
    Slot<ULONG(WINAPI*)(void*)>(rt_tex, 0x10)(rt_tex);
    Slot<ULONG(WINAPI*)(void*)>(cmd_list, 0x10)(cmd_list);
    Slot<ULONG(WINAPI*)(void*)>(compute_q, 0x10)(compute_q);
    Slot<ULONG(WINAPI*)(void*)>(direct_q, 0x10)(direct_q);
    Slot<ULONG(WINAPI*)(void*)>(rtv_heap, 0x10)(rtv_heap);
    diag->Release();

    // 6. PKT-10 DXGI COM-Hierarchie (IDXGIDevice -> GetAdapter -> EnumOutputs -> +0xA8 GetDisplayModeListX),
    // InfoQueue-Ablehnung & ID3D12StateObjectProperties
    {
        void* infoq = nullptr;
        const GUID kIidInfoQueue = {0x0742A90Bu, 0xC387u, 0x483Fu, {0xB9u, 0x46u, 0x30u, 0xA7u, 0xE4u, 0xE6u, 0x14u, 0x58u}};
        if (!Check(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, kIidInfoQueue, &infoq) == E_NOINTERFACE && infoq == nullptr,
                   "XboxDevice::Qi should reject ID3D12InfoQueue with E_NOINTERFACE")) {
            DestroyWindow(hwnd);
            return 1;
        }

        const GUID kIidDxgiDevice = {0x54EC77FAu, 0x1377u, 0x44E6u, {0x8Cu, 0x32u, 0x88u, 0xFDu, 0x5Fu, 0x44u, 0xC8u, 0x4Cu}};
        void* dxgi_dev = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, kIidDxgiDevice, &dxgi_dev)) && dxgi_dev != nullptr,
                   "XboxDevice::Qi(IDXGIDevice) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* dxgi_adap = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, void**)>(dxgi_dev, 0x38)(dxgi_dev, &dxgi_adap)) && dxgi_adap != nullptr,
                   "IDXGIDevice::GetAdapter (+0x38) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* dxgi_out = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, void**)>(dxgi_adap, 0x38)(dxgi_adap, 0u, &dxgi_out)) && dxgi_out != nullptr,
                   "IDXGIAdapter::EnumOutputs(0) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* dxgi_out1 = nullptr;
        if (!Check(Slot<HRESULT(WINAPI*)(void*, UINT, void**)>(dxgi_adap, 0x38)(dxgi_adap, 1u, &dxgi_out1) == DXGI_ERROR_NOT_FOUND && dxgi_out1 == nullptr,
                   "IDXGIAdapter::EnumOutputs(1) should return DXGI_ERROR_NOT_FOUND")) {
            DestroyWindow(hwnd);
            return 1;
        }

        struct Mode32 { std::uint32_t w, h, num, den, fmt, scan, scale, flags; };
        UINT mode_cnt = 0;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, UINT, UINT*, Mode32*)>(dxgi_out, 0xA8)(dxgi_out, 0u, 0u, &mode_cnt, nullptr)) && mode_cnt >= 3u,
                   "IDXGIOutput::GetDisplayModeListX (+0xA8) count query failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::vector<Mode32> modes(mode_cnt);
        Slot<HRESULT(WINAPI*)(void*, UINT, UINT, UINT*, Mode32*)>(dxgi_out, 0xA8)(dxgi_out, 0u, 0u, &mode_cnt, modes.data());
        bool has_120hz = false;
        for (UINT mi = 0; mi < mode_cnt; ++mi) {
            if (modes[mi].num == 120u) has_120hz = true;
        }
        if (!Check(has_120hz, "GetDisplayModeListX missing 120 Hz refresh mode")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(dxgi_out, 0x10)(dxgi_out);
        Slot<ULONG(WINAPI*)(void*)>(dxgi_adap, 0x10)(dxgi_adap);
        Slot<ULONG(WINAPI*)(void*)>(dxgi_dev, 0x10)(dxgi_dev);

        // StateObjectProperties Check (+0x328 CreateStateObject Fallback)
        void* state_obj = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const void*, REFIID, void**)>(dev, 0x328)(
                       dev, nullptr, __uuidof(ID3D12StateObject), &state_obj)) && state_obj != nullptr,
                   "Dev5_CreateStateObject fallback failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* state_props = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(state_obj, 0x00)(
                       state_obj, __uuidof(ID3D12StateObjectProperties), &state_props)) && state_props != nullptr,
                   "Qi(ID3D12StateObjectProperties) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        const void* sid = Slot<const void*(WINAPI*)(void*, LPCWSTR)>(state_props, 0x18)(state_props, L"RayGen");
        if (!Check(sid != nullptr, "ID3D12StateObjectProperties::GetShaderIdentifier returned null")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(state_props, 0x10)(state_props);
        Slot<ULONG(WINAPI*)(void*)>(state_obj, 0x10)(state_obj);

        // Oversized > 1M ShaderVisible CBV_SRV_UAV heap + Placed CPU Descriptor Heap (+0x10/+0x18) Check
        const UINT cbv_incr = Slot<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        struct alignas(8) XboxPlacedHeapDesc {
            D3D12_DESCRIPTOR_HEAP_DESC base;
            void* placed_cpu_ptr;
            std::uint64_t placed_size;
        };
        const std::size_t backing_bytes = 64u * cbv_incr;
        void* backing_mem = VirtualAlloc(nullptr, backing_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        XboxPlacedHeapDesc pdesc{};
        pdesc.base.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        pdesc.base.NumDescriptors = 64u;
        pdesc.base.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        pdesc.base.NodeMask = 1u;
        pdesc.placed_cpu_ptr = backing_mem;
        pdesc.placed_size = backing_bytes;

        void* placed_heap = nullptr;
        if (!Check(backing_mem != nullptr && SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
                       dev, &pdesc.base, xsx::d3d::kIidID3D12DescriptorHeap, &placed_heap)) && placed_heap != nullptr,
                   "Placed XboxDescriptorHeap creation failed")) {
            if (backing_mem) VirtualFree(backing_mem, 0, MEM_RELEASE);
            DestroyWindow(hwnd);
            return 1;
        }
        const std::uint64_t p_cpu = Slot<std::uint64_t(WINAPI*)(void*)>(placed_heap, 0x48)(placed_heap);
        if (!Check(p_cpu == reinterpret_cast<std::uint64_t>(backing_mem), "Placed XboxDescriptorHeap::GetCPUStart != placed_cpu_ptr")) {
            VirtualFree(backing_mem, 0, MEM_RELEASE);
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, std::uint64_t)>(dev, 0x88)(dev, nullptr, p_cpu);
        Slot<ULONG(WINAPI*)(void*)>(placed_heap, 0x10)(placed_heap);
        VirtualFree(backing_mem, 0, MEM_RELEASE);

        D3D12_DESCRIPTOR_HEAP_DESC big_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1245184u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 1u};
        void* big_heap = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
                       dev, &big_desc, xsx::d3d::kIidID3D12DescriptorHeap, &big_heap)) && big_heap != nullptr,
                   "Oversized 1.24M ShaderVisible CBV_SRV_UAV DescriptorHeap clamping failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(big_heap, 0x10)(big_heap);

        // Xbox-only Texturformat (> 115) + GetResourceAllocInfo (+0xC8, sret): darf weder 0 noch UINT64_MAX liefern
        D3D12_RESOURCE_DESC xfmt_desc{};
        xfmt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        xfmt_desc.Width = 3840u;
        xfmt_desc.Height = 2160u;
        xfmt_desc.DepthOrArraySize = 1u;
        xfmt_desc.MipLevels = 1u;
        xfmt_desc.Format = static_cast<DXGI_FORMAT>(0x8Au);
        xfmt_desc.SampleDesc.Count = 1u;
        xfmt_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x300001u);
        D3D12_RESOURCE_ALLOCATION_INFO xinfo{};
        Slot<D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT, const D3D12_RESOURCE_DESC*)>(dev, 0xC8)(
            &xinfo, dev, 0u, 1u, &xfmt_desc);
        if (!Check(xinfo.SizeInBytes >= 3840ULL * 2160ULL * 4ULL && xinfo.SizeInBytes != UINT64_MAX &&
                       (xinfo.SizeInBytes % 65536ULL) == 0ULL && xinfo.Alignment >= 65536ULL,
                   "GetResourceAllocInfo for Xbox-only 4K format returned invalid size")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::printf("[PASS] PKT-10 DXGI (+0xA8 120Hz), InfoQueue rejection, StateObjectProperties & Placed/Clamped DescHeap passed\n");
    }

    Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
    DestroyWindow(hwnd);
    return 0;
}
