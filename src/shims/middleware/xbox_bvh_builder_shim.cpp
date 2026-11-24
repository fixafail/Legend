#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

// Empirisch aus i:\1-gta6xbox\GTA6\XboxBvhBuilder.dll (0x180021646..0x180021753):
// D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2 = 80 Bytes (0x50).
#pragma pack(push, 8)
struct D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2 {
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc;                       // +0x00 (48 B)
    std::uint32_t num_postbuild_info_descs;                                             // +0x30
    std::uint32_t flags;                                                                // +0x34
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild_descs; // +0x38
    std::uint64_t reserved[2];                                                          // +0x40..+0x4F
};
#pragma pack(pop)
static_assert(sizeof(D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2) == 80,
              "BATCHED_DESC2 must be 80 bytes");

struct XboxBvhBuilderImpl {
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    ID3D12Device* nat_dev = nullptr;
    ID3D12Device5* dev5 = nullptr;
    D3D12_RAYTRACING_TIER dxr_tier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    bool use_async_compute = false;
    bool use_64bit_morton = false;
    std::atomic<std::uint64_t> build_count{0};
    std::atomic<std::uint64_t> rehydrate_count{0};
};

// Exaktes 24-Byte-Objektlayout aus XboxBvhBuilder::XboxBvhBuilder (0x180021364)
struct XboxBvhBuilderObject {
    XboxBvhBuilderImpl* impl;
    void* slot1;
    void* slot2;
};
static_assert(sizeof(XboxBvhBuilderObject) == 24, "XboxBvhBuilder must be 24 bytes");

XboxBvhBuilderImpl* GetImpl(void* self) noexcept {
    if (!self) return nullptr;
    return static_cast<XboxBvhBuilderObject*>(self)->impl;
}

D3D12_GPU_VIRTUAL_ADDRESS TranslateVa(XboxBvhBuilderImpl* impl, D3D12_GPU_VIRTUAL_ADDRESS va) noexcept {
    if (va == 0ULL) return 0ULL;
    return (impl && impl->diag) ? impl->diag->TranslateGpuVirtualAddress(va) : va;
}

ID3D12GraphicsCommandList* UnwrapCmdList(XboxBvhBuilderImpl* impl, void* cmd_list) noexcept {
    if (!cmd_list) return nullptr;
    if (impl && impl->diag) {
        if (auto* unwrapped = impl->diag->UnwrapCommandListNative(cmd_list)) {
            return unwrapped;
        }
    }
    return static_cast<ID3D12GraphicsCommandList*>(cmd_list);
}

void TranslateBuildDesc(XboxBvhBuilderImpl* impl,
                        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& in,
                        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& out,
                        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& geom_storage) noexcept {
    out = in;
    out.DestAccelerationStructureData = TranslateVa(impl, in.DestAccelerationStructureData);
    out.SourceAccelerationStructureData = TranslateVa(impl, in.SourceAccelerationStructureData);
    out.ScratchAccelerationStructureData = TranslateVa(impl, in.ScratchAccelerationStructureData);

    if (in.Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
        out.Inputs.InstanceDescs = TranslateVa(impl, in.Inputs.InstanceDescs);
    } else if (in.Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY &&
               in.Inputs.pGeometryDescs && in.Inputs.NumDescs > 0u) {
        geom_storage.assign(in.Inputs.pGeometryDescs, in.Inputs.pGeometryDescs + in.Inputs.NumDescs);
        for (auto& g : geom_storage) {
            if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
                g.Triangles.Transform3x4 = TranslateVa(impl, g.Triangles.Transform3x4);
                g.Triangles.IndexBuffer = TranslateVa(impl, g.Triangles.IndexBuffer);
                g.Triangles.VertexBuffer.StartAddress = TranslateVa(impl, g.Triangles.VertexBuffer.StartAddress);
            } else {
                g.AABBs.AABBs.StartAddress = TranslateVa(impl, g.AABBs.AABBs.StartAddress);
            }
        }
        out.Inputs.pGeometryDescs = geom_storage.data();
    }
}

void EmitFallbackBvhMarker(XboxBvhBuilderImpl* impl,
                           ID3D12GraphicsCommandList* cl,
                           const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& in) noexcept {
    if (!impl || !impl->diag || !cl) return;
    std::uint64_t dst_off = 0ULL;
    ID3D12Resource* dst_res = impl->diag->ResolveResourceFromGpuVa(in.DestAccelerationStructureData, &dst_off);
    if (dst_res) {
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = dst_res;
        cl->ResourceBarrier(1, &uav);
    }
}

void ExecuteSingleBuild(XboxBvhBuilderImpl* impl,
                        void* cmd_list,
                        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc,
                        unsigned int num_postbuild,
                        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild) noexcept {
    if (!impl || !cmd_list || !desc) return;
    impl->build_count.fetch_add(1, std::memory_order_relaxed);

    // Wenn cmd_list eine XboxCommandList ist, nutzt BuildRaytracingAccelerationStructure (+0x240) auch die d3d12_xs Telemetrie.
    ID3D12GraphicsCommandList* nat_cl = UnwrapCmdList(impl, cmd_list);
    if (!nat_cl) return;

    if (impl->dxr_tier >= D3D12_RAYTRACING_TIER_1_0) {
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(nat_cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tr{};
            std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geom_storage;
            TranslateBuildDesc(impl, *desc, tr, geom_storage);

            std::vector<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC> pb_storage;
            if (postbuild && num_postbuild > 0u) {
                pb_storage.assign(postbuild, postbuild + num_postbuild);
                for (auto& pb : pb_storage) {
                    pb.DestBuffer = TranslateVa(impl, pb.DestBuffer);
                }
            }

            // Bei XboxCommandList auch den Wrapper-Slot +0x2C0 (Slot 88) informieren falls ungleich nat_cl
            if (static_cast<void*>(nat_cl) != cmd_list) {
                using ClBuildFn = void(WINAPI*)(void*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*, UINT,
                                                const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*);
                auto** vtbl = *reinterpret_cast<void***>(cmd_list);
                reinterpret_cast<ClBuildFn>(vtbl[88])(cmd_list, desc, num_postbuild, postbuild);
                cl4->Release();
                return;
            }
            cl4->BuildRaytracingAccelerationStructure(&tr, num_postbuild, pb_storage.empty() ? nullptr : pb_storage.data());
            cl4->Release();
            return;
        }
    }

    // Fallback bei WARP / Nicht-DXR-Adapter (Pipeline-konsistente UAV-Barriere + Zaehler)
    if (static_cast<void*>(nat_cl) != cmd_list) {
        using ClBuildFn = void(WINAPI*)(void*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*, UINT,
                                        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*);
        auto** vtbl = *reinterpret_cast<void***>(cmd_list);
        reinterpret_cast<ClBuildFn>(vtbl[88])(cmd_list, desc, num_postbuild, postbuild);
    }
    EmitFallbackBvhMarker(impl, nat_cl, *desc);
}

} // namespace

extern "C" {

void* XboxBvhBuilder_Ctor(void* self, void* device11, bool use_async) {
    if (!self) return nullptr;
    auto* obj = static_cast<XboxBvhBuilderObject*>(self);
    auto* impl = new XboxBvhBuilderImpl();
    impl->use_async_compute = use_async;

    if (device11) {
        auto* unk = static_cast<IUnknown*>(device11);
        (void)unk->QueryInterface(xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&impl->diag));
        if (impl->diag) {
            impl->nat_dev = impl->diag->GetNativeDevice();
            if (impl->nat_dev) impl->nat_dev->AddRef();
        } else {
            (void)unk->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&impl->nat_dev));
        }
        if (impl->nat_dev) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
            if (SUCCEEDED(impl->nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
                impl->dxr_tier = opts5.RaytracingTier;
            }
            if (impl->dxr_tier >= D3D12_RAYTRACING_TIER_1_0) {
                (void)impl->nat_dev->QueryInterface(__uuidof(ID3D12Device5), reinterpret_cast<void**>(&impl->dev5));
            }
        }
    }

    obj->impl = impl;
    obj->slot1 = nullptr;
    obj->slot2 = nullptr;

    XSX_LOG_INFO("XboxBvhBuilder.dll",
                 std::string("XboxBvhBuilder konstruiert (dxr_tier=") +
                     std::to_string(static_cast<int>(impl->dxr_tier)) +
                     ", async=" + (use_async ? "1" : "0") + ")");
    return self;
}

void XboxBvhBuilder_Dtor(void* self) {
    if (!self) return;
    auto* obj = static_cast<XboxBvhBuilderObject*>(self);
    auto* impl = obj->impl;
    obj->impl = nullptr;
    obj->slot1 = nullptr;
    obj->slot2 = nullptr;
    if (impl) {
        if (impl->dev5) impl->dev5->Release();
        if (impl->nat_dev) impl->nat_dev->Release();
        if (impl->diag) impl->diag->Release();
        delete impl;
    }
}

void XboxBvhBuilder_Build(void* self,
                          void* cmd_list,
                          const void* desc,
                          unsigned int num_postbuild,
                          const void* postbuild_descs) {
    ExecuteSingleBuild(
        GetImpl(self), cmd_list,
        static_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*>(desc),
        num_postbuild,
        static_cast<const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*>(postbuild_descs));
}

void XboxBvhBuilder_BuildBatched2X(void* self, void* cmd_list, unsigned int count, const void* descs) {
    auto* impl = GetImpl(self);
    const auto* arr = static_cast<const D3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2*>(descs);
    if (!impl || !cmd_list || !arr || count == 0u) return;

    for (unsigned int i = 0; i < count; ++i) {
        ExecuteSingleBuild(impl, cmd_list, &arr[i].build_desc, arr[i].num_postbuild_info_descs, arr[i].postbuild_descs);
    }
    if (ID3D12GraphicsCommandList* nat_cl = UnwrapCmdList(impl, cmd_list)) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = nullptr;
        nat_cl->ResourceBarrier(1, &barrier);
    }
}

void XboxBvhBuilder_Copy(void* self, void* cmd_list, std::uint64_t dst, std::uint64_t src, int mode) {
    auto* impl = GetImpl(self);
    if (!impl || !cmd_list) return;
    ID3D12GraphicsCommandList* nat_cl = UnwrapCmdList(impl, cmd_list);
    if (!nat_cl) return;

    if (impl->dxr_tier >= D3D12_RAYTRACING_TIER_1_0) {
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(nat_cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->CopyRaytracingAccelerationStructure(
                TranslateVa(impl, dst), TranslateVa(impl, src),
                static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE>(mode));
            cl4->Release();
            return;
        }
    }
    if (impl->diag) {
        std::uint64_t doff = 0, soff = 0;
        ID3D12Resource* dr = impl->diag->ResolveResourceFromGpuVa(dst, &doff);
        ID3D12Resource* sr = impl->diag->ResolveResourceFromGpuVa(src, &soff);
        if (dr && sr) {
            const UINT64 copy_len = (std::min<UINT64>)(dr->GetDesc().Width - doff, sr->GetDesc().Width - soff);
            if (copy_len > 0ULL) nat_cl->CopyBufferRegion(dr, doff, sr, soff, (std::min<UINT64>)(copy_len, 4096ULL));
        }
    }
}

void XboxBvhBuilder_CpuValidateX(void* /*self*/, void* /*cmd_list*/, const void* /*desc*/) {
    // Keine GPU-Synchronisationssperre auf PC noetig
}

void XboxBvhBuilder_GetPrebuildInfo(void* self, const void* inputs, const void* /*stream_desc*/, void* out_info) {
    auto* impl = GetImpl(self);
    const auto* in_d = static_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS*>(inputs);
    auto* out_d = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO*>(out_info);
    if (!out_d) return;
    std::memset(out_d, 0, sizeof(*out_d));
    if (!in_d) return;

    if (impl && impl->dev5) {
        impl->dev5->GetRaytracingAccelerationStructurePrebuildInfo(in_d, out_d);
    }
    if (out_d->ResultDataMaxSizeInBytes == 0ULL) {
        const std::uint64_t descs = (std::max<std::uint64_t>)(1ULL, in_d->NumDescs);
        const auto align256 = [](std::uint64_t v) { return (v + 255ULL) & ~255ULL; };
        out_d->ResultDataMaxSizeInBytes = align256(4096ULL + descs * 512ULL);
        out_d->ScratchDataSizeInBytes = align256(4096ULL + descs * 512ULL);
        out_d->UpdateScratchDataSizeInBytes = align256(2048ULL + descs * 256ULL);
    }
}

HRESULT XboxBvhBuilder_ValidateRehydrate(void* /*self*/, const void* desc) {
    const auto* d = static_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*>(desc);
    if (!d || d->DestAccelerationStructureData == 0ULL ||
        static_cast<std::uint32_t>(d->Inputs.Type) > 1u) {
        return E_INVALIDARG;
    }
    return S_OK;
}

HRESULT XboxBvhBuilder_RehydrateBatched2X(void* self,
                                          void* cmd_list,
                                          unsigned int count,
                                          const void* descs,
                                          const std::uint64_t* /*sizes*/) {
    auto* impl = GetImpl(self);
    const auto* arr = static_cast<const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*>(descs);
    if (!impl || !cmd_list || !arr || count == 0u) return E_INVALIDARG;
    for (unsigned int i = 0; i < count; ++i) {
        if (FAILED(XboxBvhBuilder_ValidateRehydrate(self, &arr[i]))) return E_INVALIDARG;
        ExecuteSingleBuild(impl, cmd_list, &arr[i], 0u, nullptr);
    }
    impl->rehydrate_count.fetch_add(count, std::memory_order_relaxed);
    return S_OK;
}

HRESULT XboxBvhBuilder_RehydrateBatchedX(void* self, void* cmd_list, unsigned int count, const void* descs) {
    return XboxBvhBuilder_RehydrateBatched2X(self, cmd_list, count, descs, nullptr);
}

HRESULT XboxBvhBuilder_RehydrateX(void* self, void* /*device11*/, const void* desc) {
    auto* impl = GetImpl(self);
    const HRESULT hr = XboxBvhBuilder_ValidateRehydrate(self, desc);
    if (SUCCEEDED(hr) && impl) {
        impl->rehydrate_count.fetch_add(1, std::memory_order_relaxed);
    }
    return hr;
}

void XboxBvhBuilder_Set64BitMortonCodes(void* self, bool enable) {
    if (auto* impl = GetImpl(self)) {
        impl->use_64bit_morton = enable;
    }
}

} // extern "C"
