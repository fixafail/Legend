#include "common/api_abort.h"
#include "common/audio_engine.h"
#include "common/telemetry.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/d3d12_xs/d3d12_abi_slots.h"
#include "shims/d3d12_xs/d3d12_page_pool.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
#include "shims/d3d12_xs/d3d12_gpu_va_index.h"
#include "shims/d3d12_xs/d3d12_indirect_layout.h"
#include "shims/d3d12_xs/d3d12_guest_address_table.h"
#include "shims/d3d12_xs/d3d12_gpu_retirement.h"
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/uma_texture_cache.h"
#include "shims/d3d12_xs/d3d12_readable_region.h"
#include "shims/d3d12_xs/d3d12_input_upload.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shims/d3d12_xs/d3d12_pso_allowlist.h"
#include "shims/xg_xs/xg_types.h"
#include "shims/xmem/xmem_types.h"
#include "shims/d3d12_xs/d3d12_pso_library.h"
#include "shims/d3d12_xs/d3d12_compute_catalog.h"
#include "shims/d3d12_xs/d3d12_quad_sample_mask.h"
#include "shader/dxc_compiler.h"
#include "quad_mask_test_support.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <bit>
#include <d3d12.h>
#include <wrl/client.h>
#include <d3d12sdklayers.h>
#include <windows.h>
#include <dbghelp.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t, std::uintptr_t*, std::uintptr_t*);
BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t, const std::uintptr_t*);
void* WINAPI XMemVirtualAlloc(void*, std::size_t, std::uint32_t, std::uint32_t, std::uint32_t);
void* WINAPI XMemMapPhysicalPages(void*, std::uintptr_t, const std::uintptr_t*);
BOOL WINAPI XMemMapPhysicalPagesScatter(void* const*, std::uintptr_t, const std::uintptr_t*);
void WINAPI XMemFree(void*, std::uint64_t);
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

bool TestGpuVaIndex() {
    using namespace xsx::d3d;
    GpuVaIndex index;
    char owners[3]{};
    auto* big = reinterpret_cast<ID3D12Resource*>(&owners[0]);
    auto* slice = reinterpret_cast<ID3D12Resource*>(&owners[1]);
    auto* image = reinterpret_cast<ID3D12Resource*>(&owners[2]);
    const UINT64 base = 0x12fff0, sub = base + 32;
    index.Insert(image, {sub, 0, 64, image, D3D12_RESOURCE_DIMENSION_TEXTURE2D});
    index.Insert(big, {base, 0x51000000, 0x30000000, big, D3D12_RESOURCE_DIMENSION_BUFFER});
    index.Insert(slice, {sub, 0x9000fff0, 80, slice, D3D12_RESOURCE_DIMENSION_BUFFER});
    bool ok = true;
    ok &= Check(index.Find(sub).resource == image, "First registered VA lost to narrower mapping");
    ok &= Check(index.Find(sub, D3D12_RESOURCE_DIMENSION_UNKNOWN, true).translated == 0x51000020,
                "Guest address did not resolve to earliest translatable alias");
    ok &= Check(index.Find(sub, D3D12_RESOURCE_DIMENSION_BUFFER).resource == slice,
                "Exact placed buffer lost to older containing buffer");
    ok &= Check(!index.Find(sub + 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D).resource, "Interior texture used for placed view");
    // Constant and buffer views resolve with the buffer dimension: the oldest registration at an
    // interior address is the texture, the buffer lookup yields the oldest covering buffer
    // (ResolveBufferGlobal).
    ok &= Check(index.Find(sub + 16).resource == image &&
                index.Find(sub + 16, D3D12_RESOURCE_DIMENSION_BUFFER).resource == big &&
                index.Find(sub + 16, D3D12_RESOURCE_DIMENSION_BUFFER).offset == 48,
                "Buffer lookup returned an aliasing texture or wrong offset");
    ok &= Check(index.Find(0x90010000).offset == 16 && !index.Find(0x90010040).resource, "Native range boundary");
    index.Remove(big);
    index.Remove(image);
    ok &= Check(index.Find(sub + 79).resource == slice && !index.Find(sub + 80).resource, "Removed overlapping VA still visible");
    index.Insert(slice, {UINT64_MAX - 15, 0, 128, image, D3D12_RESOURCE_DIMENSION_TEXTURE2D});
    ok &= Check(index.Find(UINT64_MAX).resource == image && !index.Find(1).resource, "VA range wrapped at UINT64_MAX");
    index.Remove(slice);
    ok &= Check(!index.Find(sub).resource && !index.Find(UINT64_MAX).resource, "Owner removal left aliases");
    return ok;
}

// PKT-27 (K-03): a title address is never compared with native ranges. Run #10e's buffer: title 0xCA2ECD8E0, native
// 0x2E0200000; a title address that equals a native address by number must not resolve to that buffer.
bool TestGpuVaIndexSpaces() {
    using namespace xsx::d3d;
    GpuVaIndex index;
    char owners[2]{};
    auto* buffer = reinterpret_cast<ID3D12Resource*>(&owners[0]);
    auto* texture = reinterpret_cast<ID3D12Resource*>(&owners[1]);
    index.Insert(buffer, {0xCA2ECD8E0ULL, 0x2E0200000ULL, 7168, buffer, D3D12_RESOURCE_DIMENSION_BUFFER});
    bool ok = true;
    ok &= Check(!index.FindTitle(0x2E0200800ULL).resource, "PKT-27: a title address matched a native range by number");
    ok &= Check(index.Find(0x2E0200800ULL).resource == buffer, "PKT-27 negative control: the Any space matches the native range");
    const auto native = index.FindNative(0x2E0200800ULL);
    ok &= Check(native.resource == buffer && native.offset == 0x800, "PKT-27: native lookup lost its range");
    const auto title = index.FindTitle(0xCA2ECD8E0ULL + 0x1720, D3D12_RESOURCE_DIMENSION_BUFFER, true);
    ok &= Check(title.resource == buffer && title.translated == 0x2E0200000ULL + 0x1720, "PKT-27: title lookup of a sub-page buffer");
    ok &= Check(!index.FindNative(0xCA2ECD8E0ULL).resource, "PKT-27: a native lookup matched a title range");
    // A texture whose view base carries XOR bits: the head before the view base is its memory too.
    index.Insert(texture, {0x40020100ULL, 0, 0xFF00, texture, D3D12_RESOURCE_DIMENSION_TEXTURE2D});
    index.Insert(texture, {0x40020000ULL, 0, 0x100, texture, D3D12_RESOURCE_DIMENSION_TEXTURE2D});
    ok &= Check(index.FindTitle(0x40020080ULL).resource == texture && index.FindTitle(0x4002FFFFULL).resource == texture &&
                    !index.FindTitle(0x40030000ULL).resource,
                "PKT-27: texture head and body ranges");
    ok &= Check(index.FindTitle(0x40020100ULL, D3D12_RESOURCE_DIMENSION_TEXTURE2D).resource == texture,
                "PKT-27: the exact view base of a texture");
    index.Remove(texture);
    index.Remove(buffer);
    ok &= Check(!index.FindTitle(0x40020080ULL).resource && !index.FindTitle(0xCA2ECD8E0ULL).resource,
                "PKT-27: owner removal left a range");
    if (ok) std::printf("[PASS] PKT-27 GPU VA index keeps title and native address spaces apart\n");
    return ok;
}

bool TestIndirectBindingInheritance() {
    using namespace xsx::d3d;
    D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
    D3D12_COMMAND_SIGNATURE_DESC guest{32, 1, args, 0};
    for (const auto type : {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED,
                            D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH}) {
        args[0].Type = type;
        if (!Check(IndirectInheritsBindings(guest, DescribeIndirectProbeLayout(guest)), "Pure indirect action with padding")) return false;
    }
    const auto pure = DescribeIndirectProbeLayout(guest);
    args[1] = args[0];
    args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    args[0].Constant.Num32BitValuesToSet = 1;
    guest.NumArgumentDescs = 2;
    bool ok = Check(!IndirectInheritsBindings(guest, DescribeIndirectProbeLayout(guest)), "Indirect root write must invalidate bindings");
    ok &= Check(!IndirectInheritsBindings(guest, pure), "Guest root write stripped by native fallback");
    guest.NumArgumentDescs = 1;
    args[0].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105);
    ok &= Check(!IndirectInheritsBindings(guest, pure), "Unknown guest action translated to native terminal");
    args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
    guest.ByteStride = sizeof(D3D12_DISPATCH_RAYS_DESC);
    ok &= Check(!IndirectInheritsBindings(guest, DescribeIndirectProbeLayout(guest)), "Ray dispatch contains GPU addresses");
    args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    for (const UINT invalid_stride : {8u, 13u}) {
        guest.ByteStride = invalid_stride;
        ok &= Check(!IndirectInheritsBindings(guest, DescribeIndirectProbeLayout(guest)), "Invalid indirect stride");
    }
    return ok;
}

bool TestReadableInputRegion() {
    using xsx::d3d::ReadableInputRegion;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto page = system.dwPageSize;
    auto* allocation = static_cast<BYTE*>(VirtualAlloc(nullptr, 5ULL * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!Check(allocation != nullptr, "Allocate protected input regions")) return false;
    DWORD old{};
    bool ok = VirtualProtect(allocation + 2 * page, page, PAGE_READONLY, &old) &&
              VirtualProtect(allocation + 3 * page, page, PAGE_NOACCESS, &old) &&
              VirtualProtect(allocation + 4 * page, page, PAGE_READWRITE | PAGE_GUARD, &old);
    if (ok) {
        const auto base = reinterpret_cast<UINT64>(allocation);
        ReadableInputRegion group;
        ok &= Check(group.ReadableBytes(base, 32) == 32 && group.ReadableBytes(base + page, 16) == 16 &&
                    group.Queries() == 1, "Same readable mapping was queried again");
        ok &= Check(group.ReadableBytes(base + 2 * page - 8, 32) == 32, "Crossing two readable protections");
        ok &= Check(group.ReadableBytes(base + 3 * page - 8, 16) == 8, "Input crosses PAGE_NOACCESS");
        ok &= Check(!group.ReadableBytes(base + 4 * page, 1), "Guard page entered readable span");
        ok &= Check(!group.ReadableBytes(UINT64_MAX - 1, 4), "Input span wrapped");
        ok &= Check(group.ReadableBytes(base, 4) == 4, "Warm a valid source before its mapping changes");
        ok &= VirtualProtect(allocation, page, PAGE_NOACCESS, &old) != 0;
        BYTE copied{};
        SIZE_T count{};
        ok &= Check(!ReadProcessMemory(GetCurrentProcess(), allocation, &copied, 1, &count) && !count,
                    "Inaccessible source was accepted by the final upload read");
        ok &= VirtualProtect(allocation + page, page, PAGE_EXECUTE, &old) != 0;
        ok &= Check(!ReadableInputRegion{}.ReadableBytes(base + page, 4), "Fresh group reused obsolete protection");
    }
    VirtualFree(allocation, 0, MEM_RELEASE);
    return ok;
}

template <typename Fn>
Fn Slot(void* obj, std::size_t byte_offset) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byte_offset / sizeof(void*)]);
}

// PKT-47 (DEC-228): while a bind waits, a queued speculative prewarm job does not start (it runs as soon as the last
// wait ends); every other job still runs, so the pool does not idle while title threads bind back to back.
bool TestAsyncPsoBindWaitHold() {
    xsx::d3d::AsyncPsoCompilerPool pool;
    pool.Start(2u);
    std::atomic<int> ran{0};
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE other_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const auto still_queued = [&] { return WaitForSingleObject(done, 150u) == WAIT_TIMEOUT && ran.load() == 0; };
    bool held = false;
    bool other_ran = false;
    {
        xsx::d3d::AsyncPsoCompilerPool::BindWait outer(pool);  // queue empty: not counted
        pool.Enqueue(xsx::d3d::AsyncPsoPriority::Prewarm, [&] { ran.fetch_add(1); SetEvent(done); });
        held = still_queued();
        {
            xsx::d3d::AsyncPsoCompilerPool::BindWait inner(pool);  // finds queued work: counted
            held = held && still_queued();
            // A job of the title's own pipelines runs although a bind waits.
            pool.Enqueue(xsx::d3d::AsyncPsoPriority::PreviouslyBound, [&] { SetEvent(other_done); });
            other_ran = WaitForSingleObject(other_done, 5000u) == WAIT_OBJECT_0;
            held = held && still_queued();
        }
        held = held && still_queued();  // the outer wait still holds the prewarm job
    }
    const bool resumed = WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0 && ran.load() == 1;
    pool.WaitForIdle();
    const auto holds = pool.GetHeldBindWaits();
    pool.Shutdown();
    CloseHandle(done);
    CloseHandle(other_done);
    return Check(held && other_ran && resumed && holds == 1u,
                 "BindWait holds queued prewarm jobs until the last bind wait ends; other jobs run");
}

// PKT-31 (RA R-06): a pipeline job that throws is reported and counted; the worker goes on with the next job
// (before, the exception left the noexcept worker loop and ended the process through std::terminate).
// AUD-22 (A22-01): a job holding the last reference of the device destroys the device, and with it the pool, when the
// worker releases the job. The worker must not touch the freed pool afterwards. (A22-08): WaitForIdle returns once the
// pool shuts down, also while a bind wait holds queued jobs back.
bool TestAsyncPsoPoolLifetime() {
    struct Owner {
        xsx::d3d::AsyncPsoCompilerPool* pool;
        HANDLE released;
        Owner(xsx::d3d::AsyncPsoCompilerPool* p, HANDLE e) : pool(p), released(e) {}
        Owner(const Owner&) = delete;
        Owner& operator=(const Owner&) = delete;
        ~Owner() {
            pool->Shutdown(); // runs on the worker, as ~XboxDevice does
            delete pool;
            SetEvent(released);
        }
    };
    bool ok = true;
    for (int round = 0; round < 32 && ok; ++round) {
        auto* pool = new xsx::d3d::AsyncPsoCompilerPool();
        pool->Start(2u);
        HANDLE released = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        {
            auto owner = std::make_shared<Owner>(pool, released);
            pool->Enqueue(xsx::d3d::AsyncPsoPriority::Prewarm, [owner] { (void)owner; });
        }
        ok &= Check(WaitForSingleObject(released, 10000) == WAIT_OBJECT_0,
                    "AUD-22: a job holding the pool's last owner did not release it");
        CloseHandle(released);
    }
    xsx::d3d::AsyncPsoCompilerPool held;
    held.Start(1u);
    std::atomic<bool> idle_returned{false};
    std::thread waiter;
    {
        xsx::d3d::AsyncPsoCompilerPool::BindWait hold(held);
        held.Enqueue(xsx::d3d::AsyncPsoPriority::Graphics, [] {});
        waiter = std::thread([&] { held.WaitForIdle(); idle_returned.store(true); });
        Sleep(50);
        held.Shutdown();
        for (int i = 0; i < 200 && !idle_returned.load(); ++i) Sleep(10);
        ok &= Check(idle_returned.load(), "AUD-22: WaitForIdle did not return after Shutdown with held jobs");
    }
    if (!idle_returned.load()) waiter.detach(); else waiter.join();
    if (ok) std::printf("[PASS] AUD-22 pool lifetime: a worker releasing the last owner, WaitForIdle after Shutdown\n");
    return ok;
}

bool TestAsyncPsoJobException() {
    xsx::d3d::AsyncPsoCompilerPool pool;
    pool.Start(1u);
    std::atomic<int> ran{0};
    pool.Enqueue(xsx::d3d::AsyncPsoPriority::Graphics, [] { throw std::runtime_error("PKT-31 test job"); });
    pool.Enqueue(xsx::d3d::AsyncPsoPriority::Graphics, [] { throw 7; });
    pool.Enqueue(xsx::d3d::AsyncPsoPriority::Graphics, [&] { ran.fetch_add(1); });
    pool.WaitForIdle();
    const bool ok = pool.GetFailedCount() == 2u && ran.load() == 1 && pool.GetCompletedCount() == 3u;
    pool.Shutdown();
    return Check(ok, "PKT-31: a throwing pipeline job ended the worker or was not counted");
}

HWND CreateHiddenTestWindow(UINT w, UINT h) {
    return CreateWindowExW(0, L"STATIC", L"XSX_PKT05_TEST", WS_OVERLAPPEDWINDOW,
                           0, 0, static_cast<int>(w), static_cast<int>(h),
                           nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

// --- OMSetSampleMaskX (DEC-193) with native shaders ---
std::vector<std::uint8_t> CompileTestShader(const char* hlsl, xsx::shader::ShaderStage stage) {
    auto compiled = xsx::shader::CompileHlslToSignedDxil(hlsl, "main", stage, 6u);
    if (!compiled.success) std::fprintf(stderr, "  test shader: %s\n", compiled.errors.substr(0, 300).c_str());
    return compiled.success ? std::move(compiled.bytecode) : std::vector<std::uint8_t>{};
}
constexpr const char* kFullScreenVs =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    const float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);\n"
    "}\n";
constexpr const char* kRedPs = "float4 main() : SV_Target { return float4(1.0f, 0.0f, 0.0f, 1.0f); }\n";
constexpr const char* kWritingPs =
    "RWByteAddressBuffer marks : register(u0);\n"
    "float4 main(float4 position : SV_Position) : SV_Target {\n"
    "    uint previous;\n"
    "    marks.InterlockedAdd(0, 1, previous);\n"
    "    return float4(0.0f, 1.0f, 0.0f, 1.0f);\n"
    "}\n";
constexpr std::uint32_t kBlue = 0xFFFF0000u, kRed = 0xFF0000FFu, kGreen = 0xFF00FF00u;

// A root signature from the title's device (one root UAV u0); the device adds its system parameters.
void* MakeTitleRootSignature(void* dev) {
    D3D12_ROOT_PARAMETER uav{};
    uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav.Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC desc{1, &uav, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    ID3DBlob* blob = nullptr;
    void* rs = nullptr;
    if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
        Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
            dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
    if (blob) blob->Release();
    return rs;
}

struct QuadMaskTarget {
    void* texture = nullptr;
    void* heap = nullptr;
    std::uint64_t handle = 0;
};
QuadMaskTarget MakeQuadMaskTarget(void* dev, UINT samples, bool depth) {
    QuadMaskTarget target;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1,
                                   depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM, {samples, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &target.texture);
    const D3D12_DESCRIPTOR_HEAP_DESC hd{depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &hd, xsx::d3d::kIidID3D12DescriptorHeap, &target.heap);
    if (!target.texture || !target.heap) return target;
    target.handle = Slot<std::uint64_t(WINAPI*)(void*)>(target.heap, 0x48)(target.heap);
    Slot<void(WINAPI*)(void*, void*, const void*, std::uint64_t)>(dev, depth ? 0xA8 : 0xA0)(dev, target.texture, nullptr, target.handle);
    return target;
}

void* MakeQuadMaskPso(void* dev, void* rs, const std::vector<std::uint8_t>& vs, const std::vector<std::uint8_t>* ps,
                      UINT samples, UINT sample_mask, bool depth_only) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(rs);
    desc.VS = {vs.data(), vs.size()};
    if (ps) desc.PS = {ps->data(), ps->size()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = sample_mask;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    if (depth_only) {
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    } else {
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleDesc = {samples, 0};
    void* pso = nullptr;
    Slot<HRESULT(WINAPI*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x50)(
        dev, &desc, xsx::d3d::kIidID3D12PipelineState, &pso);
    return pso;
}

// Root signature, pipeline, viewport and a cleared target; the draw follows separately.
void BeginQuadMaskPass(void* cl, void* rs, void* pso, const QuadMaskTarget& target, bool depth, D3D12_GPU_VIRTUAL_ADDRESS marks = 0) {
    Slot<void(WINAPI*)(void*, void*)>(cl, 0x110)(cl, rs);
    Slot<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
    if (marks) Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x170)(cl, 0u, marks);
    Slot<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl, 0xA0)(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, 8, 8};
    Slot<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl, 0xA8)(cl, 1u, &viewport);
    Slot<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl, 0xB0)(cl, 1u, &scissor);
    const D3D12_CPU_DESCRIPTOR_HANDLE handle{static_cast<SIZE_T>(target.handle)};
    using SetTargetsFn = void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
    if (depth) {
        Slot<SetTargetsFn>(cl, 0x190)(cl, 0u, nullptr, FALSE, &handle);
        Slot<void(WINAPI*)(void*, std::uint64_t, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*)>(cl, 0x198)(
            cl, target.handle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0u, 0u, nullptr);
    } else {
        Slot<SetTargetsFn>(cl, 0x190)(cl, 1u, &handle, FALSE, nullptr);
        const FLOAT blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(cl, 0x1A0)(cl, target.handle, blue, 0u, nullptr);
    }
}
// Device slot 73 CreateCommandListX(pDesc, pCommandAllocator, pInitialState, riid, ppCommandList).
using CreateCommandListXFn = HRESULT(WINAPI*)(void*, const xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC*, void*, void*, REFIID, void**);

void SetQuadMask(void* cl, UINT64 mask) { Slot<void(WINAPI*)(void*, UINT64)>(cl, 0x470)(cl, mask); }
void DrawFullScreen(void* cl) { Slot<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x60)(cl, 3u, 1u, 0u, 0u); }

} // namespace

// The command list table follows the Scarlett function table order. Slots without real
// behaviour stop the title (trap) unless they are pure hints, and the moved methods,
// value waits and bottom-of-pipe writes behave as the guest API defines them.
DWORD RunAbortChild(const char* scenario, std::string* report = nullptr, const char* env_name = nullptr,
                    const char* env_value = nullptr);

bool TestCommandListAbi(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using xsx::d3d::abi::Interface;
    using xsx::d3d::abi::SlotKind;
    struct Anchor { Interface iface; UINT slot; const char* method; SlotKind kind; };
    const Anchor anchors[] = {
        {Interface::CommandList, 28, "BeginQuery", SlotKind::implemented},
        {Interface::CommandList, 31, "SetPredication", SlotKind::implemented},
        {Interface::CommandList, 57, "BeginEvent", SlotKind::implemented},
        {Interface::CommandList, 59, "InsertGpuMarker", SlotKind::hint},
        {Interface::CommandList, 62, "CopyMemoryToMemoryX", SlotKind::implemented},
        {Interface::CommandList, 63, "FillMemoryWith32BitValueX", SlotKind::trap},
        {Interface::CommandList, 73, "Wait32BitValueX", SlotKind::implemented},
        {Interface::CommandList, 75, "SetPixelShaderDepthForceZOrderX", SlotKind::implemented},
        {Interface::CommandList, 85, "CopyTextureRegionX", SlotKind::implemented},
        {Interface::CommandList, 86, "CopyResourceX", SlotKind::implemented},
        {Interface::CommandList, 95, "KickoffX", SlotKind::trap},
        {Interface::CommandList, 128, "RSSetShadingRateX", SlotKind::implemented},
        {Interface::CommandList, 142, "OMSetSampleMaskX", SlotKind::implemented},
        {Interface::CommandList, 100, "DispatchMeshX", SlotKind::trap},
        {Interface::CommandList, 101, "DriverHintX", SlotKind::hint},
        {Interface::CommandList, 103, "SampleCountersX", SlotKind::trap},
        {Interface::CommandList, 119, "BuildRaytracingAccelerationStructure", SlotKind::implemented},
        {Interface::CommandList, 129, "DispatchMesh", SlotKind::implemented},
        {Interface::CommandList, 131, "SyncTopOfPipeX", SlotKind::implemented},
        {Interface::CommandList, 148, "AllocateFromCommandAllocatorX", SlotKind::implemented},
        {Interface::CommandList, 150, "<slot beyond guest table>", SlotKind::trap},
        {Interface::CommandQueue, 20, "PIXGpuCaptureNextFrame", SlotKind::hint},
        {Interface::CommandQueue, 25, "SignalX", SlotKind::implemented},
        {Interface::CommandQueue, 27, "KickoffX", SlotKind::implemented},
        {Interface::CommandQueue, 28, "GetDesc", SlotKind::implemented},
        {Interface::CommandQueue, 29, "CopyPageMappingsX", SlotKind::trap},
        {Interface::CommandQueue, 32, "PresentX", SlotKind::implemented},
        {Interface::CommandQueue, 37, "WaitX", SlotKind::implemented},
        {Interface::Device, 44, "CreatePlacedResourceX", SlotKind::trap},
        {Interface::Device, 49, "SetDriverHintX", SlotKind::hint},
        {Interface::Device, 60, "CreateGraphicsPipelineStateX", SlotKind::implemented},
        {Interface::Device, 63, "CreateDerivedComputePipelineStateX", SlotKind::trap},
        {Interface::Device, 76, "CreateCommittedResourceX", SlotKind::trap},
        {Interface::Device, 92, "CreateCommittedResource1", SlotKind::implemented},
        {Interface::Device, 111, "CreateSamplerFeedbackUnorderedAccessViewX", SlotKind::implemented},
        {Interface::Device, 128, "CreatePlacedResource2", SlotKind::trap},
        {Interface::PipelineState, 7, "GetDevice", SlotKind::implemented},
        {Interface::PipelineState, 13, "PatchShadersX", SlotKind::trap},
        {Interface::Resource, 15, "GetPlacementDescX", SlotKind::trap},
        {Interface::Resource, 16, "GetValidationFlagsX", SlotKind::hint},
        {Interface::Resource, 19, "GetDesc1", SlotKind::implemented},
        {Interface::Fence, 12, "GetGpuAddressX", SlotKind::implemented},
        {Interface::DescriptorHeap, 11, "GetSamplerBorderColorTableX", SlotKind::trap},
        {Interface::CommandAllocator, 9, "SetAllocatorCallbackX", SlotKind::implemented},
        {Interface::DxgiOutput, 10, "WaitForVBlank", SlotKind::trap},
        {Interface::DxgiAdapter, 14, "QueryVideoMemoryInfo", SlotKind::implemented},
        {Interface::DxgiDevice, 17, "Trim", SlotKind::hint},
    };
    bool ok = true;
    for (const auto& anchor : anchors) {
        const char* method = nullptr;
        UINT kind = 0;
        const bool described = SUCCEEDED(diag->DescribeAbiSlot(static_cast<UINT>(anchor.iface), anchor.slot, &method, &kind));
        const bool match = described && method && std::strcmp(method, anchor.method) == 0 &&
                           kind == static_cast<UINT>(anchor.kind);
        ok &= Check(match, "Guest vtable slot does not follow the Scarlett table");
        if (!match) std::fprintf(stderr, "  interface %u slot %u: %s kind %u\n", static_cast<UINT>(anchor.iface),
                                 anchor.slot, method ? method : "-", kind);
    }
    // Slot counts per table: size, hints and traps.
    struct Count { Interface iface; UINT size, hints, traps; };
    const Count counts[] = {
        // PKT-28 implemented EnqueueMakeResident (one device trap less); PKT-30 (RA R-04) gave the pipeline-state and
        // resource slots their semantics (pipeline state: the hint and three traps, resource: one trap).
        {Interface::CommandList, 192, 11, 81}, {Interface::Device, 192, 17, 101}, {Interface::CommandQueue, 40, 8, 6},
        {Interface::PipelineState, 14, 0, 5}, {Interface::Resource, 20, 2, 1}, {Interface::Fence, 24, 0, 11},
        {Interface::DescriptorHeap, 16, 0, 5}, {Interface::CommandAllocator, 192, 0, 182},
        {Interface::StateObjectProperties, 8, 0, 1}, {Interface::DxgiOutput, 32, 0, 22},
        {Interface::DxgiAdapter, 24, 0, 11}, {Interface::DxgiDevice, 24, 2, 15},
    };
    for (const auto& count : counts) {
        UINT hints = 0, traps = 0, slots = 0;
        for (UINT slot = 0; slot < 256; ++slot) {
            const char* method = nullptr;
            UINT kind = 0;
            if (FAILED(diag->DescribeAbiSlot(static_cast<UINT>(count.iface), slot, &method, &kind))) break;
            ++slots;
            hints += kind == static_cast<UINT>(SlotKind::hint);
            traps += kind == static_cast<UINT>(SlotKind::trap);
        }
        const bool match = slots == count.size && hints == count.hints && traps == count.traps;
        ok &= Check(match, "Unexpected slot, hint or trap count");
        if (!match) std::fprintf(stderr, "  interface %u: slots=%u hints=%u traps=%u\n", static_cast<UINT>(count.iface),
                                 slots, hints, traps);
    }
    if (!ok) return false;

    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**);
    using CreateQueueFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateFenceFn = HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using Write32Fn = void(WINAPI*)(void*, std::uint64_t, UINT, UINT, UINT);
    using Write64Fn = void(WINAPI*)(void*, std::uint64_t, UINT64, UINT, UINT);
    using Wait32Fn = void(WINAPI*)(void*, std::uint64_t, D3D12_COMPARISON_FUNC, UINT, UINT, UINT);
    using Wait64Fn = void(WINAPI*)(void*, std::uint64_t, D3D12_COMPARISON_FUNC, UINT64, UINT);
    using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*);
    using SignalFn = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);
    constexpr UINT kFlushBaseCoherency = 0x1u, kSystemTimestamp = 0x2u;

    void* queue = nullptr;
    void* alloc = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    if (!Check(SUCCEEDED(Slot<CreateQueueFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue)) && queue &&
                   SUCCEEDED(Slot<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                            __uuidof(ID3D12CommandAllocator), &alloc)) && alloc &&
                   SUCCEEDED(Slot<CreateFenceFn>(dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                                             reinterpret_cast<void**>(&fence))) && fence,
               "Create command list ABI test objects")) return false;
    // Several lists are open at once, each on its own allocator.
    std::vector<void*> allocators{alloc};
    const auto open_list = [&] {
        void* list_alloc = nullptr;
        void* cl = nullptr;
        if (SUCCEEDED(Slot<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     __uuidof(ID3D12CommandAllocator), &list_alloc)) && list_alloc) {
            allocators.push_back(list_alloc);
            Slot<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, list_alloc, nullptr,
                                        xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
        }
        return cl;
    };
    std::uint64_t fence_value = 0;
    const auto run = [&](std::initializer_list<void*> lists) {
        std::vector<void*> recorded(lists);
        bool closed = true;
        for (void* cl : recorded) closed &= SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
        if (!closed) std::fprintf(stderr, "  a command list failed to close\n");
        Slot<ExecuteFn>(queue, 0x50)(queue, static_cast<UINT>(recorded.size()), recorded.data());
        Slot<SignalFn>(queue, 0x80)(queue, fence, ++fence_value);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(fence_value, done)) &&
                              WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
        if (done) CloseHandle(done);
        return closed && finished;
    };

    // Queue slots with the Scarlett signatures: GetDesc (28), SignalX (25), Signal2X (34), WaitX (37).
    D3D12_COMMAND_QUEUE_DESC described{};
    described.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    Slot<void(WINAPI*)(void*, D3D12_COMMAND_QUEUE_DESC*)>(queue, 0xE0)(queue, &described);
    ok &= Check(described.Type == D3D12_COMMAND_LIST_TYPE_DIRECT, "Queue GetDesc (+0xE0) did not describe the queue");
    const UINT64 signal_x = ++fence_value, signal_2x = ++fence_value;
    ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, UINT)>(queue, 0xC8)(queue, fence, signal_x, 0u)) &&
                    SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, const void*, const void*)>(queue, 0x110)(
                        queue, fence, signal_2x, nullptr, nullptr)) &&
                    SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, const void*)>(queue, 0x128)(
                        queue, fence, signal_2x, nullptr)),
                "Queue SignalX, Signal2X or WaitX failed");
    HANDLE signalled = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ok &= Check(signalled && SUCCEEDED(fence->SetEventOnCompletion(signal_2x, signalled)) &&
                    WaitForSingleObject(signalled, 5000) == WAIT_OBJECT_0,
                "Queue SignalX/Signal2X did not signal the fence");
    if (signalled) CloseHandle(signalled);

    // Device slot 92 CreateCommittedResource1 takes the protected session before riid;
    // resource slot 19 is GetDesc1 (returned through a hidden pointer).
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC buffer_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* buffer = nullptr;
    ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, void*, REFIID, void**)>(dev, 0x2E0)(
                    dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, nullptr,
                    xsx::d3d::kIidID3D12Resource, &buffer)) && buffer,
                "CreateCommittedResource1 (+0x2E0) failed");
    if (buffer) {
        D3D12_RESOURCE_DESC1 desc1{};
        Slot<D3D12_RESOURCE_DESC1*(WINAPI*)(D3D12_RESOURCE_DESC1*, void*)>(buffer, 0x98)(&desc1, buffer);
        ok &= Check(desc1.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc1.Width == 4096u,
                    "Resource GetDesc1 (+0x98) did not describe the resource");
        Slot<ULONG(WINAPI*)(void*)>(buffer, 0x10)(buffer);
    }

    // Slots 75/128/142 with values whose result the native pipeline reproduces exactly: no forced
    // Z order, an all-ones sample mask, and coarse pixel centres without coarse shading.
    {
        void* state_cl = open_list();
        if (!Check(state_cl != nullptr, "Open command list")) return false;
        struct ShadingRateSettingsX { UINT type; UINT value; } centres{1u, 0x00001100u};
        Slot<void(WINAPI*)(void*, BOOL)>(state_cl, 0x258)(state_cl, FALSE);
        Slot<void(WINAPI*)(void*, UINT64)>(state_cl, 0x470)(state_cl, ~0ULL);
        Slot<void(WINAPI*)(void*, const ShadingRateSettingsX*)>(state_cl, 0x400)(state_cl, &centres);
        Slot<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(state_cl, 0x60)(state_cl, 3u, 1u, 0u, 0u);
        ok &= Check(run({state_cl}), "Draw with exact slot 75/128/142 state did not complete");
        reinterpret_cast<IUnknown*>(state_cl)->Release();
    }

    // Slot 62 CopyMemoryToMemoryX for every endpoint combination, and slot 146 Barrier with global and
    // buffer groups on DEFAULT and UPLOAD buffers.
    {
        using CreateCommittedFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                   const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                   const D3D12_CLEAR_VALUE*, REFIID, void**);
        using CopyFn = void(WINAPI*)(void*, std::uint64_t, std::uint64_t, UINT64, UINT);
        constexpr UINT64 kBytes = 65536, kHalf = 4096;
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const auto create = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
            D3D12_HEAP_PROPERTIES heap{type};
            void* res = nullptr;
            Slot<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                              xsx::d3d::kIidID3D12Resource, &res);
            return res;
        };
        const auto gpu_va = [](void* res) { return Slot<std::uint64_t(WINAPI*)(void*)>(res, 0x58)(res); };
        const auto map = [](void* res) {
            void* data = nullptr;
            Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(res, 0x40)(res, 0u, nullptr, &data);
            return static_cast<std::uint8_t*>(data);
        };
        void* upload = create(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* upload_dst = create(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* target = create(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        auto* host = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4 * kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        ok &= Check(upload && upload_dst && target && host && gpu_va(upload) && gpu_va(target), "Create memory copy endpoints");
        if (upload && upload_dst && target && host) {
            std::uint8_t* pattern_a = map(upload);
            std::uint8_t* host_b = host;                 // host source
            std::uint8_t* host_out = host + kBytes;      // native -> host destination
            std::uint8_t* host_copy = host + 2 * kBytes; // host -> host destination
            for (UINT64 i = 0; i < kHalf; ++i) {
                pattern_a[i] = static_cast<std::uint8_t>(i * 7 + 1);
                host_b[i] = static_cast<std::uint8_t>(i * 13 + 5);
            }
            alignas(4) static volatile std::uint32_t copied_marker = 0;
            void* copies = open_list();
            const auto va = [](const void* p) { return reinterpret_cast<std::uint64_t>(p); };
            auto* copy = Slot<CopyFn>(copies, 0x1F0);
            copy(copies, gpu_va(target), gpu_va(upload), kHalf, 0u);                        // native -> native
            copy(copies, gpu_va(target) + kHalf, va(host_b), kHalf, 0u);                   // host -> native
            copy(copies, va(host_out), gpu_va(target), 2 * kHalf, 0u);                     // native -> host
            copy(copies, va(host_copy), va(host_b), kHalf, 0u);                            // host -> host
            copy(copies, gpu_va(upload_dst) + 256, va(host_b), kHalf, 0u);                 // host -> upload heap
            Slot<void(WINAPI*)(void*, std::uint64_t, UINT, UINT, UINT)>(copies, 0x238)(
                copies, va(const_cast<std::uint32_t*>(&copied_marker)), 1u, 0u, 0u);
            // Barrier groups: global, plus buffers in a DEFAULT and an UPLOAD heap.
            D3D12_GLOBAL_BARRIER global{D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_DEST,
                                        D3D12_BARRIER_ACCESS_COMMON};
            D3D12_BUFFER_BARRIER buffers[2]{};
            buffers[0] = {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_DEST,
                          D3D12_BARRIER_ACCESS_COMMON, static_cast<ID3D12Resource*>(target), 0, UINT64_MAX};
            buffers[1] = {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_SOURCE,
                          D3D12_BARRIER_ACCESS_COMMON, static_cast<ID3D12Resource*>(upload), 0, UINT64_MAX};
            D3D12_BARRIER_GROUP groups[2]{};
            groups[0].Type = D3D12_BARRIER_TYPE_GLOBAL;
            groups[0].NumBarriers = 1;
            groups[0].pGlobalBarriers = &global;
            groups[1].Type = D3D12_BARRIER_TYPE_BUFFER;
            groups[1].NumBarriers = 2;
            groups[1].pBufferBarriers = buffers;
            Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(copies, 0x490)(copies, 2u, groups);
            ok &= Check(run({copies}), "Memory copies and barriers did not complete");
            bool data_ok = copied_marker == 1u;
            const std::uint8_t* upload_out = map(upload_dst) + 256;
            for (UINT64 i = 0; i < kHalf; ++i) {
                data_ok &= host_out[i] == pattern_a[i] && host_out[kHalf + i] == host_b[i] && host_copy[i] == host_b[i] &&
                           upload_out[i] == host_b[i];
            }
            ok &= Check(data_ok, "CopyMemoryToMemoryX endpoints did not receive the source bytes before the fence");
            ok &= Check(diag->GetNativeDevice()->GetDeviceRemovedReason() == S_OK, "Memory copies removed the device");
            reinterpret_cast<IUnknown*>(copies)->Release();
        }
        for (void* res : {upload, upload_dst, target}) if (res) Slot<ULONG(WINAPI*)(void*)>(res, 0x10)(res);
        if (host) VirtualFree(host, 0, MEM_RELEASE);
    }

    // Slot 146 Barrier with texture groups in Scarlett layout values: whole textures, single mips and
    // indices, texture GENERIC_READ, a lazy placed texture; slot 62 inside one DEFAULT buffer and into a
    // placed UPLOAD buffer over guest memory. With the debug layer (XSX_D3D12_DEBUG=1) it must stay silent.
    {
        using CreateCommittedFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                   const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                   const D3D12_CLEAR_VALUE*, REFIID, void**);
        using CreatePlacedXFn = HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t,
                                                 const D3D12_CLEAR_VALUE*, REFIID, void**);
        using CopyTextureFn = void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                            const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
        using CopyFn = void(WINAPI*)(void*, std::uint64_t, std::uint64_t, UINT64, UINT);
        enum : UINT {
            kCommon = 0, kGenericRead = 1, kRenderTarget = 2, kUav = 3, kDepthWrite = 4, kShaderResource = 6,
            kCopySource = 7, kCopyDest = 8, kDirectGenericRead = 19, kPresent = 31, kUndefined = 0xFFFFFFFFu
        };
        ID3D12InfoQueue* info = nullptr;
        if (FAILED(diag->GetNativeDevice()->QueryInterface(IID_PPV_ARGS(&info)))) info = nullptr;
        const UINT64 info_start = info ? info->GetNumStoredMessages() : 0;
        const auto release = [](void* obj) { if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj); };
        const auto gpu_va = [](void* res) { return Slot<std::uint64_t(WINAPI*)(void*)>(res, 0x58)(res); };
        const auto va = [](const void* ptr) { return reinterpret_cast<std::uint64_t>(ptr); };
        const auto map = [](void* res) {
            void* data = nullptr;
            Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(res, 0x40)(res, 0u, nullptr, &data);
            return static_cast<std::uint8_t*>(data);
        };
        const auto texture = [&](UINT16 mips, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, mips, format, {1, 0},
                                           D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
            void* res = nullptr;
            Slot<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              xsx::d3d::kIidID3D12Resource, &res);
            return res;
        };
        const auto make_buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
            const D3D12_HEAP_PROPERTIES heap{type};
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            void* res = nullptr;
            Slot<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                              xsx::d3d::kIidID3D12Resource, &res);
            return res;
        };
        constexpr D3D12_BARRIER_SUBRESOURCE_RANGE kAll{0xFFFFFFFFu, 0, 0, 0, 0, 0};
        const auto mip = [](UINT first) { return D3D12_BARRIER_SUBRESOURCE_RANGE{first, 1, 0, 1, 0, 1}; };
        const auto barrier = [](void* cl, void* res, UINT before, UINT after, D3D12_BARRIER_SYNC sync_before,
                                D3D12_BARRIER_SYNC sync_after, D3D12_BARRIER_ACCESS access_before,
                                D3D12_BARRIER_ACCESS access_after, D3D12_BARRIER_SUBRESOURCE_RANGE range) {
            D3D12_TEXTURE_BARRIER b{sync_before, sync_after, access_before, access_after,
                                    static_cast<D3D12_BARRIER_LAYOUT>(before), static_cast<D3D12_BARRIER_LAYOUT>(after),
                                    static_cast<ID3D12Resource*>(res), range, D3D12_TEXTURE_BARRIER_FLAG_NONE};
            D3D12_BARRIER_GROUP group{};
            group.Type = D3D12_BARRIER_TYPE_TEXTURE;
            group.NumBarriers = 1;
            group.pTextureBarriers = &b;
            Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(cl, 0x490)(cl, 1u, &group);
        };
        const auto copy_to_readback = [](void* cl, void* readback, void* tex, UINT sub, UINT size) {
            D3D12_TEXTURE_COPY_LOCATION to{static_cast<ID3D12Resource*>(readback), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, size, size, 1, 256}};
            D3D12_TEXTURE_COPY_LOCATION from{static_cast<ID3D12Resource*>(tex), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = sub;
            Slot<CopyTextureFn>(cl, 0x80)(cl, &to, 0, 0, 0, &from, nullptr);
        };
        const auto removed = [&] { return diag->GetNativeDevice()->GetDeviceRemovedReason() != S_OK; };
        // Legacy states the open list tracks per subresource.
        const auto tracked = [&](void* cl, void* res, UINT sub) {
            UINT state = 0xFFFFFFFFu;
            return SUCCEEDED(diag->GetTrackedResourceState(cl, res, sub, &state)) ? state : 0xFFFFFFFFu;
        };
        constexpr UINT kSrvStates = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        // (a) RENDER_TARGET -> SHADER_RESOURCE on the whole texture; the cleared texels reach a readback buffer.
        void* rt = texture(1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        void* readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 64 * 256, D3D12_RESOURCE_STATE_COPY_DEST);
        void* rtv_heap = nullptr;
        const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &rtv_desc, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
        ok &= Check(rt && readback && rtv_heap, "Create render target barrier fixtures");
        if (rt && readback && rtv_heap) {
            const std::uint64_t rtv = Slot<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap);
            Slot<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(dev, rt, nullptr, rtv);
            void* cl = open_list();
            barrier(cl, rt, kCommon, kRenderTarget, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_RENDER_TARGET,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET, kAll);
            const FLOAT color[4] = {0.2f, 0.4f, 0.6f, 1.0f};
            Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(cl, 0x1A0)(cl, rtv, color, 0u, nullptr);
            barrier(cl, rt, kRenderTarget, kShaderResource, D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            ok &= Check(tracked(cl, rt, 0) == kSrvStates, "RENDER_TARGET -> SHADER_RESOURCE did not reach the shader read state");
            copy_to_readback(cl, readback, rt, 0, 64);
            ok &= Check(run({cl}), "Render target texture barriers did not complete");
            const auto* texels = reinterpret_cast<const std::uint32_t*>(map(readback));
            bool cleared = texels != nullptr;
            for (UINT i = 0; cleared && i < 64 * 64; ++i) cleared = texels[i] == 0xFF996633u;
            ok &= Check(cleared, "Texels cleared before RENDER_TARGET -> SHADER_RESOURCE did not reach the readback");
            ok &= Check(!removed(), "Render target texture barriers removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }

        // (b) UNORDERED_ACCESS -> UNORDERED_ACCESS keeps the layout and synchronizes the accesses.
        void* storage = texture(1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        // (c) mip 0 SHADER_RESOURCE beside mip 1 UNORDERED_ACCESS, joined by an index barrier, split again at Close.
        void* mipped = texture(2, DXGI_FORMAT_R8G8B8A8_UNORM,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        void* mip_rtv_heap = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &rtv_desc, xsx::d3d::kIidID3D12DescriptorHeap, &mip_rtv_heap);
        // (d) texture GENERIC_READ: shader reads and copy source, with depth read on a depth texture.
        void* readable = texture(2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        void* depth = texture(1, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        ok &= Check(storage && mipped && mip_rtv_heap && readable && depth, "Create texture barrier fixtures");
        if (storage && mipped && mip_rtv_heap && readable && depth) {
            void* uav = open_list();
            barrier(uav, storage, kCommon, kUav, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, kAll);
            barrier(uav, storage, kUav, kUav, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, kAll);
            ok &= Check(tracked(uav, storage, 0) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "UAV -> UAV left the UAV state");
            barrier(uav, storage, kUav, kPresent, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_NO_ACCESS, kAll);
            ok &= Check(tracked(uav, storage, 0) == D3D12_RESOURCE_STATE_COMMON, "Scarlett PRESENT (31) did not map to COMMON");
            ok &= Check(run({uav}), "UNORDERED_ACCESS texture barriers did not complete");
            void* split = open_list();
            barrier(split, mipped, kCommon, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, mip(0));
            barrier(split, mipped, kCommon, kUav, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, mip(1));
            ok &= Check(tracked(split, mipped, 0) == kSrvStates && tracked(split, mipped, 1) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        "Mip 0 SHADER_RESOURCE and mip 1 UNORDERED_ACCESS were not tracked apart");
            barrier(split, mipped, kUav, kShaderResource, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, {1, 0, 0, 0, 0, 0});
            ok &= Check(tracked(split, mipped, 0) == kSrvStates && tracked(split, mipped, 1) == kSrvStates,
                        "A subresource index barrier did not move mip 1");
            barrier(split, mipped, kShaderResource, kCopyDest, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_COPY,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_DEST, mip(1));
            ok &= Check(tracked(split, mipped, 0) == kSrvStates && tracked(split, mipped, 1) == D3D12_RESOURCE_STATE_COPY_DEST,
                        "Mip 1 COPY_DEST beside mip 0 SHADER_RESOURCE was not tracked");
            // Clearing the render target view of mip 1 moves only mip 1.
            D3D12_RENDER_TARGET_VIEW_DESC mip_view{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
            mip_view.Texture2D.MipSlice = 1;
            const std::uint64_t mip_rtv = Slot<std::uint64_t(WINAPI*)(void*)>(mip_rtv_heap, 0x48)(mip_rtv_heap);
            Slot<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(
                dev, mipped, &mip_view, mip_rtv);
            const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(split, 0x1A0)(
                split, mip_rtv, black, 0u, nullptr);
            ok &= Check(tracked(split, mipped, 0) == kSrvStates && tracked(split, mipped, 1) == D3D12_RESOURCE_STATE_RENDER_TARGET,
                        "Clearing the mip 1 render target view moved the whole split texture");
            ok &= Check(run({split}), "Per-mip texture barriers did not complete");
            // The next list starts from COMMON; a copy from mip 1 of the split texture moves only mip 1.
            void* next = open_list();
            barrier(next, mipped, kCommon, kCopyDest, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COPY,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_COPY_DEST, mip(0));
            ok &= Check(tracked(next, mipped, 0) == D3D12_RESOURCE_STATE_COPY_DEST &&
                            tracked(next, mipped, 1) == D3D12_RESOURCE_STATE_COMMON,
                        "A new list did not start from COMMON after Close restored the split texture");
            copy_to_readback(next, readback, mipped, 1, 32);
            ok &= Check(tracked(next, mipped, 0) == D3D12_RESOURCE_STATE_COPY_DEST &&
                            tracked(next, mipped, 1) == D3D12_RESOURCE_STATE_COPY_SOURCE,
                        "A copy from mip 1 of a split texture moved mip 0");
            ok &= Check(run({next}), "A copy from a split texture did not complete");
            void* generic = open_list();
            barrier(generic, readable, kCommon, kGenericRead, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_ALL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            barrier(generic, readable, kGenericRead, kCopySource, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_COPY,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE, mip(1));
            ok &= Check(tracked(generic, readable, 0) == (kSrvStates | D3D12_RESOURCE_STATE_COPY_SOURCE) &&
                            tracked(generic, readable, 1) == D3D12_RESOURCE_STATE_COPY_SOURCE,
                        "Texture GENERIC_READ is not shader reads plus copy source");
            ok &= Check(run({generic}), "Texture GENERIC_READ barriers did not complete");
            void* depth_read = open_list();
            barrier(depth_read, depth, kCommon, kDepthWrite, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, kAll);
            barrier(depth_read, depth, kDepthWrite, kGenericRead, D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_SYNC_ALL_SHADING,
                    D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            barrier(depth_read, depth, kGenericRead, kDirectGenericRead, D3D12_BARRIER_SYNC_ALL_SHADING,
                    D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            // A guest global barrier from depth writes to shader reads (rejected by a desktop global barrier).
            D3D12_GLOBAL_BARRIER depth_global{D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_SYNC_ALL_SHADING,
                                              D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE};
            D3D12_BARRIER_GROUP global_group{};
            global_group.Type = D3D12_BARRIER_TYPE_GLOBAL;
            global_group.NumBarriers = 1;
            global_group.pGlobalBarriers = &depth_global;
            Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(depth_read, 0x490)(depth_read, 1u, &global_group);
            ok &= Check(tracked(depth_read, depth, 0) ==
                            (kSrvStates | D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_DEPTH_READ),
                        "Depth texture GENERIC_READ is not shader reads, copy source and depth read");
            ok &= Check(run({depth_read}), "Depth texture GENERIC_READ barriers did not complete");
            ok &= Check(!removed(), "UAV, per-mip or GENERIC_READ texture barriers removed the device");
            for (void* cl : {uav, split, next, generic, depth_read}) reinterpret_cast<IUnknown*>(cl)->Release();
        }

        // A compute list receives only compute stages and accesses: pixel shading becomes SYNC_ALL,
        // render target and depth accesses fall away.
        void* compute_queue = nullptr;
        void* compute_alloc = nullptr;
        void* compute_cl = nullptr;
        D3D12_COMMAND_QUEUE_DESC compute_desc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
            dev, &compute_desc, xsx::d3d::kIidID3D12CommandQueue, &compute_queue);
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator), &compute_alloc);
        if (compute_alloc)
            Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                dev, 0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, compute_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList,
                &compute_cl);
        ok &= Check(compute_queue && compute_cl && storage, "Create compute barrier fixtures");
        if (compute_queue && compute_cl && storage) {
            barrier(compute_cl, storage, kCommon, kUav, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, kAll);
            const D3D12_GLOBAL_BARRIER graphics[2]{
                {D3D12_BARRIER_SYNC_DRAW, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE,
                 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS},
                {D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_NON_PIXEL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
                 D3D12_BARRIER_ACCESS_UNORDERED_ACCESS}};
            D3D12_BARRIER_GROUP group{};
            group.Type = D3D12_BARRIER_TYPE_GLOBAL;
            group.NumBarriers = 2;
            group.pGlobalBarriers = graphics;
            Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(compute_cl, 0x490)(compute_cl, 1u, &group);
            ok &= Check(tracked(compute_cl, storage, 0) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        "A compute list texture barrier did not reach UNORDERED_ACCESS");
            const bool closed = SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(compute_cl, 0x48)(compute_cl));
            Slot<ExecuteFn>(compute_queue, 0x50)(compute_queue, 1u, &compute_cl);
            Slot<SignalFn>(compute_queue, 0x80)(compute_queue, fence, ++fence_value);
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(fence_value, done)) &&
                                  WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
            if (done) CloseHandle(done);
            ok &= Check(closed && finished, "Graphics stages in compute list barriers did not close or complete");
            ok &= Check(!removed(), "Compute list barriers removed the device");
        }
        if (compute_cl) reinterpret_cast<IUnknown*>(compute_cl)->Release();
        if (compute_alloc) reinterpret_cast<IUnknown*>(compute_alloc)->Release();
        if (compute_queue) reinterpret_cast<IUnknown*>(compute_queue)->Release();

        // (e) A lazy placed texture keeps its state for the first use; the barrier does not create it.
        void* guest_texture = XMemVirtualAlloc(nullptr, 0x100000u, MEM_RESERVE, 0u, PAGE_NOACCESS);
        D3D12_RESOURCE_DESC1 bc7{};
        bc7.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bc7.Width = 256;
        bc7.Height = 256;
        bc7.DepthOrArraySize = 1;
        bc7.MipLevels = 9;
        bc7.Format = DXGI_FORMAT_BC7_UNORM;
        bc7.SampleDesc = {1, 0};
        bc7.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | xsx::d3d::kGfx10Sw64KB_S_X);
        void* lazy = nullptr;
        if (guest_texture)
            Slot<CreatePlacedXFn>(dev, 0x428)(dev, va(guest_texture), &bc7, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &lazy);
        ok &= Check(lazy && !diag->UnwrapResourceNative(lazy), "Create a lazy placed texture");
        if (lazy) {
            void* cl = open_list();
            barrier(cl, lazy, kCommon, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            barrier(cl, lazy, kShaderResource, kCopySource, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_COPY,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE, mip(1));
            ok &= Check(run({cl}), "Texture barriers on a lazy placed texture did not complete");
            ok &= Check(!diag->UnwrapResourceNative(lazy), "A texture barrier created the lazy placed texture");
            ok &= Check(!removed(), "Texture barriers on a lazy placed texture removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }

        // (f) Slot 62 into a placed UPLOAD buffer over guest memory writes the guest memory and the native
        // buffer; a copy inside one DEFAULT buffer goes through a second buffer.
        constexpr UINT64 kBytes = 65536, kPart = 4096;
        auto* guest = static_cast<std::uint8_t*>(XMemVirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE));
        D3D12_RESOURCE_DESC1 placed_desc{};
        placed_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        placed_desc.Width = kBytes;
        placed_desc.Height = 1;
        placed_desc.DepthOrArraySize = 1;
        placed_desc.MipLevels = 1;
        placed_desc.SampleDesc.Count = 1;
        placed_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* placed = nullptr;
        if (guest)
            Slot<CreatePlacedXFn>(dev, 0x428)(dev, va(guest), &placed_desc, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &placed);
        void* pattern = make_buffer(D3D12_HEAP_TYPE_UPLOAD, kBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* inner = make_buffer(D3D12_HEAP_TYPE_DEFAULT, kBytes, D3D12_RESOURCE_STATE_COMMON);
        auto* host_out = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        ok &= Check(placed && pattern && inner && host_out, "Create slot 62 hardening endpoints");
        if (placed && pattern && inner && host_out) {
            std::uint8_t* bytes = map(pattern);
            for (UINT64 i = 0; i < kPart; ++i) bytes[i] = static_cast<std::uint8_t>(i * 11 + 3);
            void* cl = open_list();
            auto* copy = Slot<CopyFn>(cl, 0x1F0);
            copy(cl, gpu_va(inner), gpu_va(pattern), kPart, 0u);                      // native -> native
            copy(cl, gpu_va(inner) + 0x8000, gpu_va(inner), kPart, 0u);              // inside one DEFAULT buffer
            copy(cl, va(host_out), gpu_va(inner) + 0x8000, kPart, 0u);               // DEFAULT -> host
            copy(cl, va(guest) + 256, gpu_va(inner) + 0x8000, kPart, 0u);            // DEFAULT -> placed UPLOAD
            ok &= Check(run({cl}), "Slot 62 copies inside one buffer and into a placed upload buffer did not complete");
            const std::uint8_t* native_view = map(placed);
            bool same = native_view != nullptr;
            for (UINT64 i = 0; same && i < kPart; ++i)
                same = host_out[i] == bytes[i] && guest[256 + i] == bytes[i] && native_view[256 + i] == bytes[i];
            ok &= Check(same, "A copy inside one DEFAULT buffer or into a placed upload buffer lost bytes");
            ok &= Check(!removed(), "Slot 62 hardening copies removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }

        // Layouts from and to UNDEFINED (D3D12EnhancedBarriers.md). (a) The M5 run 4 barrier
        // SHADER_RESOURCE -> UNDEFINED keeps the tracked state; (b) UNDEFINED -> RENDER_TARGET after shader
        // work moves it; (c) UNDEFINED on both sides only orders accesses; (d) single mips and a lazy
        // placed texture.
        void* undefined_rt = texture(1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        ok &= Check(undefined_rt && storage && mipped && lazy, "Create UNDEFINED barrier fixtures");
        if (undefined_rt && storage && mipped && lazy) {
            void* cl = open_list();
            barrier(cl, undefined_rt, kCommon, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            barrier(cl, undefined_rt, kShaderResource, kUndefined, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS, kAll);
            ok &= Check(tracked(cl, undefined_rt, 0) == kSrvStates, "SHADER_RESOURCE -> UNDEFINED changed the tracked state");
            barrier(cl, undefined_rt, kUndefined, kRenderTarget, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_RENDER_TARGET,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET, kAll);
            ok &= Check(tracked(cl, undefined_rt, 0) == D3D12_RESOURCE_STATE_RENDER_TARGET,
                        "UNDEFINED -> RENDER_TARGET did not reach the render target state");
            barrier(cl, storage, kCommon, kUav, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, kAll);
            barrier(cl, storage, kUndefined, kUndefined, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, kAll);
            ok &= Check(tracked(cl, storage, 0) == D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        "UNDEFINED -> UNDEFINED changed the tracked state");
            barrier(cl, mipped, kCommon, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, mip(1));
            barrier(cl, mipped, kShaderResource, kUndefined, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS, mip(1));
            ok &= Check(tracked(cl, mipped, 0) == D3D12_RESOURCE_STATE_COMMON && tracked(cl, mipped, 1) == kSrvStates,
                        "SHADER_RESOURCE -> UNDEFINED on mip 1 changed a tracked state");
            barrier(cl, mipped, kUndefined, kShaderResource, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, mip(1));
            barrier(cl, mipped, kUndefined, kCopyDest, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_COPY,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_COPY_DEST, mip(0));
            ok &= Check(tracked(cl, mipped, 0) == D3D12_RESOURCE_STATE_COPY_DEST && tracked(cl, mipped, 1) == kSrvStates,
                        "UNDEFINED -> SHADER_RESOURCE or COPY_DEST on single mips moved the wrong mip");
            barrier(cl, lazy, kShaderResource, kUndefined, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_NONE,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_NO_ACCESS, kAll);
            barrier(cl, lazy, kUndefined, kShaderResource, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, mip(1));
            ok &= Check(run({cl}), "Barriers from and to UNDEFINED did not close or complete");
            ok &= Check(!diag->UnwrapResourceNative(lazy), "A barrier from or to UNDEFINED created the lazy placed texture");
            ok &= Check(!removed(), "Barriers from and to UNDEFINED removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }

        // (e) Two placed textures on one guest address, materialized and lazy: the newer one owns the
        // address until a barrier from UNDEFINED starts the older one; UNDEFINED on both sides does not.
        void* alias_memory = XMemVirtualAlloc(nullptr, 0x100000u, MEM_RESERVE, 0u, PAGE_NOACCESS);
        void* lazy_alias_memory = XMemVirtualAlloc(nullptr, 0x100000u, MEM_RESERVE, 0u, PAGE_NOACCESS);
        D3D12_RESOURCE_DESC1 target_desc{};
        target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        target_desc.Width = 128;
        target_desc.Height = 128;
        target_desc.DepthOrArraySize = 1;
        target_desc.MipLevels = 1;
        target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        target_desc.SampleDesc = {1, 0};
        target_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);
        target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        void* older = nullptr;
        void* newer = nullptr;
        void* lazy_older = nullptr;
        void* lazy_newer = nullptr;
        const auto place = [&](void* memory, const D3D12_RESOURCE_DESC1& desc, void** out) {
            if (memory) Slot<CreatePlacedXFn>(dev, 0x428)(dev, va(memory), &desc, 0u, nullptr, xsx::d3d::kIidID3D12Resource, out);
        };
        place(alias_memory, target_desc, &older);
        place(alias_memory, target_desc, &newer);
        place(lazy_alias_memory, bc7, &lazy_older);
        place(lazy_alias_memory, bc7, &lazy_newer);
        const auto owner = [&](void* memory) {
            void* found = nullptr;
            return SUCCEEDED(diag->GetPlacedTextureOwnerByVa(va(memory), &found)) ? found : nullptr;
        };
        ok &= Check(older && newer && lazy_older && lazy_newer && !diag->UnwrapResourceNative(lazy_older) &&
                        owner(alias_memory) == newer && owner(lazy_alias_memory) == lazy_newer,
                    "The newer placed texture on a guest address does not own it");
        if (older && newer && lazy_older && lazy_newer) {
            void* cl = open_list();
            barrier(cl, older, kUndefined, kUndefined, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            ok &= Check(owner(alias_memory) == newer, "UNDEFINED -> UNDEFINED made the older placed texture the owner");
            barrier(cl, older, kUndefined, kRenderTarget, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_RENDER_TARGET,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET, kAll);
            ok &= Check(owner(alias_memory) == older && tracked(cl, older, 0) == D3D12_RESOURCE_STATE_RENDER_TARGET,
                        "UNDEFINED -> RENDER_TARGET did not make the older placed texture the owner");
            barrier(cl, lazy_older, kUndefined, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, kAll);
            ok &= Check(owner(lazy_alias_memory) == lazy_older && !diag->UnwrapResourceNative(lazy_older),
                        "UNDEFINED -> SHADER_RESOURCE did not make the older lazy placed texture the owner");
            ok &= Check(run({cl}), "Placed alias barriers did not close or complete");
            ok &= Check(!removed(), "Placed alias barriers removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }
        for (void* obj : {undefined_rt, older, newer, lazy_older, lazy_newer}) release(obj);

        // Slot 85 CopyTextureRegionX and slot 86 CopyResourceX with Flags 0, which the Scarlett
        // CopyTextureRegion and CopyResource methods call: footprints into a mip chain, the title's mip loop
        // from texture to texture with and without a box, readbacks, two mips of one texture, a copy into one
        // mip of a split texture, an empty box, and whole textures and buffers.
        using CopyRegionXFn = void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                            const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*, UINT);
        using CopyResourceXFn = void(WINAPI*)(void*, void*, void*, UINT);
        const auto sub_loc = [](void* res, UINT sub) {
            D3D12_TEXTURE_COPY_LOCATION loc{static_cast<ID3D12Resource*>(res), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            loc.SubresourceIndex = sub;
            return loc;
        };
        const auto foot_loc = [](void* res, UINT64 offset, UINT size) {
            D3D12_TEXTURE_COPY_LOCATION loc{static_cast<ID3D12Resource*>(res), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            loc.PlacedFootprint = {offset, {DXGI_FORMAT_R8G8B8A8_UNORM, size, size, 1, 256}};
            return loc;
        };
        const auto copy_region = [](void* cl, const D3D12_TEXTURE_COPY_LOCATION& to, UINT x, UINT y,
                                    const D3D12_TEXTURE_COPY_LOCATION& from, const D3D12_BOX* box) {
            Slot<CopyRegionXFn>(cl, 0x2A8)(cl, &to, x, y, 0u, &from, box, 0u);
        };
        const auto texel = [](UINT m, UINT x, UINT y) { return 0xFF000000u | (m << 16) | (y << 8) | x; };
        constexpr UINT64 kMipOffset[3] = {0, 16384, 24576}; // 512-byte aligned, rows of 256 bytes
        constexpr UINT64 kChainBytes = 28672;
        void* pixels = make_buffer(D3D12_HEAP_TYPE_UPLOAD, kChainBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* chain_back = make_buffer(D3D12_HEAP_TYPE_READBACK, 3 * kChainBytes, D3D12_RESOURCE_STATE_COPY_DEST);
        void* buffer_back = make_buffer(D3D12_HEAP_TYPE_READBACK, kChainBytes, D3D12_RESOURCE_STATE_COPY_DEST);
        void* buffer_copy = make_buffer(D3D12_HEAP_TYPE_DEFAULT, kChainBytes, D3D12_RESOURCE_STATE_COMMON);
        void* src_tex = texture(3, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        void* dst_tex = texture(3, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        void* copy_tex = texture(3, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        void* self_tex = texture(2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        void* split_tex = texture(2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        void* empty_tex = texture(1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
        const bool copy_fixtures = pixels && chain_back && buffer_back && buffer_copy && src_tex && dst_tex && copy_tex &&
                                   self_tex && split_tex && empty_tex;
        ok &= Check(copy_fixtures, "Create slot 85/86 copy fixtures");
        if (copy_fixtures) {
            auto* upload_texels = reinterpret_cast<std::uint32_t*>(map(pixels));
            for (UINT m = 0; m < 3; ++m)
                for (UINT y = 0; y < (64u >> m); ++y)
                    for (UINT x = 0; x < (64u >> m); ++x) upload_texels[(kMipOffset[m] + y * 256) / 4 + x] = texel(m, x, y);
            void* cl = open_list();
            for (UINT m = 0; m < 3; ++m) copy_region(cl, sub_loc(src_tex, m), 0, 0, foot_loc(pixels, kMipOffset[m], 64u >> m), nullptr);
            // The title's loop: each mip of one texture into another, the last one with a box over the whole mip.
            const D3D12_BOX whole_mip2{0, 0, 0, 16, 16, 1};
            for (UINT m = 0; m < 3; ++m)
                copy_region(cl, sub_loc(dst_tex, m), 0, 0, sub_loc(src_tex, m), m == 2 ? &whole_mip2 : nullptr);
            // A box inside mip 1: texels 8..23 land at 0..15.
            const D3D12_BOX inner_box{8, 8, 0, 24, 24, 1};
            copy_region(cl, sub_loc(dst_tex, 1), 0, 0, sub_loc(src_tex, 1), &inner_box);
            for (UINT m = 0; m < 3; ++m) copy_region(cl, foot_loc(chain_back, kMipOffset[m], 64u >> m), 0, 0, sub_loc(dst_tex, m), nullptr);
            // Slot 86: a whole texture and whole buffers.
            Slot<CopyResourceXFn>(cl, 0x2B0)(cl, copy_tex, src_tex, 0u);
            Slot<CopyResourceXFn>(cl, 0x2B0)(cl, buffer_copy, pixels, 0u);
            Slot<CopyResourceXFn>(cl, 0x2B0)(cl, buffer_back, buffer_copy, 0u);
            for (UINT m = 0; m < 3; ++m)
                copy_region(cl, foot_loc(chain_back, kChainBytes + kMipOffset[m], 64u >> m), 0, 0, sub_loc(copy_tex, m), nullptr);
            // Two mips of one texture: the top-left quarter of mip 0 into mip 1.
            copy_region(cl, sub_loc(self_tex, 0), 0, 0, foot_loc(pixels, 0, 64), nullptr);
            const D3D12_BOX quarter{0, 0, 0, 32, 32, 1};
            copy_region(cl, sub_loc(self_tex, 1), 0, 0, sub_loc(self_tex, 0), &quarter);
            ok &= Check(tracked(cl, self_tex, 0) == D3D12_RESOURCE_STATE_COPY_SOURCE &&
                            tracked(cl, self_tex, 1) == D3D12_RESOURCE_STATE_COPY_DEST,
                        "A copy between two mips of one texture did not move each mip on its own");
            copy_region(cl, foot_loc(chain_back, 2 * kChainBytes, 32), 0, 0, sub_loc(self_tex, 1), nullptr);
            // A texture split by a texture barrier: the copy moves only its destination mip.
            barrier(cl, split_tex, kCommon, kShaderResource, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING,
                    D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, mip(0));
            copy_region(cl, sub_loc(split_tex, 1), 0, 0, foot_loc(pixels, kMipOffset[1], 32), nullptr);
            ok &= Check(tracked(cl, split_tex, 0) == kSrvStates && tracked(cl, split_tex, 1) == D3D12_RESOURCE_STATE_COPY_DEST,
                        "A copy into one mip of a split texture moved the other mip");
            // A whole-resource copy from the split texture joins its mips.
            Slot<CopyResourceXFn>(cl, 0x2B0)(cl, self_tex, split_tex, 0u);
            ok &= Check(tracked(cl, split_tex, 0) == D3D12_RESOURCE_STATE_COPY_SOURCE &&
                            tracked(cl, split_tex, 1) == D3D12_RESOURCE_STATE_COPY_SOURCE,
                        "A whole-resource copy did not join the split texture");
            // An empty box copies nothing.
            const D3D12_BOX empty{4, 4, 0, 4, 8, 1};
            copy_region(cl, sub_loc(empty_tex, 0), 0, 0, sub_loc(src_tex, 0), &empty);
            ok &= Check(tracked(cl, empty_tex, 0) == D3D12_RESOURCE_STATE_COMMON, "An empty box moved the destination");
            ok &= Check(run({cl}), "Slot 85/86 copies did not close or complete");
            const auto* back = reinterpret_cast<const std::uint32_t*>(map(chain_back));
            const auto* whole = reinterpret_cast<const std::uint32_t*>(map(buffer_back));
            bool chain_ok = back != nullptr, copy_ok = back != nullptr, self_ok = back != nullptr;
            bool buffers_ok = whole != nullptr && upload_texels != nullptr;
            for (UINT m = 0; back && m < 3; ++m)
                for (UINT y = 0; y < (64u >> m); ++y)
                    for (UINT x = 0; x < (64u >> m); ++x) {
                        const bool moved = m == 1 && x < 16 && y < 16;
                        chain_ok &= back[(kMipOffset[m] + y * 256) / 4 + x] == (moved ? texel(1, x + 8, y + 8) : texel(m, x, y));
                        copy_ok &= back[(kChainBytes + kMipOffset[m] + y * 256) / 4 + x] == texel(m, x, y);
                    }
            for (UINT y = 0; back && y < 32; ++y)
                for (UINT x = 0; x < 32; ++x) self_ok &= back[(2 * kChainBytes + y * 256) / 4 + x] == texel(0, x, y);
            for (UINT64 i = 0; buffers_ok && i < kChainBytes / 4; ++i) buffers_ok = whole[i] == upload_texels[i];
            ok &= Check(chain_ok, "The mip loop of slot 85 did not copy the texels (with and without a box)");
            ok &= Check(copy_ok && buffers_ok, "Slot 86 did not copy the whole texture or buffer");
            ok &= Check(self_ok, "A copy between two mips of one texture lost texels");
            ok &= Check(!removed(), "Slot 85/86 copies removed the device");
            reinterpret_cast<IUnknown*>(cl)->Release();
        }
        for (void* obj : {pixels, chain_back, buffer_back, buffer_copy, src_tex, dst_tex, copy_tex, self_tex, split_tex, empty_tex})
            release(obj);

        if (info) {
            UINT errors = 0;
            for (UINT64 i = info_start; i < info->GetNumStoredMessages(); ++i) {
                SIZE_T length = 0;
                if (FAILED(info->GetMessage(i, nullptr, &length)) || !length) continue;
                std::vector<std::uint8_t> storage_bytes(length);
                auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage_bytes.data());
                if (FAILED(info->GetMessage(i, message, &length)) || message->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
                ++errors;
                std::fprintf(stderr, "  debug layer: %s\n", message->pDescription);
            }
            ok &= Check(errors == 0, "Texture barriers or slot 62 copies raised debug layer errors");
            info->Release();
        }
        for (void* obj : {rt, readback, rtv_heap, mip_rtv_heap, storage, mipped, readable, depth, lazy, placed, pattern, inner}) release(obj);
        if (host_out) VirtualFree(host_out, 0, MEM_RELEASE);
    }

    // Slot 129 reaches DispatchMesh; slot 148 takes two 32-bit arguments.
    void* mesh_cl = open_list();
    if (!Check(mesh_cl != nullptr, "Open command list")) return false;
    xsx::d3d::XsxD3D12Telemetry before{}, after{};
    diag->GetTelemetry(&before);
    Slot<void(WINAPI*)(void*, UINT, UINT, UINT)>(mesh_cl, 0x408)(mesh_cl, 1u, 1u, 1u);
    diag->GetTelemetry(&after);
    ok &= Check(after.mesh_dispatch_calls == before.mesh_dispatch_calls + 1, "Slot 129 did not reach DispatchMesh");
    void* memory = Slot<void*(WINAPI*)(void*, std::uint64_t, std::uint64_t)>(mesh_cl, 0x4A0)(
        mesh_cl, 0xDEAD000000000040ULL, 0xBEEF000000000010ULL);
    ok &= Check(memory && reinterpret_cast<std::uintptr_t>(memory) % 16u == 0u,
                "AllocateFromCommandAllocatorX read the undefined upper register halves");
    Slot<HRESULT(WINAPI*)(void*)>(mesh_cl, 0x48)(mesh_cl);
    reinterpret_cast<IUnknown*>(mesh_cl)->Release();

    // A wait on a value written earlier in the same list, a wait on a write from an earlier
    // list of the same submission, and a wait on a value already published in memory.
    alignas(8) static volatile std::uint32_t word = 0, follow = 0;
    alignas(8) static volatile std::uint64_t literal = 0, stamp = 0;
    void* producer = open_list();
    if (!Check(producer != nullptr, "Open command list")) return false;
    Slot<Write32Fn>(producer, 0x238)(producer, reinterpret_cast<std::uint64_t>(&word), 7u, kFlushBaseCoherency, 0u);
    Slot<Wait32Fn>(producer, 0x248)(producer, reinterpret_cast<std::uint64_t>(&word), D3D12_COMPARISON_FUNC_EQUAL, 7u, ~0u, 0u);
    Slot<Write64Fn>(producer, 0x240)(producer, reinterpret_cast<std::uint64_t>(&literal), 0x1122334455667788ULL,
                                     kFlushBaseCoherency, 0u);
    Slot<Write64Fn>(producer, 0x240)(producer, reinterpret_cast<std::uint64_t>(&stamp), 5ULL, 0u, kSystemTimestamp);
    void* consumer = open_list();
    if (!Check(consumer != nullptr, "Open command list")) return false;
    Slot<Wait32Fn>(consumer, 0x248)(consumer, reinterpret_cast<std::uint64_t>(&word), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 6u, 0xFFu, 0u);
    Slot<Write32Fn>(consumer, 0x238)(consumer, reinterpret_cast<std::uint64_t>(&follow), 9u, 0u, 0u);
    LARGE_INTEGER qpc_before{}, qpc_after{};
    QueryPerformanceCounter(&qpc_before);
    ok &= Check(run({producer, consumer}), "Lists with value waits did not complete");
    QueryPerformanceCounter(&qpc_after);
    ok &= Check(word == 7u && follow == 9u, "Value wait across lists did not order the writes");
    ok &= Check(literal == 0x1122334455667788ULL, "A Flush request turned a 64-bit write into a timestamp");
    ok &= Check(stamp >= static_cast<std::uint64_t>(qpc_before.QuadPart) &&
                    stamp <= static_cast<std::uint64_t>(qpc_after.QuadPart),
                "System timestamp write did not store a QueryPerformanceCounter value");
    void* published = open_list();
    if (!Check(published != nullptr, "Open command list")) return false;
    Slot<Wait64Fn>(published, 0x250)(published, reinterpret_cast<std::uint64_t>(&literal), D3D12_COMPARISON_FUNC_EQUAL,
                                      0x1122334455667788ULL, 0u);
    ok &= Check(run({published}), "Wait on a published value did not complete");

    // Waits that neither memory nor the queue's own pending write settles at submission: the
    // watcher releases the queue once it has reached the wait and guest memory satisfies it.
    {
        const auto addr = [](const volatile void* p) { return reinterpret_cast<std::uint64_t>(p); };
        void* other = nullptr;
        ID3D12Fence* other_fence = nullptr;
        std::uint64_t other_value = 0;
        if (!Check(SUCCEEDED(Slot<CreateQueueFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &other)) && other &&
                       SUCCEEDED(Slot<CreateFenceFn>(dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                                                 reinterpret_cast<void**>(&other_fence))) && other_fence,
                   "Create a second queue")) return false;
        const auto submit_on = [&](void* q, ID3D12Fence* f, std::uint64_t& value, std::initializer_list<void*> lists) {
            std::vector<void*> recorded(lists);
            bool closed = true;
            for (void* cl : recorded) closed &= SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
            Slot<ExecuteFn>(q, 0x50)(q, static_cast<UINT>(recorded.size()), recorded.data());
            Slot<SignalFn>(q, 0x80)(q, f, ++value);
            return closed;
        };
        const auto completes = [](ID3D12Fence* f, std::uint64_t value, DWORD ms) {
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const bool finished = done && SUCCEEDED(f->SetEventOnCompletion(value, done)) &&
                                  WaitForSingleObject(done, ms) == WAIT_OBJECT_0;
            if (done) CloseHandle(done);
            return finished;
        };
        const auto title_wait = [&](ID3D12Fence* gate) {
            return SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, const void*)>(queue, 0x128)(queue, gate, 1u, nullptr));
        };
        const auto make_gate = [&] {
            ID3D12Fence* gate = nullptr;
            Slot<CreateFenceFn>(dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&gate));
            return gate;
        };
        std::vector<void*> lists;
        const auto list = [&] {
            void* cl = open_list();
            if (cl) lists.push_back(cl);
            return cl;
        };
        xsx::d3d::XsxD3D12Telemetry start{};
        diag->GetTelemetry(&start);

        // (a) The waiting list B is submitted before the producer list A on another queue.
        alignas(8) static volatile std::uint64_t counter = 0;
        alignas(4) static volatile std::uint32_t after_b = 0;
        void* b = list();
        void* a = list();
        if (!Check(b && a, "Open command list")) return false;
        Slot<Wait64Fn>(b, 0x250)(b, addr(&counter), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1u, 0u);
        Slot<Write32Fn>(b, 0x238)(b, addr(&after_b), 1u, 0u, 0u);
        ok &= Check(submit_on(queue, fence, fence_value, {b}), "A waiting list failed to close");
        const auto b_done = fence_value;
        Sleep(30);
        ok &= Check(fence->GetCompletedValue() < b_done && after_b == 0u, "A wait without a producer did not hold its queue");
        Slot<Write64Fn>(a, 0x240)(a, addr(&counter), 1u, 0u, 0u);
        ok &= Check(submit_on(other, other_fence, other_value, {a}), "A producer list failed to close");
        ok &= Check(completes(fence, b_done, 5000) && after_b == 1u && counter == 1u,
                    "A producer on another queue submitted later did not release the wait");

        // (b) Two queues wait on one word: graphics [>= 5, write 6] first, then compute [>= 4, write 5]
        // with 4 in memory. Compute must not wait for the graphics write.
        alignas(8) static volatile std::uint64_t shared = 4;
        void* gfx = list();
        void* cmp = list();
        if (!Check(gfx && cmp, "Open command list")) return false;
        Slot<Wait64Fn>(gfx, 0x250)(gfx, addr(&shared), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5u, 0u);
        Slot<Write64Fn>(gfx, 0x240)(gfx, addr(&shared), 6u, 0u, 0u);
        Slot<Wait64Fn>(cmp, 0x250)(cmp, addr(&shared), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 4u, 0u);
        Slot<Write64Fn>(cmp, 0x240)(cmp, addr(&shared), 5u, 0u, 0u);
        ok &= Check(submit_on(queue, fence, fence_value, {gfx}), "A waiting list failed to close");
        const auto gfx_done = fence_value;
        ok &= Check(submit_on(other, other_fence, other_value, {cmp}), "A waiting list failed to close");
        ok &= Check(completes(other_fence, other_value, 5000) && completes(fence, gfx_done, 5000) && shared == 6u,
                    "Waits on one word from two queues deadlocked or ran out of order");

        // (c) The CPU writes the word; the mask limits the comparison to the low byte.
        alignas(4) static volatile std::uint32_t flag = 0, after_c = 0;
        void* c = list();
        if (!Check(c != nullptr, "Open command list")) return false;
        Slot<Wait32Fn>(c, 0x248)(c, addr(&flag), D3D12_COMPARISON_FUNC_EQUAL, 7u, 0xFFu, 0u);
        Slot<Write32Fn>(c, 0x238)(c, addr(&after_c), 1u, 0u, 0u);
        ok &= Check(submit_on(queue, fence, fence_value, {c}), "A waiting list failed to close");
        const auto c_done = fence_value;
        Sleep(30);
        ok &= Check(fence->GetCompletedValue() < c_done && after_c == 0u, "A wait for a CPU write did not hold its queue");
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&flag), 0x107);
        ok &= Check(completes(fence, c_done, 5000) && after_c == 1u, "A CPU write did not release the wait");

        // (d) The queue's own earlier write resets a word that satisfies the wait at submission:
        // the wait sees the reset value and holds until the CPU raises the word.
        alignas(8) static volatile std::uint64_t level = 5;
        alignas(4) static volatile std::uint32_t after_d = 0;
        void* reset = list();
        void* dl = list();
        if (!Check(reset && dl, "Open command list")) return false;
        Slot<Write64Fn>(reset, 0x240)(reset, addr(&level), 0u, 0u, 0u);
        Slot<Wait64Fn>(dl, 0x250)(dl, addr(&level), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 5u, 0u);
        Slot<Write32Fn>(dl, 0x238)(dl, addr(&after_d), 1u, 0u, 0u);
        ok &= Check(submit_on(queue, fence, fence_value, {reset, dl}), "A waiting list failed to close");
        const auto d_done = fence_value;
        Sleep(30);
        ok &= Check(fence->GetCompletedValue() < d_done && level == 0u && after_d == 0u,
                    "A wait behind its queue's own reset passed on the earlier value");
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&level), 9);
        ok &= Check(completes(fence, d_done, 5000) && after_d == 1u && level == 9u, "A CPU write did not release the wait");

        // (e) A pending timestamp of the same queue is compared once it is in memory.
        ID3D12Fence* gate_e = make_gate();
        alignas(8) static volatile std::uint64_t stamped = 0;
        void* ts = list();
        void* el = list();
        if (!Check(gate_e && ts && el, "Open command list")) return false;
        Slot<Write64Fn>(ts, 0x240)(ts, addr(&stamped), 0u, 0u, kSystemTimestamp);
        Slot<Wait64Fn>(el, 0x250)(el, addr(&stamped), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1u, 0u);
        ok &= Check(title_wait(gate_e), "Queue WaitX failed");
        ok &= Check(submit_on(queue, fence, fence_value, {ts, el}), "A waiting list failed to close");
        // The native queue runs the timestamp only after the wait is decided, so it is still pending then.
        Microsoft::WRL::ComPtr<ID3D12Fence> hold_e;
        ID3D12CommandQueue* const native_e = diag->UnwrapCommandQueueNative(queue);
        ok &= Check(native_e && SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold_e))) &&
                        SUCCEEDED(native_e->Wait(hold_e.Get(), 1)), "Hold the native queue");
        gate_e->Signal(1u);
        Sleep(30);
        if (hold_e) hold_e->Signal(1);
        ok &= Check(completes(fence, fence_value, 5000) && stamped != 0u, "A wait on the queue's own timestamp did not complete");

        // (f) The queue's own pending write satisfies the wait: submission order decides it.
        ID3D12Fence* gate_f = make_gate();
        alignas(8) static volatile std::uint64_t ordered = 0;
        alignas(4) static volatile std::uint32_t after_f = 0;
        void* pl = list();
        void* fl = list();
        if (!Check(gate_f && pl && fl, "Open command list")) return false;
        Slot<Write64Fn>(pl, 0x240)(pl, addr(&ordered), 3u, 0u, 0u);
        Slot<Wait64Fn>(fl, 0x250)(fl, addr(&ordered), D3D12_COMPARISON_FUNC_EQUAL, 3u, 0u);
        Slot<Write32Fn>(fl, 0x238)(fl, addr(&after_f), 1u, 0u, 0u);
        ok &= Check(title_wait(gate_f), "Queue WaitX failed");
        xsx::d3d::XsxD3D12Telemetry before_f{}, after_fifo{};
        diag->GetTelemetry(&before_f);
        ok &= Check(submit_on(queue, fence, fence_value, {pl, fl}), "A waiting list failed to close");
        // The queue decides the wait when it gets there, behind the title fence wait (DEC-199a). The native
        // queue runs the write only after that decision; otherwise a fast GPU can retire it first and the
        // wait is settled by memory instead (equally ordered, but not the path this case checks).
        Microsoft::WRL::ComPtr<ID3D12Fence> hold_f;
        ID3D12CommandQueue* const native_f = diag->UnwrapCommandQueueNative(queue);
        ok &= Check(native_f && SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold_f))) &&
                        SUCCEEDED(native_f->Wait(hold_f.Get(), 1)), "Hold the native queue");
        gate_f->Signal(1u);
        Sleep(30);
        if (hold_f) hold_f->Signal(1);
        ok &= Check(completes(fence, fence_value, 5000) && ordered == 3u && after_f == 1u,
                    "A wait on the queue's own pending write did not complete");
        diag->GetTelemetry(&after_fifo);
        ok &= Check(after_fifo.value_wait_fifo == before_f.value_wait_fifo + 1 &&
                        after_fifo.value_wait_tickets == before_f.value_wait_tickets,
                    "A wait on the queue's own pending write did not follow submission order");

        // (g) Memory satisfies the wait at submission, but a title fence wait holds the queue
        // while the word changes: the wait is decided once the queue gets there.
        ID3D12Fence* gate_g = make_gate();
        alignas(8) static volatile std::uint64_t held = 1;
        alignas(4) static volatile std::uint32_t after_g = 0;
        void* gl = list();
        if (!Check(gate_g && gl, "Open command list")) return false;
        Slot<Wait64Fn>(gl, 0x250)(gl, addr(&held), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1u, 0u);
        Slot<Write32Fn>(gl, 0x238)(gl, addr(&after_g), 1u, 0u, 0u);
        ok &= Check(title_wait(gate_g), "Queue WaitX failed");
        ok &= Check(submit_on(queue, fence, fence_value, {gl}), "A waiting list failed to close");
        const auto g_done = fence_value;
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&held), 0);
        gate_g->Signal(1u);
        Sleep(30);
        ok &= Check(fence->GetCompletedValue() < g_done && after_g == 0u,
                    "A wait behind a title fence wait was decided at submission");
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&held), 2);
        ok &= Check(completes(fence, g_done, 5000) && after_g == 1u, "A CPU write did not release the wait");

        xsx::d3d::XsxD3D12Telemetry end{};
        diag->GetTelemetry(&end);
        // Tickets: (a), graphics in (b), (c), (d), (e), (g); compute in (b) is settled by memory.
        ok &= Check(end.value_wait_tickets == start.value_wait_tickets + 6 &&
                        end.value_wait_satisfied == start.value_wait_satisfied + 6 &&
                        end.value_wait_immediate == start.value_wait_immediate + 1 &&
                        end.value_wait_fifo == start.value_wait_fifo + 1,
                    "Value waits took unexpected paths");
        if (!ok) {
            std::fprintf(stderr, "  value waits: tickets %llu satisfied %llu immediate %llu fifo %llu\n",
                         static_cast<unsigned long long>(end.value_wait_tickets - start.value_wait_tickets),
                         static_cast<unsigned long long>(end.value_wait_satisfied - start.value_wait_satisfied),
                         static_cast<unsigned long long>(end.value_wait_immediate - start.value_wait_immediate),
                         static_cast<unsigned long long>(end.value_wait_fifo - start.value_wait_fifo));
        }
        for (void* cl : lists) reinterpret_cast<IUnknown*>(cl)->Release();
        for (ID3D12Fence* gate : {gate_e, gate_f, gate_g}) gate->Release();
        other_fence->Release();
        reinterpret_cast<IUnknown*>(other)->Release();
    }
    for (void* cl : {producer, consumer, published}) reinterpret_cast<IUnknown*>(cl)->Release();
    fence->Release();
    for (void* used : allocators) reinterpret_cast<IUnknown*>(used)->Release();
    reinterpret_cast<IUnknown*>(queue)->Release();
    std::string report;
    ok &= Check(RunAbortChild("trap", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 63 (+0x1F8) FillMemoryWith32BitValueX (rdx=0x10000 r8=0x20000 r9=0x4 stack0=0x55 stack1=0x66)") !=
                        std::string::npos,
                "A trap slot did not stop the title with its argument registers");
    ok &= Check(RunAbortChild("copyflags", &report) == xsx::kUnimplementedApiExit &&
                    report.find("CopyMemoryToMemoryX(") != std::string::npos &&
                    report.find("copy flags are not supported") != std::string::npos,
                "CopyMemoryToMemoryX with flags did not stop the title");
    ok &= Check(RunAbortChild("texturelayout", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Barrier texture with an unsupported layout (layout 0->12, flags 0x0") != std::string::npos &&
                    report.find("subresources 4294967295/0/0/0/0/0, dim 3 fmt 28 mips 1)") != std::string::npos,
                "A texture barrier to a video layout did not stop the title with its fields");
    ok &= Check(RunAbortChild("textureflags", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Barrier texture with unknown flags (layout 0->6, flags 0x2") != std::string::npos,
                "A texture barrier with unknown flags did not stop the title");
    ok &= Check(RunAbortChild("texturerange", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Barrier texture subresource range out of range") != std::string::npos,
                "A texture barrier beyond the mip chain did not stop the title");
    ok &= Check(RunAbortChild("texturetoundefined", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Barrier texture to UNDEFINED with access after (layout 6->4294967295") != std::string::npos,
                "A texture barrier to UNDEFINED with an access after it did not stop the title");
    ok &= Check(RunAbortChild("texturefromundefined", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Barrier texture from UNDEFINED with access before (layout 4294967295->6") != std::string::npos,
                "A texture barrier from UNDEFINED with an access before it did not stop the title");
    ok &= Check(RunAbortChild("regionflags", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 85 (+0x2A8) CopyTextureRegionX with copy flags 0x10") != std::string::npos,
                "CopyTextureRegionX with copy flags did not stop the title");
    ok &= Check(RunAbortChild("resourceflags", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 86 (+0x2B0) CopyResourceX with copy flags 0x20") != std::string::npos,
                "CopyResourceX with copy flags did not stop the title");
    ok &= Check(RunAbortChild("regionsubresource", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 85 (+0x2A8) CopyTextureRegionX source subresource index out of range") != std::string::npos,
                "A copy from a subresource outside the texture did not stop the title");
    ok &= Check(RunAbortChild("regionfootprint", &report) == xsx::kUnimplementedApiExit &&
                    report.find("CopyTextureRegionX destination footprint offset not 512-byte aligned: dst +0x100") !=
                        std::string::npos,
                "A footprint at a 256-byte offset did not stop the title");
    ok &= Check(RunAbortChild("regionblock", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 85 (+0x2A8) CopyTextureRegionX destination offset not block aligned: dst sub 0 of dim 3 fmt 98") !=
                        std::string::npos,
                "A copy to an unaligned BC destination offset did not stop the title");
    ok &= Check(RunAbortChild("regionself", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 85 (+0x2A8) CopyTextureRegionX within one subresource") != std::string::npos,
                "A copy of a subresource onto itself did not stop the title");
    ok &= Check(RunAbortChild("resourceself", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 86 (+0x2B0) CopyResourceX of a resource onto itself") != std::string::npos,
                "CopyResourceX of a resource onto itself did not stop the title");
    ok &= Check(RunAbortChild("zorder", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 75 (+0x258) SetPixelShaderDepthForceZOrderX(TRUE)") != std::string::npos,
                "A forced Z order with an unclassified pixel shader did not stop the title");
    ok &= Check(RunAbortChild("wait", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Wait32BitValueX (address 0x") != std::string::npos &&
                    report.find(", EQUAL reference 0x1 mask 0x0, mem=0x0: the reference has bits outside the mask)") !=
                        std::string::npos,
                "A value wait that no word can satisfy did not stop the title at recording");
    ok &= Check(RunAbortChild("waitnever", &report) == xsx::kUnimplementedApiExit &&
                    report.find("Wait64BitValueX (address 0x") != std::string::npos &&
                    report.find(", NEVER reference 0x0 mask 0xFFFFFFFFFFFFFFFF, mem=0x0: NEVER is never satisfied)") !=
                        std::string::npos,
                "A NEVER value wait did not stop the title");
    ok &= Check(RunAbortChild("waitunreadable", &report) == xsx::kUnimplementedApiExit &&
                    report.find("mem=<unreadable>: address not readable)") != std::string::npos,
                "A value wait on unreadable memory did not stop the title");
    ok &= Check(RunAbortChild("waitsamequeue", &report, "XSX_VALUE_WAIT_DEADLOCK_MS", "50") == xsx::kUnimplementedApiExit &&
                    report.find("GREATER_EQUAL reference 0x1 mask 0xFFFFFFFFFFFFFFFF, mem=0x0: deadlocked: only a later "
                                "submission on the same queue writes a satisfying value)") != std::string::npos,
                "A wait that only a later write of its own queue satisfies did not stop the title");
    // The same wait with pending work on another queue that writes the word later.
    ok &= Check(RunAbortChild("waitotherqueue", &report, "XSX_VALUE_WAIT_DEADLOCK_MS", "50") == 0,
                "A wait with a pending producer on another queue was taken for a deadlock");
    // After 5 s the watcher reports the ticket, its queue and caller, and what every queue holds.
    ok &= Check(RunAbortChild("waitstall", &report) == 0 &&
                    report.find("mem=0x0: the queue has waited 5 s for guest memory) on queue ") != std::string::npos &&
                    report.find(" (DIRECT), ticket 1, caller xsx_d3d12_xs_test_target.exe+0x") != std::string::npos &&
                    report.find("same_queue_producer=0") != std::string::npos &&
                    report.find("tickets=1 (oldest 0x") != std::string::npos &&
                    report.find(" GREATER_EQUAL 0x1, reached) writes=0 (on the word 0) title_waits=0") != std::string::npos &&
                    report.find("tickets=0 writes=1 (on the word 1, newest 0x1) title_waits=1 (oldest fence at 0 of 1)") !=
                        std::string::npos,
                "A value wait that stalled for 5 s was not reported with its queues");
    if (report.find("the queue has waited 5 s") == std::string::npos) std::fprintf(stderr, "%s\n", report.c_str());
    return ok;
}

// OMSetSampleMaskX (DEC-193) with native shaders: the rewrite of every translated pixel shader form,
// uniform masks as the pipeline's sample mask (also with a pixel shader that writes memory, which the
// quad-mask shader may not replace), the override replacing a narrower pipeline mask until
// SetPipelineState, and the coverage shader of a depth-only pipeline. Guest pixel shaders with
// different quad lanes are covered by the shader tests.
bool TestQuadSampleMask(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    bool ok = true;
    using xsx::shader::ShaderStage;
    struct Form { const char* name; const char* hlsl; };
    const Form forms[] = {
        {"user inputs", "struct VSIn {\n    float4 in0 : TEXCOORD0;\n};\nstruct PSOut {\n    float4 out0 : SV_Target0;\n};\n"
                        "PSOut PSMain(VSIn input) {\n    PSOut output;\n    output.out0 = input.in0;\n    return output;\n}\n"},
        {"position and coverage inputs",
         "struct VSIn {\n    float4 in0 : TEXCOORD0;\n    float4 _auto_svpos : SV_Position;\n    uint _auto_cov : SV_Coverage;\n};\n"
         "struct PSOut {\n    float4 out0 : SV_Target0;\n};\n"
         "PSOut PSMain(VSIn input) {\n    PSOut output;\n    output.out0 = input._auto_svpos * float(input._auto_cov);\n    return output;\n}\n"},
        {"own coverage output", "struct VSIn {\n    float4 in0 : TEXCOORD0;\n};\nstruct PSOut {\n    float4 out0 : SV_Target0;\n"
                                "    uint out1 : SV_Coverage;\n};\nPSOut PSMain(VSIn input) {\n    PSOut output;\n"
                                "    output.out0 = input.in0;\n    output.out1 = 0x5u;\n    return output;\n}\n"},
        {"no outputs", "struct VSIn {\n    float4 in0 : TEXCOORD0;\n};\nvoid PSMain(VSIn input) {\n    if (input.in0.x < 0.0f) { discard; }\n}\n"},
        {"no inputs", "struct PSOut {\n    float4 out0 : SV_Target0;\n};\nPSOut PSMain() {\n    PSOut output;\n"
                      "    output.out0 = float4(1.0f, 0.0f, 0.0f, 1.0f);\n    return output;\n}\n"},
    };
    std::string rewritten[std::size(forms)];
    for (std::size_t i = 0; i < std::size(forms); ++i) {
        std::string error;
        const bool made = xsx::d3d::MakeQuadSampleMaskPixelHlsl(forms[i].hlsl, rewritten[i], error);
        const auto compiled = made ? xsx::shader::CompileHlslToSignedDxil(rewritten[i], "PSMain", ShaderStage::Pixel, 6u)
                                   : xsx::shader::DxilCompileResult{};
        ok &= Check(made && compiled.success && compiled.signed_dxil, "A translated pixel shader form did not become a quad-mask shader");
        if (!made || !compiled.success)
            std::fprintf(stderr, "  %s: %s %s\n", forms[i].name, error.c_str(), compiled.errors.substr(0, 300).c_str());
    }
    ok &= Check(rewritten[1].find("input._auto_cov & _xsx_quad_lane_mask(input._auto_svpos)") != std::string::npos &&
                    rewritten[1].find("_xsx_quad_position : SV_Position") == std::string::npos,
                "The quad-mask shader did not reuse the shader's position and coverage inputs");
    ok &= Check(rewritten[2].find("const uint _xsx_masked = _xsx_quad_coverage & _xsx_quad_lane_mask(_xsx_quad_position);") !=
                        std::string::npos &&
                    rewritten[2].find("result.out1 &= _xsx_masked;") != std::string::npos,
                "The quad-mask shader did not keep the shader's own coverage output");
    ok &= Check(rewritten[3].find("uint PSMain(VSIn input, float4 _xsx_quad_position : SV_Position, uint _xsx_quad_coverage : SV_Coverage) : SV_Coverage") !=
                    std::string::npos,
                "A pixel shader without outputs did not get a coverage output");
    for (const char* bad : {"[earlydepthstencil]\nvoid PSMain() {\n}\n", "void PSMain() {\n}\nvoid PSMain2() {\n}\n",
                            "float4 PSMain() : SV_Target {\n    return 1;\n}\n"}) {
        std::string out, error;
        ok &= Check(!xsx::d3d::MakeQuadSampleMaskPixelHlsl(bad, out, error) && !error.empty(), "An unsupported pixel shader form was rewritten");
    }
    const auto coverage_only = xsx::shader::CompileHlslToSignedDxil(std::string(xsx::d3d::QuadSampleMaskCoverageHlsl()), "PSMain",
                                                                    ShaderStage::Pixel, 6u);
    ok &= Check(coverage_only.success && coverage_only.signed_dxil, "The coverage-only quad-mask shader did not compile");
    ok &= Check(xsx::d3d::QuadMaskLane(0x0000FFFF0000FFFFULL, 0) == 0xFFFFu && xsx::d3d::QuadMaskLane(0x0000FFFF0000FFFFULL, 1) == 0u &&
                    xsx::d3d::QuadMaskLane(0x0000FFFF0000FFFFULL, 2) == 0xFFFFu && xsx::d3d::QuadMaskLane(0x0000FFFF0000FFFFULL, 3) == 0u,
                "Quad lanes are not 16-bit fields in pixel order (0,0), (1,0), (0,1), (1,1)");

    // Rendering with native shaders through the title's device.
    diag->SetAllowGameRootSignatures(true);
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    const auto vs = CompileTestShader(kFullScreenVs, ShaderStage::Vertex);
    const auto red = CompileTestShader(kRedPs, ShaderStage::Pixel);
    const auto writing = CompileTestShader(kWritingPs, ShaderStage::Pixel);
    void* rs = MakeTitleRootSignature(dev);
    void* pso4 = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 4u, 0xFFFFFFFFu, false) : nullptr;
    void* pso4_narrow = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 4u, 0x3u, false) : nullptr;
    void* pso4_writing = rs ? MakeQuadMaskPso(dev, rs, vs, &writing, 4u, 0xFFFFFFFFu, false) : nullptr;
    void* pso_depth = rs ? MakeQuadMaskPso(dev, rs, vs, nullptr, 1u, 0xFFFFFFFFu, true) : nullptr;
    void* pso_depth_zero = rs ? MakeQuadMaskPso(dev, rs, vs, nullptr, 1u, 0u, true) : nullptr;
    QuadMaskTarget targets[8];
    for (int i = 0; i < 8; ++i) targets[i] = MakeQuadMaskTarget(dev, i == 5 || i == 7 ? 1u : 4u, i == 5 || i == 7);
    void* marks = nullptr;
    {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &marks);
    }
    bool fixtures = queue && cl && fence && !vs.empty() && !red.empty() && !writing.empty() && rs && pso4 && pso4_narrow &&
                    pso4_writing && pso_depth && pso_depth_zero && marks;
    for (const auto& t : targets) fixtures &= t.texture && t.heap;
    ok &= Check(fixtures, "Create OMSetSampleMaskX fixtures");
    if (fixtures) {
        const auto marks_va = Slot<std::uint64_t(WINAPI*)(void*)>(marks, 0x58)(marks);
        // [0] 0x5555... on all four lanes: samples 0 and 2 through the pipeline's sample mask.
        BeginQuadMaskPass(cl, rs, pso4, targets[0], false);
        SetQuadMask(cl, 0x5555555555555555ULL);
        DrawFullScreen(cl);
        // [1] a zero mask draws no sample.
        BeginQuadMaskPass(cl, rs, pso4, targets[1], false);
        SetQuadMask(cl, 0ULL);
        DrawFullScreen(cl);
        // [2] a pipeline mask of samples 0 and 1; [3] the all-ones override replaces it; [4] SetPipelineState restores it.
        BeginQuadMaskPass(cl, rs, pso4_narrow, targets[2], false);
        DrawFullScreen(cl);
        BeginQuadMaskPass(cl, rs, pso4_narrow, targets[3], false);
        SetQuadMask(cl, ~0ULL);
        DrawFullScreen(cl);
        BeginQuadMaskPass(cl, rs, pso4_narrow, targets[4], false);
        SetQuadMask(cl, ~0ULL);
        Slot<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso4_narrow);
        DrawFullScreen(cl);
        // [5] depth only with pixels (0,0) and (0,1) of every quad enabled: the coverage shader is added.
        BeginQuadMaskPass(cl, rs, pso_depth, targets[5], true);
        SetQuadMask(cl, 0x0000FFFF0000FFFFULL);
        DrawFullScreen(cl);
        // [6] a uniform mask needs no pixel shader change, so a shader that writes memory draws with it.
        BeginQuadMaskPass(cl, rs, pso4_writing, targets[6], false, marks_va);
        SetQuadMask(cl, 0x5555555555555555ULL);
        DrawFullScreen(cl);
        // [7] the override replaces a pipeline mask that enables nothing.
        BeginQuadMaskPass(cl, rs, pso_depth_zero, targets[7], true);
        SetQuadMask(cl, 0x0000FFFF0000FFFFULL);
        DrawFullScreen(cl);
        const bool closed = SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
        if (done) CloseHandle(done);
        ok &= Check(closed && finished, "OMSetSampleMaskX draws did not close or complete");
        ID3D12Device* native = diag->GetNativeDevice();
        const auto expect = [&](const QuadMaskTarget& target, auto expected, const char* what) {
            std::vector<std::uint32_t> samples;
            std::string error;
            bool match = xsx::test::ReadTextureSamples(native, diag->UnwrapResourceNative(target.texture), samples, error);
            const UINT count = static_cast<UINT>(diag->UnwrapResourceNative(target.texture)->GetDesc().SampleDesc.Count);
            for (std::size_t i = 0; match && i < samples.size(); ++i) {
                const UINT pixel = static_cast<UINT>(i / count);
                match = samples[i] == expected(pixel % 8u, pixel / 8u, static_cast<UINT>(i % count));
                if (!match) std::fprintf(stderr, "  %s: pixel (%u,%u) sample %u = 0x%08X\n", what, pixel % 8u, pixel / 8u,
                                         static_cast<UINT>(i % count), samples[i]);
            }
            if (!error.empty()) std::fprintf(stderr, "  %s: %s\n", what, error.c_str());
            ok &= Check(match, what);
        };
        expect(targets[0], [](UINT, UINT, UINT s) { return (s & 1u) ? kBlue : kRed; },
               "A uniform quad mask 0x5555 did not draw samples 0 and 2");
        expect(targets[1], [](UINT, UINT, UINT) { return kBlue; }, "A zero quad mask drew samples");
        expect(targets[2], [](UINT, UINT, UINT s) { return s < 2u ? kRed : kBlue; }, "The pipeline sample mask 0x3 was not applied");
        expect(targets[3], [](UINT, UINT, UINT) { return kRed; }, "The all-ones quad mask did not replace the pipeline sample mask");
        expect(targets[4], [](UINT, UINT, UINT s) { return s < 2u ? kRed : kBlue; }, "SetPipelineState did not restore the pipeline sample mask");
        expect(targets[5], [](UINT x, UINT, UINT) { return (x & 1u) ? 0x3F800000u : 0x3F000000u; },
               "The depth-only quad mask did not limit depth writes to pixels (0,0) and (0,1) of each quad");
        expect(targets[6], [](UINT, UINT, UINT s) { return (s & 1u) ? kBlue : kGreen; },
               "A uniform quad mask with a pixel shader that writes memory did not draw samples 0 and 2");
        expect(targets[7], [](UINT x, UINT, UINT) { return (x & 1u) ? 0x3F800000u : 0x3F000000u; },
               "Different quad lanes did not replace a pipeline sample mask of zero");
        ok &= Check(diag->GetNativeDevice()->GetDeviceRemovedReason() == S_OK, "OMSetSampleMaskX draws removed the device");
    }
    for (void* obj : {pso4, pso4_narrow, pso4_writing, pso_depth, pso_depth_zero, rs, marks, cl, alloc, queue})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    for (const auto& t : targets)
        for (void* obj : {t.texture, t.heap})
            if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    if (fence) fence->Release();
    diag->SetAllowGameRootSignatures(false);
    std::string report;
    // A native pixel shader holds no guest program, so its memory writes cannot be classified.
    ok &= Check(RunAbortChild("quadmaskwrite", &report) == xsx::kUnimplementedApiExit &&
                    report.find("slot 142 (+0x470) OMSetSampleMaskX(0x0000FFFF0000FFFF) with pixel shader") != std::string::npos &&
                    report.find("' that could not be classified") != std::string::npos,
                "Different quad lanes with a pixel shader that could not be classified did not stop the title");
    return ok;
}

// AUD-31 (A31-01): an exception inside the pipeline build (DXC or the driver out of memory) crossed the noexcept
// materializers and ended the process. With a build fault injected, the first pipeline fails: the process lives, the
// failure is counted as a safety net, and its draw does not run. A pipeline built afterwards draws again.
bool TestPsoBuildException(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using xsx::shader::ShaderStage;
    diag->SetAllowGameRootSignatures(true);
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    const auto vs = CompileTestShader(kFullScreenVs, ShaderStage::Vertex);
    const auto red = CompileTestShader(kRedPs, ShaderStage::Pixel);
    void* rs = MakeTitleRootSignature(dev);
    auto& throws = xsx::GlobalTelemetry().pso_build_exceptions;
    diag->WaitForAsyncPsoIdle(); // no earlier test's background build may take the injected fault
    // Eager pipeline (built inside CreateGraphicsPipelineState): the creation fails with E_OUTOFMEMORY and no object,
    // the fault is counted, the process lives. Before, the exception left the WINAPI function into the caller.
    const auto eager_before = throws.load();
    diag->InjectPsoBuildFaults(1u);
    void* eager_failing = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 1u, 0xFFFFFFFFu, false) : nullptr;
    diag->InjectPsoBuildFaults(0u);
    bool eager_ok = Check(rs && eager_failing == nullptr && throws.load() == eager_before + 1u,
                          "AUD-31: a pipeline build fault at creation was not caught, failed and counted");
    if (eager_failing) Slot<ULONG(WINAPI*)(void*)>(eager_failing, 0x10)(eager_failing);
    // Deferred pipeline (built at its first bind): the bind's build fails, the draw does not run.
    // PKT-53b: only a failure in the bind's own build is final; a worker's build ahead of the bind that fails leaves
    // the pipeline to the bind. Three faults: a worker job takes at most two (its translation, then its build's), so
    // whichever of worker and bind builds first, the bind's build fails.
    diag->SetForceAsyncPsoMode(true);
    diag->WaitForAsyncPsoIdle();
    const auto throws_before = throws.load();
    diag->InjectPsoBuildFaults(3u);
    void* failing = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 1u, 0xFFFFFFFFu, false) : nullptr;
    diag->SetForceAsyncPsoMode(false);
    QuadMaskTarget failed_target = MakeQuadMaskTarget(dev, 1u, false);
    QuadMaskTarget good_target = MakeQuadMaskTarget(dev, 1u, false);
    bool ok = eager_ok;
    ok &= Check(queue && cl && fence && !vs.empty() && !red.empty() && rs && failing && failed_target.texture &&
                    good_target.texture, "AUD-31 pipeline build fault fixtures");
    if (ok) {
        BeginQuadMaskPass(cl, rs, failing, failed_target, false);
        DrawFullScreen(cl);
        diag->WaitForAsyncPsoIdle();
        ok &= Check(throws.load() >= throws_before + 1u, "AUD-31: an injected pipeline build fault was not caught and counted");
        diag->InjectPsoBuildFaults(0u);
        void* good = MakeQuadMaskPso(dev, rs, vs, &red, 1u, 0x7FFFFFFFu, false);
        ok &= Check(good != nullptr, "AUD-31: a pipeline after a failed build could not be created");
        if (good) {
            BeginQuadMaskPass(cl, rs, good, good_target, false);
            DrawFullScreen(cl);
        }
        const bool closed = SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
        if (done) CloseHandle(done);
        ok &= Check(closed && finished, "AUD-31: the list after a failed pipeline build did not close or complete");
        ID3D12Device* native = diag->GetNativeDevice();
        const auto all_of = [&](const QuadMaskTarget& t, std::uint32_t expected) {
            std::vector<std::uint32_t> px;
            std::string error;
            bool match = xsx::test::ReadTextureSamples(native, diag->UnwrapResourceNative(t.texture), px, error) && !px.empty();
            for (const auto v : px) match &= v == expected;
            return match;
        };
        ok &= Check(all_of(failed_target, kBlue), "AUD-31: the draw of a pipeline whose build failed changed its target");
        ok &= Check(all_of(good_target, kRed), "AUD-31: a pipeline built after a failed build did not draw");
        ok &= Check(native->GetDeviceRemovedReason() == S_OK, "AUD-31: a failed pipeline build removed the device");
        if (good) Slot<ULONG(WINAPI*)(void*)>(good, 0x10)(good);
    }
    diag->InjectPsoBuildFaults(0u);
    for (void* obj : {failing, rs, cl, alloc, queue, failed_target.texture, failed_target.heap, good_target.texture, good_target.heap})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    if (fence) fence->Release();
    diag->SetAllowGameRootSignatures(false);
    if (ok) std::printf("[PASS] AUD-31 a throwing pipeline build fails and is counted; the process and later pipelines go on\n");
    return ok;
}

// PKT-53b (DEC-230, Codex's review of PKT-53): a pipeline whose build ahead of its bind fails (here an injected fault in
// the worker's build, in a run E_OUTOFMEMORY while several large builds run) is built again by its bind and draws.
// Before, a previously bound variant's worker build was final: the bind returned no pipeline and the draw was lost.
bool TestPsoWorkerFaultRetriedAtBind(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using xsx::shader::ShaderStage;
    diag->SetAllowGameRootSignatures(true);
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    const auto vs = CompileTestShader(kFullScreenVs, ShaderStage::Vertex);
    const auto red = CompileTestShader(kRedPs, ShaderStage::Pixel);
    void* rs = MakeTitleRootSignature(dev);
    auto& throws = xsx::GlobalTelemetry().pso_build_exceptions;
    diag->SetForceAsyncPsoMode(true);
    diag->WaitForAsyncPsoIdle();
    const auto throws_before = throws.load();
    diag->InjectPsoBuildFaults(1u);
    // A sample mask no other test uses: a distinct pipeline, not one already built or in the library.
    void* pso = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 1u, 0x3FFFFFFFu, false) : nullptr;
    diag->SetForceAsyncPsoMode(false);
    diag->WaitForAsyncPsoIdle();  // the worker's build ran first and took the fault
    const bool worker_failed = throws.load() == throws_before + 1u;
    diag->InjectPsoBuildFaults(0u);
    QuadMaskTarget target = MakeQuadMaskTarget(dev, 1u, false);
    bool ok = Check(queue && cl && fence && !vs.empty() && !red.empty() && rs && pso && target.texture,
                    "PKT-53b worker fault fixtures");
    ok &= Check(worker_failed, "PKT-53b: the injected fault did not hit the worker's build ahead of the bind");
    if (ok) {
        BeginQuadMaskPass(cl, rs, pso, target, false);
        DrawFullScreen(cl);
        const bool closed = SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
        if (done) CloseHandle(done);
        ok &= Check(closed && finished, "PKT-53b: the list did not close or complete");
        ID3D12Device* native = diag->GetNativeDevice();
        std::vector<std::uint32_t> px;
        std::string error;
        bool all_red = xsx::test::ReadTextureSamples(native, diag->UnwrapResourceNative(target.texture), px, error) && !px.empty();
        for (const auto v : px) all_red &= v == kRed;
        ok &= Check(all_red, "PKT-53b: the bind did not build again after the worker's failed build (draw lost)");
        ok &= Check(native->GetDeviceRemovedReason() == S_OK, "PKT-53b: the device was removed");
    }
    for (void* obj : {pso, rs, cl, alloc, queue, target.texture, target.heap})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    if (fence) fence->Release();
    diag->SetAllowGameRootSignatures(false);
    if (ok) std::printf("[PASS] PKT-53b a pipeline whose build failed in a worker is built by its bind and draws\n");
    return ok;
}

// PKT-54 (DEC-230): a compute catalog entry survives writing and reading; a second write of the same key is refused;
// a damaged file is counted, not read.
bool TestComputeCatalogRoundTrip() {
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const auto dir = std::filesystem::path(temp) / ("xsx_compute_catalog_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    xsx::d3d::ComputeCatalogEntry e;
    e.compiler_fingerprint = 0x8A28D401D73BEE7BULL;
    e.node_mask = 0;
    e.plib_key = L"PSO_0ED6F219182D7DF2_73D3BF1731B8E856";
    e.dxil_cache_key = "599951e0c26115d0e12dad332647c4de1042f18b21b5636ac4b7abd7819edf37";
    e.dxil_size = 4174000;
    for (std::size_t i = 0; i < e.dxil_sha256.size(); ++i) e.dxil_sha256[i] = static_cast<std::uint8_t>(i * 7u);
    e.root_signature = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    bool ok = Check(xsx::d3d::WriteComputeCatalogEntry(dir, e), "Write a compute catalog entry");
    ok &= Check(!xsx::d3d::WriteComputeCatalogEntry(dir, e), "A second entry with the same key was written");
    std::ofstream(dir / "PSO_BROKEN.cce") << "not an entry";
    std::uint32_t rejected = 0;
    const auto read = xsx::d3d::ReadComputeCatalog(dir, &rejected);
    ok &= Check(read.size() == 1u && rejected == 1u, "Read back one entry and reject the damaged file");
    if (read.size() == 1u) {
        const auto& r = read[0];
        ok &= Check(r.compiler_fingerprint == e.compiler_fingerprint && r.node_mask == e.node_mask &&
                        r.plib_key == e.plib_key && r.dxil_cache_key == e.dxil_cache_key && r.dxil_size == e.dxil_size &&
                        r.dxil_sha256 == e.dxil_sha256 && r.root_signature == e.root_signature,
                    "The compute catalog entry read back differs");
    }
    std::filesystem::remove_all(dir, ec);
    if (ok) std::printf("[PASS] PKT-54 compute catalog entries round-trip; duplicates and damaged files are refused\n");
    return ok;
}

// Runs in a child process: both calls must stop the title with kUnimplementedApiExit.
void* MakeTitleBuffer(void* dev, UINT64 bytes, D3D12_RESOURCE_FLAGS flags);

int RunAbortScenario(void* dev, const char* scenario) {
    if (std::strcmp(scenario, "apu4g") == 0) {
        // AUD-31 (A31-N1): an address above 4 GiB has no 32-bit APU address; the title stops with a report.
        (void)xsx::audio::ApuHeapMapTo32(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x123456789000ULL)));
        return 0;
    }
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    if (FAILED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
            dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue)) ||
        FAILED(Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc)) ||
        FAILED(Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl)))
        return 2;
    if (std::strcmp(scenario, "trap") == 0) {
        // FillMemoryWith32BitValueX (+0x1F8) has no implementation yet; six arguments fill both stack slots.
        Slot<void(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t)>(cl, 0x1F8)(
            cl, 0x10000ULL, 0x20000ULL, 4ULL, 0x55ULL, 0x66ULL);
    } else if (std::strcmp(scenario, "copyflags") == 0) {
        alignas(16) static std::uint8_t from[64], to[64];
        Slot<void(WINAPI*)(void*, std::uint64_t, std::uint64_t, UINT64, UINT)>(cl, 0x1F0)(
            cl, reinterpret_cast<std::uint64_t>(to), reinterpret_cast<std::uint64_t>(from), sizeof(to), 0x10u);
    } else if (std::strncmp(scenario, "texture", 7) == 0) {
        // VIDEO_DECODE_READ (12), an unknown flag, or mip 5 of a single-mip texture.
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        void* tex = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &tex);
        if (!tex) return 2;
        D3D12_TEXTURE_BARRIER texture{D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_ACCESS_NO_ACCESS,
                                      D3D12_BARRIER_ACCESS_SHADER_RESOURCE, static_cast<D3D12_BARRIER_LAYOUT>(0),
                                      static_cast<D3D12_BARRIER_LAYOUT>(6), static_cast<ID3D12Resource*>(tex),
                                      {0xFFFFFFFFu, 0, 0, 0, 0, 0}, D3D12_TEXTURE_BARRIER_FLAG_NONE};
        if (std::strcmp(scenario, "texturelayout") == 0) texture.LayoutAfter = static_cast<D3D12_BARRIER_LAYOUT>(12);
        if (std::strcmp(scenario, "textureflags") == 0) texture.Flags = static_cast<D3D12_TEXTURE_BARRIER_FLAGS>(0x2);
        if (std::strcmp(scenario, "texturerange") == 0) texture.Subresources = {5, 1, 0, 1, 0, 1};
        if (std::strcmp(scenario, "texturetoundefined") == 0) {
            // SHADER_RESOURCE -> UNDEFINED that still names a shader read afterwards.
            texture.SyncBefore = D3D12_BARRIER_SYNC_PIXEL_SHADING;
            texture.AccessBefore = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
            texture.LayoutBefore = static_cast<D3D12_BARRIER_LAYOUT>(6);
            texture.LayoutAfter = D3D12_BARRIER_LAYOUT_UNDEFINED;
        }
        if (std::strcmp(scenario, "texturefromundefined") == 0) {
            // UNDEFINED -> SHADER_RESOURCE that names a shader read before it.
            texture.SyncBefore = D3D12_BARRIER_SYNC_ALL_SHADING;
            texture.AccessBefore = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
            texture.LayoutBefore = D3D12_BARRIER_LAYOUT_UNDEFINED;
        }
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &texture;
        Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(cl, 0x490)(cl, 1u, &group);
    } else if (std::strncmp(scenario, "region", 6) == 0 || std::strncmp(scenario, "resource", 8) == 0) {
        // Slot 85/86 copies the desktop cannot execute exactly.
        using CreateFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
        const bool block = std::strcmp(scenario, "regionblock") == 0;
        const D3D12_RESOURCE_DESC tex_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1,
                                           block ? DXGI_FORMAT_BC7_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM,
                                           {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        const D3D12_RESOURCE_DESC buf_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                           {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* a = nullptr;
        void* b = nullptr;
        void* rb = nullptr;
        Slot<CreateFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  xsx::d3d::kIidID3D12Resource, &a);
        Slot<CreateFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  xsx::d3d::kIidID3D12Resource, &b);
        Slot<CreateFn>(dev, 0xD8)(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  xsx::d3d::kIidID3D12Resource, &rb);
        if (!a || !b || !rb) return 2;
        D3D12_TEXTURE_COPY_LOCATION to{static_cast<ID3D12Resource*>(a), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION from{static_cast<ID3D12Resource*>(b), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = 0;
        from.SubresourceIndex = 0;
        UINT flags = 0;
        if (std::strcmp(scenario, "regionflags") == 0) flags = 0x10;
        if (std::strcmp(scenario, "regionsubresource") == 0) from.SubresourceIndex = 5;
        if (std::strcmp(scenario, "regionself") == 0) from.pResource = static_cast<ID3D12Resource*>(a);
        UINT dst_x = 0;
        const D3D12_BOX block_box{0, 0, 0, 16, 16, 1};
        if (block) {
            // BC7 blocks are 4x4 texels: a destination at x = 2 is not a block boundary.
            from.pResource = static_cast<ID3D12Resource*>(rb);
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = {0, {DXGI_FORMAT_BC7_UNORM, 16, 16, 1, 256}};
            dst_x = 2;
        }
        if (std::strcmp(scenario, "regionfootprint") == 0) {
            // Scarlett allows 256-byte footprint placement, desktop D3D12 needs 512.
            to.pResource = static_cast<ID3D12Resource*>(rb);
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint = {0x100, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256}};
        }
        if (std::strcmp(scenario, "resourceflags") == 0)
            Slot<void(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x2B0)(cl, a, b, 0x20u);
        else if (std::strcmp(scenario, "resourceself") == 0)
            Slot<void(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x2B0)(cl, a, a, 0u);
        else
            Slot<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*,
                               const D3D12_BOX*, UINT)>(cl, 0x2A8)(cl, &to, dst_x, 0u, 0u, &from, block ? &block_box : nullptr,
                                                                   flags);
    } else if (std::strcmp(scenario, "quadmaskwrite") == 0) {
        // A pixel shader that writes memory with different quad lanes.
        xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
        Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
        if (!diag) return 2;
        diag->SetAllowGameRootSignatures(true);
        const auto vs = CompileTestShader(kFullScreenVs, xsx::shader::ShaderStage::Vertex);
        const auto writing = CompileTestShader(kWritingPs, xsx::shader::ShaderStage::Pixel);
        void* rs = MakeTitleRootSignature(dev);
        void* pso = rs ? MakeQuadMaskPso(dev, rs, vs, &writing, 1u, 0xFFFFFFFFu, false) : nullptr;
        const auto target = MakeQuadMaskTarget(dev, 1u, false);
        void* marks = nullptr;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &marks);
        if (!pso || !target.texture || !marks) return 2;
        BeginQuadMaskPass(cl, rs, pso, target, false, Slot<std::uint64_t(WINAPI*)(void*)>(marks, 0x58)(marks));
        SetQuadMask(cl, 0x0000FFFF0000FFFFULL);
        DrawFullScreen(cl);
        return Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl) == S_OK ? 3 : 4;
    } else if (std::strncmp(scenario, "indirect", 8) == 0) {
        D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
        args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        const auto signature = [&](UINT stride, ID3D12RootSignature* root) {
            const D3D12_COMMAND_SIGNATURE_DESC desc{stride, 2, args, 0};
            void* sig = nullptr;
            Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
                dev, &desc, root, __uuidof(ID3D12CommandSignature), &sig);
            return sig;
        };
        if (std::strcmp(scenario, "indirecttable") == 0) {
            // A descriptor table set per record has no desktop equivalent.
            args[0].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(102);
            signature(12, nullptr);
            return 3;
        }
        // indirectmiss: a root SRV record with an address no buffer holds; the next submission reports it (PKT-28).
        xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
        Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC rs_desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        void* rs = nullptr;
        if (serialize && SUCCEEDED(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
            Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
        const auto code = CompileTestShader("ByteAddressBuffer src : register(t0);\nRWByteAddressBuffer dst : register(u0);\n"
                                            "[numthreads(1, 1, 1)] void main() { dst.Store(0, src.Load(0)); }\n",
                                            xsx::shader::ShaderStage::Compute);
        void* pso = nullptr;
        if (rs && !code.empty()) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = static_cast<ID3D12RootSignature*>(rs);
            cd.CS = {code.data(), code.size()};
            Slot<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x58)(
                dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso);
        }
        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
        void* sig = signature(20, static_cast<ID3D12RootSignature*>(rs));
        void* record = nullptr;
        {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                  D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, xsx::d3d::kIidID3D12Resource, &record);
        }
        void* out = MakeTitleBuffer(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Fence* fence = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
        if (!diag || !pso || !sig || !record || !out || !fence) return 2;
        std::uint32_t* words = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(record, 0x40)(record, 0u, nullptr, reinterpret_cast<void**>(&words));
        if (!words) return 2;
        const std::uint32_t bad[5] = {0xDEAD0000u, 0x7u, 1, 1, 1};
        std::memcpy(words, bad, sizeof(bad));
        diag->SetAllowGameRootSignatures(true);
        Slot<void(WINAPI*)(void*, void*)>(cl, 0x108)(cl, rs);
        Slot<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
        Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(
            cl, 1u, Slot<std::uint64_t(WINAPI*)(void*)>(out, 0x58)(out));
        Slot<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(cl, 0x1E8)(
            cl, static_cast<ID3D12CommandSignature*>(sig), 1u, record, 0u, nullptr, 0u);
        Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        void* lists[] = {cl};
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, lists);
        Slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(queue, 0x80)(queue, fence, 1);
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event || FAILED(fence->SetEventOnCompletion(1, event)) || WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) return 4;
        // The next submission reports the miss.
        Slot<HRESULT(WINAPI*)(void*, void*, void*)>(cl, 0x50)(cl, alloc, nullptr);
        Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, lists);
        return 3;
    } else if (std::strcmp(scenario, "zorder") == 0) {
        // A forced Z order with a pixel shader that cannot be proven free of memory writes.
        Slot<void(WINAPI*)(void*, BOOL)>(cl, 0x258)(cl, TRUE);
        Slot<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x60)(cl, 3u, 1u, 0u, 0u);
    } else if (std::strncmp(scenario, "wait", 4) == 0) {
        using Wait32Fn = void(WINAPI*)(void*, std::uint64_t, D3D12_COMPARISON_FUNC, UINT, UINT, UINT);
        using Wait64Fn = void(WINAPI*)(void*, std::uint64_t, D3D12_COMPARISON_FUNC, UINT64, UINT);
        using Write64Fn = void(WINAPI*)(void*, std::uint64_t, UINT64, UINT, UINT);
        using ExecuteFn = void(WINAPI*)(void*, UINT, void* const*);
        const auto close = [](void* list) { return Slot<HRESULT(WINAPI*)(void*)>(list, 0x48)(list); };
        const auto execute = [](void* q, void* list) {
            void* lists[] = {list};
            Slot<ExecuteFn>(q, 0x50)(q, 1u, lists);
        };
        const auto new_list = [&] {
            void* list_alloc = nullptr;
            void* list = nullptr;
            Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &list_alloc);
            if (list_alloc)
                Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                    dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, list_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &list);
            return list;
        };
        const auto new_fence = [&] {
            ID3D12Fence* f = nullptr;
            Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
                dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&f));
            return f;
        };
        alignas(8) static volatile std::uint64_t word = 0;
        const auto address = reinterpret_cast<std::uint64_t>(&word);
        if (std::strcmp(scenario, "wait") == 0) {
            // The mask leaves only 0, which never equals 1: stops at recording.
            Slot<Wait32Fn>(cl, 0x248)(cl, address, D3D12_COMPARISON_FUNC_EQUAL, 1u, 0u, 0u);
        } else if (std::strcmp(scenario, "waitnever") == 0) {
            Slot<Wait64Fn>(cl, 0x250)(cl, address, D3D12_COMPARISON_FUNC_NEVER, 0u, 0u);
        } else if (std::strcmp(scenario, "waitunreadable") == 0) {
            // Reserved address space without committed pages.
            void* reserved = VirtualAlloc(nullptr, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
            if (!reserved) return 2;
            Slot<Wait32Fn>(cl, 0x248)(cl, reinterpret_cast<std::uint64_t>(reserved), D3D12_COMPARISON_FUNC_EQUAL, 1u, ~0u, 0u);
            close(cl);
            execute(queue, cl);
        } else if (std::strcmp(scenario, "waitstall") == 0) {
            // The second queue writes the word behind a fence that the CPU signals after 6 s.
            void* second = nullptr;
            const D3D12_COMMAND_QUEUE_DESC second_desc{};
            void* writer = new_list();
            ID3D12Fence* gate = new_fence();
            ID3D12Fence* done = new_fence();
            if (FAILED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
                    dev, &second_desc, xsx::d3d::kIidID3D12CommandQueue, &second)) || !second || !writer || !gate || !done)
                return 2;
            Slot<Write64Fn>(writer, 0x240)(writer, address, 1u, 0u, 0u);
            close(writer);
            Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, const void*)>(second, 0x128)(second, gate, 1u, nullptr);
            execute(second, writer);
            Slot<Wait64Fn>(cl, 0x250)(cl, address, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1u, 0u);
            close(cl);
            execute(queue, cl);
            Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, done, 1u);
            Sleep(6000);
            gate->Signal(1u);
            for (int i = 0; i < 200 && done->GetCompletedValue() < 1u; ++i) Sleep(25);
            return done->GetCompletedValue() >= 1u && word == 1u ? 0 : 4;
        } else if (std::strcmp(scenario, "waitsamequeue") == 0 || std::strcmp(scenario, "waitotherqueue") == 0) {
            ID3D12Fence* gate = nullptr;
            if (std::strcmp(scenario, "waitotherqueue") == 0) {
                // First a second queue that writes the word after a fence the CPU signals well past the grace period.
                void* second = nullptr;
                const D3D12_COMMAND_QUEUE_DESC second_desc{};
                void* writer = new_list();
                gate = new_fence();
                if (FAILED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
                        dev, &second_desc, xsx::d3d::kIidID3D12CommandQueue, &second)) || !second || !writer || !gate)
                    return 2;
                Slot<Write64Fn>(writer, 0x240)(writer, address, 1u, 0u, 0u);
                close(writer);
                Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64, const void*)>(second, 0x128)(second, gate, 1u, nullptr);
                execute(second, writer);
            }
            // [wait >= 1] and then [write 1] on the same queue: the write is published only after the wait.
            void* producer = new_list();
            ID3D12Fence* done = new_fence();
            if (!producer || !done) return 2;
            Slot<Wait64Fn>(cl, 0x250)(cl, address, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1u, 0u);
            Slot<Write64Fn>(producer, 0x240)(producer, address, 1u, 0u, 0u);
            close(cl);
            close(producer);
            execute(queue, cl);
            execute(queue, producer);
            Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, done, 1u);
            if (gate) {
                Sleep(500);
                gate->Signal(1u);
            }
            // The watcher stops the title within its grace period, or the second queue releases the wait.
            for (int i = 0; i < 200 && done->GetCompletedValue() < 1u; ++i) Sleep(25);
            return gate && done->GetCompletedValue() >= 1u && word == 1u ? 0 : 4;
        }
    }
    return 3;
}

// DEC-196: quad-mask pixel shaders for pixel shaders that write memory, drawn on the native device.
// The rewritten shaders store, count atomically and take derivatives per pixel (or per sample). A pixel
// or sample the mask removes must neither count nor store; the others must still see derivatives of a
// full quad. 16 quad patterns at 1x; per-sample lanes on a triangle edge at 4x for a pixel-frequency
// shader and for the three sample-frequency forms of the translator. A probe measures whether a
// pipeline sample mask alone keeps a writing pixel shader from running.
struct SampleMaskProbe {
    UINT zero_1x = 0, zero_4x = 0, masked_only = 0, masked_only_pixels = 0, kept = 0, kept_pixels = 0;
};
bool TestQuadMaskMemoryWrites(xsx::d3d::IXsxD3D12Diagnostics* diag, SampleMaskProbe& probe) {
    using Microsoft::WRL::ComPtr;
    using xsx::shader::ShaderStage;
    bool ok = true;
    ID3D12Device* dev = diag->GetNativeDevice();
    // A triangle over the whole target, or its lower-left half with an edge through the pixel diagonal.
    const auto corners_vs = [](const char* corners) {
        return std::string("static const float2 kCorners[3] = {") + corners + "};\n"
            "struct VSOut { float4 pos : SV_Position; float4 uv : TEXCOORD0; };\n"
            "VSOut main(uint id : SV_VertexID) {\n"
            "    VSOut o;\n"
            "    o.pos = float4(kCorners[id], 0.5f, 1.0f);\n"
            "    o.uv = float4(kCorners[id], 0.0f, 1.0f);\n"
            "    return o;\n"
            "}\n";
    };
    const std::string full_vs_hlsl = corners_vs("float2(-1.0f, -1.0f), float2(-1.0f, 3.0f), float2(3.0f, -1.0f)");
    const std::string edge_vs_hlsl = corners_vs("float2(-1.0f, -1.0f), float2(-1.0f, 1.0f), float2(1.0f, -1.0f)");
    // Translator forms: pixel frequency, SV_SampleIndex, a sample-interpolated input, sample barycentrics.
    constexpr const char* kHead =
        "RWByteAddressBuffer marks : register(u0);\n";
    constexpr const char* kOut = "struct PSOut {\n    float4 out0 : SV_Target0;\n};\n";
    const std::string pixel_form = std::string(kHead) +
        "struct VSIn {\n    float4 _auto_svpos : SV_Position;\n    uint _auto_cov : SV_Coverage;\n};\n" + kOut +
        "PSOut PSMain(VSIn input) {\n"
        "    PSOut output;\n"
        "    const uint2 p = uint2(input._auto_svpos.xy);\n"
        "    const uint at = (p.y * 8u + p.x) * 16u;\n"
        "    uint previous;\n"
        "    marks.InterlockedAdd(at, 1u, previous);\n"
        "    marks.Store3(at + 4u, uint3(asuint(ddx(input._auto_svpos.x)), asuint(ddy(input._auto_svpos.y)), input._auto_cov));\n"
        "    output.out0 = float4(1.0f, 0.0f, 0.0f, 1.0f);\n"
        "    return output;\n"
        "}\n";
    const std::string index_form = std::string(kHead) +
        "struct VSIn {\n    float4 _auto_svpos : SV_Position;\n    uint _auto_sample : SV_SampleIndex;\n};\n" + kOut +
        "PSOut PSMain(VSIn input) {\n"
        "    PSOut output;\n"
        "    const uint2 p = uint2(input._auto_svpos.xy);\n"
        "    const uint at = ((p.y * 8u + p.x) * 4u + input._auto_sample) * 16u;\n"
        "    uint previous;\n"
        "    marks.InterlockedAdd(at, 1u, previous);\n"
        "    marks.Store2(at + 4u, uint2(asuint(ddx(input._auto_svpos.x)), asuint(ddy(input._auto_svpos.y))));\n"
        "    output.out0 = float4(1.0f, 0.0f, 0.0f, 1.0f);\n"
        "    return output;\n"
        "}\n";
    const auto counting_form = [&](const char* member, const char* derivative) {
        return std::string(kHead) + "struct VSIn {\n    float4 _auto_svpos : SV_Position;\n    " + member + ";\n};\n" + kOut +
            "PSOut PSMain(VSIn input) {\n"
            "    PSOut output;\n"
            "    const uint2 p = uint2(input._auto_svpos.xy);\n"
            "    const uint at = (p.y * 8u + p.x) * 16u;\n"
            "    uint previous;\n"
            "    marks.InterlockedAdd(at, 1u, previous);\n"
            "    marks.Store(at + 4u, asuint(ddx(" + derivative + ")));\n"
            "    output.out0 = float4(1.0f, 0.0f, 0.0f, 1.0f);\n"
            "    return output;\n"
            "}\n";
    };
    const std::string attribute_form = counting_form("sample float4 in0 : TEXCOORD0", "input.in0.x");
    const std::string barycentric_form = counting_form("sample float3 _bary0 : SV_Barycentrics0", "input._bary0.x");
    struct Form { const char* name; const std::string* hlsl; bool per_sample; };
    const Form forms[] = {{"pixel frequency", &pixel_form, false}, {"SV_SampleIndex", &index_form, true},
                          {"sample input", &attribute_form, true}, {"sample barycentrics", &barycentric_form, true}};
    std::vector<std::uint8_t> rewritten_ps[4];
    for (int i = 0; i < 4; ++i) {
        std::string text, error;
        const bool made = xsx::d3d::MakeQuadSampleMaskPixelHlsl(*forms[i].hlsl, text, error);
        const bool added_index = text.find("uint _xsx_quad_sample : SV_SampleIndex") != std::string::npos;
        const bool sample_test = text.find("if (((_xsx_masked >> ") != std::string::npos;
        const auto discard_at = text.find("discard;\n    ");
        const auto body_at = text.find("_xsx_quad_body(input)", text.find("_XsxQuadMaskOut PSMain("));
        ok &= Check(made && sample_test == forms[i].per_sample && added_index == (forms[i].per_sample && i >= 2) &&
                        (forms[i].per_sample || text.find("if (_xsx_masked == 0u) discard;") != std::string::npos) &&
                        discard_at != std::string::npos && body_at != std::string::npos && discard_at < body_at,
                    "A quad-mask shader did not discard removed pixels or samples before the original shader");
        auto compiled = made ? xsx::shader::CompileHlslToSignedDxil(text, "PSMain", ShaderStage::Pixel, 6u)
                             : xsx::shader::DxilCompileResult{};
        if (!made || !compiled.success) std::fprintf(stderr, "  %s: %s %s\n", forms[i].name, error.c_str(), compiled.errors.substr(0, 400).c_str());
        rewritten_ps[i] = std::move(compiled.bytecode);
    }
    const auto plain_ps = xsx::shader::CompileHlslToSignedDxil(pixel_form, "PSMain", ShaderStage::Pixel, 6u);
    const auto full_vs = CompileTestShader(full_vs_hlsl.c_str(), ShaderStage::Vertex);
    const auto edge_vs = CompileTestShader(edge_vs_hlsl.c_str(), ShaderStage::Vertex);

    // Root UAV u0 and the quad-mask constant buffer b998, space31.
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[0].Descriptor = {0, 0};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor = {998, 31};
    const D3D12_ROOT_SIGNATURE_DESC rs_desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3DBlob> rs_blob;
    ComPtr<ID3D12RootSignature> rs;
    if (serialize && SUCCEEDED(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr)))
        dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    const auto make_pso = [&](const std::vector<std::uint8_t>& ps, UINT samples, UINT sample_mask) {
        const auto& vs = samples == 1u ? full_vs : edge_vs;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rs.Get();
        desc.VS = {vs.data(), vs.size()};
        desc.PS = {ps.data(), ps.size()};
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = sample_mask;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc = {samples, 0};
        ComPtr<ID3D12PipelineState> pso;
        if (!ps.empty() && !vs.empty() && rs) dev->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
        return pso;
    };
    ComPtr<ID3D12PipelineState> quad1 = make_pso(rewritten_ps[0], 1u, 0xFFFFFFFFu), quad4[4];
    for (int i = 0; i < 4; ++i) quad4[i] = make_pso(rewritten_ps[i], 4u, 0xFFFFFFFFu);
    ComPtr<ID3D12PipelineState> probe_zero1 = make_pso(plain_ps.bytecode, 1u, 0u), probe_zero4 = make_pso(plain_ps.bytecode, 4u, 0u),
                                probe_one4 = make_pso(plain_ps.bytecode, 4u, 0x1u);
    bool fixtures = quad1 && probe_zero1 && probe_zero4 && probe_one4;
    for (const auto& pso : quad4) fixtures &= pso != nullptr;
    if (!Check(fixtures, "Create quad-mask pipelines for pixel shaders that write memory")) return false;

    constexpr UINT64 kRegion = 4096;
    constexpr UINT kRegions = 1 + 16 + 4 * 16 + 3;
    const auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        const D3D12_HEAP_PROPERTIES heap{type};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        ComPtr<ID3D12Resource> res;
        dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&res));
        return res;
    };
    auto marks = buffer(D3D12_HEAP_TYPE_DEFAULT, kRegion * kRegions, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto readback = buffer(D3D12_HEAP_TYPE_READBACK, kRegion * kRegions, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto lanes = buffer(D3D12_HEAP_TYPE_UPLOAD, 256u * 33u, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    ComPtr<ID3D12Resource> targets[2];
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2]{};
    for (UINT i = 0; i < 2 && rtv_heap; ++i) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       {i ? 4u : 1u, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                     IID_PPV_ARGS(&targets[i]));
        rtvs[i] = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtvs[i].ptr += SIZE_T(i) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (targets[i]) dev->CreateRenderTargetView(targets[i].Get(), nullptr, rtvs[i]);
    }
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    if (alloc) dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl));
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (!Check(marks && readback && lanes && targets[0] && targets[1] && queue && cl && fence, "Create quad-mask memory fixtures"))
        return false;

    // Lane words: [0] every sample, [1 + p] whole pixels of pattern p, [17 + p] sample lanes of pattern p.
    const UINT full_lanes[4] = {0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
    const UINT sample_lanes[4] = {0xFu, 0x5u, 0xAu, 0x3u};
    const auto mask_for = [](UINT pattern, const UINT lane_bits[4]) {
        UINT64 mask = 0;
        for (UINT i = 0; i < 4u; ++i)
            if (pattern & (1u << i)) mask |= UINT64(lane_bits[i]) << (16u * i);
        return mask;
    };
    std::uint8_t* lane_words = nullptr;
    lanes->Map(0, nullptr, reinterpret_cast<void**>(&lane_words));
    const auto put_mask = [&](UINT index, UINT64 mask) { std::memcpy(lane_words + 256u * index, &mask, sizeof(mask)); };
    put_mask(0, ~0ULL);
    for (UINT pattern = 0; pattern < 16u; ++pattern) {
        put_mask(1 + pattern, mask_for(pattern, full_lanes));
        put_mask(17 + pattern, mask_for(pattern, sample_lanes));
    }
    lanes->Unmap(0, nullptr);

    UINT region = 0;
    // 1x passes draw the whole target, 4x passes the triangle edge.
    const auto pass = [&](ID3D12PipelineState* pso, UINT target, UINT lane_index) {
        cl->SetGraphicsRootSignature(rs.Get());
        cl->SetPipelineState(pso);
        cl->SetGraphicsRootUnorderedAccessView(0, marks->GetGPUVirtualAddress() + kRegion * region++);
        cl->SetGraphicsRootConstantBufferView(1, lanes->GetGPUVirtualAddress() + 256u * lane_index);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, 8, 8};
        cl->RSSetViewports(1, &viewport);
        cl->RSSetScissorRects(1, &scissor);
        cl->OMSetRenderTargets(1, &rtvs[target], FALSE, nullptr);
        cl->DrawInstanced(3, 1, 0, 0);
    };
    pass(quad4[0].Get(), 1, 0);  // region 0: the raster coverage of the triangle edge at 4x
    for (UINT pattern = 0; pattern < 16u; ++pattern) pass(quad1.Get(), 0, 1 + pattern);  // regions 1..16
    for (int form = 0; form < 4; ++form)
        for (UINT pattern = 0; pattern < 16u; ++pattern) pass(quad4[form].Get(), 1, 17 + pattern);  // 17..80
    pass(probe_zero1.Get(), 0, 0);  // 81: pipeline sample mask 0 at 1x
    pass(probe_zero4.Get(), 1, 0);  // 82: pipeline sample mask 0 at 4x
    pass(probe_one4.Get(), 1, 0);   // 83: pipeline sample mask 0x1 at 4x
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {marks.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cl->ResourceBarrier(1, &barrier);
    cl->CopyResource(readback.Get(), marks.Get());
    const bool closed = SUCCEEDED(cl->Close());
    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.Get(), 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    if (!Check(closed && finished && region == kRegions && dev->GetDeviceRemovedReason() == S_OK,
               "Quad-mask draws with memory writes did not complete")) return false;

    void* mapped_words = nullptr;
    readback->Map(0, nullptr, &mapped_words);
    const auto* words = static_cast<const std::uint32_t*>(mapped_words);
    if (!Check(words != nullptr, "Map the quad-mask records")) return false;
    const auto record = [&](UINT at_region, UINT index, UINT word) { return words[(kRegion * at_region) / 4u + index * 4u + word]; };
    const auto lane_of = [](UINT x, UINT y) { return (x & 1u) | ((y & 1u) << 1u); };
    const auto one = std::bit_cast<std::uint32_t>(1.0f);
    UINT bad = 0, edge_pixels = 0;
    const auto report = [&](const char* what, UINT pattern, UINT x, UINT y, UINT got, UINT want) {
        if (bad++ < 8u) std::fprintf(stderr, "  %s pattern %u pixel (%u,%u): %u, expected %u\n", what, pattern, x, y, got, want);
    };
    for (UINT pixel = 0; pixel < 64u; ++pixel) {
        const UINT coverage = record(0, pixel, 3) & 0xFu;
        edge_pixels += coverage && coverage != 0xFu;
    }
    for (UINT pattern = 0; pattern < 16u; ++pattern) {
        for (UINT y = 0; y < 8u; ++y)
            for (UINT x = 0; x < 8u; ++x) {
                const UINT pixel = y * 8u + x;
                // 1x: whole quad pixels; a drawn pixel sees derivatives of a full quad and its coverage.
                const UINT want1 = (pattern >> lane_of(x, y)) & 1u;
                if (record(1 + pattern, pixel, 0) != want1) report("1x count", pattern, x, y, record(1 + pattern, pixel, 0), want1);
                if (want1 && (record(1 + pattern, pixel, 1) != one || record(1 + pattern, pixel, 2) != one || record(1 + pattern, pixel, 3) != 1u))
                    report("1x derivatives", pattern, x, y, record(1 + pattern, pixel, 1), one);
                // 4x: raster coverage limited by the pixel's sample lane.
                const UINT lane = xsx::d3d::QuadMaskLane(mask_for(pattern, sample_lanes), lane_of(x, y)) & 0xFu;
                const UINT kept = (record(0, pixel, 3) & 0xFu) & lane;
                const UINT r_pixel = 17 + pattern, r_index = 33 + pattern, r_attr = 49 + pattern, r_bary = 65 + pattern;
                if (record(r_pixel, pixel, 0) != (kept ? 1u : 0u)) report("4x pixel count", pattern, x, y, record(r_pixel, pixel, 0), kept ? 1u : 0u);
                if (kept && (record(r_pixel, pixel, 1) != one || record(r_pixel, pixel, 2) != one))
                    report("4x pixel derivatives", pattern, x, y, record(r_pixel, pixel, 1), one);
                for (UINT s = 0; s < 4u; ++s) {
                    const UINT want = (kept >> s) & 1u;
                    if (record(r_index, pixel * 4u + s, 0) != want) report("4x SV_SampleIndex count", pattern, x, y, record(r_index, pixel * 4u + s, 0), want);
                    if (want && (record(r_index, pixel * 4u + s, 1) != one || record(r_index, pixel * 4u + s, 2) != one))
                        report("4x SV_SampleIndex derivatives", pattern, x, y, record(r_index, pixel * 4u + s, 1), one);
                }
                const UINT samples = static_cast<UINT>(std::popcount(kept));
                if (record(r_attr, pixel, 0) != samples) report("4x sample input count", pattern, x, y, record(r_attr, pixel, 0), samples);
                if (record(r_bary, pixel, 0) != samples) report("4x sample barycentrics count", pattern, x, y, record(r_bary, pixel, 0), samples);
            }
    }
    ok &= Check(edge_pixels > 0u, "The 4x triangle edge has no partially covered pixel");
    ok &= Check(bad == 0u, "Quad-mask shaders that write memory did not follow the quad mask");
    // The pipeline sample mask alone: count invocations that ran although no covered sample remains.
    for (UINT pixel = 0; pixel < 64u; ++pixel) {
        probe.zero_1x += record(81, pixel, 0);
        probe.zero_4x += record(82, pixel, 0);
        const UINT coverage = record(0, pixel, 3) & 0xFu;
        if (coverage && !(coverage & 1u)) {
            ++probe.masked_only_pixels;
            probe.masked_only += record(83, pixel, 0);
        } else if (coverage & 1u) {
            ++probe.kept_pixels;
            probe.kept += record(83, pixel, 0);
        }
    }
    std::printf("  sample mask probe: mask 0 at 1x ran %u of 64 pixels, at 4x %u; mask 0x1 at 4x ran %u of %u pixels without sample 0 "
                "and %u of %u with it\n", probe.zero_1x, probe.zero_4x, probe.masked_only, probe.masked_only_pixels, probe.kept,
                probe.kept_pixels);
    readback->Unmap(0, nullptr);
    // Uniform quad masks keep the pipeline sample mask for shaders that write memory; that relies on it.
    ok &= Check(probe.zero_1x == 0u && probe.zero_4x == 0u && probe.masked_only == 0u && probe.masked_only_pixels > 0u &&
                    probe.kept == probe.kept_pixels && probe.kept_pixels > 0u,
                "A pipeline sample mask did not keep a pixel shader that writes memory from running on removed pixels");
    return ok;
}

// A title root signature with one root UAV (u0). Root views bind only under a root signature (PKT-27, RA P1-01).
void* MakeTitleUavRootSignature(void* dev) {
    D3D12_ROOT_PARAMETER uav_param{};
    uav_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav_param.Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rs_desc{1, &uav_param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    ID3DBlob* blob = nullptr;
    void* rs = nullptr;
    if (serialize && SUCCEEDED(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) && blob) {
        Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
            dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
    }
    if (blob) blob->Release();
    return rs;
}

// DEC-195: the thread that creates the buffer of a guest-VA base holds no device lock while the
// driver imports guest memory, which can wait for running GPU queues. Threads with the same base
// wait for that buffer instead of importing the pages again; other bases and placed buffers over
// guest pages, which take the same lock, go on.
bool TestGuestBackingConcurrency(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    struct Gate {
        HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<int> calls{0};
    } gate;
    if (!Check(gate.entered && gate.release, "Create guest backing gate events")) return false;
    // Three mapped runs of two 64 KiB pages each: the contended one, an independent one, and one
    // for a placed buffer.
    std::uintptr_t n = 2, pfns_a[2]{}, pfns_b[2]{}, pfns_c[2]{};
    if (!Check(XMemAllocatePhysicalPages(0, &n, pfns_a) && n == 2, "Allocate pages for guest backing") ||
        !Check(XMemAllocatePhysicalPages(0, &n, pfns_b) && n == 2, "Allocate pages for guest backing") ||
        !Check(XMemAllocatePhysicalPages(0, &n, pfns_c) && n == 2, "Allocate pages for guest backing")) return false;
    auto* run_a = static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 2, pfns_a));
    auto* run_b = static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 2, pfns_b));
    auto* run_c = static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 2, pfns_c));
    if (!Check(run_a && run_b && run_c, "Map pages for guest backing")) return false;
    const auto va_a = reinterpret_cast<std::uint64_t>(run_a), va_b = reinterpret_cast<std::uint64_t>(run_b);
    const auto va_c = reinterpret_cast<std::uint64_t>(run_c);
    // The first creation stops in the hook until the test releases it.
    diag->SetGuestBackingCreateHook([](void* context, UINT64) {
        auto* g = static_cast<Gate*>(context);
        if (g->calls.fetch_add(1) == 0) {
            SetEvent(g->entered);
            WaitForSingleObject(g->release, 60000);
        }
    }, &gate);
    void* uav_rs = MakeTitleUavRootSignature(dev);
    if (!Check(uav_rs != nullptr, "Title root signature with a root UAV")) return false;
    // Title root signatures run only when allowed (as in the world runs, XSX_ALLOW_GAME_ROOT_SIG=1).
    diag->SetAllowGameRootSignatures(true);
    const auto bind_uav = [dev, uav_rs](std::uint64_t va, std::atomic<bool>* done) {
        void* alloc = nullptr;
        void* cl = nullptr;
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
        if (alloc)
            Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
        // SetComputeRootSignature (+0x108), then SetComputeRootUnorderedAccessView (+0x168) backs an unregistered
        // guest address.
        if (cl) Slot<void(WINAPI*)(void*, void*)>(cl, 0x108)(cl, uav_rs);
        if (cl) Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(cl, 0u, va);
        if (cl) {
            Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            reinterpret_cast<IUnknown*>(cl)->Release();
        }
        if (alloc) reinterpret_cast<IUnknown*>(alloc)->Release();
        done->store(true);
    };
    const auto wait_for = [](const std::atomic<bool>& flag, DWORD ms) {
        for (DWORD waited = 0; !flag.load() && waited < ms; waited += 5) Sleep(5);
        return flag.load();
    };
    bool ok = true;
    std::atomic<bool> first{false}, second{false}, other{false}, placed_done{false};
    void* placed = nullptr;
    std::thread creator(bind_uav, va_a + 0x40, &first);
    const bool entered = WaitForSingleObject(gate.entered, 10000) == WAIT_OBJECT_0;
    ok &= Check(entered, "Creating a guest-VA buffer did not reach the driver calls");
    std::thread same_base(bind_uav, va_a + 0x80, &second);
    std::thread other_base(bind_uav, va_b + 0x40, &other);
    // CreatePlacedResourceX (+0x428) looks up and records the shared guest pages under the same lock.
    std::thread placed_thread([&] {
        D3D12_RESOURCE_DESC1 desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 65536;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*,
                              REFIID, void**)>(dev, 0x428)(dev, va_c, &desc, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &placed);
        placed_done.store(true);
    });
    ok &= Check(wait_for(other, 10000), "Another guest-VA base waited for a creation in progress");
    ok &= Check(wait_for(placed_done, 10000) && placed, "A placed buffer over guest pages waited for a creation in progress");
    Sleep(50);
    ok &= Check(!first.load() && !second.load() && gate.calls.load() == 2,
                "A second thread imported the same guest-VA base again");
    SetEvent(gate.release);
    ok &= Check(wait_for(first, 10000) && wait_for(second, 10000), "Threads on one guest-VA base did not finish");
    creator.join();
    same_base.join();
    other_base.join();
    placed_thread.join();
    if (placed) reinterpret_cast<IUnknown*>(placed)->Release();
    diag->SetGuestBackingCreateHook(nullptr, nullptr);
    std::uint64_t offset_first = 0, offset_second = 0;
    ID3D12Resource* const res_first = diag->ResolveResourceFromGpuVa(va_a + 0x40, &offset_first);
    ID3D12Resource* const res_second = diag->ResolveResourceFromGpuVa(va_a + 0x80, &offset_second);
    ok &= Check(gate.calls.load() == 2 && res_first && res_first == res_second && offset_second == offset_first + 0x40,
                "Threads on one guest-VA base did not share its buffer");
    // The device keeps the buffers, so the pages stay mapped until the process ends.
    CloseHandle(gate.entered);
    CloseHandle(gate.release);
    Slot<ULONG(WINAPI*)(void*)>(uav_rs, 0x10)(uav_rs);
    diag->SetAllowGameRootSignatures(false);
    return ok;
}

// AUD-001 (DEC-197): every one of the 150 Scarlett command list slots, checked against the function
// the guest vtable really holds (resolved through d3d12_xs.pdb). A trap slot holds TrapSlot<0, slot>,
// a hint slot HintSlot<0, slot>, and an implemented slot the method of kCommandListMethods; the few
// implementations named differently are listed explicitly. The linker folds identical functions onto
// one address (NopX shares its empty body with other functions, SyncTopOfPipeX with SyncBottomOfPipeX),
// and which of their names SymFromAddr reports depends on the link. The check therefore accepts a slot
// when the expected function is among all names the PDB records at the slot's address.
bool TestCommandListVtableContract(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using xsx::d3d::abi::SlotKind;
    struct Alias { UINT slot; const char* function; };
    static const Alias kAliases[] = {
        {0u, "Qi"},
        {41u, "SetComputeRootCBV"},
        {42u, "SetGraphicsRootCBV"},
        {43u, "SetComputeRootSRV"},
        {44u, "SetGraphicsRootSRV"},
        {45u, "SetComputeRootUAV"},
        {46u, "SetGraphicsRootUAV"},
        {53u, "ClearUavUint"},
        {54u, "ClearUavFloat"},
        {70u, "OMSetDepthBounds"},
        {120u, "EmitRaytracingPostbuildInfo"},
        {148u, "CmdList_AllocateCommandMemory"},
    };
    bool ok = true;
    void* alloc = nullptr;
    void* cl = nullptr;
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    HMODULE shim = GetModuleHandleW(L"d3d12_xs.dll");
    wchar_t shim_path[MAX_PATH]{};
    if (!Check(cl && shim && GetModuleFileNameW(shim, shim_path, MAX_PATH), "Create a command list for the vtable contract"))
        return false;
    const HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS);
    const bool symbols = SymInitializeW(process, nullptr, FALSE) &&
        SymLoadModuleExW(process, nullptr, shim_path, nullptr, reinterpret_cast<DWORD64>(shim), 0, nullptr, 0) != 0;
    ok &= Check(symbols, "d3d12_xs.pdb could not be loaded for the vtable contract");
    // Every name the PDB records per address, reduced to its last component.
    std::unordered_map<DWORD64, std::vector<std::string>> names_at;
    if (symbols) {
        const auto collect = [](PSYMBOL_INFO info, ULONG, PVOID context) -> BOOL {
            auto& names = *static_cast<std::unordered_map<DWORD64, std::vector<std::string>>*>(context);
            const std::string full(info->Name, info->NameLen);
            const auto last = full.rfind("::");
            names[info->Address].push_back(last == std::string::npos ? full : full.substr(last + 2));
            return TRUE;
        };
        ok &= Check(SymEnumSymbols(process, reinterpret_cast<ULONG64>(shim), "*", collect, &names_at) && !names_at.empty(),
                    "d3d12_xs.pdb symbols could not be enumerated for the vtable contract");
    }
    const auto* vtable = *static_cast<const void* const* const*>(cl);
    UINT mismatches = 0;
    for (UINT slot = 0; symbols && slot < xsx::d3d::abi::kCommandListMethods.size(); ++slot) {
        const char* described = nullptr;
        UINT kind = 0;
        const bool known = SUCCEEDED(diag->DescribeAbiSlot(0u, slot, &described, &kind));
        std::string expected(xsx::d3d::abi::kCommandListMethods[slot]);
        if (kind == static_cast<UINT>(SlotKind::trap)) expected = "TrapSlot<0," + std::to_string(slot) + ">";
        else if (kind == static_cast<UINT>(SlotKind::hint)) expected = "HintSlot<0," + std::to_string(slot) + ">";
        else
            for (const auto& alias : kAliases)
                if (alias.slot == slot) expected = alias.function;
        const auto at = names_at.find(reinterpret_cast<DWORD64>(vtable[slot]));
        const bool holds = at != names_at.end() && std::find(at->second.begin(), at->second.end(), expected) != at->second.end();
        const bool match = known && described && holds && std::string_view(described) == xsx::d3d::abi::kCommandListMethods[slot];
        if (!match && mismatches++ < 40) {
            std::string names;
            if (at != names_at.end())
                for (const auto& name : at->second) names += (names.empty() ? "" : ", ") + name;
            std::fprintf(stderr, "  slot %u %s (kind %u): expected %s, vtable address holds %s\n", slot,
                         std::string(xsx::d3d::abi::kCommandListMethods[slot]).c_str(), kind, expected.c_str(),
                         names.empty() ? "<no symbol>" : names.c_str());
        }
    }
    ok &= Check(symbols && mismatches == 0, "A command list vtable slot does not hold the function of its Scarlett method");
    if (symbols) SymCleanup(process);
    reinterpret_cast<IUnknown*>(cl)->Release();
    reinterpret_cast<IUnknown*>(alloc)->Release();
    return ok;
}

// AUD-004 (DEC-197): within one submission, two written descriptors whose logical slots fold onto the
// same native slot of a 1,000,000-descriptor heap collide. Slots below 393,216 map 1:1, slots from
// 960,000 on fold into [393216, 960000).
bool TestFoldedSlotCollisions() {
    struct Range { std::uint64_t begin, end; };
    constexpr std::uint64_t kNative = 1000000, kWindow = 960000 - 393216;
    std::vector<std::array<std::uint64_t, 3>> reports;
    const auto run = [&](std::vector<Range> ranges, auto occupied) {
        reports.clear();
        return xsx::d3d::ForEachFoldedSlotCollision(ranges, kNative, occupied, [&](std::uint64_t a, std::uint64_t b, std::uint64_t n) {
            reports.push_back({(std::min)(a, b), (std::max)(a, b), n});
        });
    };
    const auto written = [](std::uint64_t) { return true; };
    bool ok = true;
    ok &= Check(run({{400000, 400001}, {400000 + kWindow, 400001 + kWindow}}, written) == 1 && reports.size() == 1 &&
                    reports[0] == std::array<std::uint64_t, 3>{400000, 400000 + kWindow, 400000},
                "A folded slot sharing its native slot with a direct slot was not reported");
    ok &= Check(run({{100, 200}, {970000, 970010}}, written) == 0, "Slots without a shared native slot were reported");
    ok &= Check(run({{400000, 400001}, {400000 + kWindow, 400001 + kWindow}},
                    [](std::uint64_t slot) { return slot != 400000 + kWindow; }) == 0,
                "An empty descriptor was reported as a collision");
    ok &= Check(run({{960000, 960000 + kWindow + 2}}, written) == 2 && reports.size() == 2 &&
                    reports[0] == std::array<std::uint64_t, 3>{960000, 960000 + kWindow, 393216},
                "A folded range longer than the window did not collide with itself");
    ok &= Check(run({{393216, 960000}, {960000, 960000 + kWindow}}, written) == 4096,
                "A large overlap was not limited to 4096 inspected slots");
    return ok;
}

// AUD-007 (DEC-197): CreateCommandListX reads {type, flags, node_mask, batch size}, takes the title's
// allocator and an optional initial pipeline, and returns an open list like CreateCommandList. Writing a
// closed list still reopens it, and that is counted.
bool TestCreateCommandListX(void* dev) {
    bool ok = true;
    using xsx::shader::ShaderStage;
    const auto make_alloc = [dev] {
        void* alloc = nullptr;
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
        return alloc;
    };
    void* alloc = make_alloc();
    void* alloc2 = make_alloc();
    void* rs = MakeTitleRootSignature(dev);
    const auto vs = CompileTestShader(kFullScreenVs, ShaderStage::Vertex);
    const auto red = CompileTestShader(kRedPs, ShaderStage::Pixel);
    void* pso = rs ? MakeQuadMaskPso(dev, rs, vs, &red, 1u, 0xFFFFFFFFu, false) : nullptr;
    if (!Check(alloc && alloc2 && pso, "Create CreateCommandListX fixtures")) return false;
    auto& reopens = xsx::GlobalTelemetry().ensure_open_reopens;
    const auto topology = [](void* cl) {
        Slot<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl, 0xA0)(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    };
    const auto close = [](void* cl) { return Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl); };
    // The title's descriptor: a direct list, flags 0x2 (no automatic kickoffs), node mask 1.
    const xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC desc{0u, 0x2u, 1u, 0u};
    void* cl = nullptr;
    const auto before = reopens.load();
    const HRESULT created = Slot<CreateCommandListXFn>(dev, 0x248)(dev, &desc, alloc, pso, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    ok &= Check(SUCCEEDED(created) && cl != nullptr, "CreateCommandListX with an allocator and an initial pipeline failed");
    if (cl) {
        topology(cl);
        ok &= Check(SUCCEEDED(close(cl)) && reopens.load() == before, "CreateCommandListX did not return an open list");
        // Recording into the closed list reopens it, and the reopen is counted.
        topology(cl);
        ok &= Check(reopens.load() == before + 1 && SUCCEEDED(close(cl)), "A reopened command list was not counted");
        reinterpret_cast<IUnknown*>(cl)->Release();
    }
    void* plain = nullptr;
    ok &= Check(SUCCEEDED(Slot<CreateCommandListXFn>(dev, 0x248)(dev, &desc, alloc2, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &plain)) &&
                    plain && SUCCEEDED(close(plain)),
                "CreateCommandListX without an initial pipeline failed");
    if (plain) reinterpret_cast<IUnknown*>(plain)->Release();
    void* missing = reinterpret_cast<void*>(1);
    ok &= Check(Slot<CreateCommandListXFn>(dev, 0x248)(dev, &desc, nullptr, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &missing) ==
                        E_INVALIDARG && missing == nullptr,
                "CreateCommandListX without an allocator did not fail with E_INVALIDARG");
    for (void* obj : {pso, rs, alloc, alloc2})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    return ok;
}

// Starts this test executable with an abort scenario and returns its exit code and stderr.
DWORD RunAbortChild(const char* scenario, std::string* report, const char* env_name, const char* env_value) {
    wchar_t self[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return 0;
    std::wstring command = L"\"" + std::wstring(self) + L"\" --abort-scenario ";
    for (const char* c = scenario; *c; ++c) command.push_back(static_cast<wchar_t>(*c));
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) return 0;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = write_end;
    si.hStdOutput = write_end;
    PROCESS_INFORMATION pi{};
    // The child inherits the variable; this process read its settings when it created its device.
    if (env_name) SetEnvironmentVariableA(env_name, env_value);
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    if (env_name) SetEnvironmentVariableA(env_name, nullptr);
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        return 0;
    }
    std::string output;
    char chunk[4096];
    DWORD got = 0;
    while (ReadFile(read_end, chunk, sizeof(chunk), &got, nullptr) && got) output.append(chunk, got);
    CloseHandle(read_end);
    DWORD code = 0;
    if (WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    GetExitCodeProcess(pi.hProcess, &code);
    if (report) *report = std::move(output);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

// --- DEC-198a: one coalesced guest snapshot per submission and a persistent upload cache ---
struct SnapshotResult {
    std::vector<std::uint8_t> bytes;
    unsigned pieces = 0;
    bool failed = false;
};

bool TestBulkGuestSnapshot() {
    using xsx::d3d::BulkGuestSnapshot;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const std::uint64_t page = system.dwPageSize;
    constexpr std::uint64_t chunk = BulkGuestSnapshot::kChunkBytes;
    const std::uint64_t readable = 3 * chunk;
    const std::uint64_t total = readable + 2 * page;
    auto* memory = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(total), MEM_RESERVE | MEM_COMMIT,
                                                           PAGE_READWRITE));
    if (!Check(memory != nullptr, "Allocate guest memory for the snapshot")) return false;
    for (std::uint64_t i = 0; i < total; ++i) memory[i] = static_cast<std::uint8_t>(i * 131u + (i >> 12));
    DWORD old{};
    bool ok = Check(VirtualProtect(memory + readable, static_cast<SIZE_T>(page), PAGE_NOACCESS, &old) != 0,
                    "Protect the hole in the snapshot memory");
    const auto base = reinterpret_cast<std::uint64_t>(memory);
    const std::vector<BulkGuestSnapshot::Range> ranges{
        {base, 256},                                   // 0..3 share one read
        {base + 256, 512},                             //   adjacent
        {base + 64, 64},                               //   interior
        {base + 768 + 4096, 1024},                     //   behind a small readable gap
        {base + (1ull << 20), 4096},                   // 4: the gap before it is too large
        {base + (1ull << 20) + 8192, 2 * chunk + 100}, // 5: arrives in three pieces
        {base + readable - 128, 128},                  // 6: ends where the hole begins
        {base + readable - 16, 64},                    // 7: crosses into the hole
        {base + readable + page, 128},                 // 8: behind the hole; the gap is not readable
    };
    std::vector<SnapshotResult> got(ranges.size());
    BulkGuestSnapshot snapshot;
    if (ok) {
        snapshot.Read(ranges, [&](std::size_t i, std::uint64_t offset, const std::uint8_t* data, std::uint64_t length) {
            auto& result = got[i];
            ++result.pieces;
            if (!data || offset != result.bytes.size()) {
                result.failed = true;
                return;
            }
            result.bytes.insert(result.bytes.end(), data, data + length);
        });
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            if (i == 7) continue;
            ok &= Check(!got[i].failed && got[i].bytes.size() == ranges[i].bytes &&
                        std::memcmp(got[i].bytes.data(), reinterpret_cast<const void*>(ranges[i].address),
                                    got[i].bytes.size()) == 0,
                        "Snapshot returned other bytes than the guest holds");
        }
        ok &= Check(got[7].failed && got[7].pieces == 1 && got[7].bytes.empty(), "A range into PAGE_NOACCESS was read");
        ok &= Check(got[5].pieces == 3 && got[0].pieces == 1 && got[1].pieces == 1,
                    "Ranges did not arrive in pieces of at most 8 MiB");
        // Ranges 0-3 share one read, 4, 6 and 8 are read alone, 5 needs three reads.
        ok &= Check(snapshot.Reads() == 7, "Snapshot did not coalesce its reads");
        ok &= Check(snapshot.RegionQueries() <= 4, "Snapshot queried the same region again");
        ok &= Check(snapshot.BytesRead() == (768 + 4096 + 1024) + 4096 + (2 * chunk + 100) + 128 + 128,
                    "Snapshot read bytes outside its ranges");
    }
    VirtualFree(memory, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] DEC-198a guest snapshot: coalesced reads, 8 MiB pieces, unreadable ranges\n");
    return ok;
}

// Test-only readback; the cache itself only ever writes upload memory.
bool ReadUpload(ID3D12Resource* resource, std::uint64_t offset, std::uint64_t bytes, std::vector<std::uint8_t>& out) {
    void* mapped = nullptr;
    const D3D12_RANGE range{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
    if (!resource || FAILED(resource->Map(0, &range, &mapped)) || !mapped) return false;
    const auto* first = static_cast<const std::uint8_t*>(mapped) + offset;
    out.assign(first, first + bytes);
    const D3D12_RANGE written{};
    resource->Unmap(0, &written);
    return true;
}

bool ScribbleUpload(ID3D12Resource* resource, std::uint64_t offset, std::uint64_t bytes) {
    void* mapped = nullptr;
    const D3D12_RANGE none{};
    if (!resource || FAILED(resource->Map(0, &none, &mapped)) || !mapped) return false;
    std::memset(static_cast<std::uint8_t*>(mapped) + offset, 0xEE, static_cast<std::size_t>(bytes));
    const D3D12_RANGE written{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
    resource->Unmap(0, &written);
    return true;
}

bool TestAddressUploadCache(ID3D12Device* device) {
    using Cache = xsx::d3d::AddressUploadCache;
    if (!Check(device != nullptr, "Native device for the upload cache")) return false;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const std::uint64_t page = system.dwPageSize;
    constexpr std::uint64_t size = 64 * 1024;
    auto* memory = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(size + page), MEM_RESERVE | MEM_COMMIT,
                                                           PAGE_READWRITE));
    if (!Check(memory != nullptr, "Allocate guest memory for the upload cache")) return false;
    for (std::uint64_t i = 0; i < size; ++i) memory[i] = static_cast<std::uint8_t>(i * 7u + 3u);
    DWORD old{};
    bool ok = Check(VirtualProtect(memory + size, static_cast<SIZE_T>(page), PAGE_NOACCESS, &old) != 0,
                    "Protect the page behind the cached guest memory");
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    ok &= Check(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "Create the reader fence");
    const auto g = reinterpret_cast<std::uint64_t>(memory);
    std::vector<Cache::Key> keys{{g, 4096}, {g + 8192, 1002}, {g + 16384, 300}};
    std::vector<Cache::Location> at(keys.size());
    Cache::Stats stats{};
    Cache cache(1ull << 30);
    const auto matches = [&](const Cache::Location& location, const Cache::Key& key) {
        std::vector<std::uint8_t> bytes;
        return location.resource && ReadUpload(location.resource, location.offset, key.bytes, bytes) &&
               std::memcmp(bytes.data(), reinterpret_cast<const void*>(key.address), static_cast<std::size_t>(key.bytes)) == 0;
    };
    if (ok) {
        cache.Stage(device, keys, {fence, 1}, at, stats);
        ok &= Check(stats.uploads == 3 && stats.hits == 0 && stats.uploaded_bytes == 4096 + 1002 + 300 &&
                    stats.slabs == 1 && stats.reads == 1,
                    "First submission did not read the ranges once and upload each of them");
        for (std::size_t i = 0; i < keys.size(); ++i) ok &= Check(matches(at[i], keys[i]), "Upload does not hold the guest bytes");
        std::vector<std::uint8_t> tail;
        ok &= Check(ReadUpload(at[1].resource, at[1].offset + 1002, 22, tail) &&
                    std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0; }),
                    "The bytes behind a partial last DWORD are not zero");

        // The dirty check compares guest memory with the host shadow and never reads the upload heap:
        // bytes scribbled into an upload stay unnoticed while the guest is unchanged.
        ok &= Check(ScribbleUpload(at[0].resource, at[0].offset, 4096), "Scribble over the first upload");
        const auto first = at;
        cache.Stage(device, keys, {fence, 2}, at, stats);
        ok &= Check(stats.hits == 3 && stats.uploads == 0 && stats.uploaded_bytes == 0 &&
                    stats.reused_bytes == 4096 + 1002 + 300, "Unchanged guest bytes were uploaded again");
        for (std::size_t i = 0; i < keys.size(); ++i)
            ok &= Check(at[i].allocation == first[i].allocation && at[i].resource == first[i].resource &&
                        at[i].offset == first[i].offset && !at[i].uploaded, "An unchanged range changed its upload");

        // Work that reads value 2 is still pending: a change moves the range, the old location keeps its bytes.
        const auto before = memory[8192 + 10];
        memory[8192 + 10] = static_cast<std::uint8_t>(before ^ 0x5A);
        cache.Stage(device, keys, {fence, 3}, at, stats);
        ok &= Check(stats.uploads == 1 && stats.hits == 2 && stats.uploaded_bytes == 1002 && stats.retired_bytes == 1024,
                    "A range read by pending work was overwritten");
        ok &= Check(at[1].allocation != first[1].allocation && at[1].uploaded && matches(at[1], keys[1]),
                    "The moved range does not hold the new guest bytes");
        std::vector<std::uint8_t> kept;
        ok &= Check(ReadUpload(first[1].resource, first[1].offset + 10, 1, kept) && kept[0] == before,
                    "Pending work lost the bytes it reads");
        const auto moved = at[1];

        // Every reader is done: the change lands in place, only the changed byte is written,
        // and the retired location returns to its slab.
        ok &= Check(SUCCEEDED(fence->Signal(3)), "Signal the reader fence");
        memory[8192 + 500] ^= 0x33;
        cache.Stage(device, keys, {fence, 4}, at, stats);
        ok &= Check(stats.uploads == 1 && stats.uploaded_bytes == 1 && stats.retired_bytes == 0 &&
                    at[1].allocation == moved.allocation && at[1].offset == moved.offset && matches(at[1], keys[1]),
                    "A range without pending readers was not updated in place");

        // The freed block serves the next range of its size from the same slab.
        keys.push_back({g + 24576, 1002});
        at.resize(keys.size());
        cache.Stage(device, keys, {fence, 5}, at, stats);
        ok &= Check(stats.slabs == 1 && at[3].resource == first[1].resource && at[3].offset == first[1].offset &&
                    matches(at[3], keys[3]), "A freed slab block was not reused");

        // A range now bound from a native buffer leaves the cache once its readers are done.
        ok &= Check(SUCCEEDED(fence->Signal(5)), "Signal the reader fence again");
        cache.Release(keys[2]);
        keys.erase(keys.begin() + 2);
        at.resize(keys.size());
        cache.Stage(device, keys, {fence, 6}, at, stats);
        ok &= Check(stats.entries == 3 && stats.hits == 3, "A released range stayed in the cache");

        // Unreadable guest memory yields no upload and no entry.
        const std::vector<Cache::Key> hole{{g + size - 16, 64}};
        std::vector<Cache::Location> none(1);
        cache.Stage(device, hole, {fence, 7}, none, stats);
        ok &= Check(!none[0].resource && stats.unreadable == 1 && stats.entries == 3, "Unreadable guest memory was cached");
    }
    if (ok) {
        // Over budget, ranges the current submission does not stage leave in LRU order, but only
        // after the work that reads them has finished.
        Cache tight(8192);
        const std::vector<Cache::Key> pair{{g, 4096}, {g + 8192, 1002}};
        const std::vector<Cache::Key> other{{g + 32768, 4096}};
        std::vector<Cache::Location> two(2), one(1);
        ok &= Check(SUCCEEDED(fence->Signal(9)), "Advance the reader fence");
        tight.Stage(device, pair, {fence, 10}, two, stats);
        tight.Stage(device, other, {fence, 11}, one, stats);
        ok &= Check(stats.evicted == 0 && stats.cached_bytes == 4096 + 1024 + 4096,
                    "Eviction removed a range that pending work reads");
        ok &= Check(SUCCEEDED(fence->Signal(11)), "Finish the pending readers");
        tight.Stage(device, other, {fence, 12}, one, stats);
        ok &= Check(stats.evicted == 1 && stats.evicted_bytes == 4096 && stats.cached_bytes == 1024 + 4096 && stats.hits == 1,
                    "The least recently staged range did not leave the cache over budget");
        tight.Stage(device, pair, {fence, 13}, two, stats);
        ok &= Check(stats.uploads == 1 && stats.hits == 1 && matches(two[0], pair[0]),
                    "An evicted range was not uploaded again");
        tight.Shutdown();
    }
    cache.Shutdown();
    VirtualFree(memory, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] DEC-198a upload cache: shadow dirty check, slab reuse, fence retention, eviction, release\n");
    return ok;
}

bool TestAddressBindings() {
    using xsx::d3d::GuestView;
    xsx::d3d::GuestViewStore store;
    const SIZE_T dest = 0x10040;
    bool ok = Check(store.ClaimAddressBinding(dest, 7, 64), "A new slot binding was not written");
    ok &= Check(!store.ClaimAddressBinding(dest, 7, 64), "An unchanged slot binding was written again");
    ok &= Check(store.ClaimAddressBinding(dest, 8, 64) && store.ClaimAddressBinding(dest, 8, 32),
                "A different upload or view size kept the old descriptor");
    // Remember rewrites or clears the native descriptor and its raw offset.
    store.Remember(dest, GuestView::AddressSrv(0x200000, 32));
    ok &= Check(store.ClaimAddressBinding(dest, 8, 32) && !store.ClaimAddressBinding(dest, 8, 32),
                "Remember kept a stale slot binding");
    ok &= Check(store.ForgetAddressSrv(dest) && store.ClaimAddressBinding(dest, 8, 32),
                "ForgetAddressSrv kept a stale slot binding");
    // A native descriptor copy without a guest view (Dev_CopyDescriptors) remembers an empty view:
    // the slot leaves the address views, its registered view and its binding.
    store.Remember(dest, GuestView::AddressSrv(0x200000, 32));
    ok &= Check(store.ClaimAddressBinding(dest, 8, 32) && !store.ClaimAddressBinding(dest, 8, 32) &&
                store.AddressSrvs(dest, dest + 1).size() == 1, "Track an address view before the copy");
    store.Remember(dest, {});
    ok &= Check(store.AddressSrvs(dest, dest + 1).empty() && !store.Recall(dest).Valid() &&
                store.ClaimAddressBinding(dest, 8, 32), "An empty view kept the slot's address view or binding");
    store.ForgetAddressBinding(dest);
    ok &= Check(store.ClaimAddressBinding(dest, 8, 32), "A view from outside the cache kept the slot binding");
    const int owner = 0;
    store.AddHeap(&owner, 0x10000, 0, 0, 16, 32, 32, true);
    store.Remember(dest, GuestView::AddressSrv(0x200000, 32));
    ok &= Check(store.ClaimAddressBinding(dest, 9, 32), "Bind a slot of the heap");
    store.RemoveHeap(&owner);
    ok &= Check(store.ClaimAddressBinding(dest, 9, 32), "Removing a heap kept the bindings of its slots");
    store.Shutdown();
    if (ok) std::printf("[PASS] DEC-198a slot bindings: skip unchanged, invalidate on Remember, Forget and RemoveHeap\n");
    return ok;
}

// --- DEC-198c: title programs whose entry names were stripped ---
bool TestNamelessProgramHash() {
    using xsx::d3d::ClassifyGamePso;
    using xsx::d3d::DescribePsoProgram;
    const auto nameless = ClassifyGamePso(true, true, false, "", "", "", "", "", "", "1576c6dc9e0f1122", "");
    const auto named = ClassifyGamePso(true, true, false, "", "", "main", "", "", "", "1576c6dc9e0f1122", "");
    bool ok = Check(nameless.program_hash != 0 && nameless.program_hash == nameless.pso_hash,
                    "A title program without entry names has no scheduling identity");
    ok &= Check(named.pso_hash == nameless.pso_hash && named.program_hash != 0 && named.program_hash != named.pso_hash,
                "A named program lost its entry-name identity");
    ok &= Check(DescribePsoProgram(nameless) == "CS=#1576c6dc" && DescribePsoProgram(named) == "CS=main",
                "Log description of a compute program");
    const auto graphics = ClassifyGamePso(true, false, false, "", "", "", "", "aaaa1111ffff", "bbbb2222ffff", "", "");
    ok &= Check(graphics.program_hash == graphics.pso_hash && DescribePsoProgram(graphics) == "VS=#aaaa1111 PS=#bbbb2222",
                "A nameless graphics program");
    const auto desktop = ClassifyGamePso(false, true, false, "", "", "", "", "", "", "1576c6dc9e0f1122", "");
    ok &= Check(!desktop.program_hash, "A desktop pipeline entered title program scheduling");
    const auto empty = ClassifyGamePso(true, true, false, "", "", "", "", "", "", "", "");
    ok &= Check(!empty.program_hash && DescribePsoProgram(empty).starts_with("pso="), "A pipeline without stage identity");
    if (ok) std::printf("[PASS] DEC-198c nameless title programs: stage-set identity for warmup, readable log names\n");
    return ok;
}

// --- DEC-199d: pipeline library keys with variant suffixes survive a reload ---
Microsoft::WRL::ComPtr<ID3D12PipelineState> MakeNativeComputePso(ID3D12Device* device,
                                                                 Microsoft::WRL::ComPtr<ID3D12RootSignature>& root,
                                                                 D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                                                                 std::vector<std::uint8_t>& code) {
    D3D12_ROOT_PARAMETER uav{};
    uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav.Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rs{1, &uav, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    if (!serialize || FAILED(serialize(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return {};
    code = CompileTestShader("RWByteAddressBuffer o : register(u0);\n"
                             "[numthreads(1, 1, 1)] void main() { o.Store(0, 7u); }\n", xsx::shader::ShaderStage::Compute);
    if (code.empty()) return {};
    desc = {};
    desc.pRootSignature = root.Get();
    desc.CS = {code.data(), code.size()};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)))) return {};
    return pso;
}

bool TestPipelineLibraryVariantKeys(ID3D12Device* device) {
    using Library = xsx::d3d::D3D12PsoLibrary;
    const std::string base = "PSO_0ED6F219182D7DF2_73D3BF1731B8E856";
    bool ok = Check(Library::IsPipelineKeyName(base) && Library::IsPipelineKeyName(base + "_RL") &&
                    Library::IsPipelineKeyName(base + "_QSM2") && Library::IsPipelineKeyName(base + "_QSM10") &&
                    Library::IsPipelineKeyName(base + "_SM00FF"), "A valid pipeline key with a variant suffix was refused");
    ok &= Check(!Library::IsPipelineKeyName(base + "_BAD") && !Library::IsPipelineKeyName(base + "_QSM") &&
                !Library::IsPipelineKeyName(base + "_SM0FF") && !Library::IsPipelineKeyName(base + "_SM00fg") &&
                !Library::IsPipelineKeyName(base + "_RL_QSM2") && !Library::IsPipelineKeyName("PSO_0ED6F219182D7DF2_73D3BF1731B8E85"),
                "A malformed pipeline key was accepted");
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    std::vector<std::uint8_t> code;
    const auto pso = MakeNativeComputePso(device, root, desc, code);
    if (!Check(pso != nullptr, "Create a native compute pipeline for the library")) return false;
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const auto dir = std::filesystem::path(temp) / ("xsx_plib_keys_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const auto store_and_reload = [&](const std::vector<std::wstring>& names, std::uint64_t& resets, std::size_t& hits) {
        Library library;
        library.Initialize(device, dir, 0x1234ULL);
        bool stored = true;
        for (const auto& name : names) stored &= library.Store(name, pso.Get());
        stored &= library.FlushToDisk(true);
        library.Shutdown();
        Library reloaded;
        reloaded.Initialize(device, dir, 0x1234ULL);
        hits = 0;
        for (const auto& name : names) {
            if (auto* loaded = reloaded.TryLoadCompute(name, desc)) {
                ++hits;
                loaded->Release();
            }
        }
        resets = reloaded.GetStats().corrupt_resets;
        reloaded.Shutdown();
        return stored;
    };
    const std::wstring wide(base.begin(), base.end());
    std::uint64_t resets = 0;
    std::size_t hits = 0;
    ok &= Check(store_and_reload({wide + L"_QSM2", wide + L"_SM00FF", wide + L"_RL"}, resets, hits) && resets == 0 && hits == 3,
                "Pipelines stored under variant keys did not survive a reload");
    std::filesystem::remove_all(dir, ec);
    ok &= Check(store_and_reload({wide + L"_BAD"}, resets, hits) && resets == 1 && hits == 0,
                "A segment with a malformed key was loaded");
    std::filesystem::remove_all(dir, ec);
    if (ok) std::printf("[PASS] DEC-199d pipeline library keeps _QSM2, _SM00FF and _RL entries across a reload\n");
    return ok;
}

// PKT-53 (DEC-230): the bind history answers whether an exact shader set (pso_hash) was bound, from the file of earlier
// runs and from binds of this run; the early build of large compute pipelines depends on it.
bool TestShaderSetBindHistory(ID3D12Device* device) {
    using Library = xsx::d3d::D3D12PsoLibrary;
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const auto dir = std::filesystem::path(temp) / ("xsx_bind_history_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::ofstream(dir / "pso_first_use.txt") << "237fc5c42f241531\n";
    Library library;
    library.Initialize(device, dir, 0x1234ULL);
    bool ok = Check(library.WasRecordedBound(0x237fc5c42f241531ULL), "A variant from the history file is known");
    ok &= Check(!library.WasRecordedBound(0xf10503dc5504f542ULL), "A variant never bound is not known");
    ok &= Check(!library.WasRecordedBound(0), "The empty key (0) is never known");
    ok &= Check(library.RecordProgramUse(0xf10503dc5504f542ULL) && library.WasRecordedBound(0xf10503dc5504f542ULL),
                "A variant bound in this run is known afterwards");
    library.Shutdown();
    std::filesystem::remove_all(dir, ec);
    if (ok) std::printf("[PASS] PKT-53 bind history knows exact variants from earlier runs and this one\n");
    return ok;
}

// --- DEC-199c: guest recordings that the desktop runtime refuses at Close ---
struct TitleList {
    void* alloc = nullptr;
    void* list = nullptr;
};
TitleList MakeTitleList(void* dev, D3D12_COMMAND_LIST_TYPE type) {
    TitleList l;
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, type, __uuidof(ID3D12CommandAllocator), &l.alloc);
    if (l.alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, type, l.alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &l.list);
    return l;
}
void ReleaseTitleList(TitleList& l) {
    if (l.list) reinterpret_cast<IUnknown*>(l.list)->Release();
    if (l.alloc) reinterpret_cast<IUnknown*>(l.alloc)->Release();
    l = {};
}
HRESULT CloseTitleList(void* list) { return Slot<HRESULT(WINAPI*)(void*)>(list, 0x48)(list); }
void ResetTitleList(TitleList& l) { Slot<HRESULT(WINAPI*)(void*, void*, void*)>(l.list, 0x50)(l.list, l.alloc, nullptr); }
void* MakeTitleBuffer(void* dev, UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    void* resource = nullptr;
    Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &resource);
    return resource;
}

// Every pairing of these stages and accesses, as a global and as a buffer barrier, closes on direct,
// compute and copy lists: SYNC_NONE with an access, an access without its stage, graphics accesses on
// compute and copy queues and COMMON facing SYNC_NONE all fail a desktop Close without normalization.
bool TestBarrierCombinationsClose(void* dev) {
    // Single stages and accesses plus multi-bit scopes (PIXEL|COMPUTE, ALL_SHADING|COMPUTE, CLEAR_UAV|COMPUTE)
    // and access sets (UAV|SRV, COPY_DEST|UAV, SHADING_RATE|SRV).
    static constexpr UINT kSyncs[] = {0x0u, 0x1u, 0x2u, 0x10u, 0x40u, 0x80u, 0x200u, 0x800u, 0x2000u, 0x8000u,
                                      0x90u, 0x1080u, 0x8080u};
    static constexpr UINT kAccesses[] = {0x0u, 0x80000000u, 0x1u, 0x2u, 0x8u, 0x10u, 0x20u, 0x80u, 0x200u, 0x400u, 0x800u,
                                         0x2000u, 0x10000u, 0x90u, 0x410u, 0x10080u};
    void* buffer = MakeTitleBuffer(dev, 65536, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!Check(buffer != nullptr, "Create a buffer for the barrier combinations")) return false;
    bool ok = true;
    std::size_t recordings = 0, failures = 0;
    for (const auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY}) {
        auto l = MakeTitleList(dev, type);
        if (!Check(l.list != nullptr, "Create a list for the barrier combinations")) {
            ReleaseTitleList(l);
            ok = false;
            continue;
        }
        (void)CloseTitleList(l.list);
        for (const bool as_buffer : {false, true}) {
            for (const UINT sb : kSyncs) for (const UINT ab : kAccesses) for (const UINT sa : kSyncs) for (const UINT aa : kAccesses) {
                if (!l.list) continue;
                if ((++recordings & 1023u) == 0u) Slot<HRESULT(WINAPI*)(void*)>(l.alloc, 0x40)(l.alloc);
                if (FAILED(Slot<HRESULT(WINAPI*)(void*, void*, void*)>(l.list, 0x50)(l.list, l.alloc, nullptr))) {
                    // A recording that failed Close leaves its allocator unusable for this list.
                    ReleaseTitleList(l);
                    l = MakeTitleList(dev, type);
                    if (!l.list) continue;
                }
                D3D12_BARRIER_GROUP group{};
                D3D12_GLOBAL_BARRIER global{static_cast<D3D12_BARRIER_SYNC>(sb), static_cast<D3D12_BARRIER_SYNC>(sa),
                                            static_cast<D3D12_BARRIER_ACCESS>(ab), static_cast<D3D12_BARRIER_ACCESS>(aa)};
                D3D12_BUFFER_BARRIER buf{static_cast<D3D12_BARRIER_SYNC>(sb), static_cast<D3D12_BARRIER_SYNC>(sa),
                                         static_cast<D3D12_BARRIER_ACCESS>(ab), static_cast<D3D12_BARRIER_ACCESS>(aa),
                                         static_cast<ID3D12Resource*>(buffer), 0, UINT64_MAX};
                group.Type = as_buffer ? D3D12_BARRIER_TYPE_BUFFER : D3D12_BARRIER_TYPE_GLOBAL;
                group.NumBarriers = 1;
                if (as_buffer) group.pBufferBarriers = &buf;
                else group.pGlobalBarriers = &global;
                Slot<void(WINAPI*)(void*, UINT, const D3D12_BARRIER_GROUP*)>(l.list, 0x490)(l.list, 1u, &group);
                const HRESULT hr = CloseTitleList(l.list);
                if (FAILED(hr)) {
                    ReleaseTitleList(l);
                    l = MakeTitleList(dev, type);
                    if (l.list) (void)CloseTitleList(l.list);
                }
                if (FAILED(hr) && failures++ < 8)
                    std::fprintf(stderr, "  barrier list %d %s sync 0x%X->0x%X access 0x%X->0x%X: Close hr=0x%08lX\n",
                                 static_cast<int>(type), as_buffer ? "buffer" : "global", sb, sa, ab, aa, static_cast<unsigned long>(hr));
            }
        }
        ok &= Check(l.list != nullptr, "A list for the barrier combinations could not be created again");
        ReleaseTitleList(l);
    }
    reinterpret_cast<IUnknown*>(buffer)->Release();
    ok &= Check(failures == 0, "A normalized barrier failed Close");
    if (ok) std::printf("[PASS] DEC-199c %zu global and buffer barrier combinations close on direct, compute and copy lists\n", recordings);
    return ok;
}

bool TestCloseValidRecordings(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    bool ok = TestBarrierCombinationsClose(dev);
    // A texture in GENERIC_READ on a compute list: the buffer-only INDIRECT_ARGUMENT bit fails Close.
    void* texture = nullptr;
    {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, xsx::d3d::kIidID3D12Resource, &texture);
    }
    ok &= Check(texture != nullptr, "Create a texture for the legacy barrier");
    for (const auto type : {D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_DIRECT}) {
        if (!texture) break;
        auto l = MakeTitleList(dev, type);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = static_cast<ID3D12Resource*>(texture);
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
        if (l.list) Slot<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(l.list, 0xD0)(l.list, 1u, &b);
        ok &= Check(l.list && SUCCEEDED(CloseTitleList(l.list)),
                    type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "GENERIC_READ on a texture failed Close on a compute list"
                                                            : "GENERIC_READ on a texture failed Close on a direct list");
        ReleaseTitleList(l);
    }
    if (texture) reinterpret_cast<IUnknown*>(texture)->Release();
    // ExecuteIndirect with MaxCommandCount 4096 and a count buffer in a 64-byte argument buffer.
    void* rs = MakeTitleRootSignature(dev);
    const auto code = CompileTestShader("RWByteAddressBuffer o : register(u0);\n"
                                        "[numthreads(1, 1, 1)] void main() { o.Store(0, 7u); }\n", xsx::shader::ShaderStage::Compute);
    void* pso = nullptr;
    if (rs && !code.empty()) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = static_cast<ID3D12RootSignature*>(rs);
        cd.CS = {code.data(), code.size()};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x58)(
            dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso);
    }
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sig_desc{12, 1, &arg, 0};
    void* sig = nullptr;
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
        dev, &sig_desc, nullptr, __uuidof(ID3D12CommandSignature), &sig);
    void* args = MakeTitleBuffer(dev, 64);
    void* count = MakeTitleBuffer(dev, 64);
    ok &= Check(rs && pso && sig && args && count, "Create the ExecuteIndirect fixtures");
    if (rs && pso && sig && args && count) {
        // Title root signatures execute only with the allowlist open; otherwise ExecuteIndirect records nothing.
        diag->SetAllowGameRootSignatures(true);
        const auto executed_before = xsx::GlobalTelemetry().indirect_executed.load();
        auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (l.list) {
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0x108)(l.list, rs);
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0xC8)(l.list, pso);
            Slot<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(l.list, 0x1E8)(
                l.list, static_cast<ID3D12CommandSignature*>(sig), 4096u, args, 0u, count, 0u);
        }
        ok &= Check(l.list && SUCCEEDED(CloseTitleList(l.list)),
                    "ExecuteIndirect with MaxCommandCount 4096 in a 64-byte argument buffer failed Close");
        ok &= Check(xsx::GlobalTelemetry().indirect_executed.load() == executed_before + 1,
                    "The ExecuteIndirect fixture did not execute");
        diag->SetAllowGameRootSignatures(false);
        ReleaseTitleList(l);
    }
    for (void* object : {pso, sig, args, count, rs})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    if (ok) std::printf("[PASS] DEC-199c texture GENERIC_READ on compute and direct lists, ExecuteIndirect beyond its argument buffer\n");
    return ok;
}

// --- DEC-199b: an Unmap upload reaches a title queue's next submission without a CPU wait ---
bool TestUnifiedUploadOrdering(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    constexpr UINT64 kBytes = 256 * 1024;
    void* buffer = MakeTitleBuffer(dev, kBytes);
    void* readback = nullptr;
    {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, xsx::d3d::kIidID3D12Resource, &readback);
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    void* queue = nullptr;
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
        dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    ID3D12Fence* fence = nullptr;
    Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    bool ok = Check(buffer && readback && queue && fence, "Create the unified upload fixtures");
    // In the last round the upload queue is held until the test releases it: the title queue's copy must
    // wait for the upload, not run before it.
    Microsoft::WRL::ComPtr<ID3D12Fence> hold;
    ok &= Check(SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold))),
                "Create the upload hold fence");
    for (int round = 0; ok && round < 4; ++round) {
        const bool held = round == 3;
        if (held) diag->SetUnifiedUploadHold(hold.Get(), 1);
        // The title writes the mapped DEFAULT buffer and unmaps it; the copy runs asynchronously.
        std::uint32_t* words = nullptr;
        ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(buffer, 0x40)(
                        buffer, 0u, nullptr, reinterpret_cast<void**>(&words))) && words, "Map the DEFAULT buffer");
        if (!ok) break;
        for (UINT64 i = 0; i < kBytes / 4; ++i) words[i] = static_cast<std::uint32_t>(i * 2654435761u + round);
        Slot<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(buffer, 0x48)(buffer, 0u, nullptr);
        // At once, a compute queue of the title copies it out.
        auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (l.list)
            Slot<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(l.list, 0x78)(l.list, readback, 0u, buffer, 0u, kBytes);
        ok &= Check(l.list && SUCCEEDED(CloseTitleList(l.list)), "Record the copy out of the uploaded buffer");
        if (ok) {
            Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &l.list);
            const UINT64 value = static_cast<UINT64>(round) + 1;
            Slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(queue, 0x80)(queue, fence, value);
            if (held) {
                Sleep(200);
                ok &= Check(fence->GetCompletedValue() < value, "A title queue copied a buffer before its held upload ran");
                diag->SetUnifiedUploadHold(nullptr, 0);
                ok &= Check(SUCCEEDED(hold->Signal(1)), "Release the held upload");
            }
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ok &= Check(done && SUCCEEDED(fence->SetEventOnCompletion(value, done)) &&
                        WaitForSingleObject(done, 10000) == WAIT_OBJECT_0, "The copy out of the uploaded buffer did not finish");
            if (done) CloseHandle(done);
            const std::uint32_t* read = nullptr;
            const D3D12_RANGE whole{0, static_cast<SIZE_T>(kBytes)};
            ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(readback, 0x40)(
                            readback, 0u, &whole, reinterpret_cast<void**>(const_cast<std::uint32_t**>(&read)))) && read,
                        "Map the readback buffer");
            UINT64 mismatches = 0;
            for (UINT64 i = 0; read && i < kBytes / 4; ++i)
                mismatches += read[i] != static_cast<std::uint32_t>(i * 2654435761u + round);
            const D3D12_RANGE none{};
            if (read) Slot<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(readback, 0x48)(readback, 0u, &none);
            ok &= Check(mismatches == 0, "A title queue read the buffer before its Unmap upload landed");
        }
        ReleaseTitleList(l);
    }
    if (fence) fence->Release();
    for (void* object : {queue, readback, buffer})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    if (ok) std::printf("[PASS] DEC-199b Unmap uploads without a CPU wait reach the next submission of a title compute queue\n");
    return ok;
}

// --- DEC-199a: no native queue waits for a signal that is not yet submitted ---
namespace dec199a {
using Wait64Fn = void(WINAPI*)(void*, std::uint64_t, D3D12_COMPARISON_FUNC, UINT64, UINT);
using Write32Fn = void(WINAPI*)(void*, std::uint64_t, UINT, UINT, UINT);
using Write64Fn = void(WINAPI*)(void*, std::uint64_t, UINT64, UINT, UINT);
using CopyFn = void(WINAPI*)(void*, std::uint64_t, std::uint64_t, UINT64, UINT);
using QueueFenceFn = HRESULT(WINAPI*)(void*, void*, UINT64);
std::uint64_t Va(const volatile void* p) { return reinterpret_cast<std::uint64_t>(p); }
void* MakeQueue(void* dev, D3D12_COMMAND_LIST_TYPE type) {
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = type;
    void* queue = nullptr;
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
        dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    return queue;
}
ID3D12Fence* MakeFence(void* dev) {
    ID3D12Fence* fence = nullptr;
    Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    return fence;
}
void Execute(void* queue, void* list) {
    void* lists[] = {list};
    Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, lists);
}
HRESULT QueueSignal(void* queue, ID3D12Fence* fence, UINT64 value) { return Slot<QueueFenceFn>(queue, 0x80)(queue, fence, value); }
HRESULT QueueWait(void* queue, ID3D12Fence* fence, UINT64 value) { return Slot<QueueFenceFn>(queue, 0x88)(queue, fence, value); }
bool Completes(ID3D12Fence* fence, UINT64 value, DWORD ms) {
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(value, done)) && WaitForSingleObject(done, ms) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    return finished;
}
// The native queue of a title queue runs a signal at its end at once: nothing on it waits.
bool NativeQueueRuns(xsx::d3d::IXsxD3D12Diagnostics* diag, void* queue) {
    ID3D12CommandQueue* native = diag->UnwrapCommandQueueNative(queue);
    Microsoft::WRL::ComPtr<ID3D12Fence> probe;
    return native && SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&probe))) &&
           SUCCEEDED(native->Signal(probe.Get(), 1)) && Completes(probe.Get(), 1, 3000);
}
} // namespace dec199a

// A compute list waits for a frame counter that a direct queue writes only later. Meanwhile the title
// resets the same list on another allocator and submits more work, a guest-VA buffer is imported
// (OpenExistingHeapFromAddress1, which waits for the GPU queues), and the CPU writes the bytes the
// waiting list copies. The native compute queue must keep running, nothing behind the wait may run
// before the counter, and the copy must read the bytes written before the counter.
bool TestDeferredValueWait(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    constexpr UINT64 kBytes = 65536;
    constexpr std::uint64_t kFrame = 0x100B;
    alignas(8) static volatile std::uint64_t frame = 0;
    alignas(4) static volatile std::uint32_t after_reset = 0;
    auto* host = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 2 * kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    std::uint8_t* const late = host;            // the CPU writes it after the submission
    std::uint8_t* const result = host + kBytes; // the waiting list copies the bytes here
    void* compute = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    void* direct = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Fence* compute_done = MakeFence(dev);
    ID3D12Fence* direct_done = MakeFence(dev);
    void* target = MakeTitleBuffer(dev, kBytes);
    auto waiting = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    void* other_alloc = nullptr;
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator), &other_alloc);
    auto producer = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    bool ok = Check(host && compute && direct && compute_done && direct_done && target && waiting.list && other_alloc &&
                        producer.list, "Create the deferred value wait fixtures");
    std::uintptr_t pages = 2, pfns[2]{};
    std::uint8_t* guest = nullptr;
    if (ok) {
        ok &= Check(XMemAllocatePhysicalPages(0, &pages, pfns) && pages == 2, "Allocate pages for a guest-VA buffer");
        guest = ok ? static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 2, pfns)) : nullptr;
        ok &= Check(guest != nullptr, "Map pages for a guest-VA buffer");
    }
    if (ok) {
        std::memset(late, 0x11, 16);
        std::memset(result, 0, 16);
        const auto target_va = Slot<std::uint64_t(WINAPI*)(void*)>(target, 0x58)(target);
        // [wait frame >= 0x100B] [target <- late] [result <- target]
        Slot<Wait64Fn>(waiting.list, 0x250)(waiting.list, Va(&frame), D3D12_COMPARISON_FUNC_GREATER_EQUAL, kFrame, 0u);
        Slot<CopyFn>(waiting.list, 0x1F0)(waiting.list, target_va, Va(late), 16u, 0u);
        Slot<CopyFn>(waiting.list, 0x1F0)(waiting.list, Va(result), target_va, 16u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(waiting.list)), "Close the waiting list");
        Execute(compute, waiting.list);
        ok &= Check(SUCCEEDED(QueueSignal(compute, compute_done, 1)), "Signal after the waiting list");
        // The title resets the list on another allocator at once and submits more work behind the wait.
        ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, void*, void*)>(waiting.list, 0x50)(waiting.list, other_alloc, nullptr)),
                    "Reset a list that its queue still holds");
        Slot<Write32Fn>(waiting.list, 0x238)(waiting.list, Va(&after_reset), 1u, 0u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(waiting.list)), "Close the list recorded after the reset");
        Execute(compute, waiting.list);
        ok &= Check(SUCCEEDED(QueueSignal(compute, compute_done, 2)), "Signal after the second list");
        // The native compute queue does not wait for the counter.
        ok &= Check(NativeQueueRuns(diag, compute), "The native compute queue waits for a value that no signal produces yet");
        // Importing a guest-VA buffer waits for the GPU queues; it must not wait for the counter.
        std::atomic<bool> imported{false};
        // The root UAV binds under a title root signature (PKT-27, RA P1-01); title root signatures are allowed.
        void* import_rs = MakeTitleUavRootSignature(dev);
        diag->SetAllowGameRootSignatures(true);
        std::thread importer([&] {
            auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
            if (l.list && import_rs) Slot<void(WINAPI*)(void*, void*)>(l.list, 0x108)(l.list, import_rs);
            if (l.list) Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(l.list, 0x168)(l.list, 0u, Va(guest + 0x40));
            if (l.list) (void)CloseTitleList(l.list);
            ReleaseTitleList(l);
            imported.store(true);
        });
        for (int i = 0; i < 2000 && !imported.load(); ++i) Sleep(5);
        ok &= Check(imported.load(), "Importing a guest-VA buffer waited for a held value wait");
        importer.join();
        diag->SetAllowGameRootSignatures(false);
        if (import_rs) Slot<ULONG(WINAPI*)(void*)>(import_rs, 0x10)(import_rs);
        std::uint64_t offset = 0;
        ok &= Check(diag->ResolveResourceFromGpuVa(Va(guest + 0x40), &offset) != nullptr, "The guest-VA buffer was not imported");
        // Negative control: nothing behind the wait ran.
        Sleep(50);
        ok &= Check(compute_done->GetCompletedValue() == 0 && result[0] == 0 && after_reset == 0u,
                    "Work behind an open value wait ran before its counter");
        // The CPU writes the bytes before it raises the counter; the held copy reads them.
        std::memset(late, 0x5A, 16);
        Slot<Write64Fn>(producer.list, 0x240)(producer.list, Va(&frame), kFrame, 0u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(producer.list)), "Close the producer list");
        Execute(direct, producer.list);
        ok &= Check(SUCCEEDED(QueueSignal(direct, direct_done, 1)), "Signal after the producer");
        ok &= Check(Completes(compute_done, 2, 10000), "The held compute work did not run after its counter");
        bool copied = true;
        for (int i = 0; i < 16; ++i) copied &= result[i] == 0x5A;
        ok &= Check(copied && after_reset == 1u && frame == kFrame,
                    "The held list did not read the bytes written before its counter, or the reset list did not run");
        ok &= Check(Completes(direct_done, 1, 5000), "The producer queue did not finish");
    }
    ok &= Check(diag->GetNativeDevice()->GetDeviceRemovedReason() == S_OK, "The deferred value wait removed the device");
    ReleaseTitleList(waiting);
    ReleaseTitleList(producer);
    for (void* object : {other_alloc, target, compute, direct})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    for (ID3D12Fence* fence : {compute_done, direct_done})
        if (fence) fence->Release();
    if (host) VirtualFree(host, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] DEC-199a a held value wait leaves its native queue running, survives a reset and reads late bytes\n");
    return ok;
}

// A title fence wait whose signal comes later: the native queue does not wait yet, the work behind it
// holds, and a signal from another queue or from the CPU releases it.
bool TestGatedFenceWait(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    alignas(4) static volatile std::uint32_t after_wait[2] = {0, 0};
    void* waiter = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    void* signaler = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    bool ok = Check(waiter && signaler, "Create the gated fence wait queues");
    for (int round = 0; ok && round < 2; ++round) {
        const bool from_queue = round == 0;
        ID3D12Fence* gate = MakeFence(dev);
        ID3D12Fence* done = MakeFence(dev);
        auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        ok &= Check(gate && done && l.list, "Create the gated fence wait fixtures");
        if (ok) {
            ok &= Check(SUCCEEDED(QueueWait(waiter, gate, 1)), "Queue Wait on a fence without a signal");
            Slot<Write32Fn>(l.list, 0x238)(l.list, Va(&after_wait[round]), 1u, 0u, 0u);
            ok &= Check(SUCCEEDED(CloseTitleList(l.list)), "Close the list behind the wait");
            Execute(waiter, l.list);
            ok &= Check(SUCCEEDED(QueueSignal(waiter, done, 1)), "Signal behind the wait");
            ok &= Check(NativeQueueRuns(diag, waiter), "A queue waits natively for a fence that no queue signals yet");
            Sleep(50);
            // Negative control: the work behind the wait holds.
            ok &= Check(done->GetCompletedValue() == 0 && after_wait[round] == 0u, "Work behind a fence wait ran before its signal");
            if (from_queue) ok &= Check(SUCCEEDED(QueueSignal(signaler, gate, 1)), "Signal the gate from another queue");
            else ok &= Check(SUCCEEDED(gate->Signal(1)), "Signal the gate from the CPU");
            ok &= Check(Completes(done, 1, 5000) && after_wait[round] == 1u,
                        from_queue ? "A signal from another queue did not release the fence wait"
                                   : "A CPU signal did not release the fence wait");
        }
        ReleaseTitleList(l);
        for (ID3D12Fence* fence : {gate, done})
            if (fence) fence->Release();
    }
    for (void* queue : {waiter, signaler})
        if (queue) reinterpret_cast<IUnknown*>(queue)->Release();
    if (ok) std::printf("[PASS] DEC-199a a fence wait waits natively only once its signal is submitted\n");
    return ok;
}

// A fence signaled after a bottom-of-pipe write completes only once the write is in memory, although
// the native queue does not wait for the publication.
bool TestMarkerBeforeSignal(void* dev) {
    using namespace dec199a;
    alignas(8) static volatile std::uint64_t marker = 0;
    void* queue = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Fence* done = MakeFence(dev);
    auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    bool ok = Check(queue && done && l.list, "Create the marker ordering fixtures");
    UINT64 early = 0;
    for (UINT64 i = 1; ok && i <= 200; ++i) {
        if (i > 1) ResetTitleList(l);
        Slot<Write64Fn>(l.list, 0x240)(l.list, Va(&marker), i, 0u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(l.list)), "Close the marker list");
        Execute(queue, l.list);
        ok &= Check(SUCCEEDED(QueueSignal(queue, done, i)), "Signal after the marker");
        ok &= Check(Completes(done, i, 5000), "The signal after a marker did not complete");
        early += marker != i;
    }
    ok &= Check(early == 0, "A fence completed before the bottom-of-pipe write before it was in memory");
    ReleaseTitleList(l);
    if (done) done->Release();
    if (queue) reinterpret_cast<IUnknown*>(queue)->Release();
    if (ok) std::printf("[PASS] DEC-199a a signal after a bottom-of-pipe write completes after the write\n");
    return ok;
}

// A signal behind an unpublished bottom-of-pipe write is made by the CPU after the write. A producer that
// the title does not order against it can move the fence further first; the late signal must not take
// the fence back. A test fence wait on the native queue keeps the write unpublished meanwhile.
bool TestLateSignalKeepsHigherValue(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    alignas(8) static volatile std::uint64_t marker = 0;
    void* queue = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Fence* fence = MakeFence(dev);
    ID3D12Fence* done = MakeFence(dev);
    auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    Microsoft::WRL::ComPtr<ID3D12Fence> slow;
    ID3D12CommandQueue* const native_queue = queue ? diag->UnwrapCommandQueueNative(queue) : nullptr;
    bool ok = Check(queue && fence && done && l.list && native_queue &&
                        SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slow))),
                    "Create the late signal fixtures");
    if (ok) {
        Slot<Write64Fn>(l.list, 0x240)(l.list, Va(&marker), 1u, 0u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(l.list)), "Close the marker list");
        ok &= Check(SUCCEEDED(native_queue->Wait(slow.Get(), 1)), "Hold the native queue");
        Execute(queue, l.list);
        ok &= Check(SUCCEEDED(QueueSignal(queue, fence, 5)) && SUCCEEDED(QueueSignal(queue, done, 1)), "Signal behind the marker");
        // Another producer, not ordered against the queue, moves the fence to 6 first.
        ok &= Check(SUCCEEDED(fence->Signal(6)), "Signal the fence from the CPU");
        ok &= Check(SUCCEEDED(slow->Signal(1)) && Completes(done, 1, 5000), "The queue did not finish after its hold");
        // A waiter for 6 sees the native fence; the wrapper's completed value only rises.
        ok &= Check(marker == 1u && Completes(fence, 6, 2000), "A late signal behind a marker moved the fence back");
    } else if (slow) {
        (void)slow->Signal(1);
    }
    ReleaseTitleList(l);
    for (ID3D12Fence* f : {fence, done})
        if (f) f->Release();
    if (queue) reinterpret_cast<IUnknown*>(queue)->Release();
    if (ok) std::printf("[PASS] DEC-199a a late signal behind a marker does not move its fence back\n");
    return ok;
}

// The native queue does not wait for host publications (DEC-199a), so the queue holds the lists that
// have to see one: a list behind a value wait that the queue's own earlier write satisfies, and a list
// after a copy into host memory, read what was written. A test fence wait on the native queue keeps the
// first list from running until the shim has decided the second, so a missing gate always reads early.
bool TestOwnWriteGate(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    alignas(8) static volatile std::uint64_t word = 0;
    auto* host = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    void* queue = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    ID3D12Fence* done = MakeFence(dev);
    void* target = MakeTitleBuffer(dev, 65536);
    void* second = MakeTitleBuffer(dev, 65536);
    auto first_list = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    auto next_list = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    Microsoft::WRL::ComPtr<ID3D12Fence> slow;
    ID3D12CommandQueue* const native_queue = queue ? diag->UnwrapCommandQueueNative(queue) : nullptr;
    bool ok = Check(host && queue && done && target && second && first_list.list && next_list.list && native_queue &&
                        SUCCEEDED(diag->GetNativeDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slow))),
                    "Create the own-write gate fixtures");
    UINT64 slow_value = 0;
    // The native queue runs the first list only after the shim has handled both.
    const auto hold_gpu = [&] { return SUCCEEDED(native_queue->Wait(slow.Get(), ++slow_value)); };
    const auto release_gpu = [&] {
        Sleep(20);
        return SUCCEEDED(slow->Signal(slow_value));
    };
    const auto gpu_va = [](void* res) { return Slot<std::uint64_t(WINAPI*)(void*)>(res, 0x58)(res); };
    std::uint8_t* const pattern = host;            // the CPU's bytes
    std::uint8_t* const written = host + 4096;     // a copy writes them back here
    std::uint8_t* const after_wait = host + 8192;  // read behind the value wait
    std::uint8_t* const after_copy = host + 12288; // read after the write-back
    UINT64 value = 0;
    std::uint32_t wrong_wait = 0, wrong_copy = 0;
    for (std::uint32_t round = 1; ok && round <= 20; ++round) {
        const auto a = first_list.list, b = next_list.list;
        if (round > 1) {
            ResetTitleList(first_list);
            ResetTitleList(next_list);
        }
        // [word := round]  [wait word == round] [target <- word] [after_wait <- target]
        Slot<Write64Fn>(a, 0x240)(a, Va(&word), round, 0u, 0u);
        Slot<Wait64Fn>(b, 0x250)(b, Va(&word), D3D12_COMPARISON_FUNC_EQUAL, round, 0u);
        Slot<CopyFn>(b, 0x1F0)(b, gpu_va(target), Va(&word), 8u, 0u);
        Slot<CopyFn>(b, 0x1F0)(b, Va(after_wait), gpu_va(target), 8u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(a)) && SUCCEEDED(CloseTitleList(b)), "Close the own-write lists");
        void* lists[] = {a, b};
        ok &= Check(hold_gpu(), "Hold the native queue");
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 2u, lists);
        const bool signaled = SUCCEEDED(QueueSignal(queue, done, ++value));
        const bool released = release_gpu();
        ok &= Check(signaled && released && Completes(done, value, 5000), "The own-write lists did not finish");
        std::uint64_t seen = 0;
        std::memcpy(&seen, after_wait, sizeof(seen));
        wrong_wait += seen != round;
        // [target <- pattern] [written <- target]  [second <- written] [after_copy <- second]
        ResetTitleList(first_list);
        ResetTitleList(next_list);
        std::memset(pattern, static_cast<int>(round), 16);
        Slot<CopyFn>(a, 0x1F0)(a, gpu_va(target), Va(pattern), 16u, 0u);
        Slot<CopyFn>(a, 0x1F0)(a, Va(written), gpu_va(target), 16u, 0u);
        Slot<CopyFn>(b, 0x1F0)(b, gpu_va(second), Va(written), 16u, 0u);
        Slot<CopyFn>(b, 0x1F0)(b, Va(after_copy), gpu_va(second), 16u, 0u);
        ok &= Check(SUCCEEDED(CloseTitleList(a)) && SUCCEEDED(CloseTitleList(b)), "Close the write-back lists");
        ok &= Check(hold_gpu(), "Hold the native queue");
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 2u, lists);
        const bool signaled_back = SUCCEEDED(QueueSignal(queue, done, ++value));
        const bool released_back = release_gpu();
        ok &= Check(signaled_back && released_back && Completes(done, value, 5000), "The write-back lists did not finish");
        bool same = true;
        for (int i = 0; i < 16; ++i) same &= after_copy[i] == static_cast<std::uint8_t>(round);
        wrong_copy += !same;
    }
    ok &= Check(wrong_wait == 0, "A list behind a wait on its queue's own write read the word before the write");
    ok &= Check(wrong_copy == 0, "A list after a copy into host memory read the bytes before the copy");
    if (!ok) std::fprintf(stderr, "  own-write gate: %u of 20 waits and %u of 20 write-backs read early\n", wrong_wait, wrong_copy);
    ReleaseTitleList(first_list);
    ReleaseTitleList(next_list);
    for (void* object : {target, second, queue})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    if (done) done->Release();
    if (host) VirtualFree(host, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] DEC-199a lists behind a publication of their own queue read what it wrote\n");
    return ok;
}

// --- DEC-200: guest command signatures and the GPU address table ---
bool TestIndirectSignaturePlan() {
    using xsx::d3d::IndirectFieldKind;
    using xsx::d3d::PlanIndirectSignature;
    bool ok = true;
    const auto arg = [](UINT type, UINT first = 0) {
        D3D12_INDIRECT_ARGUMENT_DESC a{};
        a.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(type);
        a.VertexBuffer.Slot = first; // the first union dword: slot, root index, padding bytes, dispatch flags
        return a;
    };
    const auto plan = [](std::initializer_list<D3D12_INDIRECT_ARGUMENT_DESC> args, UINT stride) {
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> list(args);
        return PlanIndirectSignature(D3D12_COMMAND_SIGNATURE_DESC{stride, static_cast<UINT>(list.size()), list.data(), 0});
    };
    // A plain draw and a trailing padding keep their layout.
    auto p = plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)}, 20);
    ok &= Check(!p.unsupported && !p.rewrite && p.native_stride == 20 && p.native.size() == 1, "A plain indexed draw was rewritten");
    p = plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW), arg(100, 8)}, 24);
    ok &= Check(!p.unsupported && !p.rewrite && p.native.size() == 1 && p.native_stride == 24, "A trailing padding moved a draw");
    // A root SRV address is translated; the draw stays behind it.
    p = plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW, 3), arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)}, 28);
    ok &= Check(!p.unsupported && p.rewrite && p.root_signature && p.native_stride == 28 && p.ops.size() == 2 &&
                    p.ops[0].kind == IndirectFieldKind::read_address && p.ops[0].src_dword == 0 && p.ops[0].dwords == 2 &&
                    p.ops[1].kind == IndirectFieldKind::copy && p.ops[1].src_dword == 2 && p.ops[1].dst_dword == 2 && p.ops[1].dwords == 5,
                "A root SRV before an indexed draw was not planned as an address");
    // Vertex buffer views and UAVs.
    p = plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW, 1), arg(D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW, 0),
              arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)}, 40);
    ok &= Check(!p.unsupported && p.rewrite && p.ops.size() == 3 && p.ops[0].kind == IndirectFieldKind::view_address &&
                    p.ops[0].dwords == 4 && p.ops[1].kind == IndirectFieldKind::write_address && p.ops[1].src_dword == 4 &&
                    p.native.size() == 3 && p.native[0].VertexBuffer.Slot == 1,
                "A vertex buffer view and a UAV were not planned as addresses");
    // Padding and topology in front move the draw up.
    p = plan({arg(100, 8), arg(101), arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)}, 28);
    ok &= Check(!p.unsupported && p.rewrite && p.native.size() == 1 && p.native_stride == 16 && p.ops.size() == 1 &&
                    p.ops[0].src_dword == 3 && p.ops[0].dst_dword == 0 && p.ops[0].dwords == 4,
                "Padding and topology before a draw did not move it");
    // DISPATCH_L2 is a dispatch; its thread-dimension flag converts on the GPU. DISPATCHX carries its flags.
    p = plan({arg(105, 0)}, 12);
    ok &= Check(!p.unsupported && !p.rewrite && p.native.size() == 1 && p.native[0].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH,
                "DISPATCH_L2 without flags was not a plain dispatch");
    p = plan({arg(105, 0x20)}, 12);
    ok &= Check(!p.unsupported && p.rewrite && p.ops.size() == 1 && p.ops[0].kind == IndirectFieldKind::thread_counts,
                "DISPATCH_L2 with thread dimensions was not converted");
    p = plan({arg(104)}, 16);
    ok &= Check(!p.unsupported && p.rewrite && p.native_stride == 12 && p.ops.size() == 1 &&
                    p.ops[0].kind == IndirectFieldKind::dispatchx && p.ops[0].dwords == 4,
                "DISPATCHX was not reduced to a dispatch");
    // DISPATCH_RAYS: four shader table addresses.
    p = plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)}, 100);
    std::size_t tables = 0;
    for (const auto& op : p.ops) tables += op.kind == IndirectFieldKind::table_address;
    ok &= Check(!p.unsupported && p.rewrite && tables == 4 && p.native_stride == 100, "DISPATCH_RAYS tables were not translated");
    // Refused: no desktop equivalent, too short a stride, a bad padding.
    for (UINT type : {102u, 103u, 107u, 108u, 109u, 77u})
        ok &= Check(plan({arg(type), arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)}, 32).unsupported != nullptr,
                    "An argument without a desktop equivalent was accepted");
    ok &= Check(plan({arg(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW), arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)}, 20).unsupported != nullptr,
                "Arguments longer than ByteStride were accepted");
    ok &= Check(plan({arg(100, 6), arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)}, 24).unsupported != nullptr, "A padding of 6 bytes was accepted");
    const std::vector<D3D12_INDIRECT_ARGUMENT_DESC> described{arg(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW, 3), arg(105, 0x20)};
    ok &= Check(xsx::d3d::DescribeIndirectSignature(D3D12_COMMAND_SIGNATURE_DESC{20, 2, described.data(), 0}) ==
                    "stride=20 [SRV(r3) DISPATCH_L2(0x20)]", "A signature was described wrongly");
    if (ok) std::printf("[PASS] DEC-200 guest command signatures: layouts, addresses, thread counts and refused arguments\n");
    return ok;
}

bool TestGuestAddressTable() {
    using xsx::d3d::GuestAddressTable;
    std::vector<std::uint32_t> memory(4u << 20);
    GuestAddressTable table(memory);
    bool ok = true;
    int a = 0, b = 0, n = 0, older = 0, newer = 0, identity = 0, guest = 0, x1 = 0, x2 = 0;
    // A sub-page guest buffer like the one run #10d faulted in.
    ok &= Check(table.Insert(&a, 0xCEC2CD8E0ULL, 0x1000000ULL, 7168), "Insert a sub-page guest buffer");
    ok &= Check(table.Translate(0xCEC2CF000ULL) == 0x1000000ULL + (0xCEC2CF000ULL - 0xCEC2CD8E0ULL) &&
                    table.Translate(0xCEC2CD8E0ULL) == 0x1000000ULL && !table.Translate(0xCEC2CD8DFULL) &&
                    !table.Translate(0xCEC2CD8E0ULL + 7168), "A sub-page guest buffer did not translate exactly");
    // A buffer over several pages, ending inside one.
    ok &= Check(table.Insert(&b, 0x60900000ULL, 0x2000000ULL, 0x30123ULL), "Insert a multi-page guest buffer");
    ok &= Check(table.Translate(0x60910004ULL) == 0x2010004ULL && table.Translate(0x60930122ULL) == 0x2030122ULL &&
                    !table.Translate(0x60930123ULL), "A multi-page guest buffer did not translate");
    // A native buffer without a guest address maps to itself.
    ok &= Check(table.Insert(&n, 0, 0x70000000ULL, 0x10000), "Insert a native buffer");
    ok &= Check(table.Translate(0x70000010ULL) == 0x70000010ULL, "A native address did not map to itself");
    // Overlaps: the older registration wins; removing it uncovers the newer one.
    ok &= Check(table.Insert(&older, 0x80000000ULL, 0x5000000ULL, 0x1000) && table.Insert(&newer, 0x80000800ULL, 0x6000000ULL, 0x1000),
                "Insert overlapping guest buffers");
    ok &= Check(table.Translate(0x80000900ULL) == 0x5000900ULL && table.Translate(0x80001200ULL) == 0x6000A00ULL,
                "An overlap did not keep the older registration");
    table.Remove(&older);
    ok &= Check(table.Translate(0x80000900ULL) == 0x6000100ULL && !table.Translate(0x80000100ULL),
                "Removing the older registration did not uncover the newer one");
    // A guest range wins over a native one at the same address, whatever their order.
    ok &= Check(table.Insert(&identity, 0, 0x90000000ULL, 0x1000) && table.Insert(&guest, 0x90000000ULL, 0x7000000ULL, 0x800),
                "Insert a native and a guest range at one address");
    ok &= Check(table.Translate(0x90000100ULL) == 0x7000100ULL && table.Translate(0x90000900ULL) == 0x90000900ULL,
                "A native range covered a guest range");
    table.Remove(&a);
    ok &= Check(!table.Translate(0xCEC2CF000ULL), "A removed buffer still translated");
    // A replaced interval block returns only after the readers before the change have completed.
    ok &= Check(table.Insert(&x1, 0xA0000100ULL, 0x8000000ULL, 0x100) && table.Insert(&x2, 0xA0000400ULL, 0x8001000ULL, 0x100),
                "Insert two buffers into one page");
    bool reader_done = false;
    table.AddReader([&] { return reader_done; });
    table.Remove(&x2);                      // two intervals -> one: the two-interval block retires
    const auto before = table.AllocatedDwords();
    ok &= Check(table.Insert(&x2, 0xA0000400ULL, 0x8001000ULL, 0x100), "Insert the second buffer again");
    ok &= Check(table.AllocatedDwords() > before, "A block was reused while a reader before its change was pending");
    reader_done = true;
    table.Remove(&x2);
    const auto after = table.AllocatedDwords();
    ok &= Check(table.Insert(&x2, 0xA0000400ULL, 0x8001000ULL, 0x100) && table.AllocatedDwords() == after,
                "A block was not reused after its readers completed");
    ok &= Check(table.Translate(0xA0000410ULL) == 0x8001010ULL && table.Translate(0xA0000110ULL) == 0x8000010ULL,
                "Reused blocks translated wrongly");
    ok &= Check(table.PendingReaders() <= 1, "Completed readers were kept");
    // A table without room maps nothing new and says so.
    std::vector<std::uint32_t> cramped(GuestAddressTable::kL1Dwords + 16);
    GuestAddressTable full(cramped);
    int f = 0;
    ok &= Check(!full.Insert(&f, 0x40000000ULL, 0x1000ULL, 0x100) && full.Exhausted() && !full.Translate(0x40000000ULL),
                "A full table did not report the missing room");
    if (ok) std::printf("[PASS] DEC-200 guest address table: exact sub-page ranges, overlaps, native ranges, reader-safe reuse\n");
    return ok;
}

// The GPU rewrites the records right before ExecuteIndirect: a record that an earlier copy of the same list
// writes holds the guest address of a placed buffer whose native address differs; a count buffer limits the
// records that are read; thread counts of DISPATCH_L2 become thread groups.
bool TestIndirectAddressRewrite(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    bool ok = true;
    const auto serialize_root = [&](bool with_srv) -> void* {
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[0].Descriptor = {0, 0};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor = {0, 0};
        const D3D12_ROOT_SIGNATURE_DESC desc{with_srv ? 2u : 1u, with_srv ? params : params + 1, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        void* rs = nullptr;
        if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
            Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
        return rs;
    };
    const auto make_pso = [&](void* rs, const char* hlsl) -> void* {
        const auto code = CompileTestShader(hlsl, xsx::shader::ShaderStage::Compute);
        void* pso = nullptr;
        if (!rs || code.empty()) return nullptr;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = static_cast<ID3D12RootSignature*>(rs);
        cd.CS = {code.data(), code.size()};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x58)(
            dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso);
        return pso;
    };
    const auto make_signature = [&](std::initializer_list<D3D12_INDIRECT_ARGUMENT_DESC> args, UINT stride, void* rs) -> void* {
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> list(args);
        const D3D12_COMMAND_SIGNATURE_DESC desc{stride, static_cast<UINT>(list.size()), list.data(), 0};
        void* sig = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
            dev, &desc, static_cast<ID3D12RootSignature*>(rs), __uuidof(ID3D12CommandSignature), &sig);
        return sig;
    };
    const auto make_upload = [&](UINT64 bytes) -> void* {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* res = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, xsx::d3d::kIidID3D12Resource, &res);
        return res;
    };
    const auto map = [](void* res) {
        void* data = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(res, 0x40)(res, 0u, nullptr, &data);
        return static_cast<std::uint32_t*>(data);
    };
    const auto gpu_va = [](void* res) { return Slot<std::uint64_t(WINAPI*)(void*)>(res, 0x58)(res); };
    const auto copy = [](void* list, void* dst, UINT64 doff, void* src, UINT64 soff, UINT64 bytes) {
        Slot<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(list, 0x78)(list, dst, doff, src, soff, bytes);
    };
    // A placed buffer over guest pages: the title sees its guest address, the GPU another one.
    std::uintptr_t pages = 1, pfns[1]{};
    auto* guest = XMemAllocatePhysicalPages(0, &pages, pfns) && pages == 1
        ? static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 1, pfns)) : nullptr;
    void* placed = nullptr;
    if (guest) {
        D3D12_RESOURCE_DESC1 desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 65536;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*,
                              REFIID, void**)>(dev, 0x428)(dev, reinterpret_cast<std::uint64_t>(guest), &desc, 0u, nullptr,
                                                           xsx::d3d::kIidID3D12Resource, &placed);
    }
    void* srv_rs = serialize_root(true);
    void* uav_rs = serialize_root(false);
    void* copy_pso = make_pso(srv_rs, "ByteAddressBuffer src : register(t0);\nRWByteAddressBuffer dst : register(u0);\n"
                                      "[numthreads(1, 1, 1)] void main(uint3 g : SV_GroupID) { dst.Store(g.x * 4, src.Load(g.x * 4)); }\n");
    void* count_pso = make_pso(uav_rs, "RWByteAddressBuffer dst : register(u0);\n"
                                       "[numthreads(64, 1, 1)] void main(uint3 g : SV_GroupID, uint3 t : SV_GroupThreadID) {"
                                       " if (t.x == 0) dst.Store(g.x * 4, 1u); }\n");
    D3D12_INDIRECT_ARGUMENT_DESC srv_arg{};
    srv_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
    srv_arg.ShaderResourceView.RootParameterIndex = 0;
    D3D12_INDIRECT_ARGUMENT_DESC dispatch_arg{};
    dispatch_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_INDIRECT_ARGUMENT_DESC threads_arg{};
    threads_arg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105); // DISPATCH_L2
    threads_arg.VertexBuffer.Slot = 0x20;                             // USE_THREAD_DIMENSIONS
    void* srv_sig = make_signature({srv_arg, dispatch_arg}, 20, srv_rs);
    void* threads_sig = make_signature({threads_arg}, 12, nullptr);
    void* staging = make_upload(65536);
    void* args = MakeTitleBuffer(dev, 256);
    void* count = MakeTitleBuffer(dev, 256);
    void* out = MakeTitleBuffer(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* out2 = MakeTitleBuffer(dev, 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* readback = nullptr;
    {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 2048, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, xsx::d3d::kIidID3D12Resource, &readback);
    }
    void* queue = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    ID3D12Fence* done = MakeFence(dev);
    ok &= Check(guest && placed && srv_rs && uav_rs && copy_pso && count_pso && srv_sig && threads_sig && staging && args &&
                    count && out && out2 && readback && queue && done, "Create the indirect rewrite fixtures");
    std::uint64_t native_va = 0;
    ID3D12Resource* const native_placed = placed ? diag->UnwrapResourceNative(placed) : nullptr;
    if (native_placed) native_va = native_placed->GetGPUVirtualAddress();
    const std::uint64_t guest_va = placed ? gpu_va(placed) : 0;
    ok &= Check(guest_va == reinterpret_cast<std::uint64_t>(guest) && native_va && native_va != guest_va,
                "The placed buffer does not have a guest address apart from its native one");
    if (ok) {
        std::uint32_t* words = map(staging);
        // [0..4): the placed buffer's data. [256..): the SRV record (address, 4 groups) and one with an unknown
        // address after it that the count buffer excludes. [512]: the count. [768..): 128 x 1 x 1 threads.
        for (std::uint32_t i = 0; i < 4; ++i) words[i] = 0x11111111u * (i + 1);
        const std::uint32_t records[10] = {static_cast<std::uint32_t>(guest_va), static_cast<std::uint32_t>(guest_va >> 32), 4, 1, 1,
                                           0xDEAD0000u, 0x7u, 1, 1, 1};
        std::memcpy(words + 64, records, sizeof(records));
        words[128] = 1;
        words[192] = 128;
        words[193] = 1;
        words[194] = 1;
        diag->SetAllowGameRootSignatures(true);
        auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (l.list) {
            copy(l.list, placed, 0, staging, 0, 16);
            copy(l.list, args, 0, staging, 256, 40); // written on the GPU, right before ExecuteIndirect
            copy(l.list, count, 0, staging, 512, 4);
            copy(l.list, args, 64, staging, 768, 12);
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0x108)(l.list, srv_rs);
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0xC8)(l.list, copy_pso);
            Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(l.list, 0x168)(l.list, 1u, gpu_va(out));
            Slot<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(l.list, 0x1E8)(
                l.list, static_cast<ID3D12CommandSignature*>(srv_sig), 2u, args, 0u, count, 0u);
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0x108)(l.list, uav_rs);
            Slot<void(WINAPI*)(void*, void*)>(l.list, 0xC8)(l.list, count_pso);
            Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(l.list, 0x168)(l.list, 0u, gpu_va(out2));
            Slot<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(l.list, 0x1E8)(
                l.list, static_cast<ID3D12CommandSignature*>(threads_sig), 1u, args, 64u, nullptr, 0u);
            copy(l.list, readback, 0, out, 0, 256);
            copy(l.list, readback, 1024, out2, 0, 1024);
        }
        ok &= Check(l.list && SUCCEEDED(CloseTitleList(l.list)), "Record the rewritten indirect commands");
        if (ok) {
            Execute(queue, l.list);
            ok &= Check(SUCCEEDED(QueueSignal(queue, done, 1)) && Completes(done, 1, 10000), "The rewritten indirect commands did not finish");
        }
        diag->SetAllowGameRootSignatures(false);
        ReleaseTitleList(l);
        ok &= Check(diag->GetNativeDevice()->GetDeviceRemovedReason() == S_OK, "The rewritten indirect commands removed the device");
        if (ok) {
            const std::uint32_t* result = map(readback);
            bool copied = true;
            for (std::uint32_t i = 0; i < 4; ++i) copied &= result[i] == 0x11111111u * (i + 1);
            ok &= Check(copied, "The root SRV in an argument record did not reach the placed buffer through its guest address");
            ok &= Check(result[256] == 1 && result[257] == 1 && result[258] == 0,
                        "DISPATCH_L2 with thread dimensions did not dispatch 128 threads as two groups");
        }
        // A later submission reports an untranslated address; the excluded record had one, so none may come.
        auto next = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        ok &= Check(next.list && SUCCEEDED(CloseTitleList(next.list)), "Record an empty list");
        if (next.list) {
            Execute(queue, next.list);
            ok &= Check(SUCCEEDED(QueueSignal(queue, done, 2)) && Completes(done, 2, 10000), "The list after the rewrite did not finish");
        }
        ReleaseTitleList(next);
    }
    for (void* object : {srv_sig, threads_sig, copy_pso, count_pso, srv_rs, uav_rs, staging, args, count, out, out2, readback, placed, queue})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    if (done) done->Release();
    std::string report;
    ok &= Check(RunAbortChild("indirecttable", &report) == xsx::kUnimplementedApiExit &&
                    report.find("CreateCommandSignature stride=12 [DESCRIPTOR_TABLE(r0) DISPATCH]: an indirect descriptor table has no "
                                "desktop equivalent (argument type 102)") != std::string::npos,
                "An indirect descriptor table did not stop the title with its signature");
    // PKT-28: the rewrite reads zeros for the unknown address; the safety net reports it and the title runs on.
    ok &= Check(RunAbortChild("indirectmiss", &report) == 3u &&
                    report.find("SAFETY NET: ExecuteIndirect read a root CBV or SRV address 0x7DEAD0000 from its argument records "
                                "that no registered buffer holds") != std::string::npos,
                "An argument record with an unknown address was not reported by the safety net");
    if (ok) std::printf("[PASS] DEC-200 indirect records are rewritten on the GPU: guest addresses, count, thread counts, refusals\n");
    return ok;
}

// DEC-200 (Gate 1): rewritten records next to the game's own use of its argument and count buffers. The
// compute dispatches bind both buffers as root UAVs and write them; a later dispatch and copies use them
// again; a draw's pixel shader writes its argument buffer through a graphics root UAV. After each command
// the list tracks the buffers in the state their UAV binding needs, so every barrier the shim records next
// starts from the state the GPU has. MaxCommandCount far above what the
// 256-byte buffer holds is clamped before the rewrite, and a count beyond 65535 x 64 records runs the
// rewrite in two rows of groups.
bool TestIndirectRewriteSharedBuffers(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using namespace dec199a;
    bool ok = true;
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    // Root views in register order: t0 when srv, then u0, u1, u2.
    const auto root = [&](bool srv) -> void* {
        D3D12_ROOT_PARAMETER params[4]{};
        UINT n = 0;
        if (srv) params[n++].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        for (UINT u = 0; u < 3; ++u) {
            params[n].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            params[n++].Descriptor = {u, 0};
        }
        const D3D12_ROOT_SIGNATURE_DESC desc{n, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        void* rs = nullptr;
        if (serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
            Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
        return rs;
    };
    const auto make_pso = [&](void* rs, const char* hlsl) -> void* {
        const auto code = CompileTestShader(hlsl, xsx::shader::ShaderStage::Compute);
        void* pso = nullptr;
        if (!rs || code.empty()) return nullptr;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = static_cast<ID3D12RootSignature*>(rs);
        cd.CS = {code.data(), code.size()};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x58)(
            dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso);
        return pso;
    };
    const auto make_signature = [&](std::initializer_list<D3D12_INDIRECT_ARGUMENT_DESC> args, UINT stride, void* rs) -> void* {
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> list(args);
        const D3D12_COMMAND_SIGNATURE_DESC desc{stride, static_cast<UINT>(list.size()), list.data(), 0};
        void* sig = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
            dev, &desc, static_cast<ID3D12RootSignature*>(rs), __uuidof(ID3D12CommandSignature), &sig);
        return sig;
    };
    const auto make_buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) -> void* {
        const D3D12_HEAP_PROPERTIES heap{type};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* res = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                              D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, xsx::d3d::kIidID3D12Resource, &res);
        return res;
    };
    const auto map = [](void* res) {
        void* data = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(res, 0x40)(res, 0u, nullptr, &data);
        return static_cast<std::uint32_t*>(data);
    };
    const auto gpu_va = [](void* res) { return Slot<std::uint64_t(WINAPI*)(void*)>(res, 0x58)(res); };
    const auto copy = [](void* list, void* dst, UINT64 doff, void* src, UINT64 soff, UINT64 bytes) {
        Slot<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(list, 0x78)(list, dst, doff, src, soff, bytes);
    };
    const auto set_root = [](void* list, void* rs, void* pso) {
        Slot<void(WINAPI*)(void*, void*)>(list, 0x108)(list, rs);
        Slot<void(WINAPI*)(void*, void*)>(list, 0xC8)(list, pso);
    };
    const auto set_uav = [](void* list, UINT index, std::uint64_t va) {
        Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(list, 0x168)(list, index, va);
    };
    const auto execute_indirect = [](void* list, void* sig, UINT max, void* args, UINT64 aoff, void* count, UINT64 coff) {
        Slot<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(list, 0x1E8)(
            list, static_cast<ID3D12CommandSignature*>(sig), max, args, aoff, count, coff);
    };
    // A placed buffer over guest pages, read through the SRV record.
    std::uintptr_t pages = 1, pfns[1]{};
    auto* guest = XMemAllocatePhysicalPages(0, &pages, pfns) && pages == 1
        ? static_cast<std::uint8_t*>(XMemMapPhysicalPages(nullptr, 1, pfns)) : nullptr;
    void* placed = nullptr;
    if (guest) {
        D3D12_RESOURCE_DESC1 desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 65536;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*,
                              REFIID, void**)>(dev, 0x428)(dev, reinterpret_cast<std::uint64_t>(guest), &desc, 0u, nullptr,
                                                           xsx::d3d::kIidID3D12Resource, &placed);
    }
    void* srv_rs = root(true);
    void* uav_rs = root(false);
    void* copy_pso = make_pso(srv_rs,
        "ByteAddressBuffer src : register(t0);\nRWByteAddressBuffer dst : register(u0);\n"
        "RWByteAddressBuffer args_uav : register(u1);\nRWByteAddressBuffer count_uav : register(u2);\n"
        "[numthreads(1, 1, 1)] void main(uint3 g : SV_GroupID) { dst.Store(g.x * 4, src.Load(g.x * 4));"
        " if (g.x == 0) { args_uav.Store(252, 0xA5A5A5A5u); count_uav.Store(252, 0x5A5A5A5Au); } }\n");
    void* groups_pso = make_pso(uav_rs,
        "RWByteAddressBuffer dst : register(u0);\nRWByteAddressBuffer args_uav : register(u1);\n"
        "RWByteAddressBuffer count_uav : register(u2);\n"
        "[numthreads(64, 1, 1)] void main(uint3 g : SV_GroupID, uint3 t : SV_GroupThreadID) {"
        " if (t.x == 0) dst.Store(g.x * 4, 1u);"
        " if (g.x == 0 && t.x == 0) { args_uav.Store(248, 0x11u); count_uav.Store(248, 0x22u); } }\n");
    void* later_pso = make_pso(uav_rs,
        "RWByteAddressBuffer dst : register(u0);\nRWByteAddressBuffer args_uav : register(u1);\n"
        "RWByteAddressBuffer count_uav : register(u2);\n"
        "[numthreads(1, 1, 1)] void main() { args_uav.Store(244, 0x77u); count_uav.Store(244, 0x77u); dst.Store(1020, 0x99u); }\n");
    D3D12_INDIRECT_ARGUMENT_DESC srv_arg{};
    srv_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
    srv_arg.ShaderResourceView.RootParameterIndex = 0;
    D3D12_INDIRECT_ARGUMENT_DESC dispatch_arg{};
    dispatch_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_INDIRECT_ARGUMENT_DESC dispatchx_arg{};
    dispatchx_arg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(104); // DISPATCHX: X, Y, Z, flags
    D3D12_INDIRECT_ARGUMENT_DESC threads_arg{};
    threads_arg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105); // DISPATCH_L2
    threads_arg.VertexBuffer.Slot = 0x20;                             // USE_THREAD_DIMENSIONS
    void* srv_sig = make_signature({srv_arg, dispatch_arg}, 20, srv_rs);
    void* dispatchx_sig = make_signature({dispatchx_arg}, 16, nullptr);
    void* threads_sig = make_signature({threads_arg}, 12, nullptr);
    // Two rows of rewrite groups: one record past 65535 x 64.
    constexpr UINT kTiledRecords = 65535u * 64u + 1u;
    constexpr UINT64 kTiledBytes = ((UINT64{kTiledRecords} * 12u) + 0xFFFFu) & ~UINT64{0xFFFF};
    void* staging = make_buffer(D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 8192, D3D12_RESOURCE_STATE_COPY_DEST);
    void* args = MakeTitleBuffer(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* count = MakeTitleBuffer(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* out = MakeTitleBuffer(dev, 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* out2 = MakeTitleBuffer(dev, 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* out3 = MakeTitleBuffer(dev, 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* out4 = MakeTitleBuffer(dev, 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* big_args = MakeTitleBuffer(dev, kTiledBytes);
    void* big_count = MakeTitleBuffer(dev, 256);
    void* queue = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    ID3D12Fence* done = MakeFence(dev);
    // The draw: a padding dword moves the DRAW record, so it is rewritten; the pixel shader counts its pixels
    // into dword 0 of the argument buffer.
    void* gfx_rs = MakeTitleRootSignature(dev);
    const auto vs = CompileTestShader(kFullScreenVs, xsx::shader::ShaderStage::Vertex);
    const auto ps = CompileTestShader(kWritingPs, xsx::shader::ShaderStage::Pixel);
    void* gfx_pso = gfx_rs && !vs.empty() && !ps.empty() ? MakeQuadMaskPso(dev, gfx_rs, vs, &ps, 1u, ~0u, false) : nullptr;
    const QuadMaskTarget target = MakeQuadMaskTarget(dev, 1u, false);
    D3D12_INDIRECT_ARGUMENT_DESC padding_arg{};
    padding_arg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(100); // PADDING
    padding_arg.VertexBuffer.Slot = 4;                                // Padding.SizeInBytes
    D3D12_INDIRECT_ARGUMENT_DESC draw_arg{};
    draw_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    void* draw_sig = make_signature({padding_arg, draw_arg}, 20, nullptr);
    void* draw_args = MakeTitleBuffer(dev, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    void* direct = MakeQueue(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ok &= Check(guest && placed && srv_rs && uav_rs && copy_pso && groups_pso && later_pso && srv_sig && dispatchx_sig &&
                    threads_sig && staging && readback && args && count && out && out2 && out3 && out4 && big_args &&
                    big_count && queue && done && gfx_pso && target.texture && target.heap && draw_sig && draw_args && direct,
                "Create the shared-buffer rewrite fixtures");
    const std::uint64_t guest_va = placed ? gpu_va(placed) : 0;
    // With enhanced barriers a count buffer stays a UAV beside its indirect-argument use.
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
    const bool enhanced = SUCCEEDED(diag->GetNativeDevice()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12,
                                                                                 sizeof(options12))) &&
                          options12.EnhancedBarriersSupported;
    const auto tracked = [&](void* list, void* resource) {
        UINT state = ~0u;
        return SUCCEEDED(diag->GetTrackedResourceState(list, resource, 0, &state)) ? state : ~0u;
    };
    std::uint32_t states_wrong = 0;
    const auto expect_uav = [&](void* list) {
        const UINT want_count = enhanced ? UINT{D3D12_RESOURCE_STATE_UNORDERED_ACCESS} : UINT{D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        if (tracked(list, args) != UINT{D3D12_RESOURCE_STATE_UNORDERED_ACCESS} || tracked(list, count) != want_count) {
            std::fprintf(stderr, "  tracked states: args 0x%X count 0x%X\n", tracked(list, args), tracked(list, count));
            ++states_wrong;
        }
    };
    if (ok) {
        std::uint32_t* words = map(staging);
        // [0..4): the placed buffer's data. [64..): the SRV record (4 groups). [128..): DISPATCHX for 128
        // threads. [192]: a count of one. [256..): DISPATCH_L2 for 128 threads. [320]: the tiled count.
        for (std::uint32_t i = 0; i < 4; ++i) words[i] = 0x31313131u * (i + 1);
        const std::uint32_t srv_record[5] = {static_cast<std::uint32_t>(guest_va), static_cast<std::uint32_t>(guest_va >> 32), 4, 1, 1};
        std::memcpy(words + 16, srv_record, sizeof(srv_record));
        const std::uint32_t dispatchx_record[4] = {128, 1, 1, 0x20};
        std::memcpy(words + 32, dispatchx_record, sizeof(dispatchx_record));
        words[48] = 1;
        words[64] = 128;
        words[65] = 1;
        words[66] = 1;
        words[80] = kTiledRecords;
        const std::uint32_t draw_record[4] = {3, 1, 0, 0};
        std::memcpy(words + 96, draw_record, sizeof(draw_record));
        xsx::d3d::XsxD3D12Telemetry before{}, after{};
        diag->GetTelemetry(&before);
        diag->SetAllowGameRootSignatures(true);
        auto l = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (l.list) {
            copy(l.list, placed, 0, staging, 0, 16);
            copy(l.list, args, 0, staging, 64, 20);
            copy(l.list, args, 64, staging, 128, 16);
            copy(l.list, count, 0, staging, 192, 4);
            copy(l.list, count, 64, staging, 192, 4);
            // SRV and DISPATCH, both buffers bound as UAVs that the dispatch writes.
            set_root(l.list, srv_rs, copy_pso);
            set_uav(l.list, 1, gpu_va(out));
            set_uav(l.list, 2, gpu_va(args));
            set_uav(l.list, 3, gpu_va(count));
            execute_indirect(l.list, srv_sig, 1u, args, 0u, count, 0u);
            expect_uav(l.list);
            // DISPATCHX with thread dimensions, the same buffers bound as UAVs.
            set_root(l.list, uav_rs, groups_pso);
            set_uav(l.list, 0, gpu_va(out2));
            set_uav(l.list, 1, gpu_va(args));
            set_uav(l.list, 2, gpu_va(count));
            execute_indirect(l.list, dispatchx_sig, 1u, args, 64u, count, 64u);
            expect_uav(l.list);
            // A later dispatch writes both buffers again.
            set_root(l.list, uav_rs, later_pso);
            set_uav(l.list, 0, gpu_va(out2));
            set_uav(l.list, 1, gpu_va(args));
            set_uav(l.list, 2, gpu_va(count));
            Slot<void(WINAPI*)(void*, UINT, UINT, UINT)>(l.list, 0x70)(l.list, 1u, 1u, 1u);
            // MaxCommandCount far beyond the 12 records that the 256-byte buffer holds; the count runs one.
            set_root(l.list, srv_rs, copy_pso);
            set_uav(l.list, 1, gpu_va(out3));
            set_uav(l.list, 2, gpu_va(args));
            set_uav(l.list, 3, gpu_va(count));
            execute_indirect(l.list, srv_sig, 5000000u, args, 0u, count, 0u);
            expect_uav(l.list);
            copy(l.list, readback, 0, out, 0, 1024);
            copy(l.list, readback, 1024, out2, 0, 1024);
            copy(l.list, readback, 2048, out3, 0, 1024);
            copy(l.list, readback, 3072, args, 0, 256);
            copy(l.list, readback, 3328, count, 0, 256);
        }
        ok &= Check(states_wrong == 0, "A rewritten command left its argument or count buffer out of its UAV state");
        ok &= Check(l.list && SUCCEEDED(CloseTitleList(l.list)), "Record rewritten records beside shared UAVs");
        if (ok) {
            Execute(queue, l.list);
            ok &= Check(SUCCEEDED(QueueSignal(queue, done, 1)) && Completes(done, 1, 10000), "The shared-buffer commands did not finish");
        }
        diag->GetTelemetry(&after);
        ok &= Check(after.indirect_records_rewritten - before.indirect_records_rewritten == 1u + 1u + 12u,
                    "MaxCommandCount was not clamped to the records the argument buffer holds before the rewrite");
        ok &= Check(after.indirect_record_slab_bytes <= before.indirect_record_slab_bytes + (1ull << 20),
                    "The rewrite allocated records for commands the argument buffer cannot hold");
        ReleaseTitleList(l);
        // One record past 65535 x 64: the last one runs 128 threads.
        auto t = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (ok && t.list) {
            copy(t.list, big_args, UINT64{kTiledRecords - 1u} * 12u, staging, 256, 12);
            copy(t.list, big_count, 0, staging, 320, 4);
            set_root(t.list, uav_rs, groups_pso);
            set_uav(t.list, 0, gpu_va(out4));
            set_uav(t.list, 1, gpu_va(out3));
            set_uav(t.list, 2, gpu_va(out3));
            execute_indirect(t.list, threads_sig, kTiledRecords, big_args, 0u, big_count, 0u);
            copy(t.list, readback, 4096, out4, 0, 1024);
        }
        ok &= Check(t.list && SUCCEEDED(CloseTitleList(t.list)), "Record the tiled rewrite");
        if (ok) {
            Execute(queue, t.list);
            ok &= Check(SUCCEEDED(QueueSignal(queue, done, 2)) && Completes(done, 2, 30000), "The tiled rewrite did not finish");
        }
        ReleaseTitleList(t);
        auto g = MakeTitleList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT);
        bool draw_state = false;
        if (ok && g.list) {
            copy(g.list, draw_args, 4, staging, 384, 16);
            BeginQuadMaskPass(g.list, gfx_rs, gfx_pso, target, false, gpu_va(draw_args));
            execute_indirect(g.list, draw_sig, 1u, draw_args, 0u, nullptr, 0u);
            const UINT state = tracked(g.list, draw_args);
            draw_state = state == UINT{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            if (!draw_state) std::fprintf(stderr, "  tracked state: draw arguments 0x%X\n", state);
            copy(g.list, readback, 5120, draw_args, 0, 256);
        }
        ok &= Check(draw_state, "A rewritten draw left its argument buffer out of its graphics root UAV state");
        ok &= Check(g.list && SUCCEEDED(CloseTitleList(g.list)), "Record the rewritten draw");
        if (ok) {
            Execute(direct, g.list);
            ok &= Check(SUCCEEDED(QueueSignal(direct, done, 3)) && Completes(done, 3, 10000), "The rewritten draw did not finish");
        }
        ReleaseTitleList(g);
        diag->SetAllowGameRootSignatures(false);
        ok &= Check(diag->GetNativeDevice()->GetDeviceRemovedReason() == S_OK, "The shared-buffer commands removed the device");
        if (ok) {
            const std::uint32_t* r = map(readback);
            bool copied = true, again = true;
            for (std::uint32_t i = 0; i < 4; ++i) {
                copied &= r[i] == 0x31313131u * (i + 1);
                again &= r[512 + i] == 0x31313131u * (i + 1);
            }
            ok &= Check(copied && r[4] == 0, "The SRV record beside shared UAVs did not read the placed buffer");
            ok &= Check(r[256] == 1 && r[257] == 1 && r[258] == 0 && r[256 + 255] == 0x99u,
                        "DISPATCHX with thread dimensions did not run 128 threads as two groups");
            ok &= Check(again, "The clamped command did not run its one record");
            const std::uint32_t* a = r + 768;
            const std::uint32_t* c = r + 832;
            ok &= Check(a[0] == srv_record[0] && a[1] == srv_record[1] && a[2] == 4 && a[16] == 128 && a[19] == 0x20 &&
                            a[63] == 0xA5A5A5A5u && a[62] == 0x11u && a[61] == 0x77u,
                        "The argument buffer did not keep its records and the dispatches' UAV writes");
            ok &= Check(c[0] == 1 && c[16] == 1 && c[63] == 0x5A5A5A5Au && c[62] == 0x22u && c[61] == 0x77u,
                        "The count buffer did not keep its counts and the dispatches' UAV writes");
            ok &= Check(r[1024] == 1 && r[1025] == 1 && r[1026] == 0,
                        "The record past 65535 x 64 did not run 128 threads as two groups");
            ok &= Check(r[1280] == 64u && r[1281] == 3u && r[1282] == 1u,
                        "The rewritten draw did not shade its 64 pixels into its own argument buffer");
        }
    }
    for (void* object : {srv_sig, dispatchx_sig, threads_sig, copy_pso, groups_pso, later_pso, srv_rs, uav_rs, staging, readback,
                         args, count, out, out2, out3, out4, big_args, big_count, placed, queue, gfx_pso, gfx_rs, target.texture,
                         target.heap, draw_sig, draw_args, direct})
        if (object) reinterpret_cast<IUnknown*>(object)->Release();
    if (done) done->Release();
    if (ok) std::printf("[PASS] DEC-200 rewritten records beside shared argument and count UAVs, clamped and tiled\n");
    return ok;
}

namespace dec200b {
// Records its own final release.
struct ReleaseProbe final : IUnknown {
    std::atomic<ULONG> refs{1};
    std::atomic<bool>* released;
    explicit ReleaseProbe(std::atomic<bool>* flag) : released(flag) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (riid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs;
        if (!left) {
            released->store(true);
            delete this;
        }
        return left;
    }
};

bool WaitQueueIdle(ID3D12Device* device, ID3D12CommandQueue* queue) {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    return SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
           SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr));
}

// The bytes of one subresource, row by row.
bool ReadSubresource(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* texture, UINT subresource,
                     std::vector<std::uint8_t>& out) {
    const D3D12_RESOURCE_DESC rd = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    device->GetCopyableFootprints(&rd, subresource, 1, 0, &footprint, &rows, &row_bytes, &total);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&buffer))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
        return false;
    D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = subresource;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (!WaitQueueIdle(device, queue)) return false;
    void* mapped = nullptr;
    if (FAILED(buffer->Map(0, nullptr, &mapped))) return false;
    out.resize(static_cast<std::size_t>(row_bytes * rows));
    for (UINT row = 0; row < rows; ++row)
        std::memcpy(out.data() + row * row_bytes, static_cast<const std::uint8_t*>(mapped) + footprint.Offset +
                    std::size_t(row) * footprint.Footprint.RowPitch, static_cast<std::size_t>(row_bytes));
    buffer->Unmap(0, nullptr);
    return true;
}
} // namespace dec200b

// DEC-200: an object retired now is released only after the GPU has finished the work submitted before.
bool TestGpuRetirement(ID3D12Device* device) {
    using namespace dec200b;
    bool ok = true;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> hold;
    if (!Check(device && SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
                   SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold))),
               "DEC-200 retirement: setup failed")) return false;
    xsx::d3d::GpuRetirement retirement;
    ok &= Check(retirement.AddQueue(queue.Get()), "DEC-200 retirement: AddQueue failed");
    // GPU work submitted before the retirement: the queue waits for hold.
    ok &= Check(SUCCEEDED(queue->Wait(hold.Get(), 1)), "DEC-200 retirement: queue wait failed");
    std::atomic<bool> first{false};
    retirement.Retire(new ReleaseProbe(&first));
    retirement.Poll();
    Sleep(20);
    retirement.Poll();
    ok &= Check(!first.load() && retirement.RetiredCount() == 1 && retirement.Snapshots() == 1,
                "DEC-200 retirement: an object was released before the GPU work submitted earlier had completed");
    ok &= Check(SUCCEEDED(hold->Signal(1)) && WaitQueueIdle(device, queue.Get()), "DEC-200 retirement: hold release failed");
    retirement.Poll();
    ok &= Check(first.load() && retirement.RetiredCount() == 0,
                "DEC-200 retirement: completed GPU work did not release the object");
    // A stamp taken before a snapshot completes with it; an object retired after it started waits for the next one.
    ok &= Check(SUCCEEDED(queue->Wait(hold.Get(), 2)), "DEC-200 retirement: second queue wait failed");
    const auto before = retirement.Now();
    retirement.Poll();
    std::atomic<bool> second{false};
    retirement.Retire(new ReleaseProbe(&second));
    ok &= Check(!retirement.Completed(before), "DEC-200 retirement: a stamp completed while its queue was held");
    ok &= Check(SUCCEEDED(hold->Signal(2)) && WaitQueueIdle(device, queue.Get()), "DEC-200 retirement: second release failed");
    retirement.Poll();
    ok &= Check(retirement.Completed(before) && !second.load(),
                "DEC-200 retirement: an object retired after a snapshot started was released by that snapshot");
    ok &= Check(WaitQueueIdle(device, queue.Get()), "DEC-200 retirement: idle wait failed");
    retirement.Poll();
    ok &= Check(second.load(), "DEC-200 retirement: the next snapshot did not release the object");
    // Nothing waits, so no snapshot signals the queues.
    const auto snapshots = retirement.Snapshots();
    retirement.Poll();
    retirement.Poll();
    ok &= Check(retirement.Snapshots() == snapshots, "DEC-200 retirement: snapshots were taken while nothing waited");
    std::atomic<bool> third{false};
    retirement.Retire(new ReleaseProbe(&third));
    retirement.Drain();
    ok &= Check(third.load() && retirement.RetiredCount() == 0, "DEC-200 retirement: Drain kept an object");
    retirement.RemoveQueue(queue.Get());
    if (ok) std::printf("[PASS] DEC-200 GPU retirement releases objects once the earlier GPU work completed\n");
    return ok;
}

// PKT-28 (L-01): a queue that holds work in user mode places the snapshot signal behind that work. The signaller
// models a held submission: while it refuses, the snapshot cannot complete; an object retired before it is released
// only once the signal is placed and has completed. Negative control: without a signaller the snapshot signals at once.
namespace pkt28 {
struct HeldQueue {
    ID3D12CommandQueue* queue = nullptr;
    std::atomic<bool> holding{true};
    std::atomic<int> refused{0}, placed{0};
};
bool PlaceBehindHeldWork(void* context, ID3D12Fence* fence, std::uint64_t value) noexcept {
    auto* q = static_cast<HeldQueue*>(context);
    if (q->holding.load()) {
        ++q->refused;
        return false;
    }
    ++q->placed;
    return SUCCEEDED(q->queue->Signal(fence, value));
}
} // namespace pkt28

bool TestGpuRetirementHeldWork(ID3D12Device* device) {
    using namespace dec200b;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    if (!Check(device && SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))), "PKT-28 retirement: setup failed"))
        return false;
    bool ok = true;
    pkt28::HeldQueue held{queue.Get()};
    xsx::d3d::GpuRetirement retirement;
    ok &= Check(retirement.AddQueue(queue.Get(), &pkt28::PlaceBehindHeldWork, &held), "PKT-28 retirement: AddQueue failed");
    std::atomic<bool> released{false};
    retirement.Retire(new ReleaseProbe(&released));
    for (int i = 0; i < 4; ++i) {
        retirement.Poll();
        Sleep(5);
    }
    ok &= Check(!released.load() && held.refused.load() >= 2 && held.placed.load() == 0,
                "PKT-28 retirement: an object was released while the queue still held the work before its retirement");
    held.holding = false; // the held work reached the native queue; the signal follows it
    retirement.Poll();
    ok &= Check(held.placed.load() == 1 && WaitQueueIdle(device, queue.Get()), "PKT-28 retirement: the signal was not placed");
    retirement.Poll();
    ok &= Check(released.load() && retirement.RetiredCount() == 0,
                "PKT-28 retirement: the placed signal did not release the object");
    retirement.RemoveQueue(queue.Get());
    // Negative control: a queue without a signaller is signalled directly (the DEC-200 behaviour).
    xsx::d3d::GpuRetirement direct;
    ok &= Check(direct.AddQueue(queue.Get()), "PKT-28 retirement: direct AddQueue failed");
    std::atomic<bool> direct_released{false};
    direct.Retire(new ReleaseProbe(&direct_released));
    direct.Poll();
    ok &= Check(WaitQueueIdle(device, queue.Get()), "PKT-28 retirement: direct idle wait failed");
    direct.Poll();
    ok &= Check(direct_released.load(), "PKT-28 retirement negative control: a queue without held work was not signalled");
    direct.RemoveQueue(queue.Get());
    if (ok) std::printf("[PASS] PKT-28 retirement signals follow work a queue holds in user mode\n");
    return ok;
}

// PKT-28 (L-02): a native slot that showed a view whose resource is gone gets a null view of the view's description.
bool TestStaleViewNull(ID3D12Device* device) {
    using namespace xsx::d3d;
    if (!Check(device != nullptr, "PKT-28 stale views: no device")) return false;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> target;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (!Check(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                         IID_PPV_ARGS(&buffer))) &&
                   SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&target))),
               "PKT-28 stale views: setup failed")) return false;
    GuestViewStore store;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = 1024;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    bool created = false;
    const GuestView token = store.Intern(device, buffer.Get(), nullptr, &srv, sizeof(srv), false, created);
    const SIZE_T dest = target->GetCPUDescriptorHandleForHeapStart().ptr;
    bool ok = Check(token.Valid() && store.Source(token) != 0, "PKT-28 stale views: the view was not interned");
    ok &= Check(!store.WriteNullForStaleView(device, token, dest), "PKT-28 stale views: a live view was nulled");
    store.Forget(buffer.Get());
    ok &= Check(store.Source(token) == 0, "PKT-28 stale views: the released view still has a source");
    ok &= Check(store.WriteNullForStaleView(device, token, dest), "PKT-28 stale views: the stale slot was not written as a null view");
    store.Shutdown();
    // AUD-28 (A28-07): the null view of a shown slot is written through the retirement, after the work before the
    // release. A heap destroyed before that write is left alone (the smoke run's driver removed the device for a
    // write into a released heap). Positive control: with the heap still registered, the write happens.
    const auto through_retirement = [&](bool remove_heap) {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&res)))) return -1;
        auto shared = std::make_shared<GuestViewStore>();
        shared->SetNullViewDevice(device);
        static const int owner_tag = 0;
        shared->AddHeap(&owner_tag, dest, 0u, 0u, hd.NumDescriptors,
                        device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), 32u, false);
        bool made = false;
        const GuestView view = shared->Intern(device, res.Get(), nullptr, &srv, sizeof(srv), false, made);
        if (!view.Valid()) return -1;
        shared->NoteShown(dest, view);
        auto& nulled = xsx::GlobalTelemetry().stale_views_nulled;
        const auto before = nulled.load();
        shared->Forget(res.Get()); // a null-view writer waits in the retirement
        if (remove_heap) shared->RemoveHeap(&owner_tag);
        GlobalGpuRetirement().Drain();
        const auto written = static_cast<int>(nulled.load() - before);
        shared->Shutdown();
        return written;
    };
    ok &= Check(through_retirement(false) == 1, "AUD-28 stale views: the retired null-view write did not happen (positive control)");
    ok &= Check(through_retirement(true) == 0, "AUD-28 stale views: a null view was written into a removed heap");
    if (ok) std::printf("[PASS] PKT-28 slots of released views are written as null views of their description\n");
    return ok;
}

// PKT-28 (L-05): EnqueueMakeResident (device slot 89, +0x2C8) signals its fence once the objects are resident.
bool TestEnqueueMakeResident(void* dev) {
    using EnqueueFn = HRESULT(WINAPI*)(void*, D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable* const*, ID3D12Fence*, UINT64);
    using CreateCommitted = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using EvictFn = HRESULT(WINAPI*)(void*, UINT, ID3D12Pageable* const*);
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* resource = nullptr;
    ID3D12Fence* fence = nullptr;
    bool ok = Check(SUCCEEDED(Slot<CreateCommitted>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                              nullptr, xsx::d3d::kIidID3D12Resource, &resource)) && resource &&
                        SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
                            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))) && fence,
                    "PKT-28 residency: setup failed");
    if (ok) {
        auto* pageable = static_cast<ID3D12Pageable*>(resource);
        // A deferred eviction, then the title makes the object resident again: both run (AUD-28, A28-03: residency
        // is counted, so the later Evict leaves the object resident once, as the title's two calls do).
        ok &= Check(SUCCEEDED(Slot<EvictFn>(dev, 0x118)(dev, 1u, &pageable)), "PKT-28 residency: Evict failed");
        ok &= Check(SUCCEEDED(Slot<EnqueueFn>(dev, 0x2C8)(dev, D3D12_RESIDENCY_FLAG_NONE, 1u, &pageable, fence, 7u)),
                    "PKT-28 residency: EnqueueMakeResident failed");
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ok &= Check(event && SUCCEEDED(fence->SetEventOnCompletion(7u, event)) && WaitForSingleObject(event, 10000) == WAIT_OBJECT_0,
                    "PKT-28 residency: EnqueueMakeResident did not signal its fence");
        if (event) CloseHandle(event);
        // AUD-28 (A28-02): the title's fence word follows the driver's signal without a call on the fence (a title
        // polls it through GetCpuVirtualAddressX); (A28-10): an empty request signals its fence at once.
        ID3D12Fence* polled = nullptr;
        ID3D12Fence* empty = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&polled));
        Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&empty));
        ok &= Check(polled && empty, "AUD-28 residency: fences");
        if (polled && empty) {
            const auto* word = Slot<const volatile UINT64*(WINAPI*)(void*)>(polled, 0x60)(polled);
            ok &= Check(word && SUCCEEDED(Slot<EnqueueFn>(dev, 0x2C8)(dev, D3D12_RESIDENCY_FLAG_NONE, 1u, &pageable, polled, 9u)),
                        "AUD-28 residency: EnqueueMakeResident with a polled fence failed");
            bool seen = false;
            for (int i = 0; word && i < 500 && !seen; ++i) {
                seen = *word >= 9u;
                if (!seen) Sleep(10);
            }
            ok &= Check(seen, "AUD-28 A28-02: the fence word never showed the value EnqueueMakeResident signaled");
            ok &= Check(SUCCEEDED(Slot<EnqueueFn>(dev, 0x2C8)(dev, D3D12_RESIDENCY_FLAG_NONE, 0u, nullptr, empty, 3u)) &&
                            empty->GetCompletedValue() == 3u,
                        "AUD-28 A28-10: an empty EnqueueMakeResident did not signal its fence");
        }
        if (polled) polled->Release();
        if (empty) empty->Release();
    }
    if (fence) fence->Release();
    if (resource) Slot<ULONG(WINAPI*)(void*)>(resource, 0x10)(resource);
    if (ok) std::printf("[PASS] PKT-28/AUD-28 EnqueueMakeResident signals its fence and its word; Evict and MakeResident count\n");
    return ok;
}

// AUD-27 (M-04): a placed buffer without UAV access is a native upload copy; the title writes its bytes through the
// title address. Before every submission the copy takes those bytes. Before, it kept the bytes of its creation.
bool TestPlacedUploadMirror(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    std::uintptr_t n = 1, pfn[1]{};
    if (!Check(XMemAllocatePhysicalPages(0, &n, pfn) && n == 1, "AUD-27 M-04: page")) return false;
    auto* guest = static_cast<std::uint32_t*>(XMemMapPhysicalPages(nullptr, 1, pfn));
    if (!Check(guest != nullptr, "AUD-27 M-04: map")) return false;
    guest[0] = 0x11111111u;
    D3D12_RESOURCE_DESC1 desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 4096;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* placed = nullptr;
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*, REFIID,
                          void**)>(dev, 0x428)(dev, reinterpret_cast<std::uint64_t>(guest) + 256u, &desc, 0u, nullptr,
                                               xsx::d3d::kIidID3D12Resource, &placed);
    D3D12_COMMAND_QUEUE_DESC qd{};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    ID3D12Resource* native = placed ? diag->UnwrapResourceNative(placed) : nullptr;
    bool ok = Check(placed && queue && cl && native, "AUD-27 M-04: setup");
    D3D12_HEAP_PROPERTIES heap{};
    ok &= Check(native && SUCCEEDED(native->GetHeapProperties(&heap, nullptr)) && heap.Type == D3D12_HEAP_TYPE_UPLOAD,
                "AUD-27 M-04: a placed buffer without UAV access is not an upload copy (test premise)");
    if (ok) {
        guest[64] = 0xCAFEF00Du; // title bytes 0..3 of the buffer (256 bytes into the page), written after creation
        guest[65] = 0x0BADBEEFu;
        Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
        void* mapped = nullptr;
        const D3D12_RANGE all{0, 8};
        ok &= Check(SUCCEEDED(native->Map(0, &all, &mapped)) && mapped, "AUD-27 M-04: map the native copy");
        if (mapped) {
            const auto* words = static_cast<const std::uint32_t*>(mapped);
            ok &= Check(words[0] == 0xCAFEF00Du && words[1] == 0x0BADBEEFu,
                        "AUD-27 M-04: the native copy of a placed upload buffer did not take the title's bytes");
            const D3D12_RANGE none{0, 0};
            native->Unmap(0, &none);
        }
    }
    for (void* obj : {placed, cl, alloc, queue})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    XMemMapPhysicalPages(guest, 1, nullptr);
    XMemFree(guest, 0);
    XMemFreePhysicalPages(1, pfn);
    if (ok) std::printf("[PASS] AUD-27 M-04 placed upload buffers carry the title's bytes at submission\n");
    return ok;
}

// AUD-28 (A28-01): a queue that holds work behind a gate that never opens carries the retirement snapshot's signal
// behind that work. Releasing the queue drops the held work; the signal still goes, so the release returns and later
// snapshots complete. Before, the release waited for the dropped signal for ever.
bool TestQueueReleaseWithHeldRetirement(void* dev) {
    void* held_queue = nullptr;
    void* other_queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    void* gate = nullptr;
    void* done = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &held_queue);
    Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &other_queue);
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    using CreateFence = HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    Slot<CreateFence>(dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &gate);
    Slot<CreateFence>(dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &done);
    bool ok = Check(held_queue && other_queue && cl && gate && done, "AUD-28 A28-01: setup");
    if (ok) {
        // The held queue waits for a value nobody signals; work behind it stays in user mode.
        Slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(held_queue, 0x88)(held_queue, gate, 1u);
        Slot<HRESULT(WINAPI*)(void*, void*, UINT64)>(held_queue, 0x80)(held_queue, done, 1u);
        // A released resource asks for a retirement snapshot; a submission on the other queue starts it, and its
        // signal on the held queue goes behind the held work.
        void* buffer = MakeTitleBuffer(dev, 65536, D3D12_RESOURCE_FLAG_NONE);
        if (buffer) Slot<ULONG(WINAPI*)(void*)>(buffer, 0x10)(buffer);
        Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        for (int i = 0; i < 3; ++i) {
            Slot<void(WINAPI*)(void*, UINT, void* const*)>(other_queue, 0x50)(other_queue, 1u, &cl);
            Sleep(20);
        }
        HANDLE released = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread releaser([&] {
            Slot<ULONG(WINAPI*)(void*)>(held_queue, 0x10)(held_queue);
            SetEvent(released);
        });
        const bool returned = WaitForSingleObject(released, 15000) == WAIT_OBJECT_0;
        ok &= Check(returned, "AUD-28 A28-01: releasing a queue with held work and a retirement signal did not return");
        if (returned) releaser.join();
        else releaser.detach();
        held_queue = nullptr;
        CloseHandle(released);
    }
    for (void* obj : {held_queue, other_queue, cl, alloc, gate, done})
        if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    if (ok) std::printf("[PASS] AUD-28 a released queue signals the retirement behind the work it drops\n");
    return ok;
}

// DEC-200: the texture cache keeps its VRAM budget with bound textures: a block-compressed texture loses its
// top mip once the smaller storage has been uploaded on the GPU, the previous storage is retired behind the
// GPU work that may still sample it, other formats and the 256 floor stay, unbound textures leave first, and
// trimmed textures get their mips back below the low watermark.
bool TestUmaTextureBudget(ID3D12Device* device) {
    using namespace dec200b;
    using xsx::d3d::UmaTextureCache;
    bool ok = true;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> hold;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    if (!Check(device && SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
                   SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold))) &&
                   SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))),
               "DEC-200 budget: setup failed")) return false;
    const auto handle = [&](UINT i) {
        return std::uint64_t{heap->GetCPUDescriptorHandleForHeapStart().ptr} +
               std::uint64_t{i} * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    };
    xsx::d3d::GpuRetirement retirement;
    xsx::d3d::D3D12Gfx10Detiler detiler;
    if (!Check(retirement.AddQueue(queue.Get()) && SUCCEEDED(detiler.Initialize(device)), "DEC-200 budget: detiler setup failed"))
        return false;
    struct GuestImage {
        void* memory = nullptr;
        xsx::shader::DecodedGfx10ImageDesc image{};
    };
    // A linear guest image with a full mip chain and a fixed byte pattern.
    const auto make_image = [](DXGI_FORMAT format, UINT edge, std::uint8_t seed) {
        GuestImage g;
        xsx::d3d::Gfx10SurfaceLayout layout{};
        const UINT mips = static_cast<UINT>(std::bit_width(edge));
        if (!xsx::d3d::ComputeGfx10SurfaceLayout(edge, edge, 1, mips, false, format, 0, layout) || !layout.valid) return g;
        g.memory = VirtualAlloc(nullptr, static_cast<SIZE_T>(layout.total_byte_size), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g.memory) return g;
        auto* bytes = static_cast<std::uint8_t*>(g.memory);
        for (std::uint64_t i = 0; i < layout.total_byte_size; ++i)
            bytes[i] = static_cast<std::uint8_t>(((i * 2654435761ULL) >> 13) + seed);
        auto& d = g.image;
        d.gpu_va = d.raw_va = d.image_base_va = reinterpret_cast<std::uint64_t>(g.memory);
        d.width = d.height = edge;
        d.mip_levels = mips;
        d.total_resource_mips = static_cast<std::uint8_t>(mips);
        d.max_mip = static_cast<std::uint8_t>(mips - 1);
        d.format = format;
        d.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.srv_desc.Format = format;
        d.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.srv_desc.Texture2D.MipLevels = mips;
        return g;
    };
    GuestImage bc = make_image(DXGI_FORMAT_BC1_UNORM, 1024, 0x11), rgba = make_image(DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 0x5A);
    if (!Check(bc.memory && rgba.memory, "DEC-200 budget: guest images failed")) return false;
    const int owner = 0;
    {
        UmaTextureCache cache(false, retirement);
        Microsoft::WRL::ComPtr<ID3D12Resource> resident;
        const auto bind = [&](const GuestImage& g, UINT slot) {
            resident.Reset();
            return cache.ResolveTSharpAndCreateSrv(device, &detiler, g.image, handle(slot), &owner, slot, &resident) && resident;
        };
        // One submission: the per-submission refresh with every descriptor reachable, then its uploads.
        const auto submit = [&](bool wait) {
            xsx::d3d::TextureDescriptorUses uses;
            uses.unrestricted = true;
            cache.RefreshDirtyBoundDescriptors(device, &detiler, uses);
            const bool submitted = SUCCEEDED(detiler.SubmitPendingJobs(device, queue.Get()));
            const bool idle = !wait || WaitQueueIdle(device, queue.Get());
            retirement.Poll();
            return submitted && idle;
        };
        const auto edge_of = [&](const GuestImage& g, UINT slot) {
            return bind(g, slot) ? static_cast<UINT>(resident->GetDesc().Width) : 0u;
        };
        ok &= Check(bind(bc, 0) && resident->GetDesc().Width == 1024 && resident->GetDesc().MipLevels == 11 && submit(true),
                    "DEC-200 budget: the BC1 texture was not cached");
        std::vector<std::uint8_t> mip1, trimmed_top, restored_mip1;
        ok &= Check(ReadSubresource(device, queue.Get(), resident.Get(), 1, mip1) && !mip1.empty(),
                    "DEC-200 budget: readback of mip 1 failed");
        resident.Reset();
        const auto full_bytes = cache.GetStats().vram_bytes_allocated;
        cache.SetBudgetBytes(full_bytes - 1);
        // The replacement uploads behind GPU work that has not run yet.
        ok &= Check(SUCCEEDED(queue->Wait(hold.Get(), 1)), "DEC-200 budget: queue wait failed");
        ok &= Check(submit(false), "DEC-200 budget: submission failed");
        auto st = cache.GetStats();
        ok &= Check(st.pending_transitions == 1 && st.trims == 0, "DEC-200 budget: a bound BC1 texture over budget was not trimmed");
        ok &= Check(submit(false), "DEC-200 budget: second submission failed");
        st = cache.GetStats();
        ok &= Check(st.pending_transitions == 1 && st.trims == 0,
                    "DEC-200 budget: the trimmed storage took over before its uploads completed on the GPU");
        ok &= Check(SUCCEEDED(hold->Signal(1)) && WaitQueueIdle(device, queue.Get()), "DEC-200 budget: hold release failed");
        // GPU work submitted before the descriptors move on may still sample the previous storage.
        ok &= Check(SUCCEEDED(queue->Wait(hold.Get(), 2)), "DEC-200 budget: second queue wait failed");
        ok &= Check(submit(false), "DEC-200 budget: third submission failed");
        st = cache.GetStats();
        ok &= Check(st.pending_transitions == 0 && st.trims == 1 && st.vram_bytes_allocated < full_bytes / 3,
                    "DEC-200 budget: the uploaded trimmed storage did not take over");
        ok &= Check(retirement.RetiredCount() >= 1,
                    "DEC-200 budget: the previous storage was released while earlier GPU work could still sample it");
        ok &= Check(SUCCEEDED(hold->Signal(2)) && WaitQueueIdle(device, queue.Get()), "DEC-200 budget: second release failed");
        retirement.Poll();
        ok &= Check(retirement.RetiredCount() == 0, "DEC-200 budget: the previous storage outlived the GPU work");
        ok &= Check(bind(bc, 1) && resident->GetDesc().Width == 512 && resident->GetDesc().MipLevels == 10,
                    "DEC-200 budget: the bound descriptor does not name the trimmed storage");
        ok &= Check(ReadSubresource(device, queue.Get(), resident.Get(), 0, trimmed_top) && trimmed_top == mip1,
                    "DEC-200 budget: the trimmed storage does not hold the guest's mip 1");
        resident.Reset();
        // An uncompressed texture is never trimmed and the BC1 texture stops at a 256 top mip.
        const auto bc_bytes = cache.GetStats().vram_bytes_allocated;
        ok &= Check(bind(rgba, 2) && submit(true), "DEC-200 budget: the RGBA8 texture was not cached");
        const auto rgba_bytes = cache.GetStats().vram_bytes_allocated - bc_bytes;
        cache.SetBudgetBytes(rgba_bytes + 1);
        for (int i = 0; i < 4; ++i) ok &= Check(submit(true), "DEC-200 budget: floor submission failed");
        st = cache.GetStats();
        ok &= Check(st.trims == 2 && st.pending_transitions == 0, "DEC-200 budget: the BC1 texture did not stop at its 256 floor");
        // The 1024 RGBA8 top mip is longer than the BC1 one, so only its format keeps it whole.
        ok &= Check(edge_of(rgba, 3) == 1024 && resident->GetDesc().MipLevels == 11, "DEC-200 budget: an RGBA8 texture was trimmed");
        ok &= Check(edge_of(bc, 4) == 256, "DEC-200 budget: the BC1 texture is not at its 256 floor");
        resident.Reset();
        // Unbound textures leave first; the trimmed texture then gets one mip back below the low watermark of a
        // budget twice its 512 storage.
        cache.SetBudgetBytes(bc_bytes * 2);
        ok &= Check(cache.ForgetDescriptor(handle(2)) && cache.ForgetDescriptor(handle(3)), "DEC-200 budget: unbind failed");
        for (int i = 0; i < 3; ++i) ok &= Check(submit(true), "DEC-200 budget: eviction submission failed");
        st = cache.GetStats();
        ok &= Check(st.evictions == 1 && st.promotions == 1 && st.pending_transitions == 0,
                    "DEC-200 budget: the unbound texture did not leave or the trimmed one got no mip back");
        ok &= Check(edge_of(bc, 5) == 512, "DEC-200 budget: the promoted BC1 texture does not have a 512 top mip");
        resident.Reset();
        cache.SetBudgetBytes(64ull << 20);
        for (int i = 0; i < 3; ++i) ok &= Check(submit(true), "DEC-200 budget: promotion submission failed");
        st = cache.GetStats();
        ok &= Check(st.promotions == 2 && st.cancelled_transitions == 0 && edge_of(bc, 6) == 1024,
                    "DEC-200 budget: the BC1 texture did not get its full mip chain back");
        ok &= Check(resident && ReadSubresource(device, queue.Get(), resident.Get(), 1, restored_mip1) && restored_mip1 == mip1,
                    "DEC-200 budget: the restored texture does not hold the guest's mip 1");
        resident.Reset();
        cache.Shutdown();
    }
    detiler.Shutdown();
    retirement.Drain();
    retirement.RemoveQueue(queue.Get());
    VirtualFree(bc.memory, 0, MEM_RELEASE);
    VirtualFree(rgba.memory, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] DEC-200 texture budget trims bound BC textures fence-safely, evicts unbound ones, promotes back\n");
    return ok;
}

// PKT-27 (K-01, K-02): the memory layout of runs #10d/#10e. A 64x150 render target, then three sub-page buffers
// (7168 B UAV, 1024 B UAV, 1088 B upload) and a gap before the next 64 KiB page. Before PKT-27 the texture claimed a
// fixed 64 KiB, so an address in the gap matched it and went to the GPU as a raw title address.
bool TestTitleAddressResolution(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using CreatePlacedX = HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*,
                                           REFIID, void**);
    using Release = ULONG(WINAPI*)(void*);
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<void*>(xsx::mem::kGuestGpuVaLimit - 1u);
    req.Alignment = 0x10000;
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    auto* region = static_cast<std::uint8_t*>(VirtualAlloc2(GetCurrentProcess(), nullptr, 0x40000, MEM_RESERVE, PAGE_NOACCESS, &ext, 1));
    if (!Check(region != nullptr, "PKT-27: title test region below 2^40")) return false;
    // The first page is committed title memory; the second stays reserved (uncommitted).
    bool ok = Check(VirtualAlloc(region, 0x10000, MEM_COMMIT, PAGE_READWRITE) != nullptr, "PKT-27: commit the first page");
    const auto x = reinterpret_cast<std::uint64_t>(region);
    const auto create = Slot<CreatePlacedX>(dev, 0x428);
    D3D12_RESOURCE_DESC1 tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = 64;
    tex.Height = 150;
    tex.DepthOrArraySize = 1;
    tex.MipLevels = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.SampleDesc.Count = 1;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; // render targets are GPU-authoritative
    // As the title creates it in #10e: an explicit gfx10 4 KiB swizzle (layout 0x100 | mode) and 4 KiB placement; 40,960
    // bytes in the run's allocation trace (10 blocks of 32x32 texels). Without them the desktop driver's 64 KiB applies.
    tex.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | 6u);
    tex.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT; // the title places it at 4 KiB granularity
    D3D12_RESOURCE_DESC1 buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* target = nullptr;
    void* first = nullptr;
    void* second = nullptr;
    void* third = nullptr;
    ok &= Check(SUCCEEDED(create(dev, x + 0x1000, &tex, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &target)) && target,
                "PKT-27: CreatePlacedResourceX(64x150 render target)");
    buf.Width = 7168;
    buf.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ok &= Check(SUCCEEDED(create(dev, x + 0xD8E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &first)) && first,
                "PKT-27: CreatePlacedResourceX(7168 B UAV buffer)");
    buf.Width = 1024;
    ok &= Check(SUCCEEDED(create(dev, x + 0xF4E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &second)) && second,
                "PKT-27: CreatePlacedResourceX(1024 B UAV buffer)");
    buf.Width = 1088;
    buf.Flags = D3D12_RESOURCE_FLAG_NONE;
    ok &= Check(SUCCEEDED(create(dev, x + 0xF8E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &third)) && third,
                "PKT-27: CreatePlacedResourceX(1088 B upload buffer)");
    if (ok) {
        UINT kind = 0, reason = 0;
        UINT64 native = 0;
        // The fault page of #10e: inside the 7168 B buffer, at +0x1720.
        ID3D12Resource* first_native = diag->UnwrapResourceNative(first);
        ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(x + 0xD8E0 + 0x1720, &kind, &reason, &native)) && kind == 1u &&
                        first_native && native == first_native->GetGPUVirtualAddress() + 0x1720,
                    "PKT-27: an address in a sub-page buffer resolves to that buffer's native address");
        // The gap after the third buffer: no resource holds it, the page is committed, so the title's bytes are the data.
        ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(x + 0xFD20, &kind, &reason, &native)) && kind == 2u && native == 0,
                    "PKT-27: the gap after the sub-page buffers is CPU input, never a raw GPU address");
        std::uint64_t offset = 0;
        ok &= Check(diag->ResolveResourceFromGpuVa(x + 0xFD20, &offset) == nullptr,
                    "PKT-27 regression: the texture no longer claims a fixed 64 KiB (the gap matched it in #10e)");
        // Inside the render target, outside every buffer: its title bytes are stale, nothing can serve a buffer binding.
        ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(x + 0x2000, &kind, &reason, &native)) && kind == 3u && reason == 1u &&
                        native == 0,
                    "PKT-27: title memory under a GPU-written texture is unresolved");
        // Reserved but not committed title memory.
        ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(x + 0x18000, &kind, &reason, &native)) && kind == 3u && reason == 2u &&
                        native == 0,
                    "PKT-27: uncommitted title memory is unresolved");
        ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(0, &kind, &reason, &native)) && kind == 0u, "PKT-27: address 0 is null");
    }
    for (void* r : {third, second, first, target})
        if (r) Slot<Release>(r, 0x10)(r);
    VirtualFree(region, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] PKT-27 title addresses resolve to native buffers, CPU input or a reported fault, never a raw address\n");
    return ok;
}

// PKT-33 (RA K-04): the shader directory holds every byte of sub-page buffers and of the head of an unaligned buffer,
// several buffers in one page included (run #10e: three buffers behind a texture in one page). Negative controls: the
// gap between them and an unregistered page resolve to nothing; after a release the page shows the remaining ones.
bool TestVaDirIntervals(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using CreatePlacedX = HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*,
                                           REFIID, void**);
    using Release = ULONG(WINAPI*)(void*);
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<void*>(xsx::mem::kGuestGpuVaLimit - 1u);
    req.Alignment = 0x10000;
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    auto* region = static_cast<std::uint8_t*>(VirtualAlloc2(GetCurrentProcess(), nullptr, 0x40000, MEM_RESERVE | MEM_COMMIT,
                                                            PAGE_READWRITE, &ext, 1));
    if (!Check(region != nullptr, "PKT-33: title test region below 2^40")) return false;
    const auto x = reinterpret_cast<std::uint64_t>(region);
    const auto create = Slot<CreatePlacedX>(dev, 0x428);
    D3D12_RESOURCE_DESC1 buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* a = nullptr;
    void* b = nullptr;
    void* c = nullptr;
    void* span = nullptr;
    bool ok = true;
    buf.Width = 7168;
    ok &= Check(SUCCEEDED(create(dev, x + 0xD8E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &a)) && a, "PKT-33: 7168 B buffer");
    buf.Width = 1024;
    ok &= Check(SUCCEEDED(create(dev, x + 0xF4E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &b)) && b, "PKT-33: 1024 B buffer");
    buf.Width = 1088;
    buf.Flags = D3D12_RESOURCE_FLAG_NONE;
    ok &= Check(SUCCEEDED(create(dev, x + 0xF8E0, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &c)) && c, "PKT-33: 1088 B buffer");
    // An unaligned buffer over two page boundaries: its head (in page 1) was left out before.
    buf.Width = 0x18000;
    buf.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ok &= Check(SUCCEEDED(create(dev, x + 0x1C010, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &span)) && span,
                "PKT-33: unaligned buffer over page boundaries");
    UINT srv_a = 0, srv_b = 0, srv_c = 0, srv_s = 0, uav = 0, off = 0, perm = 0;
    if (ok) {
        ok &= Check(diag->ResolveVaDirAddress(x + 0xD8E0 + 0x1720, &srv_a, &uav, &off, &perm) == S_OK && off == 0x1720u &&
                        (perm & 3u) == 3u,
                    "PKT-33: an address in the first sub-page buffer reaches it at its own offset, writable");
        ok &= Check(diag->ResolveVaDirAddress(x + 0xF4E0 + 0x10, &srv_b, &uav, &off, &perm) == S_OK && off == 0x10u && srv_b != srv_a,
                    "PKT-33: the second buffer of the same page is its own interval");
        ok &= Check(diag->ResolveVaDirAddress(x + 0xF8E0 + 0x43C, &srv_c, &uav, &off, &perm) == S_OK && off == 0x43Cu &&
                        (perm & 3u) == 1u && srv_c != srv_b,
                    "PKT-33: the third (no UAV access) is read-only in the directory");
        ok &= Check(diag->ResolveVaDirAddress(x + 0xFD20, &srv_s, &uav, &off, &perm) == S_FALSE,
                    "PKT-33 negative control: the gap after the sub-page buffers holds nothing");
        ok &= Check(diag->ResolveVaDirAddress(x + 0x1C010 + 4u, &srv_s, &uav, &off, &perm) == S_OK && off == 4u,
                    "PKT-33: the head of an unaligned buffer before its first page boundary is held");
        UINT srv_t = 0;
        ok &= Check(diag->ResolveVaDirAddress(x + 0x1C010 + 0x17FF0, &srv_t, &uav, &off, &perm) == S_OK && off == 0x17FF0u &&
                        srv_t == srv_s,
                    "PKT-33: its tail in the last page is held at the right offset");
        ok &= Check(diag->ResolveVaDirAddress(x + 0x1C010 + 0x18000, &srv_t, &uav, &off, &perm) == S_FALSE,
                    "PKT-33 negative control: the byte after the buffer holds nothing");
        ok &= Check(diag->ResolveVaDirAddress(x + 0x38000, &srv_t, &uav, &off, &perm) == S_FALSE,
                    "PKT-33 negative control: an unregistered page holds nothing");
    }
    if (b) Slot<Release>(b, 0x10)(b);
    b = nullptr;
    if (ok) {
        UINT s1 = 0;
        ok &= Check(diag->ResolveVaDirAddress(x + 0xF4E0 + 0x10, &s1, &uav, &off, &perm) == S_FALSE,
                    "PKT-33: a released buffer leaves its interval");
        ok &= Check(diag->ResolveVaDirAddress(x + 0xD8E0 + 0x20, &s1, &uav, &off, &perm) == S_OK && s1 == srv_a && off == 0x20u,
                    "PKT-33: the other buffers of the page stay");
    }
    for (void* r : {span, c, b, a})
        if (r) Slot<Release>(r, 0x10)(r);
    VirtualFree(region, 0, MEM_RELEASE);
    if (ok) std::printf("[PASS] PKT-33 _xsx_va_dir holds sub-page buffers, unaligned heads and several buffers per page exactly\n");
    return ok;
}

// PKT-29 (M-01): a remap under a guest-VA buffer withdraws it, so the next binding imports the current pages; a placed
// buffer keeps its native storage and its later address bindings are counted. Negative control: a redundant mapping of
// the same page changes nothing.
bool TestTitleRemaps(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using Release = ULONG(WINAPI*)(void*);
    constexpr std::uintptr_t page = 65536;
    std::uintptr_t n = 4, pfns[4]{};
    if (!Check(XMemAllocatePhysicalPages(0, &n, pfns) && n == 4, "PKT-29 remaps: physical pages")) return false;
    void* slot = XMemMapPhysicalPages(nullptr, 1, pfns);
    void* placed_slot = XMemMapPhysicalPages(nullptr, 1, pfns + 2);
    if (!Check(slot && placed_slot, "PKT-29 remaps: map one page each")) return false;
    const auto va = reinterpret_cast<std::uint64_t>(slot);
    // The root UAV binds under a title root signature (PKT-27, RA P1-01); title root signatures are allowed.
    void* remap_rs = MakeTitleUavRootSignature(dev);
    if (!Check(remap_rs != nullptr, "PKT-29 remaps: title root signature")) return false;
    diag->SetAllowGameRootSignatures(true);
    const auto bind_uav = [dev, remap_rs](std::uint64_t address) {
        void* alloc = nullptr;
        void* cl = nullptr;
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
        if (alloc)
            Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
        // SetComputeRootSignature (+0x108), then SetComputeRootUnorderedAccessView (+0x168) backs an unregistered guest
        // address with a guest-VA buffer.
        if (cl) Slot<void(WINAPI*)(void*, void*)>(cl, 0x108)(cl, remap_rs);
        if (cl) Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(cl, 0u, address);
        if (cl) {
            Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            reinterpret_cast<IUnknown*>(cl)->Release();
        }
        if (alloc) reinterpret_cast<IUnknown*>(alloc)->Release();
    };
    UINT kind = 0, reason = 0;
    UINT64 first_native = 0, again_native = 0, native = 0;
    auto& telemetry = xsx::GlobalTelemetry();
    bind_uav(va + 0x40);
    bool ok = Check(SUCCEEDED(diag->ResolveTitleAddress(va + 0x40, &kind, &reason, &first_native)) && kind == 1u && first_native,
                    "PKT-29 remaps: the root UAV did not create a guest-VA buffer");
    // Negative control: the same page again is no remap.
    const auto retired_before = telemetry.remapped_backings_retired.load();
    ok &= Check(XMemMapPhysicalPagesScatter(&slot, 1, pfns) &&
                    SUCCEEDED(diag->ResolveTitleAddress(va + 0x40, &kind, &reason, &native)) && kind == 1u && native == first_native &&
                    telemetry.remapped_backings_retired.load() == retired_before,
                "PKT-29 remaps: a redundant mapping withdrew the guest-VA buffer");
    // Another page under the guest-VA buffer: it is withdrawn, the address is title memory again.
    ok &= Check(XMemMapPhysicalPagesScatter(&slot, 1, pfns + 1) &&
                    SUCCEEDED(diag->ResolveTitleAddress(va + 0x40, &kind, &reason, &native)) && kind == 2u &&
                    telemetry.remapped_backings_retired.load() == retired_before + 1,
                "PKT-29 remaps (M-01): the guest-VA buffer of the previous page stayed bound after a remap");
    bind_uav(va + 0x40);
    ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(va + 0x40, &kind, &reason, &again_native)) && kind == 1u && again_native &&
                    again_native != first_native,
                "PKT-29 remaps (M-01): the next binding did not import the current page");
    // A placed buffer keeps its storage; its address bindings after the remap are counted.
    D3D12_RESOURCE_DESC1 buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = page;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* placed = nullptr;
    const auto placed_va = reinterpret_cast<std::uint64_t>(placed_slot);
    ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t,
                                                const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0x428)(
                    dev, placed_va, &buf, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &placed)) && placed,
                "PKT-29 remaps: placed buffer");
    const auto uses_before = telemetry.remapped_resource_uses.load();
    ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(placed_va + 0x100, &kind, &reason, &native)) && kind == 1u &&
                    telemetry.remapped_resource_uses.load() == uses_before,
                "PKT-29 remaps: a placed buffer without a remap was counted");
    ok &= Check(XMemMapPhysicalPagesScatter(&placed_slot, 1, pfns + 3) &&
                    SUCCEEDED(diag->ResolveTitleAddress(placed_va + 0x100, &kind, &reason, &native)) && kind == 1u &&
                    telemetry.remapped_resource_uses.load() == uses_before + 1,
                "PKT-29 remaps (M-01): an address binding of a placed buffer after a remap of its pages was not counted");
    if (placed) Slot<Release>(placed, 0x10)(placed);
    XMemMapPhysicalPages(slot, 1, nullptr);
    XMemMapPhysicalPages(placed_slot, 1, nullptr);
    XMemFreePhysicalPages(n, pfns);
    if (ok) std::printf("[PASS] PKT-29 a remap withdraws guest-VA buffers of the previous pages and counts placed buffer uses\n");
    diag->SetAllowGameRootSignatures(false);
    Slot<ULONG(WINAPI*)(void*)>(remap_rs, 0x10)(remap_rs);
    return ok;
}

// PKT-29 (M-03): title memory a queued CopyPageMappingsBatchX maps is CPU input staged after the mapping, not an
// uncommitted address. A WriteBufferImmediate to it lands in the new page once the queue reached the mapping.
// Negative control: an uncommitted address no mapping is queued for stays a reported fault.
bool TestPendingPageMapping(void* dev, xsx::d3d::IXsxD3D12Diagnostics* diag) {
    using CopyPages = HRESULT(WINAPI*)(void*, UINT, const xsx::d3d::PageMappingBatch*, std::uintptr_t, UINT, UINT);
    using FenceOp = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);
    constexpr std::uintptr_t page = 65536;
    void* queue = nullptr;
    ID3D12Fence* gate = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    bool ok = Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
                        dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue)) && queue &&
                        SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
                            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&gate))) && gate,
                    "PKT-29 pending mapping: queue and gate");
    std::uintptr_t n = 2, pfns[2]{};
    ok &= Check(XMemAllocatePhysicalPages(0, &n, pfns) && n == 2, "PKT-29 pending mapping: pool pages");
    if (!ok) return false;
    auto* pool = static_cast<std::uint32_t*>(XMemMapPhysicalPages(nullptr, n, pfns));
    auto* alias = static_cast<std::uint32_t*>(XMemVirtualAlloc(nullptr, 2 * page, MEM_RESERVE, 0, PAGE_READWRITE));
    if (!Check(pool && alias, "PKT-29 pending mapping: pool and destination")) return false;
    const auto pool_base = reinterpret_cast<std::uintptr_t>(pool);
    const auto dest = reinterpret_cast<std::uint64_t>(alias);
    HANDLE pool_handle = nullptr;
    ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uintptr_t, UINT, HANDLE*)>(dev, 0x250)(dev, pool_base, 2, &pool_handle)) &&
                    pool_handle, "PKT-29 pending mapping: register the pool");
    // The queue waits for the gate; the mapping of pool page 1 at the destination is queued behind that wait.
    Slot<FenceOp>(queue, 0x88)(queue, gate, 1);
    xsx::d3d::PageMappingRange range{1, 1, 1};
    xsx::d3d::PageMappingBatch batch{dest, 1, &range};
    ok &= Check(SUCCEEDED(Slot<CopyPages>(queue, 0xf8)(queue, 1, &batch, pool_base, 2, 0)), "PKT-29 pending mapping: queue the mapping");
    UINT kind = 0, reason = 0;
    UINT64 native = 0;
    ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(dest + 16, &kind, &reason, &native)) && kind == 2u,
                "PKT-29 pending mapping (M-03): a destination of a queued mapping is not CPU input");
    ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(dest + page + 16, &kind, &reason, &native)) && kind == 3u && reason == 2u,
                "PKT-29 pending mapping: negative control, an uncommitted address without a queued mapping");
    // A list that writes the destination with WriteBufferImmediate (+0x388).
    void* alloc = nullptr;
    void* cl = nullptr;
    Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    ok &= Check(alloc && cl, "PKT-29 pending mapping: command list");
    auto& telemetry = xsx::GlobalTelemetry();
    const auto dropped_before = telemetry.net_dropped_gpu_work.load();
    if (cl) {
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER write{dest + 16, 0xC0FFEE29u};
        Slot<void(WINAPI*)(void*, UINT, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER*, const D3D12_WRITEBUFFERIMMEDIATE_MODE*)>(
            cl, 0x388)(cl, 1u, &write, nullptr);
        ok &= Check(telemetry.net_dropped_gpu_work.load() == dropped_before,
                    "PKT-29 pending mapping (M-03): a write to a queued mapping's destination was dropped");
        Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        void* lists[] = {cl};
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1, lists);
    }
    Slot<FenceOp>(queue, 0x80)(queue, gate, 2);
    ok &= Check(SUCCEEDED(gate->Signal(1)) && SUCCEEDED(gate->SetEventOnCompletion(2, nullptr)), "PKT-29 pending mapping: run the queue");
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(alias, &info, sizeof(info));
    ok &= Check(info.State == MEM_COMMIT && alias[4] == 0xC0FFEE29u && pool[page / sizeof(*pool) + 4] == 0xC0FFEE29u,
                "PKT-29 pending mapping (M-03): the write did not land in the newly mapped page");
    ok &= Check(SUCCEEDED(diag->ResolveTitleAddress(dest + page + 16, &kind, &reason, &native)) && kind == 3u,
                "PKT-29 pending mapping: the unmapped neighbour became pending");
    if (cl) reinterpret_cast<IUnknown*>(cl)->Release();
    if (alloc) reinterpret_cast<IUnknown*>(alloc)->Release();
    Slot<void(WINAPI*)(void*, HANDLE)>(dev, 0x258)(dev, pool_handle);
    XMemMapPhysicalPages(alias, 1, nullptr);
    XMemMapPhysicalPages(pool, n, nullptr);
    XMemFreePhysicalPages(n, pfns);
    gate->Release();
    Slot<ULONG(WINAPI*)(void*)>(queue, 0x10)(queue);
    if (ok) std::printf("[PASS] PKT-29 a queued page mapping's destination is staged and written after the mapping\n");
    return ok;
}

// PKT-30: slots that stopped the title or returned without their outputs.
// (P1-14) GetResourceAllocationInfo1 fills each resource's offset, alignment and size; the total matches the call
// without the array (negative control). (R-04) pipeline-state private data, SetName and GetDevice with an HRESULT.
// (F-04) CopyMemoryToMemoryX into a zero-copy guest-VA buffer lands in the title's page (it stopped the title before).
bool TestPkt30Slots(void* dev) {
    bool ok = true;
    {
        using AllocInfo1 = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                                     const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_ALLOCATION_INFO1*);
        using AllocInfo = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                                    const D3D12_RESOURCE_DESC*);
        D3D12_RESOURCE_DESC descs[2]{};
        for (auto& d : descs) {
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        }
        descs[0].Width = 100000;
        descs[1].Width = 300;
        D3D12_RESOURCE_ALLOCATION_INFO1 each[2]{};
        D3D12_RESOURCE_ALLOCATION_INFO total{}, plain{};
        Slot<AllocInfo1>(dev, 0x2F8)(dev, &total, 0u, 2u, descs, each);
        Slot<AllocInfo>(dev, 0xC8)(dev, &plain, 0u, 2u, descs);
        ok &= Check(each[0].Offset == 0 && each[0].SizeInBytes >= 100000 && each[1].Offset >= each[0].SizeInBytes &&
                        each[1].Alignment && each[1].Offset % each[1].Alignment == 0 && each[1].SizeInBytes >= 300 &&
                        total.SizeInBytes >= each[1].Offset + each[1].SizeInBytes,
                    "PKT-30 P1-14: GetResourceAllocationInfo1 did not fill the per-resource information");
        ok &= Check(total.SizeInBytes == plain.SizeInBytes && total.Alignment == plain.Alignment,
                    "PKT-30 P1-14: the total differs from GetResourceAllocationInfo");
    }
    {
        struct alignas(void*) TopologyOnlyStream {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY;
            D3D12_PRIMITIVE_TOPOLOGY_TYPE topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        } stream;
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(stream), &stream};
        void* pso = nullptr;
        ok &= Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(dev, 0x2B0)(
                        dev, &sdesc, xsx::d3d::kIidID3D12PipelineState, &pso)) && pso,
                    "PKT-30 R-04: pipeline state");
        if (pso) {
            constexpr GUID key = {0x1234abcd, 0x1, 0x2, {3, 4, 5, 6, 7, 8, 9, 10}};
            constexpr GUID debug_name = {0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};
            const auto get = Slot<HRESULT(WINAPI*)(void*, REFGUID, UINT*, void*)>(pso, 0x18);
            const auto set = Slot<HRESULT(WINAPI*)(void*, REFGUID, UINT, const void*)>(pso, 0x20);
            UINT size = 99;
            std::uint32_t value = 0xA5A5F00Du, read = 0, tiny = 0;
            ok &= Check(get(pso, key, &size, &read) == DXGI_ERROR_NOT_FOUND && size == 0,
                        "PKT-30 R-04: missing private data must be DXGI_ERROR_NOT_FOUND");
            ok &= Check(set(pso, key, sizeof(value), &value) == S_OK, "PKT-30 R-04: SetPrivateData");
            size = 0;
            ok &= Check(get(pso, key, &size, nullptr) == S_OK && size == sizeof(value), "PKT-30 R-04: private data size query");
            size = 2;
            ok &= Check(get(pso, key, &size, &tiny) == DXGI_ERROR_MORE_DATA && size == sizeof(value),
                        "PKT-30 R-04: a short buffer must be DXGI_ERROR_MORE_DATA");
            size = sizeof(read);
            ok &= Check(get(pso, key, &size, &read) == S_OK && read == value, "PKT-30 R-04: GetPrivateData");
            ok &= Check(set(pso, key, 0, nullptr) == S_OK && get(pso, key, &size, &read) == DXGI_ERROR_NOT_FOUND,
                        "PKT-30 R-04: SetPrivateData without data removes the entry");
            wchar_t name[16]{};
            size = sizeof(name);
            ok &= Check(Slot<HRESULT(WINAPI*)(void*, LPCWSTR)>(pso, 0x30)(pso, L"pkt30") == S_OK &&
                            get(pso, debug_name, &size, name) == S_OK && std::wcscmp(name, L"pkt30") == 0,
                        "PKT-30 R-04: SetName stores the debug name");
            void* device = nullptr;
            ok &= Check(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(pso, 0x38)(pso, xsx::d3d::kIidID3D12Device11, &device) == S_OK &&
                            device == dev, "PKT-30 R-04: GetDevice must return S_OK and the device");
            if (device) Slot<ULONG(WINAPI*)(void*)>(device, 0x10)(device);
            Slot<ULONG(WINAPI*)(void*)>(pso, 0x10)(pso);
        }
    }
    {
        constexpr std::uintptr_t page = 65536;
        std::uintptr_t n = 1, pfn = 0;
        void* slot = nullptr;
        ok &= Check(XMemAllocatePhysicalPages(0, &n, &pfn) && (slot = XMemMapPhysicalPages(nullptr, 1, &pfn)) != nullptr,
                    "PKT-30 F-04: title page");
        void* queue = nullptr;
        ID3D12Fence* fence = nullptr;
        void* alloc = nullptr;
        void* cl = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd{};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
        Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
        if (alloc)
            Slot<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
        ok &= Check(slot && queue && fence && cl, "PKT-30 F-04: queue, fence, list");
        auto* source = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (ok && source) {
            for (unsigned i = 0; i < 256; ++i) source[i] = static_cast<std::uint8_t>(i ^ 0x5A);
            const auto title = reinterpret_cast<std::uint64_t>(slot);
            // A root UAV backs the title page with a zero-copy guest-VA buffer (custom heap).
            Slot<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(cl, 0u, title);
            Slot<void(WINAPI*)(void*, std::uint64_t, std::uint64_t, UINT64, UINT)>(cl, 0x1F0)(
                cl, title + 0x100, reinterpret_cast<std::uint64_t>(source), 256u, 0u);
            Slot<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            void* lists[] = {cl};
            Slot<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1, lists);
            Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
            ok &= Check(SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)) &&
                            std::memcmp(static_cast<std::uint8_t*>(slot) + 0x100, source, 256) == 0,
                        "PKT-30 F-04: CopyMemoryToMemoryX into a zero-copy guest-VA buffer did not reach the title page");
        }
        if (source) VirtualFree(source, 0, MEM_RELEASE);
        if (cl) reinterpret_cast<IUnknown*>(cl)->Release();
        if (alloc) reinterpret_cast<IUnknown*>(alloc)->Release();
        if (fence) fence->Release();
        if (queue) Slot<ULONG(WINAPI*)(void*)>(queue, 0x10)(queue);
        if (slot) XMemMapPhysicalPages(slot, 1, nullptr);
        if (pfn) XMemFreePhysicalPages(1, &pfn);
        (void)page;
    }
    if (ok) std::printf("[PASS] PKT-30 GetResourceAllocationInfo1, pipeline-state private data, copy into a guest-VA buffer\n");
    return ok;
}

int main(int argc, char** argv) {
    if (!TestIndirectSignaturePlan() || !TestGuestAddressTable()) return 1;
    if (!TestGpuVaIndexSpaces()) return 1;
    if (!TestGpuVaIndex() || !TestIndirectBindingInheritance() || !TestReadableInputRegion() ||
        !TestAsyncPsoBindWaitHold() || !TestAsyncPsoJobException() || !TestAsyncPsoPoolLifetime() || !TestBulkGuestSnapshot() || !TestAddressBindings() ||
        !TestNamelessProgramHash()) return 1;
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

    if (argc == 3 && std::strcmp(argv[1], "--abort-scenario") == 0) return RunAbortScenario(dev, argv[2]);

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    auto fnDevQi = Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00);
    if (!Check(SUCCEEDED(fnDevQi(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) && diag != nullptr,
               "QueryInterface(kIidXsxD3D12Diagnostics) failed")) {
        return 1;
    }
    if (!TestCommandListAbi(dev, diag)) return 1;
    if (!TestQuadSampleMask(dev, diag)) return 1;
    if (!TestPsoBuildException(dev, diag)) return 1;
    if (!TestPsoWorkerFaultRetriedAtBind(dev, diag)) return 1;
    if (!TestComputeCatalogRoundTrip()) return 1;
    {
        // AUD-31 (A31-N1): an APU address is the CPU address; above 4 GiB there is none (before: its low half).
        std::string report;
        const auto below = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x7654321ULL));
        if (!Check(xsx::audio::ApuHeapMapTo32(below) == 0x7654321u, "AUD-31: an APU address below 4 GiB was not kept") ||
            !Check(RunAbortChild("apu4g", &report) == xsx::kUnimplementedApiExit &&
                       report.find("ApuHeapMapTo32") != std::string::npos,
                   "AUD-31: an APU address above 4 GiB did not stop the title with a report")) return 1;
        std::printf("[PASS] AUD-31 APU addresses: identity below 4 GiB, a controlled stop above\n");
    }
    if (!TestCreateCommandListX(dev)) return 1;
    if (!TestFoldedSlotCollisions()) return 1;
    if (!TestCommandListVtableContract(dev, diag)) return 1;
    SampleMaskProbe probe;
    if (!TestQuadMaskMemoryWrites(diag, probe)) return 1;
    if (!TestGuestBackingConcurrency(dev, diag)) return 1;
    if (!TestAddressUploadCache(diag->GetNativeDevice())) return 1;
    if (!TestPipelineLibraryVariantKeys(diag->GetNativeDevice())) return 1;
    if (!TestShaderSetBindHistory(diag->GetNativeDevice())) return 1;
    if (!TestCloseValidRecordings(dev, diag)) return 1;
    if (!TestUnifiedUploadOrdering(dev, diag)) return 1;
    if (!TestDeferredValueWait(dev, diag) || !TestGatedFenceWait(dev, diag) || !TestMarkerBeforeSignal(dev) ||
        !TestLateSignalKeepsHigherValue(dev, diag) || !TestOwnWriteGate(dev, diag)) return 1;
    if (!TestIndirectAddressRewrite(dev, diag) || !TestIndirectRewriteSharedBuffers(dev, diag)) return 1;
    if (!TestGpuRetirement(diag->GetNativeDevice()) || !TestUmaTextureBudget(diag->GetNativeDevice())) return 1;
    if (!TestTitleAddressResolution(dev, diag)) return 1;
    if (!TestVaDirIntervals(dev, diag)) return 1;
    if (!TestGpuRetirementHeldWork(diag->GetNativeDevice()) || !TestStaleViewNull(diag->GetNativeDevice()) ||
        !TestEnqueueMakeResident(dev) || !TestQueueReleaseWithHeldRetirement(dev) || !TestPlacedUploadMirror(dev, diag)) return 1;
    if (!TestTitleRemaps(dev, diag) || !TestPendingPageMapping(dev, diag)) return 1;
    if (!TestPkt30Slots(dev)) return 1;
    // Placed resources the ABI test created; main adds two more below.
    xsx::d3d::XsxD3D12Telemetry abi_telemetry{};
    diag->GetTelemetry(&abi_telemetry);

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

    ID3D12CommandAllocator* cmd_alloc = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                   dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&cmd_alloc))) && cmd_alloc != nullptr,
               "CreateCommandAllocator failed")) {
        return 1;
    }
    xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC cl_desc{};
    cl_desc.type = 0; // DIRECT
    void* cmd_list = nullptr;
    if (!Check(SUCCEEDED(Slot<CreateCommandListXFn>(dev, 0x248)(
                   dev, &cl_desc, cmd_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cmd_list)) && cmd_list != nullptr,
               "CreateCommandListX (+0x248) failed")) {
        return 1;
    }
    // The list starts open; the title closes it right away (game_scarlett_master.exe @ 0x142478CC2).
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cmd_list, 0x48)(cmd_list)),
               "Initial Close() after CreateCommandListX failed")) {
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

    // Resources without guest memory get a reserved title VA below the 40-bit limit, never a native VA.
    {
        using CreateCommitted = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                 D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
        using GetVa = D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = 0x30000;
        buf.Height = 1;
        buf.DepthOrArraySize = 1;
        buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RESOURCE_DESC tex{};
        tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tex.Width = 256;
        tex.Height = 256;
        tex.DepthOrArraySize = 1;
        tex.MipLevels = 1;
        tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tex.SampleDesc.Count = 1;
        void* committed_a = nullptr;
        void* committed_b = nullptr;
        void* committed_tex = nullptr;
        const auto create = Slot<CreateCommitted>(dev, 0xD8);
        const bool created =
            SUCCEEDED(create(dev, &heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COMMON, nullptr,
                             xsx::d3d::kIidID3D12Resource, &committed_a)) &&
            SUCCEEDED(create(dev, &heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COMMON, nullptr,
                             xsx::d3d::kIidID3D12Resource, &committed_b)) &&
            SUCCEEDED(create(dev, &heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_COMMON, nullptr,
                             xsx::d3d::kIidID3D12Resource, &committed_tex));
        if (!Check(created && committed_a && committed_b && committed_tex, "CreateCommittedResource fixtures failed")) return 1;
        const auto va_a = Slot<GetVa>(committed_a, 0x58)(committed_a);
        const auto va_b = Slot<GetVa>(committed_b, 0x58)(committed_b);
        const auto va_tex = Slot<GetVa>(committed_tex, 0x58)(committed_tex);
        const auto reserved = [](std::uint64_t va, std::uint64_t bytes) {
            MEMORY_BASIC_INFORMATION mbi{};
            return VirtualQuery(reinterpret_cast<const void*>(va), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                   mbi.State == MEM_RESERVE && mbi.AllocationBase == reinterpret_cast<void*>(va) && mbi.RegionSize >= bytes;
        };
        const auto limit = xsx::mem::kGuestGpuVaLimit;
        if (!Check(va_a && va_b && va_tex && va_a + buf.Width <= limit && va_b + buf.Width <= limit && va_tex < limit &&
                       (va_a + buf.Width <= va_b || va_b + buf.Width <= va_a) && reserved(va_a, buf.Width) &&
                       reserved(va_b, buf.Width) && reserved(va_tex, 0x10000),
                   "Committed resources get distinct reserved VAs below 2^40")) {
            return 1;
        }
        for (void* r : {committed_a, committed_b, committed_tex}) Slot<ULONG(WINAPI*)(void*)>(r, 0x10)(r);
        MEMORY_BASIC_INFORMATION freed{};
        if (!Check(VirtualQuery(reinterpret_cast<const void*>(va_a), &freed, sizeof(freed)) == sizeof(freed) &&
                       freed.State == MEM_FREE,
                   "Releasing a committed resource frees its VA reservation")) {
            return 1;
        }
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
    if (!Check(got_tex_desc.Width == 128 && got_tex_desc.Height == 128, "XboxResource::GetDesc (Clang sret) mismatch")) return 1;
    D3D12_RESOURCE_DESC got_tex_desc_msvc{};
    Slot<D3D12_RESOURCE_DESC*(WINAPI*)(void*, D3D12_RESOURCE_DESC*)>(rt_tex, 0x50)(rt_tex, &got_tex_desc_msvc);
    if (!Check(got_tex_desc_msvc.Width == 128 && got_tex_desc_msvc.Height == 128, "XboxResource::GetDesc (MSVC COM sret) mismatch")) return 1;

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
    Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(cmd_list, 0x1A0)(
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
    Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(direct_q, 0x80)(direct_q, fence, 1ULL);
    if (fence->GetCompletedValue() < 1ULL) {
        fence->SetEventOnCompletion(1ULL, fev);
        WaitForSingleObject(fev, 5000u);
    }
    CloseHandle(fev);
    // PKT-12: XboxFence Slot +0x60 (GetCpuVirtualAddressX) Unified-Memory-Polling verifizieren
    const volatile UINT64* fence_cpu_va = Slot<const volatile UINT64*(WINAPI*)(void*)>(fence, 0x60)(fence);
    if (!Check(fence_cpu_va != nullptr && (reinterpret_cast<std::uintptr_t>(fence_cpu_va) % 64u) == 0u,
               "XboxFence::GetCpuVirtualAddressX (+0x60) null or not 64-byte cacheline aligned")) {
        return 1;
    }
    Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(direct_q, 0x80)(direct_q, fence, 7ULL);
    for (int spin = 0; spin < 500 && *fence_cpu_va < 7ULL; ++spin) {
        Sleep(5u);
    }
    if (!Check(*fence_cpu_va >= 7ULL && fence->GetCompletedValue() >= 7ULL,
               "XboxFence (+0x60) cpu_completed_value did not advance after Queue::Signal (+0x80)")) {
        return 1;
    }
    Slot<HRESULT(WINAPI*)(void*, UINT64)>(fence, 0x50)(fence, 9ULL);
    if (!Check(*fence_cpu_va == 9ULL, "XboxFence::Signal (+0x50) did not immediately update *fence_cpu_va")) {
        return 1;
    }
    std::printf("[PASS] D3D12XS Scarlett ABI, PlacedResourceX, ExecuteCommandListsX & XboxFence (+0x60/+0x80) passed\n");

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
    if (!Check(fstats[0] == 1ULL && tel.present_count == 1ULL && tel.has_swap_chain &&
                   tel.placed_resource_x_count == abi_telemetry.placed_resource_x_count + 2ULL,
               "FrameStatisticsX / SwapChain telemetry mismatch")) {
        DestroyWindow(hwnd);
        return 1;
    }
    std::printf("[PASS] SwapChain HWND + WaitFrameEventX + PresentX + FrameStatisticsX passed (warp=%d)\n",
                tel.using_warp ? 1 : 0);

    // A guest texture can use a 4 KiB placement even when its independent
    // desktop render target needs the adapter's ordinary allocation alignment.
    D3D12_RESOURCE_DESC1 mip_target = tex_desc1;
    mip_target.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    mip_target.Width = 128;
    mip_target.Height = 72;
    mip_target.MipLevels = 7;
    mip_target.Format = DXGI_FORMAT_R32_FLOAT;
    mip_target.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    mip_target.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* mip_resource = nullptr;
    if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40300000ULL, &mip_target, 0, nullptr,
                    xsx::d3d::kIidID3D12Resource, &mip_resource)) && mip_resource,
               "Small-alignment render target creation failed")) return 1;
    D3D12_RESOURCE_DESC actual_mips{};
    Slot<D3D12_RESOURCE_DESC*(WINAPI*)(void*, D3D12_RESOURCE_DESC*)>(mip_resource, 0x50)(mip_resource, &actual_mips);
    Slot<ULONG(WINAPI*)(void*)>(mip_resource, 0x10)(mip_resource);
    if (!Check(actual_mips.MipLevels == 7 && actual_mips.Width == 128 && actual_mips.Height == 72 &&
                   actual_mips.Format == DXGI_FORMAT_R32_FLOAT && actual_mips.SampleDesc.Count == 1,
               "Native desktop render target lost a valid mip chain to the guest placement alignment")) return 1;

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
        xg_desc.swizzle_mode = 0x10A; // console GFX10 64 KB display swizzle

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
                   "XG CopyIntoSubresource failed")) {
            return false;
        }

        // The extra Scarlett argument precedes the texture pointer. A padded output
        // distinguishes the row pitch from the slice pitch and verifies the write extent.
        const UINT padded_pitch = linear_pitch + 19;
        std::vector<std::uint8_t> roundtrip(padded_pitch * elem_h + 32, 0xCD);
        auto expected = roundtrip;
        for (UINT y = 0; y < elem_h; ++y) {
            std::memcpy(expected.data() + y * padded_pitch, ref_linear.data() + y * linear_pitch, linear_pitch);
        }
        auto copy_from = Slot<HRESULT(WINAPI*)(void*, void*, UINT, UINT, UINT, const void*, UINT, UINT)>(comp, 0x48);
        if (!Check(SUCCEEDED(copy_from(comp, roundtrip.data(), 0, 0, 0, tiled.data(), padded_pitch,
                                       padded_pitch * elem_h)) && roundtrip == expected,
                   "XG Scarlett tiled readback differs or overwrote row padding")) return false;
        // The legacy MicroTile compute kernel expects Morton input. Construct its reference independently.
        const UINT tiles_per_row = (elem_w + 7) / 8;
        std::vector<std::uint8_t> morton(tiles_per_row * ((elem_h + 7) / 8) * 64 * bpe);
        for (UINT y = 0; y < elem_h; ++y) {
            for (UINT x = 0; x < elem_w; ++x) {
                const UINT index = ((y / 8) * tiles_per_row + x / 8) * 64 + xsx::xg::EncodeMorton8x8(x, y);
                std::memcpy(morton.data() + index * bpe, ref_linear.data() + y * linear_pitch + x * bpe, bpe);
            }
        }
        std::vector<std::uint8_t> gpu_untiled(ref_linear.size(), 0u);
        const HRESULT uhr = diag->ComputeUntile2D(static_cast<ID3D12CommandQueue*>(direct_q),
                                                  morton.data(),
                                                  morton.size(),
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

    {
        xsx::xg::XG_RESOURCE_DESC xd{};
        xd.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        xd.width = xd.height = 1024;
        xd.depth_or_array = 2;
        xd.mip_levels = 11;
        xd.format = DXGI_FORMAT_BC1_UNORM;
        xd.sample_count = 1;
        xd.swizzle_mode = 0x10A;
        void* comp = nullptr;
        if (!Check(SUCCEEDED(XGCreateTextureComputer(&xd, &comp)), "XG tiled array creation")) return 1;
        using GetTiling = HRESULT(WINAPI*)(void*, UINT*, D3D12_PACKED_MIP_INFO*, D3D12_TILE_SHAPE*,
                                          UINT*, UINT, D3D12_SUBRESOURCE_TILING*);
        const auto query = Slot<GetTiling>(comp, 0x50);
        D3D12_PACKED_MIP_INFO packed{};
        D3D12_TILE_SHAPE shape{};
        D3D12_SUBRESOURCE_TILING tiles[4]{};
        UINT total = 0, count = 3;
        HRESULT hr = query(comp, &total, &packed, &shape, &count, 0, tiles);
        if (!Check(SUCCEEDED(hr) && total == 22 && count == 3 && shape.WidthInTexels == 512 &&
                shape.HeightInTexels == 256 && packed.NumStandardMips == 2 && packed.NumPackedMips == 9 &&
                packed.NumTilesForPackedMips == 1 && tiles[0].WidthInTiles == 2 && tiles[0].HeightInTiles == 4 &&
                tiles[0].StartTileIndexInOverallResource == 3 && tiles[1].StartTileIndexInOverallResource == 1 &&
                tiles[2].StartTileIndexInOverallResource == D3D12_PACKED_TILE && tiles[3].WidthInTiles == 0,
                "XG packed BC1 tile shape, mip order or output limit")) return 1;
        count = 4;
        hr = query(comp, nullptr, nullptr, nullptr, &count, 20, tiles);
        if (!Check(SUCCEEDED(hr) && count == 2 && tiles[0].StartTileIndexInOverallResource == D3D12_PACKED_TILE,
                "XG subresource range exceeds last array slice")) return 1;
        Slot<ULONG(WINAPI*)(void*)>(comp, 0x08)(comp);
    }
    {
        D3D12_RESOURCE_DESC texture_desc{};
        texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture_desc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        texture_desc.Width = texture_desc.Height = 64;
        texture_desc.DepthOrArraySize = texture_desc.MipLevels = 1;
        texture_desc.Format = DXGI_FORMAT_R8_UNORM;
        texture_desc.SampleDesc.Count = 1;
        D3D12_RESOURCE_ALLOCATION_INFO info{};
        using Alloc = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*,void*,UINT,UINT,const D3D12_RESOURCE_DESC*);
        const auto alloc = Slot<Alloc>(dev, 0xC8);
        alloc(&info, dev, 1, 1, &texture_desc);
        if (!Check(info.SizeInBytes == 4096 && info.Alignment == 4096, "4 KB resource allocation was inflated")) return 1;
        texture_desc.Width = texture_desc.Height = 2048;
        alloc(&info, dev, 1, 1, &texture_desc);
        if (!Check(info.SizeInBytes == UINT64_MAX, "invalid small alignment reported a usable allocation")) return 1;
        texture_desc.Width = 64;
        texture_desc.Height = 128;
        texture_desc.MipLevels = 6;
        texture_desc.Format = DXGI_FORMAT_BC1_UNORM;
        texture_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x106);
        alloc(&info, dev, 1, 1, &texture_desc);
        if (!Check(info.SizeInBytes == 12288 && info.Alignment == 4096, "BC1 4 KB tile mip-chain extent")) return 1;
        texture_desc.Width = 128;
        texture_desc.Height = 64;
        texture_desc.Format = DXGI_FORMAT_BC7_UNORM;
        alloc(&info, dev, 1, 1, &texture_desc);
        if (!Check(info.SizeInBytes == 16384 && info.Alignment == 4096, "BC7 4 KB tile mip-chain extent")) return 1;
    }
    {
        // XboxBvhBuilder.dll serializes root signatures with console-only flags (0x03000000).
        using SerFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
        const auto ser = reinterpret_cast<SerFn>(
            GetProcAddress(GetModuleHandleW(L"d3d12_xs.dll"), "D3D12SerializeVersionedRootSignature"));
        D3D12_ROOT_PARAMETER1 rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants = {0u, 0u, 4u};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
        vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vrs.Desc_1_1.NumParameters = 1u;
        vrs.Desc_1_1.pParameters = &rp;
        vrs.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x03000000u);
        ID3DBlob* rs_blob = nullptr;
        const HRESULT shr = ser ? ser(&vrs, &rs_blob, nullptr) : E_NOTIMPL;
        const bool ser_ok = SUCCEEDED(shr) && rs_blob && rs_blob->GetBufferSize() > 0u;
        if (rs_blob) rs_blob->Release();
        if (!Check(ser_ok, "console root signature flags rejected by serializer")) return 1;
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
        SetEnvironmentVariableW(L"XSX_DISPLAY_MODE", L"1920x1080");
        UINT capped = static_cast<UINT>(modes.size());
        const HRESULT capped_hr = Slot<HRESULT(WINAPI*)(void*, UINT, UINT, UINT*, Mode32*)>(dxgi_out, 0xA8)(
            dxgi_out, 0u, 0u, &capped, modes.data());
        SetEnvironmentVariableW(L"XSX_DISPLAY_MODE", nullptr);
        if (!Check(SUCCEEDED(capped_hr) && capped == 2u &&
                   modes[0].w == 1920u && modes[1].w == 1920u && modes[0].h == 1080u && modes[1].h == 1080u &&
                   modes[0].num == 60u && modes[1].num == 120u, "Configured guest display modes differ")) return 1;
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

    // 7. PKT-11 Scarlett CommandList Vtable (+0x100 SetDescriptorHeaps, +0x238 Write32BitValueBottomOfPipeX),
    // Dev_CreateCBV VA-Uebersetzung + Null-CBV-Fallback, Shaderless PSO Stream, CreateCommandSignature Typ 105 & Allocator +0x458
    {
        void* pkt11_alloc = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                       dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &pkt11_alloc)) && pkt11_alloc != nullptr,
                   "PKT-11 CreateCommandAllocator failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        // GetDevice (+0x38) muss XboxDevice liefern. (+0x458 ist ResetX der Command List, kein Allocator-Slot.)
        void* got_dev = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(pkt11_alloc, 0x38)(
                       pkt11_alloc, xsx::d3d::kIidID3D12Device11, &got_dev)) && got_dev == dev,
                   "XboxCommandAllocator::GetDevice (+0x38) did not return parent XboxDevice")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(got_dev, 0x10)(got_dev);

        // CBV Heap + Placed Resource VA (0x40100000) -> Dev_CreateCBV (+0x88) mit unaligned Offset +0x80 & Size=128 (kein Device-Removal!)
        D3D12_DESCRIPTOR_HEAP_DESC cbv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        void* cbv_heap = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &cbv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cbv_heap);
        const std::uint64_t cbv_cpu = Slot<std::uint64_t(WINAPI*)(void*)>(cbv_heap, 0x48)(cbv_heap);
        const UINT cbv_inc = Slot<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        void* cb_res = nullptr;
        fnCreatePlacedX(dev, 0x40100000ULL, &buf_desc1, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &cb_res);
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv1{0x40100080ULL, 128u};
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv2{0x77770000ULL, 64u}; // Unaufgeloeste VA -> Null-CBV-Fallback
        Slot<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, std::uint64_t)>(dev, 0x88)(dev, &cbv1, cbv_cpu);
        Slot<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, std::uint64_t)>(dev, 0x88)(dev, &cbv2, cbv_cpu + cbv_inc);
        D3D12_SHADER_RESOURCE_VIEW_DESC raw_view{};
        raw_view.Format = DXGI_FORMAT_R32_TYPELESS;
        raw_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw_view.Shader4ComponentMapping = 0x1918u; // V# selectors seen on the boot buffer
        raw_view.Buffer.FirstElement = 18u;
        raw_view.Buffer.NumElements = 24u;
        raw_view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        Slot<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, cb_res, &raw_view, cbv_cpu + 2u * cbv_inc);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(dev, 0x128)(dev)),
                   "Live V# component selectors on a RAW buffer SRV removed the device")) return 1;
        auto rgb_buffer_desc = buf_desc1;
        rgb_buffer_desc.Width = 16384;
        void* rgb_buffer = nullptr;
        if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40180000ULL, &rgb_buffer_desc, 0u, nullptr,
                    xsx::d3d::kIidID3D12Resource, &rgb_buffer)), "RGB32 buffer allocation failed")) return 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC rgb{};
        rgb.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rgb.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rgb.Buffer.NumElements = 4096;
        for (auto fmt : {DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_SINT}) {
            rgb.Format = fmt;
            Slot<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
                dev, rgb_buffer, &rgb, cbv_cpu + 3u * cbv_inc);
            if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(dev, 0x128)(dev)),
                       "Oversized 96-bit buffer SRV removed the native D3D12 device")) return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(rgb_buffer, 0x10)(rgb_buffer);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(dev, 0x128)(dev)),
                   "Device was removed after Dev_CreateCBV unified-memory VA translation / fallback")) {
            DestroyWindow(hwnd);
            return 1;
        }

        // CommandListX (+0x248, starts open) -> Close -> Allocator::ResetX (+0x48) + CommandList::ResetX (+0x458) -> SetDescriptorHeaps (+0x100) + Write32BitValueBottomOfPipeX (+0x238)
        xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC clx_desc{};
        clx_desc.type = 0u;
        void* cl2 = nullptr;
        if (!Check(SUCCEEDED(Slot<CreateCommandListXFn>(dev, 0x248)(
                       dev, &clx_desc, pkt11_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl2)) && cl2 != nullptr,
                   "PKT-11 CreateCommandListX failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<HRESULT(WINAPI*)(void*)>(cl2, 0x48)(cl2);
        Slot<HRESULT(WINAPI*)(void*)>(pkt11_alloc, 0x48)(pkt11_alloc);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl2, 0x458)(cl2, pkt11_alloc, nullptr, 0u)),
                   "XboxCommandList::ResetX (+0x458) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* heaps_arr[1] = {cbv_heap};
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(cl2, 0x100)(cl2, 1u, heaps_arr);
        // PKT-12: Xbox GDK Inline-CommandList-Zugriffe ([cl+0x18]==0, [cl+0x30]==0, Schreibzugriff auf +0x544/+0x554)
        auto* cl2_bytes = static_cast<std::uint8_t*>(cl2);
        if (!Check(*reinterpret_cast<const std::uint64_t*>(cl2_bytes + 0x18) == 0ULL &&
                       *reinterpret_cast<const std::uint64_t*>(cl2_bytes + 0x30) == 0ULL,
                   "XboxCommandList inline PM4 ring fields (+0x18/+0x30) must be 0 so RAGE uses virtual path")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::memset(cl2_bytes + 0x544, 0x5A, 32u); // darf s->native nicht korrumpieren!
        Slot<void(WINAPI*)(void*, void*)>(cl2, 0x110)(cl2, nullptr); // SetGraphicsRootSignature(nullptr)
        volatile std::uint32_t bop_fence_word = 0u;
        Slot<HRESULT(WINAPI*)(void*, std::uint64_t, std::uint32_t, std::uint32_t, std::uint64_t)>(cl2, 0x238)(
            cl2, reinterpret_cast<std::uint64_t>(const_cast<std::uint32_t*>(&bop_fence_word)), 0xCAFE1234u, 0u, 0ULL);
        if (!Check(bop_fence_word == 0, "Recording a bottom-of-pipe marker published it early")) {
            DestroyWindow(hwnd);
            return 1;
        }
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(cl2, 0x48)(cl2)), "PKT-11 CommandList Close after SetDescriptorHeaps (+0x100) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }

        void* marker_q = nullptr;
        D3D12_COMMAND_QUEUE_DESC marker_desc{};
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(
            dev, 0x40)(dev, &marker_desc, xsx::d3d::kIidID3D12CommandQueue, &marker_q)), "Create marker test queue")) return 1;
        ID3D12Fence* gate = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(
            dev, 0x120)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&gate))),
                   "Create marker test gate")) return 1;
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x88)(marker_q, gate, 1);
        void* marked[] = {cl2};
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(marker_q, 0x50)(marker_q, 1, marked);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x80)(marker_q, gate, 2);
        const auto before_retirement = bop_fence_word;
        gate->Signal(1);
        HANDLE published = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const auto event_hr = gate->SetEventOnCompletion(2, published);
        const bool complete = published && SUCCEEDED(event_hr) && WaitForSingleObject(published, 3000) == WAIT_OBJECT_0;
        if (published) CloseHandle(published);
        using CopyPages = HRESULT(WINAPI*)(void*, UINT, const xsx::d3d::PageMappingBatch*, std::uintptr_t, UINT, UINT);
        std::uintptr_t n = 2, pfns[2]{};
        if (!Check(XMemAllocatePhysicalPages(0, &n, pfns), "Allocate page pool")) return 1;
        constexpr std::uintptr_t page_size = 65536;
        auto* pool = static_cast<std::uint32_t*>(XMemMapPhysicalPages(nullptr, n, pfns));
        auto* alias = static_cast<std::uint32_t*>(XMemVirtualAlloc(nullptr, n * page_size, MEM_RESERVE, 0, PAGE_READWRITE));
        if (!Check(pool && alias, "Create page pool views")) return 1;
        pool[0] = 0x892ab4;
        pool[page_size / sizeof(*pool)] = 0x34ca72;
        HANDLE pool_handle = nullptr;
        const auto pool_base = reinterpret_cast<std::uintptr_t>(pool);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uintptr_t, UINT, HANDLE*)>(dev, 0x250)(
            dev, pool_base, 2, &pool_handle)) && pool_handle, "Register page pool")) return 1;
        xsx::d3d::PageMappingRange range{1, 1, 1};
        xsx::d3d::PageMappingBatch batch{reinterpret_cast<std::uintptr_t>(alias), 1, &range};
        const auto copy_pages = Slot<CopyPages>(marker_q, 0xf8);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x88)(marker_q, gate, 3);
        const auto queued = copy_pages(marker_q, 1, &batch, pool_base, 2, 0);
        range.first_page = 0; // Submission must own the original range after the API returns.
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(alias, &info, sizeof(info));
        const bool early = info.State == MEM_COMMIT;
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x80)(marker_q, gate, 4);
        gate->Signal(3);
        gate->SetEventOnCompletion(4, nullptr);
        if (!Check(SUCCEEDED(queued) && !early && alias[0] == 0x34ca72,
                   "GPU page map ignored its queue gate, source page, or range lifetime")) return 1;
        if (!Check(SUCCEEDED(copy_pages(marker_q, 1, &batch, pool_base, 2, 0)), "Remap existing GPU address")) return 1;
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x80)(marker_q, gate, 5);
        gate->SetEventOnCompletion(5, nullptr);
        if (!Check(alias[0] == pool[0], "Rebound view must expose the new physical page")) return 1;
        alias[0] = 25;
        if (!Check(pool[0] == 25 && pool[page_size / sizeof(*pool)] == 0x34ca72, "Aliases did not share backing")) return 1;
        range.type = 2;
        if (!Check(SUCCEEDED(copy_pages(marker_q, 1, &batch, pool_base, 2, 0)), "Clear a GPU mapping")) return 1;
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(marker_q, 0x80)(marker_q, gate, 6);
        gate->SetEventOnCompletion(6, nullptr);
        VirtualQuery(alias, &info, sizeof(info));
        if (!Check(info.State == MEM_RESERVE, "Cleared GPU page remained resident")) return 1;
        Slot<void(WINAPI*)(void*, HANDLE)>(dev, 0x258)(dev, pool_handle);
        XMemMapPhysicalPages(pool, n, nullptr);
        XMemFreePhysicalPages(n, pfns);
        gate->Release();
        Slot<ULONG(WINAPI*)(void*)>(marker_q, 0x10)(marker_q);
        if (!Check(complete && before_retirement == 0 && bop_fence_word == 0xCAFE1234u,
                   "Bottom-of-pipe publication must occur between the GPU wait and the following signal")) return 1;

        // Shaderloser PSO-Stream (+0x2B0) + Xbox Device PSO Slot (+0x1C8) + CreateCommandSignature Typ 105 (+0x148)
        struct alignas(void*) TopologyOnlyStream {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY;
            D3D12_PRIMITIVE_TOPOLOGY_TYPE topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        } topo_stream;
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(topo_stream), &topo_stream};
        void* sl_pso = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(dev, 0x2B0)(
                       dev, &sdesc, xsx::d3d::kIidID3D12PipelineState, &sl_pso)) && sl_pso != nullptr,
                   "Shaderless PSO stream (+0x2B0) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* slot_pso = reinterpret_cast<void*>(0x1);
        std::uint64_t dummy_desc[4]{1, 2, 3, 4};
        const HRESULT hr_1c8 = Slot<HRESULT(WINAPI*)(void*, const void*, REFIID, void**)>(dev, 0x1C8)(
            dev, dummy_desc, xsx::d3d::kIidID3D12PipelineState, &slot_pso);
        if (!Check(hr_1c8 == static_cast<HRESULT>(0x887E0002L) && slot_pso == nullptr,
                   "Xbox Device prebaked PSO slot (+0x1C8) must return D3D12_ERROR_DRIVER_VERSION_MISMATCH")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* slot_pso_218 = reinterpret_cast<void*>(0x1);
        const HRESULT hr_218 = Slot<HRESULT(WINAPI*)(void*, const void*, REFIID, void**)>(dev, 0x218)(
            dev, dummy_desc, xsx::d3d::kIidID3D12PipelineState, &slot_pso_218);
        if (!Check(hr_218 == static_cast<HRESULT>(0x887E0002L) && slot_pso_218 == nullptr,
                   "Xbox Device prebaked PSO slot (+0x218) must return D3D12_ERROR_DRIVER_VERSION_MISMATCH")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* slot_pso6 = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const void*, UINT, const void*, REFIID, void**)>(dev, 0x1B8)(
                       dev, sl_pso, 1u, dummy_desc, xsx::d3d::kIidID3D12PipelineState, &slot_pso6)) && slot_pso6 != nullptr,
                   "Xbox Device 6-arg derived PSO slot (+0x1B8) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(slot_pso6, 0x10)(slot_pso6);

        D3D12_INDIRECT_ARGUMENT_DESC xarg{};
        xarg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105);
        D3D12_COMMAND_SIGNATURE_DESC csig_desc{12u, 1u, &xarg, 0u};
        ID3D12CommandSignature* csig = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
                       dev, &csig_desc, nullptr, __uuidof(ID3D12CommandSignature), reinterpret_cast<void**>(&csig))) && csig != nullptr,
                   "CreateCommandSignature (+0x148) Xbox type 105 fallback failed")) {
            DestroyWindow(hwnd);
            return 1;
        }

        // RegisterFrameEventX (+0x270) + ScheduleFrameEventX (+0x278) Event-Signalisierung
        HANDLE fev2 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Slot<HRESULT(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t)>(dev, 0x270)(
            dev, 0ULL, reinterpret_cast<std::uint64_t>(fev2), 0ULL, 0ULL);
        ResetEvent(fev2);
        Slot<HRESULT(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(dev, 0x278)(dev, 0u, 1u, nullptr, 0u);
        const DWORD wait_rc = WaitForSingleObject(fev2, 0u);
        CloseHandle(fev2);
        if (!Check(wait_rc == WAIT_OBJECT_0, "RegisterFrameEventX/ScheduleFrameEventX did not signal event")) {
            DestroyWindow(hwnd);
            return 1;
        }

        csig->Release();
        Slot<ULONG(WINAPI*)(void*)>(sl_pso, 0x10)(sl_pso);
        Slot<ULONG(WINAPI*)(void*)>(cl2, 0x10)(cl2);
        Slot<ULONG(WINAPI*)(void*)>(cb_res, 0x10)(cb_res);
        Slot<ULONG(WINAPI*)(void*)>(cbv_heap, 0x10)(cbv_heap);
        Slot<ULONG(WINAPI*)(void*)>(pkt11_alloc, 0x10)(pkt11_alloc);
        std::printf("[PASS] PKT-11 CommandList (+0x100/+0x238), CBV VA translation, Shaderless PSO, CmdSig 105 & FrameEventX passed\n");
    }

    // 8. PKT-12: RTV/DSV Format-Casting (sRGB auf Placed B8G8R8A8_UNORM ohne explizites ALLOW_RENDER_TARGET),
    // uninitialisierte RTV/DSV-Clear-Guards & Deferred-Resource-Retirement vor GPU-Execute
    {
        void* p12_alloc = nullptr;
        void* p12_cl = nullptr;
        void* p12_q = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd12{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        Slot<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
            dev, &qd12, xsx::d3d::kIidID3D12CommandQueue, &p12_q);
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &p12_alloc);
        xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC cld12{0u, 0u};
        Slot<CreateCommandListXFn>(dev, 0x248)(
            dev, &cld12, p12_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &p12_cl);

        D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        D3D12_DESCRIPTOR_HEAP_DESC dhd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        void* rheap = nullptr;
        void* dheap = nullptr;
        Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &rhd, xsx::d3d::kIidID3D12DescriptorHeap, &rheap);
        Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &dhd, xsx::d3d::kIidID3D12DescriptorHeap, &dheap);
        const std::uint64_t rbase = Slot<std::uint64_t(WINAPI*)(void*)>(rheap, 0x48)(rheap);
        const std::uint64_t dbase = Slot<std::uint64_t(WINAPI*)(void*)>(dheap, 0x48)(dheap);
        const UINT rinc = Slot<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        // Placed BGRA8 ohne ALLOW_RENDER_TARGET + sRGB-RTV-Cast + vorzeitiges Release vor ExecuteCommandListsX
        D3D12_RESOURCE_DESC1 bgra{};
        bgra.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bgra.Width = 256u;
        bgra.Height = 256u;
        bgra.DepthOrArraySize = 1u;
        bgra.MipLevels = 1u;
        bgra.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        bgra.SampleDesc.Count = 1u;
        void* bgra_tex = nullptr;
        if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40200000ULL, &bgra, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &bgra_tex)) && bgra_tex != nullptr,
                   "PKT-12 CreatePlacedResourceX(B8G8R8A8_UNORM) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        D3D12_RENDER_TARGET_VIEW_DESC srgb_rtv{};
        srgb_rtv.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        srgb_rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        Slot<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(
            dev, bgra_tex, &srgb_rtv, rbase);

        // Xbox Depth-Format (>115) mit ALLOW_DEPTH_STENCIL | ALLOW_UNORDERED_ACCESS
        D3D12_RESOURCE_DESC1 xdepth = bgra;
        xdepth.Format = static_cast<DXGI_FORMAT>(0x8Bu);
        xdepth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        void* ds_tex = nullptr;
        if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40300000ULL, &xdepth, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &ds_tex)) && ds_tex != nullptr,
                   "PKT-12 CreatePlacedResourceX(Xbox Depth) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<void(WINAPI*)(void*, void*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, std::uint64_t)>(dev, 0xA8)(
            dev, ds_tex, nullptr, dbase);

        Slot<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(p12_cl, 0x458)(p12_cl, p12_alloc, nullptr, 0u);
        const FLOAT ccol[4] = {0.1f, 0.2f, 0.3f, 1.0f};
        // Uninitialisierter RTV-Slot (rbase + rinc) darf keinen VA=0x0 GPU-Page-Fault ausloesen
        Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(p12_cl, 0x1A0)(
            p12_cl, rbase + rinc, ccol, 0u, nullptr);
        // Gueltiger gecasteter RTV + Xbox-DSV Clear
        Slot<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(p12_cl, 0x1A0)(
            p12_cl, rbase, ccol, 0u, nullptr);
        Slot<void(WINAPI*)(void*, std::uint64_t, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*)>(p12_cl, 0x198)(
            p12_cl, dbase, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0u, 0u, nullptr);
        // Ressourcen vor ExecuteCommandListsX auf CPU freigeben (Unified-Memory-Verhalten)
        Slot<ULONG(WINAPI*)(void*)>(bgra_tex, 0x10)(bgra_tex);
        Slot<ULONG(WINAPI*)(void*)>(ds_tex, 0x10)(ds_tex);
        Slot<HRESULT(WINAPI*)(void*)>(p12_cl, 0x48)(p12_cl);
        Slot<HRESULT(WINAPI*)(void*, UINT, void* const*, std::uint64_t, UINT)>(p12_q, 0x118)(p12_q, 1u, &p12_cl, 1ULL, 0u);

        ID3D12Fence* p12_fence = nullptr;
        Slot<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0ULL, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&p12_fence));
        const volatile UINT64* p12_va = Slot<const volatile UINT64*(WINAPI*)(void*)>(p12_fence, 0x60)(p12_fence);
        Slot<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(p12_q, 0x80)(p12_q, p12_fence, 1ULL);
        for (int sp = 0; sp < 500 && *p12_va < 1ULL; ++sp) Sleep(5u);

        // Unified-Memory Map/Unmap auf DEFAULT-TEXTURE2D (z. B. Scaleform GFx 256x1 RGBA32F GradientImage)
        D3D12_RESOURCE_DESC1 grad_desc{};
        grad_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        grad_desc.Width = 256u;
        grad_desc.Height = 1u;
        grad_desc.DepthOrArraySize = 1u;
        grad_desc.MipLevels = 1u;
        grad_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        grad_desc.SampleDesc.Count = 1u;
        void* grad_tex = nullptr;
        if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40400000ULL, &grad_desc, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &grad_tex)) && grad_tex != nullptr,
                   "PKT-12 CreatePlacedResourceX(256x1 RGBA32F) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        void* grad_mapped = nullptr;
        D3D12_RANGE read_r{0u, 4096u};
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(grad_tex, 0x40)(
                       grad_tex, 0u, &read_r, &grad_mapped)) && grad_mapped != nullptr,
                   "PKT-12 XboxResource::Map (+0x40) on DEFAULT TEXTURE2D failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::memset(grad_mapped, 0x3F, 4096u);
        Slot<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(grad_tex, 0x48)(grad_tex, 0u, &read_r);
        Slot<ULONG(WINAPI*)(void*)>(grad_tex, 0x10)(grad_tex);

        const HRESULT rem_hr = Slot<HRESULT(WINAPI*)(void*)>(dev, 0x128)(dev);
        p12_fence->Release();
        Slot<ULONG(WINAPI*)(void*)>(dheap, 0x10)(dheap);
        Slot<ULONG(WINAPI*)(void*)>(rheap, 0x10)(rheap);
        Slot<ULONG(WINAPI*)(void*)>(p12_cl, 0x10)(p12_cl);
        Slot<ULONG(WINAPI*)(void*)>(p12_alloc, 0x10)(p12_alloc);
        Slot<ULONG(WINAPI*)(void*)>(p12_q, 0x10)(p12_q);
        if (!Check(SUCCEEDED(rem_hr), "PKT-12 RTV/DSV clear + deferred retirement triggered device removal")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::printf("[PASS] PKT-12 RTV/DSV casting, uninitialized clear guard & deferred resource retirement passed\n");
    }

    // 9. PKT-13: Agility SDK 1.614.1 (SM 6.6+, HEAP_DIRECTLY_INDEXED 0xC00 ohne Flag-Strip),
    // CreateComputePipelineStateX (+0x1F0) & Scarlett-Mesh-Shader-Stream (+0x2B0 Typ 23/24)
    {
        D3D12_FEATURE_DATA_SHADER_MODEL sm_feat{D3D_SHADER_MODEL_6_6};
        const HRESULT sm_hr = Slot<HRESULT(WINAPI*)(void*, D3D12_FEATURE, void*, UINT)>(dev, 0x68)(
            dev, D3D12_FEATURE_SHADER_MODEL, &sm_feat, sizeof(sm_feat));
        if (!Check(SUCCEEDED(sm_hr) && sm_feat.HighestShaderModel >= D3D_SHADER_MODEL_6_6,
                   "PKT-13 CheckFeatureSupport(D3D_SHADER_MODEL_6_6) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }

        HMODULE h_shim = GetModuleHandleW(L"d3d12_xs.dll");
        using PfnSerVer = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
        const auto fn_ser_ver = h_shim ? reinterpret_cast<PfnSerVer>(
                                             GetProcAddress(h_shim, "D3D12SerializeVersionedRootSignature"))
                                       : nullptr;
        if (!Check(fn_ser_ver != nullptr, "PKT-13 D3D12SerializeVersionedRootSignature export missing")) {
            DestroyWindow(hwnd);
            return 1;
        }

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
        vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vrs.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x400u | 0x800u); // HEAP_DIRECTLY_INDEXED
        ID3DBlob* rs_blob = nullptr;
        ID3DBlob* rs_err = nullptr;
        const HRESULT ser_hr = fn_ser_ver(&vrs, &rs_blob, &rs_err);
        if (rs_err) rs_err->Release();
        if (!Check(SUCCEEDED(ser_hr) && rs_blob != nullptr && rs_blob->GetBufferSize() >= 48u,
                   "PKT-13 D3D12SerializeVersionedRootSignature(0xC00) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }

        // Pruefen, dass RTS0 die Flags 0xC00 nativ enthaelt (kein Strip durch System-19041-Fallback)
        bool found_unstripped_rts0 = false;
        const auto* bytes = static_cast<const std::uint8_t*>(rs_blob->GetBufferPointer());
        const std::size_t bsz = rs_blob->GetBufferSize();
        for (std::size_t off = 0u; off + 32u <= bsz; off += 4u) {
            if (std::memcmp(bytes + off, "RTS0", 4u) == 0) {
                std::uint32_t rts_flags = 0u;
                std::memcpy(&rts_flags, bytes + off + 8u + 20u, sizeof(rts_flags));
                if ((rts_flags & 0xC00u) == 0xC00u) {
                    found_unstripped_rts0 = true;
                    break;
                }
            }
        }
        ID3D12RootSignature* ag_rs = nullptr;
        const HRESULT crs_hr = Slot<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
            dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
            __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&ag_rs));
        rs_blob->Release();
        if (!Check(found_unstripped_rts0 && SUCCEEDED(crs_hr) && ag_rs != nullptr,
                   "PKT-13 Agility SDK RootSignature 0xC00 native creation/flag retention failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        ag_rs->Release();

        // +0x1F0 (CreateComputePipelineStateX, 6 Argumente wie in 0x14247FE66)
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpso_desc{};
        void* cpso_x = nullptr;
        const HRESULT hr_1f0 = Slot<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
                                                     std::uint64_t, std::uint64_t, REFIID, void**)>(dev, 0x1F0)(
            dev, &cpso_desc, 0ULL, 0ULL, xsx::d3d::kIidID3D12PipelineState, &cpso_x);
        if (!Check(SUCCEEDED(hr_1f0) && cpso_x != nullptr,
                   "PKT-13 CreateComputePipelineStateX (+0x1F0) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(cpso_x, 0x10)(cpso_x);

        // Scarlett-Mesh-Shader-Stream (+0x2B0): Typ 23 (Scarlett-AS) + Typ 24 (Scarlett-MS) + leere IA/DS-Tokens
        struct alignas(void*) ScarlettMeshStream {
            struct alignas(void*) { std::uint32_t t = 23u; std::uint32_t pad = 0u; D3D12_SHADER_BYTECODE bc{}; } as_tok;
            struct alignas(void*) { std::uint32_t t = 24u; std::uint32_t pad = 0u; D3D12_SHADER_BYTECODE bc{}; } ms_tok;
            struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS; D3D12_SHADER_BYTECODE bc{}; } ds_tok;
            struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT; D3D12_INPUT_LAYOUT_DESC il{}; } il_tok;
            struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY; D3D12_PRIMITIVE_TOPOLOGY_TYPE pt = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; } pt_tok;
        } ms_stream{};
        D3D12_PIPELINE_STATE_STREAM_DESC ms_sdesc{sizeof(ms_stream), &ms_stream};
        void* ms_pso = nullptr;
        const HRESULT hr_ms = Slot<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(dev, 0x2B0)(
            dev, &ms_sdesc, xsx::d3d::kIidID3D12PipelineState, &ms_pso);
        if (!Check(SUCCEEDED(hr_ms) && ms_pso != nullptr,
                   "PKT-13 Scarlett AS/MS (23/24) stream translation (+0x2B0) failed")) {
            DestroyWindow(hwnd);
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(ms_pso, 0x10)(ms_pso);
        std::printf("[PASS] PKT-13 Agility SDK 614 (SM 6.6+, 0xC00 native), +0x1F0 ComputePSO & Scarlett AS/MS stream passed\n");
    }

    // 10. PKT-14: Direkte CPU-Schreibzugriffe mit rohen AMD-gfx10-T#-Deskriptoren in platzierte Xbox-Descriptor-Heaps
    // werden bei SetDescriptorHeaps verlustfrei in native Desktop-D3D12-SRVs materialisiert
    {
        const UINT cbv_incr = Slot<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(
            dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const std::size_t heap_slots = 16u;
        const std::size_t heap_bytes = heap_slots * cbv_incr;
        auto* placed_mem = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, (heap_bytes + 4095u) & ~std::size_t{4095u}, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));

        struct alignas(8) XboxPlacedHeapDesc {
            D3D12_DESCRIPTOR_HEAP_DESC base;
            std::uint64_t placed_va;
            std::uint64_t placed_bytes;
        } phd{};
        phd.base = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<UINT>(heap_slots),
                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        phd.placed_va = reinterpret_cast<std::uint64_t>(placed_mem);
        phd.placed_bytes = heap_bytes;

        void* p14_heap = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
                       dev, &phd.base, xsx::d3d::kIidID3D12DescriptorHeap, &p14_heap)) && p14_heap != nullptr,
                   "PKT-14 Placed CBV_SRV_UAV heap creation failed")) {
            VirtualFree(placed_mem, 0, MEM_RELEASE);
            DestroyWindow(hwnd);
            return 1;
        }

        // Platzierte 64x64 RGBA8 Textur auf Xbox-VA 0x40500000 anlegen
        D3D12_RESOURCE_DESC1 tdesc{};
        tdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tdesc.Width = 64u;
        tdesc.Height = 64u;
        tdesc.DepthOrArraySize = 1u;
        tdesc.MipLevels = 1u;
        tdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tdesc.SampleDesc.Count = 1u;
        void* p14_tex = nullptr;
        if (!Check(SUCCEEDED(fnCreatePlacedX(dev, 0x40500000ULL, &tdesc, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &p14_tex)) && p14_tex != nullptr,
                   "PKT-14 CreatePlacedResourceX(0x40500000) failed")) {
            Slot<ULONG(WINAPI*)(void*)>(p14_heap, 0x10)(p14_heap);
            VirtualFree(placed_mem, 0, MEM_RELEASE);
            DestroyWindow(hwnd);
            return 1;
        }

        // Rohen 32-Byte AMD gfx10 T# (64x64 RGBA8_UNORM=56, type=9 2D, VA=0x40500000) direkt per CPU in Slot 2 schreiben
        std::uint32_t tsharp[8]{};
        const std::uint64_t xva = 0x40500000ULL;
        tsharp[0] = static_cast<std::uint32_t>((xva >> 8) & 0xFFFFFFFFULL);
        tsharp[1] = static_cast<std::uint32_t>((xva >> 40) & 0xFFULL) | (56u << 20) | ((63u & 3u) << 30);
        tsharp[2] = ((63u >> 2) & 0xFFFu) | (63u << 12);
        tsharp[3] = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9) | (9u << 28);
        std::memcpy(placed_mem + 2u * cbv_incr, tsharp, sizeof(tsharp));

        void* p14_alloc = nullptr;
        void* p14_cl = nullptr;
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &p14_alloc);
        xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC cld14{0u, 0u};
        Slot<CreateCommandListXFn>(dev, 0x248)(
            dev, &cld14, p14_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &p14_cl);
        Slot<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(p14_cl, 0x458)(p14_cl, p14_alloc, nullptr, 0u);

        void* heaps14[1] = {p14_heap};
        Slot<void(WINAPI*)(void*, UINT, void* const*)>(p14_cl, 0x100)(p14_cl, 1u, heaps14);
        Slot<HRESULT(WINAPI*)(void*)>(p14_cl, 0x48)(p14_cl);

        const HRESULT rem14 = Slot<HRESULT(WINAPI*)(void*)>(dev, 0x128)(dev);
        Slot<ULONG(WINAPI*)(void*)>(p14_cl, 0x10)(p14_cl);
        Slot<ULONG(WINAPI*)(void*)>(p14_alloc, 0x10)(p14_alloc);
        Slot<ULONG(WINAPI*)(void*)>(p14_tex, 0x10)(p14_tex);
        Slot<ULONG(WINAPI*)(void*)>(p14_heap, 0x10)(p14_heap);
        VirtualFree(placed_mem, 0, MEM_RELEASE);

        if (!Check(SUCCEEDED(rem14), "PKT-14 Placed gfx10 T# descriptor materialization triggered device removal")) {
            DestroyWindow(hwnd);
            return 1;
        }
        std::printf("[PASS] PKT-14 Placed Xbox DescriptorHeap raw gfx10 T# materialization verified\n");
    }

    // 11. PKT-15: Prozessweite Telemetrie-Zaehler (PresentX Frame-Timing, PSOs, Draws/Workarounds & Summary-Tabelle)
    {
        void* p15_alloc = nullptr;
        void* p15_cl = nullptr;
        Slot<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &p15_alloc);
        xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC cld15{0u, 0u};
        Slot<CreateCommandListXFn>(dev, 0x248)(
            dev, &cld15, p15_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &p15_cl);
        Slot<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(p15_cl, 0x458)(p15_cl, p15_alloc, nullptr, 0u);
        // Topologie 0x11 (RECTLIST -> exakter gs_6_6-Pfad, topo_approx bleibt 0) + unbekannte Xbox-Topologie 0x13 -> zaehlt topo_approx & draws_skipped
        const std::uint64_t topo_before_rect = xsx::GlobalTelemetry().workaround_topology_approx.load();
        Slot<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(p15_cl, 0xA0)(
            p15_cl, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(0x11u));
        const std::uint64_t topo_after_rect = xsx::GlobalTelemetry().workaround_topology_approx.load();
        Slot<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(p15_cl, 0xA0)(
            p15_cl, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(0x13u));
        Slot<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(p15_cl, 0x60)(p15_cl, 3u, 1u, 0u, 0u);
        Slot<HRESULT(WINAPI*)(void*)>(p15_cl, 0x48)(p15_cl);
        Slot<ULONG(WINAPI*)(void*)>(p15_cl, 0x10)(p15_cl);
        Slot<ULONG(WINAPI*)(void*)>(p15_alloc, 0x10)(p15_alloc);

        // Zweiter PresentX-Tick fuer echtes Intervall (avg/p99 > 0)
        Sleep(2u);
        xsx::RecordPresentFrameTick();

        const auto& gt = xsx::GlobalTelemetry();
        const auto ft = xsx::ComputeFrameTimeStats(gt, 0u, true);
        const std::string summary = xsx::FormatTelemetrySummary(gt, "UNIT_TEST");
        if (!Check(topo_after_rect == topo_before_rect &&
                       gt.present_frames.load() >= 2u && ft.sample_count >= 1u && ft.avg_ms > 0.0 && ft.p99_ms > 0.0 &&
                       gt.draws_skipped.load() >= 1u && gt.workaround_draw_skip.load() >= 1u &&
                       gt.workaround_topology_approx.load() >= 1u && gt.workaround_format_sanitize.load() >= 1u &&
                       gt.psos_dummy.load() >= 1u && gt.device_removed_count.load() == 0u &&
                       summary.find("Draws per Frame") != std::string::npos &&
                       summary.find("Workaround Counters") != std::string::npos,
                   "PKT-15 GlobalTelemetry counters or summary table validation failed")) {
            Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
            DestroyWindow(hwnd);
            return 1;
        }
        std::printf("[PASS] PKT-15 Telemetry counters (frames=%llu, avg=%.2fms, p99=%.2fms, draws_skip=%llu, dummy_pso=%llu) verified\n",
                    static_cast<unsigned long long>(gt.present_frames.load()),
                    ft.avg_ms, ft.p99_ms,
                    static_cast<unsigned long long>(gt.draws_skipped.load()),
                    static_cast<unsigned long long>(gt.psos_dummy.load()));
    }

    // 12. DRED-Telemetrie-Status, FlushLogFile & WatchDeviceRemoval-Lebenszyklus ueber zweites Device pruefen
    {
        auto& gt = xsx::GlobalTelemetry();
        if (!Check(gt.dred_collection_state.load() == 0u,
                   "TelemetrySharedBlock::dred_collection_state should start idle (0)")) {
            Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
            DestroyWindow(hwnd);
            return 1;
        }
        gt.dred_collection_state.store(1u);
        gt.dred_collection_state.store(2u);
        xsx::FlushLogFile();
        gt.dred_collection_state.store(0u);
        void* dev2 = nullptr;
        const HRESULT hr2 = D3D12XboxCreateDevice(nullptr, &dev_params, xsx::d3d::kIidID3D12Device11, &dev2);
        if (!Check(SUCCEEDED(hr2) && dev2 != nullptr, "Second D3D12XboxCreateDevice failed")) {
            Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
            DestroyWindow(hwnd);
            return 1;
        }
        const HRESULT rem2 = Slot<HRESULT(WINAPI*)(void*)>(dev2, 0x128)(dev2);
        Slot<ULONG(WINAPI*)(void*)>(dev2, 0x10)(dev2);
        if (!Check(SUCCEEDED(rem2), "Second device reported unexpected removal")) {
            Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
            DestroyWindow(hwnd);
            return 1;
        }
        std::printf("[PASS] DRED telemetry flush state and WatchDeviceRemoval lifecycle verified\n");
    }

    Slot<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
    DestroyWindow(hwnd);
    return 0;
}
