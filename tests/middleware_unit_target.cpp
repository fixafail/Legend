#include "common/logger.h"
#include "test_root_signature.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);

// Mangled XboxBvhBuilder Exporte (@1..@12) via direkte C-Linkage/GetProcAddress
namespace {

template <typename T>
T VtblCall(void* obj, std::size_t byte_off) {
    auto** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vtbl[byte_off / sizeof(void*)]);
}

#pragma pack(push, 8)
struct XboxBatchedBvhDesc2 {
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc;
    std::uint32_t num_postbuild_info_descs;
    std::uint32_t flags;
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild_descs;
    std::uint64_t reserved[2];
};
#pragma pack(pop)
static_assert(sizeof(XboxBatchedBvhDesc2) == 80, "XboxBatchedBvhDesc2 must be 80 bytes");

struct FfxApiHeader {
    std::uint64_t type;
    FfxApiHeader* pNext;
};
struct FfxAllocationCallbacks {
    void* pUserData;
    void* (*alloc)(void* pUserData, std::uint64_t size);
    void (*dealloc)(void* pUserData, void* ptr);
};
struct FfxCreateBackendDx12Desc {
    FfxApiHeader header;
    void* device;
};
struct FfxCreateContextUpscaleDesc {
    FfxApiHeader header;
    std::uint32_t flags;
    std::uint32_t maxRenderW;
    std::uint32_t maxRenderH;
    std::uint32_t maxOutW;
    std::uint32_t maxOutH;
    void* fpMessage;
};
struct FfxQueryGetVersionsDesc {
    FfxApiHeader header;
    std::uint64_t createDescType;
    void* device;
    std::uint64_t* outputCount;
    std::uint64_t* versionIds;
    const char** versionNames;
};
struct FfxQueryJitterOffsetDesc {
    FfxApiHeader header;
    std::int32_t index;
    std::int32_t phaseCount;
    float* pOutX;
    float* pOutY;
};
struct FfxConfigureKeyValueDesc {
    FfxApiHeader header;
    std::uint64_t key;
    std::uint64_t u64;
    void* ptr;
};
struct FfxApiResourceDesc {
    std::uint32_t type;
    std::uint32_t format;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t depth;
    std::uint32_t mipCount;
    std::uint32_t flags;
    std::uint32_t usage;
};
struct FfxApiResource {
    void* resource;
    FfxApiResourceDesc description;
    std::uint32_t state;
};
struct FfxDispatchUpscaleDesc {
    FfxApiHeader header;
    void* commandList;
    FfxApiResource color;
    FfxApiResource depth;
    FfxApiResource motionVectors;
    FfxApiResource exposure;
    FfxApiResource reactive;
    FfxApiResource transparencyAndComposition;
    FfxApiResource output;
    float jitterOffsetX;
    float jitterOffsetY;
    float motionVectorScaleX;
    float motionVectorScaleY;
    std::uint32_t renderW;
    std::uint32_t renderH;
    std::uint32_t upscaleW;
    std::uint32_t upscaleH;
    bool enableSharpening;
    float sharpness;
    float frameTimeDelta;
    float preExposure;
    bool reset;
    float cameraNear;
    float cameraFar;
    float cameraFovVertical;
    float viewSpaceToMeters;
    std::uint32_t flags;
};

struct AllocTracker {
    std::atomic<int> allocs{0};
    std::atomic<int> deallocs{0};
};
void* TestAlloc(void* user, std::uint64_t sz) {
    static_cast<AllocTracker*>(user)->allocs.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(static_cast<std::size_t>(sz));
}
void TestFree(void* user, void* p) {
    static_cast<AllocTracker*>(user)->deallocs.fetch_add(1, std::memory_order_relaxed);
    std::free(p);
}

bool ExecAndWait(ID3D12Device* nat_dev, void* q_raw, void* cl_raw) {
    using CloseFn = HRESULT(WINAPI*)(void*);
    using ExecFn = void(WINAPI*)(void*, UINT, void* const*);
    using SigFn = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);
    if (FAILED(VtblCall<CloseFn>(cl_raw, 0x48)(cl_raw))) return false;
    void* lists[1] = {cl_raw};
    VtblCall<ExecFn>(q_raw, 0x50)(q_raw, 1u, lists);

    ID3D12Fence* fence = nullptr;
    if (FAILED(nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) return false;
    static std::atomic<UINT64> seq{1};
    const UINT64 v = seq.fetch_add(1, std::memory_order_relaxed);
    bool completed = SUCCEEDED(VtblCall<SigFn>(q_raw, 0x80)(q_raw, fence, v));
    if (completed && fence->GetCompletedValue() < v) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        completed = ev && SUCCEEDED(fence->SetEventOnCompletion(v, ev)) && WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0;
        if (ev) CloseHandle(ev);
    }
    completed = completed && fence->GetCompletedValue() == v && SUCCEEDED(nat_dev->GetDeviceRemovedReason());
    fence->Release();
    return completed;
}

} // namespace

int main() {
    xsx::SetLogConsoleEnabled(false);

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        std::fprintf(stderr, "[FAIL] D3D12XboxCreateDevice failed\n");
        return 1;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    VtblCall<QiFn>(dev_raw, 0x00)(dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? diag->GetNativeDevice() : nullptr;

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    void* q_raw = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    void* cl_raw = nullptr;
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**);
    VtblCall<CreateQFn>(dev_raw, 0x40)(dev_raw, &qd, xsx::d3d::kIidID3D12CommandQueue, &q_raw);
    VtblCall<CreateAllocFn>(dev_raw, 0x48)(dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    VtblCall<CreateClFn>(dev_raw, 0x60)(dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl_raw);

    // ------------------------------------------------------------------------
    // 1. XboxBvhBuilder Test (24-B Objekt, CreatePlacedResourceX xbox_va, BLAS Build/Batch/Copy/Rehydrate)
    // ------------------------------------------------------------------------
    HMODULE bvh_dll = LoadLibraryW(L"XboxBvhBuilder.dll");
    if (!bvh_dll) {
        std::fprintf(stderr, "[FAIL] Could not load XboxBvhBuilder.dll\n");
        return 1;
    }
    using CtorFn = void*(WINAPI*)(void*, void*, bool);
    using DtorFn = void(WINAPI*)(void*);
    using GetPrebuildFn = void(WINAPI*)(void*, const void*, const void*, void*);
    using BuildFn = void(WINAPI*)(void*, void*, const void*, unsigned int, const void*);
    using BuildBatched2Fn = void(WINAPI*)(void*, void*, unsigned int, const void*);
    using CopyFn = void(WINAPI*)(void*, void*, std::uint64_t, std::uint64_t, int);
    using ValidateFn = HRESULT(WINAPI*)(void*, const void*);
    using RehydrateBatchFn = HRESULT(WINAPI*)(void*, void*, unsigned int, const void*, const std::uint64_t*);
    using Set64Fn = void(WINAPI*)(void*, bool);

    auto pCtor = reinterpret_cast<CtorFn>(GetProcAddress(bvh_dll, "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z"));
    auto pDtor = reinterpret_cast<DtorFn>(GetProcAddress(bvh_dll, "??1XboxBvhBuilder@@QEAA@XZ"));
    auto pPrebuild = reinterpret_cast<GetPrebuildFn>(GetProcAddress(bvh_dll, "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z"));
    auto pBuild = reinterpret_cast<BuildFn>(GetProcAddress(bvh_dll, "?BuildRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@IPEBUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC@@@Z"));
    auto pBatch2 = reinterpret_cast<BuildBatched2Fn>(GetProcAddress(bvh_dll, "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z"));
    auto pCopy = reinterpret_cast<CopyFn>(GetProcAddress(bvh_dll, "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z"));
    auto pVal = reinterpret_cast<ValidateFn>(GetProcAddress(bvh_dll, "?ValidateRehydrateAccelerationStructureBuildDesc@XboxBvhBuilder@@QEAAJPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z"));
    auto pRehyd = reinterpret_cast<RehydrateBatchFn>(GetProcAddress(bvh_dll, "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z"));
    auto pSet64 = reinterpret_cast<Set64Fn>(GetProcAddress(bvh_dll, "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z"));

    alignas(16) std::uint8_t bvh_storage[24]{};
    pCtor(bvh_storage, dev_raw, false);
    pSet64(bvh_storage, true);

    using CreatePlacedXFn = HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*, REFIID, void**);
    auto pPlacedX = VtblCall<CreatePlacedXFn>(dev_raw, 0x428);

    D3D12_RESOURCE_DESC1 vb_desc{};
    vb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    vb_desc.Width = 4096;
    vb_desc.Height = 1;
    vb_desc.DepthOrArraySize = 1;
    vb_desc.MipLevels = 1;
    vb_desc.SampleDesc = {1, 0};
    vb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    void* vb_res = nullptr;
    constexpr std::uint64_t kVbXboxVa = 0x300000000ULL;
    pPlacedX(dev_raw, kVbXboxVa, &vb_desc, 0, nullptr, xsx::d3d::kIidID3D12Resource, &vb_res);
    {
        ID3D12Resource* nat_vb = diag->UnwrapResourceNative(vb_res);
        void* m = nullptr;
        const float tri[9] = {0.0f, 1.0f, 0.0f, 1.0f, -1.0f, 0.0f, -1.0f, -1.0f, 0.0f};
        if (nat_vb && SUCCEEDED(nat_vb->Map(0, nullptr, &m)) && m) {
            std::memcpy(m, tri, sizeof(tri));
            nat_vb->Unmap(0, nullptr);
        }
    }

    D3D12_RAYTRACING_GEOMETRY_DESC geom{};
    geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geom.Triangles.VertexCount = 3;
    geom.Triangles.VertexBuffer.StartAddress = kVbXboxVa;
    geom.Triangles.VertexBuffer.StrideInBytes = 12;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.NumDescs = 1;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = &geom;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pb_info{};
    pPrebuild(bvh_storage, &inputs, nullptr, &pb_info);
    if (pb_info.ResultDataMaxSizeInBytes == 0ULL || pb_info.ScratchDataSizeInBytes == 0ULL) {
        std::fprintf(stderr, "[FAIL] XboxBvhBuilder PrebuildInfo returned zero size\n");
        return 1;
    }

    D3D12_RESOURCE_DESC1 uav_desc = vb_desc;
    uav_desc.Width = (std::max<UINT64>)(65536ULL, pb_info.ResultDataMaxSizeInBytes + pb_info.ScratchDataSizeInBytes);
    uav_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* blas_res = nullptr;
    void* scratch_res = nullptr;
    void* copy_res = nullptr;
    constexpr std::uint64_t kBlasVa = 0x310000000ULL;
    constexpr std::uint64_t kScratchVa = 0x320000000ULL;
    constexpr std::uint64_t kCopyVa = 0x330000000ULL;
    pPlacedX(dev_raw, kBlasVa, &uav_desc, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, xsx::d3d::kIidID3D12Resource, &blas_res);
    pPlacedX(dev_raw, kScratchVa, &uav_desc, 0, nullptr, xsx::d3d::kIidID3D12Resource, &scratch_res);
    pPlacedX(dev_raw, kCopyVa, &uav_desc, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, xsx::d3d::kIidID3D12Resource, &copy_res);

    if (diag->TranslateGpuVirtualAddress(kVbXboxVa) == kVbXboxVa ||
        diag->TranslateGpuVirtualAddress(kBlasVa) == 0ULL) {
        std::fprintf(stderr, "[FAIL] xbox_va GPU VA registry translation failed\n");
        return 1;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
    build_desc.DestAccelerationStructureData = kBlasVa;
    build_desc.Inputs = inputs;
    build_desc.ScratchAccelerationStructureData = kScratchVa;

    if (FAILED(pVal(bvh_storage, &build_desc)) || SUCCEEDED(pVal(bvh_storage, nullptr))) {
        std::fprintf(stderr, "[FAIL] ValidateRehydrateAccelerationStructureBuildDesc check failed\n");
        return 1;
    }

    pBuild(bvh_storage, cl_raw, &build_desc, 0u, nullptr);
    XboxBatchedBvhDesc2 bdesc2{};
    bdesc2.build_desc = build_desc;
    const D3D12_RAYTRACING_GEOMETRY_DESC* geometry_pointer = &geom;
    bdesc2.build_desc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS;
    bdesc2.build_desc.Inputs.ppGeometryDescs = &geometry_pointer;
    pBatch2(bvh_storage, cl_raw, 1u, &bdesc2);
    pCopy(bvh_storage, cl_raw, kCopyVa, kBlasVa, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    if (FAILED(pRehyd(bvh_storage, cl_raw, 1u, &build_desc, nullptr))) {
        std::fprintf(stderr, "[FAIL] RehydrateRaytracingAccelerationStructureBatched2X failed\n");
        return 1;
    }
    if (!ExecAndWait(nat_dev, q_raw, cl_raw)) {
        std::fprintf(stderr, "[FAIL] DXR GPU command execution failed\n");
        return 1;
    }
    std::printf("[PASS] XboxBvhBuilder DXR 1.1 BLAS + Batched2X + Copy + Rehydrate (xbox_va translated) passed\n");

    // ------------------------------------------------------------------------
    // 2. FidelityFX Loader Test (2-Arg Configure, Query + Halton, GPU Compute Upscale 32x32->64x64)
    // ------------------------------------------------------------------------
    HMODULE ffx_dll = LoadLibraryW(L"amd_fidelityfx_loader_xbox.dll");
    if (!ffx_dll) {
        std::fprintf(stderr, "[FAIL] Could not load amd_fidelityfx_loader_xbox.dll\n");
        return 1;
    }
    using FfxConfigFn = std::uint32_t(*)(void**, const void*);
    using FfxCreateFn = std::uint32_t(*)(void**, void*, const void*);
    using FfxDestroyFn = std::uint32_t(*)(void**, const void*);
    using FfxDispatchFn = std::uint32_t(*)(void**, const void*);
    using FfxQueryFn = std::uint32_t(*)(void**, void*);

    auto pFfxCfg = reinterpret_cast<FfxConfigFn>(GetProcAddress(ffx_dll, "ffxConfigure"));
    auto pFfxCreate = reinterpret_cast<FfxCreateFn>(GetProcAddress(ffx_dll, "ffxCreateContext"));
    auto pFfxDestroy = reinterpret_cast<FfxDestroyFn>(GetProcAddress(ffx_dll, "ffxDestroyContext"));
    auto pFfxDispatch = reinterpret_cast<FfxDispatchFn>(GetProcAddress(ffx_dll, "ffxDispatch"));
    auto pFfxQuery = reinterpret_cast<FfxQueryFn>(GetProcAddress(ffx_dll, "ffxQuery"));

    std::uint64_t ver_cnt = 1, ver_id = 0;
    const char* ver_nm = nullptr;
    FfxQueryGetVersionsDesc qver{{0x4ULL, nullptr}, 0x00010000ULL, dev_raw, &ver_cnt, &ver_id, &ver_nm};
    float jx = 0.0f, jy = 0.0f;
    FfxQueryJitterOffsetDesc qjit{{0x00010004ULL, nullptr}, 0, 8, &jx, &jy};
    if (!pFfxQuery || pFfxQuery(nullptr, &qver) != 0u || ver_id == 0ULL ||
        pFfxQuery(nullptr, &qjit) != 0u || jx == 0.5f) {
        std::fprintf(stderr, "[FAIL] ffxQuery version/Halton jitter check failed\n");
        return 1;
    }

    AllocTracker tracker{};
    FfxAllocationCallbacks alloc_cb{&tracker, &TestAlloc, &TestFree};
    FfxCreateBackendDx12Desc be_desc{{0x00000002ULL, nullptr}, dev_raw};
    FfxCreateContextUpscaleDesc up_desc{{0x00010000ULL, &be_desc.header}, 0u, 32, 32, 64, 64, nullptr};
    void* ffx_ctx = nullptr;
    if (pFfxCreate(&ffx_ctx, &up_desc, &alloc_cb) != 0u || !ffx_ctx) {
        std::fprintf(stderr, "[FAIL] ffxCreateContext failed\n");
        return 1;
    }
    float sharp_val = 0.8f;
    FfxConfigureKeyValueDesc kv_cfg{{0x00010002ULL, nullptr}, 0ULL, 0ULL, &sharp_val};
    if (pFfxCfg(&ffx_ctx, &kv_cfg) != 0u) {
        std::fprintf(stderr, "[FAIL] 2-arg ffxConfigure failed\n");
        return 1;
    }

    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_HEAP_PROPERTIES hp_up{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};

    D3D12_RESOURCE_DESC in_td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 32, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC out_td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC up_bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 32ULL * 256ULL, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC rb_bd = up_bd;
    rb_bd.Width = 64ULL * 256ULL;

    ID3D12Resource *in_tex = nullptr, *out_tex = nullptr, *up_buf = nullptr, *rb_buf = nullptr;
    nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &in_td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&in_tex));
    nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &out_td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out_tex));
    nat_dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &up_bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up_buf));
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rb_bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_buf));

    {
        std::uint8_t* p = nullptr;
        up_buf->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 32; ++x) {
                p[y * 256 + x * 4 + 0] = 64u;
                p[y * 256 + x * 4 + 1] = 160u;
                p[y * 256 + x * 4 + 2] = 224u;
                p[y * 256 + x * 4 + 3] = 255u;
            }
        }
        up_buf->Unmap(0, nullptr);
    }

    alloc->Reset();
    VtblCall<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cl_raw, 0x50)(cl_raw, alloc, nullptr);
    ID3D12GraphicsCommandList* nat_cl = diag->UnwrapCommandListNative(cl_raw);

    D3D12_TEXTURE_COPY_LOCATION dloc{in_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION sloc{up_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    sloc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 256};
    nat_cl->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);

    D3D12_RESOURCE_BARRIER b_in{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
    b_in.Transition = {in_tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    nat_cl->ResourceBarrier(1, &b_in);

    FfxDispatchUpscaleDesc disp{};
    disp.header = {0x00010000ULL, nullptr};
    disp.commandList = cl_raw;
    disp.color.resource = in_tex;
    disp.output.resource = out_tex;
    disp.renderW = 32; disp.renderH = 32;
    disp.upscaleW = 64; disp.upscaleH = 64;
    disp.enableSharpening = true;
    disp.sharpness = 0.8f;

    if (pFfxDispatch(&ffx_ctx, &disp) != 0u) {
        std::fprintf(stderr, "[FAIL] ffxDispatch failed\n");
        return 1;
    }

    D3D12_RESOURCE_BARRIER b_out{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE, {}};
    b_out.Transition = {out_tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    nat_cl->ResourceBarrier(1, &b_out);
    D3D12_TEXTURE_COPY_LOCATION rbdst{rb_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rbdst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256};
    D3D12_TEXTURE_COPY_LOCATION rbsrc{out_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    nat_cl->CopyTextureRegion(&rbdst, 0, 0, 0, &rbsrc, nullptr);

    if (!ExecAndWait(nat_dev, q_raw, cl_raw)) {
        std::fprintf(stderr, "[FAIL] FidelityFX GPU compute execution failed\n");
        return 1;
    }

    // ------------------------------------------------------------------------
    // 3. Extended GPU Features (VRS Tier 2 + Mesh Shading + Sampler Feedback)
    // ------------------------------------------------------------------------
    alloc->Reset();
    VtblCall<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cl_raw, 0x50)(cl_raw, alloc, nullptr);

    using VrsRateFn = void(WINAPI*)(void*, D3D12_SHADING_RATE, const D3D12_SHADING_RATE_COMBINER*);
    using VrsImgFn = void(WINAPI*)(void*, void*);
    using MeshFn = void(WINAPI*)(void*, UINT, UINT, UINT);
    VtblCall<VrsRateFn>(cl_raw, 0x3F0)(cl_raw, D3D12_SHADING_RATE_2X2, nullptr);
    VtblCall<VrsImgFn>(cl_raw, 0x3F8)(cl_raw, nullptr);

    // Sampler Feedback UAV erzeugen
    D3D12_DESCRIPTOR_HEAP_DESC uav_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* sf_heap = nullptr;
    nat_dev->CreateDescriptorHeap(&uav_hd, IID_PPV_ARGS(&sf_heap));
    // Scarlett CreateSamplerFeedbackUnorderedAccessViewX passes an optional view description before the destination.
    using CreateSfFn = void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, std::uint64_t);
    VtblCall<CreateSfFn>(dev_raw, 0x378)(dev_raw, in_tex, scratch_res, nullptr,
                                         static_cast<std::uint64_t>(sf_heap->GetCPUDescriptorHandleForHeapStart().ptr));

    // Mesh Shading ueber +0x2B0 Stream PSO (DXBC/PSV0 Stage=13 MS + Stage=0 PS) falls Hardware Mesh Tier 1
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
    void* mesh_pso = nullptr;
    ID3D12RootSignature* mesh_rs = nullptr;
    ID3D12Resource* mesh_rtv_tex = nullptr;
    ID3D12DescriptorHeap* mesh_rtv_heap = nullptr;
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof(opts7))) &&
        opts7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1) {
        auto make_min_dxbc = [](std::uint8_t psv_stage) {
            std::vector<std::uint8_t> d(36u + 8u + 4u + 0x34u + 4u, 0u);
            std::memcpy(d.data(), "DXBC", 4u);
            const std::uint32_t tot = static_cast<std::uint32_t>(d.size());
            const std::uint32_t one = 1u;
            const std::uint32_t psv_off = 36u;
            std::memcpy(d.data() + 20u, &one, 4u);
            std::memcpy(d.data() + 24u, &tot, 4u);
            std::memcpy(d.data() + 28u, &one, 4u);
            std::memcpy(d.data() + 32u, &psv_off, 4u);
            std::memcpy(d.data() + 36u, "PSV0", 4u);
            const std::uint32_t psv_sz = 4u + 0x34u + 4u;
            const std::uint32_t info_sz = 0x34u;
            std::memcpy(d.data() + 40u, &psv_sz, 4u);
            std::memcpy(d.data() + 44u, &info_sz, 4u);
            d[48u + 24u] = psv_stage;
            return d;
        };
        D3D12_ROOT_SIGNATURE_DESC rs_empty{};
        HMODULE h_d3d12 = GetModuleHandleW(L"d3d12.dll");
        using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        auto p_ser = h_d3d12 ? reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle)) : nullptr;
        ID3DBlob* rs_blob = nullptr;
        if (p_ser && SUCCEEDED(p_ser(&rs_empty, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr)) && rs_blob) {
            nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&mesh_rs));
            rs_blob->Release();
        }
        D3D12_RESOURCE_DESC rtv_td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 64, 1, 1,
                                   DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &rtv_td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&mesh_rtv_tex));
        nat_dev->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&mesh_rtv_heap));
        if (mesh_rtv_tex && mesh_rtv_heap) {
            nat_dev->CreateRenderTargetView(mesh_rtv_tex, nullptr, mesh_rtv_heap->GetCPUDescriptorHandleForHeapStart());
        }

        const auto ms_blob = make_min_dxbc(13u);
        const auto ps_blob = make_min_dxbc(0u);
        struct alignas(void*) TokRs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; ID3D12RootSignature* rs; };
        struct alignas(void*) TokBc { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; D3D12_SHADER_BYTECODE b; };
        struct alignas(void*) TokRt { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; D3D12_RT_FORMAT_ARRAY r; };
        struct MeshStream { TokRs rs; TokBc ms; TokBc ps; TokRt rtv; } mstr{};
        mstr.rs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, mesh_rs};
        mstr.ms = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, {ms_blob.data(), ms_blob.size()}};
        mstr.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {ps_blob.data(), ps_blob.size()}};
        mstr.rtv.t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
        mstr.rtv.r.NumRenderTargets = 1;
        mstr.rtv.r.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(mstr), &mstr};
        using CreateStreamPsoFn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
        const HRESULT pso_hr = VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(dev_raw, &sdesc, xsx::d3d::kIidID3D12PipelineState, &mesh_pso);
        if (FAILED(pso_hr) || !mesh_pso || !mesh_rs || !mesh_rtv_tex || !mesh_rtv_heap) {
            std::fprintf(stderr, "[FAIL] Mesh Pipeline/RTV setup failed (hr=0x%08X)\n", static_cast<unsigned>(pso_hr));
            return 1;
        }
        D3D12_VIEWPORT vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, 64, 64};
        nat_cl->SetGraphicsRootSignature(mesh_rs);
        nat_cl->RSSetViewports(1, &vp);
        nat_cl->RSSetScissorRects(1, &sc);
        const auto rtv_cpu = mesh_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        nat_cl->OMSetRenderTargets(1, &rtv_cpu, FALSE, nullptr);
        VtblCall<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, mesh_pso);
        VtblCall<MeshFn>(cl_raw, 0x408)(cl_raw, 1u, 1u, 1u);
    } else {
        VtblCall<MeshFn>(cl_raw, 0x408)(cl_raw, 1u, 1u, 1u);
    }

    if (!ExecAndWait(nat_dev, q_raw, cl_raw)) {
        std::fprintf(stderr, "[FAIL] Extended GPU Features execution failed (removed=0x%08X)\n",
                     static_cast<unsigned>(nat_dev->GetDeviceRemovedReason()));
        return 1;
    }
    if (mesh_pso) VtblCall<ULONG(WINAPI*)(void*)>(mesh_pso, 0x10)(mesh_pso);
    if (mesh_rtv_heap) mesh_rtv_heap->Release();
    if (mesh_rtv_tex) mesh_rtv_tex->Release();
    if (mesh_rs) mesh_rs->Release();

    std::uint8_t px[4]{};
    {
        void* rm = nullptr;
        rb_buf->Map(0, nullptr, &rm);
        std::memcpy(px, static_cast<const std::uint8_t*>(rm) + 32u * 256u + 32u * 4u, 4u);
        rb_buf->Unmap(0, nullptr);
    }

    pFfxDestroy(&ffx_ctx, &alloc_cb);
    if (tracker.allocs.load() == 0 || tracker.allocs.load() != tracker.deallocs.load()) {
        std::fprintf(stderr, "[FAIL] FidelityFX custom allocator mismatch (alloc=%d, dealloc=%d)\n",
                     tracker.allocs.load(), tracker.deallocs.load());
        return 1;
    }

    xsx::d3d::XsxD3D12Telemetry tel{};
    diag->GetTelemetry(&tel);

    pDtor(bvh_storage);
    using RelFn = ULONG(WINAPI*)(void*);
    VtblCall<RelFn>(copy_res, 0x10)(copy_res);
    VtblCall<RelFn>(scratch_res, 0x10)(scratch_res);
    VtblCall<RelFn>(blas_res, 0x10)(blas_res);
    VtblCall<RelFn>(vb_res, 0x10)(vb_res);
    sf_heap->Release();
    rb_buf->Release();
    up_buf->Release();
    out_tex->Release();
    in_tex->Release();
    VtblCall<RelFn>(cl_raw, 0x10)(cl_raw);
    VtblCall<RelFn>(q_raw, 0x10)(q_raw);
    alloc->Release();
    diag->Release();
    VtblCall<RelFn>(dev_raw, 0x10)(dev_raw);

    if (px[0] < 60 || px[0] > 68 || px[1] < 155 || px[1] > 165 || px[2] < 219 || px[2] > 229 || px[3] != 255) {
        std::fprintf(stderr, "[FAIL] FidelityFX GPU compute upscale output mismatch: RGBA(%u,%u,%u,%u)\n",
                     px[0], px[1], px[2], px[3]);
        return 1;
    }
    if (tel.dxr_build_calls < 2ULL || tel.vrs_calls < 2ULL || tel.mesh_dispatch_calls < 1ULL || tel.sampler_feedback_views < 1ULL) {
        std::fprintf(stderr, "[FAIL] Extended GPU telemetry mismatch (dxr=%llu, vrs=%llu, mesh=%llu, sf=%llu)\n",
                     tel.dxr_build_calls, tel.vrs_calls, tel.mesh_dispatch_calls, tel.sampler_feedback_views);
        return 1;
    }

    std::printf("[PASS] FidelityFX PC-FSR Compute Upscale 32x32->64x64: RGBA(%u,%u,%u,%u), version=%s\n",
                px[0], px[1], px[2], px[3], ver_nm ? ver_nm : "?");
    std::printf("[PASS] Extended GPU Features: dxr_builds=%llu, vrs=%llu, mesh=%llu, sampler_feedback=%llu, native_psos=%llu\n",
                tel.dxr_build_calls, tel.vrs_calls, tel.mesh_dispatch_calls, tel.sampler_feedback_views, tel.native_pso_count);
    std::fflush(stdout);
    FreeLibrary(ffx_dll);
    FreeLibrary(bvh_dll);
    return 0;
}
