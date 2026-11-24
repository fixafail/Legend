#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// Offizielle AMD FidelityFX API Rückgabecodes (verifiziert im Disassembly 0x180001170..0x180001540)
constexpr std::uint32_t kFfxApiOk = 0u;
constexpr std::uint32_t kFfxApiError = 1u;
constexpr std::uint32_t kFfxApiNoProvider = 4u;
constexpr std::uint32_t kFfxApiErrorParameter = 6u;

// Struktur-Header Typkonstanten (FFX API SDK 1.1)
constexpr std::uint64_t kFfxCreateBackendDx12 = 0x00000002ULL;
constexpr std::uint64_t kFfxCreateEffectUpscale = 0x00010000ULL;
constexpr std::uint64_t kFfxConfigureUpscaleKeyValue = 0x00010002ULL;
constexpr std::uint64_t kFfxQueryGetVersions = 0x00000004ULL;
constexpr std::uint64_t kFfxQueryUpscaleRatio = 0x00010001ULL;
constexpr std::uint64_t kFfxQueryRenderRes = 0x00010002ULL;
constexpr std::uint64_t kFfxQueryJitterPhaseCount = 0x00010003ULL;
constexpr std::uint64_t kFfxQueryJitterOffset = 0x00010004ULL;
constexpr std::uint64_t kFfxDispatchUpscale = 0x00010000ULL;

struct FfxApiHeader {
    std::uint64_t type;
    FfxApiHeader* pNext;
};

// Empirisch aus amd_fidelityfx_loader_xbox.dll @ 0x180001225: [rbx+0]=pUserData, [+8]=alloc, [+16]=dealloc
struct FfxAllocationCallbacks {
    void* pUserData;
    void* (*alloc)(void* pUserData, std::uint64_t size);
    void (*dealloc)(void* pUserData, void* ptr);
};

struct FfxApiDimensions2D {
    std::uint32_t width;
    std::uint32_t height;
};

struct FfxApiResourceDescription {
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
    FfxApiResourceDescription description;
    std::uint32_t state;
};

struct FfxCreateBackendDx12Desc {
    FfxApiHeader header;
    void* device;
};

struct FfxCreateContextUpscaleDesc {
    FfxApiHeader header;
    std::uint32_t flags;
    FfxApiDimensions2D maxRenderSize;
    FfxApiDimensions2D maxUpscaleSize;
    void* fpMessage;
};

struct FfxConfigureKeyValueDesc {
    FfxApiHeader header;
    std::uint64_t key;
    std::uint64_t u64;
    void* ptr;
};

struct FfxQueryGetVersionsDesc {
    FfxApiHeader header;
    std::uint64_t createDescType;
    void* device;
    std::uint64_t* outputCount;
    std::uint64_t* versionIds;
    const char** versionNames;
};

struct FfxQueryUpscaleRatioDesc {
    FfxApiHeader header;
    std::uint32_t qualityMode;
    float* pOutHorizontalScale;
    float* pOutVerticalScale;
};

struct FfxQueryRenderResDesc {
    FfxApiHeader header;
    std::uint32_t displayWidth;
    std::uint32_t displayHeight;
    std::uint32_t qualityMode;
    std::uint32_t* pOutRenderWidth;
    std::uint32_t* pOutRenderHeight;
};

struct FfxQueryJitterPhaseDesc {
    FfxApiHeader header;
    std::uint32_t renderWidth;
    std::uint32_t displayWidth;
    std::int32_t* pOutPhaseCount;
};

struct FfxQueryJitterOffsetDesc {
    FfxApiHeader header;
    std::int32_t index;
    std::int32_t phaseCount;
    float* pOutX;
    float* pOutY;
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
    FfxApiDimensions2D renderSize;
    FfxApiDimensions2D upscaleSize;
    bool enableSharpening;
    float sharpness;
    float frameTimeDelta;
    float preExposure;
    bool reset;
    float cameraNear;
    float cameraFar;
    float cameraFovAngleVertical;
    float viewSpaceToMetersFactor;
    std::uint32_t flags;
};

const char* kFsrUpscaleCs = R"(
cbuffer FsrParams : register(b0) {
    uint4 dims;      // renderW, renderH, outW, outH
    float4 tuning;   // jitterX, jitterY, sharpness, flags
};
Texture2D<float4> g_color : register(t0);
RWTexture2D<float4> g_output : register(u0);
SamplerState g_samp : register(s0);

[numthreads(8, 8, 1)]
void FsrUpscaleMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= dims.z || dtid.y >= dims.w) return;
    float2 uv = (float2(dtid.xy) + 0.5f) / float2(dims.zw);
    float2 texel = 1.0f / max(float2(dims.xy), float2(1.0f, 1.0f));
    float3 c = g_color.SampleLevel(g_samp, uv, 0.0f).rgb;
    float3 n = g_color.SampleLevel(g_samp, uv + float2(0.0f, -texel.y), 0.0f).rgb;
    float3 s = g_color.SampleLevel(g_samp, uv + float2(0.0f,  texel.y), 0.0f).rgb;
    float3 e = g_color.SampleLevel(g_samp, uv + float2( texel.x, 0.0f), 0.0f).rgb;
    float3 w = g_color.SampleLevel(g_samp, uv + float2(-texel.x, 0.0f), 0.0f).rgb;
    float3 avg = 0.25f * (n + s + e + w);
    float3 sharp = saturate(c + (c - avg) * clamp(tuning.z, 0.0f, 1.0f) * 0.5f);
    g_output[dtid.xy] = float4(sharp, 1.0f);
}
)";

struct FfxContextImpl {
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    ID3D12Device* nat_dev = nullptr;
    ID3D12RootSignature* root_sig = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    UINT incr_size = 32;
    UINT next_slot = 0;
    std::mutex mutex;
    std::uint32_t max_render_w = 1920;
    std::uint32_t max_render_h = 1080;
    std::uint32_t max_out_w = 3840;
    std::uint32_t max_out_h = 2160;
    float global_rcas_sharpness = 0.5f;
    std::atomic<std::uint64_t> dispatch_count{0};
};

float QualityRatioForMode(std::uint32_t mode) noexcept {
    switch (mode) {
        case 0: return 1.0f;   // NativeAA
        case 1: return 1.5f;   // Quality
        case 2: return 1.7f;   // Balanced
        case 3: return 2.0f;   // Performance
        case 4: return 3.0f;   // UltraPerformance
        default: return 1.5f;
    }
}

float Halton(std::int32_t index, std::int32_t base) noexcept {
    float f = 1.0f;
    float r = 0.0f;
    std::int32_t i = index;
    while (i > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

bool InitializeDx12Upscaler(FfxContextImpl* ctx, void* raw_dev) noexcept {
    if (!ctx || !raw_dev) return false;
    auto* unk = static_cast<IUnknown*>(raw_dev);
    if (SUCCEEDED(unk->QueryInterface(xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&ctx->diag))) && ctx->diag) {
        ctx->nat_dev = ctx->diag->GetNativeDevice();
        if (ctx->nat_dev) ctx->nat_dev->AddRef();
    } else {
        (void)unk->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&ctx->nat_dev));
    }
    if (!ctx->nat_dev) return false;

    HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE h_comp = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h_d3d12 || !h_comp) return false;

    auto p_compile = reinterpret_cast<pD3DCompile>(GetProcAddress(h_comp, "D3DCompile"));
    using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto p_ser = reinterpret_cast<PfnSer>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
    if (!p_compile || !p_ser) return false;

    ID3DBlob* cs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = p_compile(kFsrUpscaleCs, std::strlen(kFsrUpscaleCs), "fsr_upscale.hlsl", nullptr, nullptr,
                           "FsrUpscaleMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &err_blob);
    if (err_blob) err_blob->Release();
    if (FAILED(hr) || !cs_blob) {
        if (cs_blob) cs_blob->Release();
        return false;
    }

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 8};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rs_blob = nullptr;
    hr = p_ser(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
    if (SUCCEEDED(hr) && rs_blob) {
        hr = ctx->nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                               IID_PPV_ARGS(&ctx->root_sig));
    }
    if (rs_blob) rs_blob->Release();

    if (SUCCEEDED(hr) && ctx->root_sig) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = ctx->root_sig;
        pso_desc.CS = {cs_blob->GetBufferPointer(), cs_blob->GetBufferSize()};
        hr = ctx->nat_dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&ctx->pso));
    }
    cs_blob->Release();

    if (SUCCEEDED(hr)) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        hr = ctx->nat_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&ctx->heap));
        ctx->incr_size = ctx->nat_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    return SUCCEEDED(hr) && ctx->pso && ctx->heap;
}

void ReleaseContextImpl(FfxContextImpl* ctx) noexcept {
    if (!ctx) return;
    if (ctx->heap) ctx->heap->Release();
    if (ctx->pso) ctx->pso->Release();
    if (ctx->root_sig) ctx->root_sig->Release();
    if (ctx->nat_dev) ctx->nat_dev->Release();
    if (ctx->diag) ctx->diag->Release();
    ctx->~FfxContextImpl();
}

} // namespace

extern "C" {

// Empirisch korrigierte 2-Parameter-Signatur aus amd_fidelityfx_loader_xbox.dll @ 0x180001310
std::uint32_t ffxConfigure(void** context, const void* desc) {
    if (!desc) return kFfxApiErrorParameter;
    const auto* hdr = static_cast<const FfxApiHeader*>(desc);
    if (hdr->type == kFfxConfigureUpscaleKeyValue && context && *context) {
        auto* ctx = static_cast<FfxContextImpl*>(*context);
        const auto* kv = static_cast<const FfxConfigureKeyValueDesc*>(desc);
        if (kv->key == 0ULL && kv->ptr) {
            ctx->global_rcas_sharpness = *static_cast<const float*>(kv->ptr);
        }
        return kFfxApiOk;
    }
    return kFfxApiOk;
}

std::uint32_t ffxCreateContext(void** context, void* desc, const void* mem_cb) {
    if (!context || !desc) return kFfxApiErrorParameter;
    *context = nullptr;

    void* backend_dev = nullptr;
    std::uint32_t render_w = 1920, render_h = 1080, out_w = 3840, out_h = 2160;
    bool has_effect = false;

    for (const auto* cur = static_cast<const FfxApiHeader*>(desc); cur; cur = cur->pNext) {
        if ((cur->type & 0x00FF0000ULL) == kFfxCreateEffectUpscale || cur->type == kFfxCreateEffectUpscale) {
            has_effect = true;
            const auto* up = reinterpret_cast<const FfxCreateContextUpscaleDesc*>(cur);
            if (up->maxRenderSize.width > 0u) render_w = up->maxRenderSize.width;
            if (up->maxRenderSize.height > 0u) render_h = up->maxRenderSize.height;
            if (up->maxUpscaleSize.width > 0u) out_w = up->maxUpscaleSize.width;
            if (up->maxUpscaleSize.height > 0u) out_h = up->maxUpscaleSize.height;
        } else if (cur->type == kFfxCreateBackendDx12) {
            const auto* be = reinterpret_cast<const FfxCreateBackendDx12Desc*>(cur);
            backend_dev = be->device;
        }
    }

    if (!has_effect && !backend_dev) {
        return kFfxApiNoProvider;
    }

    const auto* cb = static_cast<const FfxAllocationCallbacks*>(mem_cb);
    void* mem = (cb && cb->alloc) ? cb->alloc(cb->pUserData, sizeof(FfxContextImpl))
                                  : std::malloc(sizeof(FfxContextImpl));
    if (!mem) return kFfxApiError;

    auto* ctx = new (mem) FfxContextImpl();
    ctx->max_render_w = render_w;
    ctx->max_render_h = render_h;
    ctx->max_out_w = out_w;
    ctx->max_out_h = out_h;

    if (backend_dev && !InitializeDx12Upscaler(ctx, backend_dev)) {
        ReleaseContextImpl(ctx);
        if (cb && cb->dealloc) cb->dealloc(cb->pUserData, mem);
        else std::free(mem);
        return kFfxApiError;
    }

    *context = ctx;
    XSX_LOG_INFO("amd_fidelityfx_loader_xbox.dll",
                 "FfxContext erstellt (max=" + std::to_string(out_w) + "x" + std::to_string(out_h) + ")");
    return kFfxApiOk;
}

std::uint32_t ffxDestroyContext(void** context, const void* mem_cb) {
    if (!context || !*context) return kFfxApiErrorParameter;
    void* raw = *context;
    *context = nullptr;
    auto* ctx = static_cast<FfxContextImpl*>(raw);
    ReleaseContextImpl(ctx);

    const auto* cb = static_cast<const FfxAllocationCallbacks*>(mem_cb);
    if (cb && cb->dealloc) cb->dealloc(cb->pUserData, raw);
    else std::free(raw);
    return kFfxApiOk;
}

std::uint32_t ffxDispatch(void** context, const void* desc) {
    if (!context || !*context || !desc) return kFfxApiErrorParameter;
    auto* ctx = static_cast<FfxContextImpl*>(*context);
    const auto* hdr = static_cast<const FfxApiHeader*>(desc);
    if ((hdr->type & 0x00FF0000ULL) != kFfxDispatchUpscale && hdr->type != kFfxDispatchUpscale) {
        return kFfxApiOk;
    }

    const auto* d = static_cast<const FfxDispatchUpscaleDesc*>(desc);
    ctx->dispatch_count.fetch_add(1, std::memory_order_relaxed);
    if (!d->commandList || !ctx->nat_dev || !ctx->pso || !ctx->root_sig || !ctx->heap) {
        return kFfxApiErrorParameter;
    }

    ID3D12GraphicsCommandList* nat_cl = ctx->diag
                                            ? ctx->diag->UnwrapCommandListNative(d->commandList)
                                            : static_cast<ID3D12GraphicsCommandList*>(d->commandList);
    ID3D12Resource* color_res = ctx->diag ? ctx->diag->UnwrapResourceNative(d->color.resource)
                                          : static_cast<ID3D12Resource*>(d->color.resource);
    ID3D12Resource* out_res = ctx->diag ? ctx->diag->UnwrapResourceNative(d->output.resource)
                                        : static_cast<ID3D12Resource*>(d->output.resource);
    if (!nat_cl || !color_res || !out_res) return kFfxApiErrorParameter;

    const D3D12_RESOURCE_DESC cdesc = color_res->GetDesc();
    const D3D12_RESOURCE_DESC odesc = out_res->GetDesc();
    const std::uint32_t rw = d->renderSize.width ? d->renderSize.width : static_cast<std::uint32_t>(cdesc.Width);
    const std::uint32_t rh = d->renderSize.height ? d->renderSize.height : cdesc.Height;
    const std::uint32_t ow = d->upscaleSize.width ? d->upscaleSize.width : static_cast<std::uint32_t>(odesc.Width);
    const std::uint32_t oh = d->upscaleSize.height ? d->upscaleSize.height : odesc.Height;

    UINT pair_idx = 0;
    {
        std::lock_guard<std::mutex> lock(ctx->mutex);
        pair_idx = ctx->next_slot;
        ctx->next_slot = (ctx->next_slot + 1u) % 64u;
    }
    const UINT base_desc = pair_idx * 2u;
    auto cpu_h = ctx->heap->GetCPUDescriptorHandleForHeapStart();
    cpu_h.ptr += static_cast<SIZE_T>(base_desc) * ctx->incr_size;
    auto gpu_h = ctx->heap->GetGPUDescriptorHandleForHeapStart();
    gpu_h.ptr += static_cast<UINT64>(base_desc) * ctx->incr_size;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = cdesc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ctx->nat_dev->CreateShaderResourceView(color_res, &srv, cpu_h);

    auto uav_cpu = cpu_h;
    uav_cpu.ptr += ctx->incr_size;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = odesc.Format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ctx->nat_dev->CreateUnorderedAccessView(out_res, nullptr, &uav, uav_cpu);

    struct FsrConsts {
        std::uint32_t dims[4];
        float tuning[4];
    } consts{{rw, rh, ow, oh},
             {d->jitterOffsetX, d->jitterOffsetY,
              d->enableSharpening ? d->sharpness : ctx->global_rcas_sharpness,
              static_cast<float>(d->flags)}};

    ID3D12DescriptorHeap* heaps[1] = {ctx->heap};
    nat_cl->SetDescriptorHeaps(1, heaps);
    nat_cl->SetComputeRootSignature(ctx->root_sig);
    nat_cl->SetPipelineState(ctx->pso);
    nat_cl->SetComputeRoot32BitConstants(0, 8, &consts, 0);
    nat_cl->SetComputeRootDescriptorTable(1, gpu_h);
    nat_cl->Dispatch((ow + 7u) / 8u, (oh + 7u) / 8u, 1u);
    return kFfxApiOk;
}

std::uint32_t ffxQuery(void** /*context*/, void* desc) {
    if (!desc) return kFfxApiErrorParameter;
    const auto* hdr = static_cast<const FfxApiHeader*>(desc);
    if (hdr->type == kFfxQueryGetVersions) {
        auto* q = static_cast<FfxQueryGetVersionsDesc*>(desc);
        if (!q->outputCount) return kFfxApiErrorParameter;
        const std::uint64_t cap = *q->outputCount;
        *q->outputCount = 1ULL;
        if (cap >= 1ULL && q->versionIds) q->versionIds[0] = 0x000300010000ULL;
        if (cap >= 1ULL && q->versionNames) q->versionNames[0] = "3.1.0-xsx-pc";
        return kFfxApiOk;
    }
    if (hdr->type == kFfxQueryUpscaleRatio) {
        auto* q = static_cast<FfxQueryUpscaleRatioDesc*>(desc);
        const float r = QualityRatioForMode(q->qualityMode);
        if (q->pOutHorizontalScale) *q->pOutHorizontalScale = r;
        if (q->pOutVerticalScale) *q->pOutVerticalScale = r;
        return kFfxApiOk;
    }
    if (hdr->type == kFfxQueryRenderRes) {
        auto* q = static_cast<FfxQueryRenderResDesc*>(desc);
        const float r = QualityRatioForMode(q->qualityMode);
        if (q->pOutRenderWidth) {
            *q->pOutRenderWidth = (std::max<std::uint32_t>)(1u, static_cast<std::uint32_t>(static_cast<float>(q->displayWidth) / r));
        }
        if (q->pOutRenderHeight) {
            *q->pOutRenderHeight = (std::max<std::uint32_t>)(1u, static_cast<std::uint32_t>(static_cast<float>(q->displayHeight) / r));
        }
        return kFfxApiOk;
    }
    if (hdr->type == kFfxQueryJitterPhaseCount) {
        auto* q = static_cast<FfxQueryJitterPhaseDesc*>(desc);
        const float ratio = q->renderWidth ? (static_cast<float>(q->displayWidth) / static_cast<float>(q->renderWidth)) : 1.5f;
        if (q->pOutPhaseCount) {
            *q->pOutPhaseCount = (std::max<std::int32_t>)(8, static_cast<std::int32_t>(std::ceil(8.0f * ratio * ratio)));
        }
        return kFfxApiOk;
    }
    if (hdr->type == kFfxQueryJitterOffset) {
        auto* q = static_cast<FfxQueryJitterOffsetDesc*>(desc);
        const std::int32_t phase = (q->phaseCount > 0) ? (q->index % q->phaseCount) : q->index;
        const std::int32_t idx = (phase < 0 ? phase + q->phaseCount : phase) + 1;
        if (q->pOutX) *q->pOutX = Halton(idx, 2) - 0.5f;
        if (q->pOutY) *q->pOutY = Halton(idx, 3) - 0.5f;
        return kFfxApiOk;
    }
    return kFfxApiError;
}

} // extern "C"
