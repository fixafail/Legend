#include "shims/d3d12_xs/d3d12_root_abi_bridge.h"
#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "common/logger.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace xsx::d3d {

namespace {

inline bool GuidEq(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

const void* const kRootSigVtable[8] = {
    reinterpret_cast<const void*>(&XboxRootSignature::Qi),                      // +0x00
    reinterpret_cast<const void*>(&XboxRootSignature::AddRef),                  // +0x08
    reinterpret_cast<const void*>(&XboxRootSignature::Release),                 // +0x10
    reinterpret_cast<const void*>(&XboxRootSignature::GetPrivateData),          // +0x18
    reinterpret_cast<const void*>(&XboxRootSignature::SetPrivateData),          // +0x20
    reinterpret_cast<const void*>(&XboxRootSignature::SetPrivateDataInterface), // +0x28
    reinterpret_cast<const void*>(&XboxRootSignature::SetName),                 // +0x30
    reinterpret_cast<const void*>(&XboxRootSignature::GetDevice),               // +0x38
};

std::atomic<int> g_allow_game_rs_exec{-1}; // -1 = lazy env check, 0 = off, 1 = on

std::uint32_t ComputeParamDwordCost(const D3D12_ROOT_PARAMETER1& p) noexcept {
    switch (p.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1u;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: return 2u;
        default: return 2u;
    }
}

} // namespace

HRESULT WINAPI XboxRootSignature::Qi(XboxRootSignature* self, REFIID riid, void** ppv) noexcept {
    if (!ppv) return E_POINTER;
    if (!self) {
        *ppv = nullptr;
        return E_INVALIDARG;
    }
    if (GuidEq(riid, __uuidof(IUnknown)) || GuidEq(riid, __uuidof(ID3D12Object)) ||
        GuidEq(riid, __uuidof(ID3D12DeviceChild)) || GuidEq(riid, __uuidof(ID3D12RootSignature)) ||
        GuidEq(riid, kIidID3D12XboxReserved)) {
        self->ref_count.fetch_add(1u, std::memory_order_relaxed);
        *ppv = self;
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG WINAPI XboxRootSignature::AddRef(XboxRootSignature* self) noexcept {
    return self->ref_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG WINAPI XboxRootSignature::Release(XboxRootSignature* self) noexcept {
    const ULONG r = self->ref_count.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (r == 0u) {
        delete self;
    }
    return r;
}

HRESULT WINAPI XboxRootSignature::GetPrivateData(XboxRootSignature* self, REFGUID guid, UINT* data_size, void* data) noexcept {
    return (self && self->native) ? self->native->GetPrivateData(guid, data_size, data) : E_FAIL;
}

HRESULT WINAPI XboxRootSignature::SetPrivateData(XboxRootSignature* self, REFGUID guid, UINT data_size, const void* data) noexcept {
    return (self && self->native) ? self->native->SetPrivateData(guid, data_size, data) : E_FAIL;
}

HRESULT WINAPI XboxRootSignature::SetPrivateDataInterface(XboxRootSignature* self, REFGUID guid, const IUnknown* data) noexcept {
    return (self && self->native) ? self->native->SetPrivateDataInterface(guid, data) : E_FAIL;
}

HRESULT WINAPI XboxRootSignature::SetName(XboxRootSignature* self, LPCWSTR name) noexcept {
    return (self && self->native) ? self->native->SetName(name) : S_OK;
}

HRESULT WINAPI XboxRootSignature::GetDevice(XboxRootSignature* self, REFIID riid, void** ppv) noexcept {
    return (self && self->native) ? self->native->GetDevice(riid, ppv) : E_FAIL;
}

const XboxRootSignature* AsXboxRootSignature(const void* rs) noexcept {
    if (!rs) return nullptr;
    const auto* cand = static_cast<const XboxRootSignature*>(rs);
    return (cand->vtable == kRootSigVtable) ? cand : nullptr;
}

XboxRootSignature* AsXboxRootSignatureMutable(void* rs) noexcept {
    if (!rs) return nullptr;
    auto* cand = static_cast<XboxRootSignature*>(rs);
    return (cand->vtable == kRootSigVtable) ? cand : nullptr;
}

ID3D12RootSignature* UnwrapRootSignature(const void* rs) noexcept {
    if (!rs) return nullptr;
    if (const auto* xrs = AsXboxRootSignature(rs)) {
        return xrs->native;
    }
    return const_cast<ID3D12RootSignature*>(static_cast<const ID3D12RootSignature*>(rs));
}

bool IsXboxGameRootSigFast(const void* rs) noexcept {
    const auto* xrs = AsXboxRootSignature(rs);
    return xrs && xrs->is_game_rs;
}

void SetAllowGameRootSigExecution(bool allow) noexcept {
    g_allow_game_rs_exec.store(allow ? 1 : 0, std::memory_order_release);
}

bool IsGameRootSigExecutionAllowed() noexcept {
    int cur = g_allow_game_rs_exec.load(std::memory_order_acquire);
    if (cur >= 0) return cur != 0;
    wchar_t buf[16]{};
    const DWORD n = GetEnvironmentVariableW(L"XSX_ALLOW_GAME_ROOT_SIG", buf, 16u);
    const int resolved = (n > 0u && buf[0] == L'1') ? 1 : 0;
    int expected = -1;
    if (g_allow_game_rs_exec.compare_exchange_strong(expected, resolved, std::memory_order_acq_rel)) {
        return resolved != 0;
    }
    return g_allow_game_rs_exec.load(std::memory_order_acquire) != 0;
}

HRESULT CreateWrappedGameRootSignature(ID3D12Device* native_dev,
                                       UINT node_mask,
                                       const void* blob,
                                       SIZE_T blob_size,
                                       REFIID riid,
                                       void** ppv) noexcept {
    if (!native_dev || !blob || blob_size == 0u || !ppv) return E_INVALIDARG;
    *ppv = nullptr;

    auto* xrs = new XboxRootSignature();
    xrs->vtable = kRootSigVtable;
    xrs->is_game_rs = true;

    // 1. Versuche RootSignature zu deserialisieren, HEAP_DIRECTLY_INDEXED (0xC00) zu aktivieren
    //    und den Root-Constant-Slot (b999, space31) fuer tableBase[idx] anzuhaengen.
    ID3D12VersionedRootSignatureDeserializer* deser = nullptr;
    if (SUCCEEDED(CreateRootSignatureDeserializerWithAgility(
            blob, blob_size, __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&deser))) &&
        deser) {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc = nullptr;
        if (SUCCEEDED(deser->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vdesc)) && vdesc) {
            const auto& src = vdesc->Desc_1_1;
            const UINT n_params = (std::min<UINT>)(src.NumParameters, kMaxTrackedRootParams);
            xrs->num_game_params = n_params;

            std::vector<D3D12_ROOT_PARAMETER1> aug_params(src.pParameters, src.pParameters + src.NumParameters);
            std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> range_copies(src.NumParameters);

            std::uint32_t dword_cost = 0u;
            std::int32_t max_table_idx = -1;
            for (UINT i = 0u; i < src.NumParameters; ++i) {
                const auto& p = src.pParameters[i];
                dword_cost += ComputeParamDwordCost(p);
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    p.DescriptorTable.NumDescriptorRanges > 0u && p.DescriptorTable.pDescriptorRanges) {
                    range_copies[i].assign(p.DescriptorTable.pDescriptorRanges,
                                           p.DescriptorTable.pDescriptorRanges + p.DescriptorTable.NumDescriptorRanges);
                    for (auto& rg : range_copies[i]) {
                        // Auf SM 6.6 / Tier 3 erlauben DESCRIPTORS_VOLATILE | DATA_VOLATILE dynamische Placed-Heaps ohne Validierungsfehler
                        if (rg.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                            rg.Flags |= D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                        } else {
                            rg.Flags |= D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
                        }
                    }
                    aug_params[i].DescriptorTable.pDescriptorRanges = range_copies[i].data();
                    if (i < kMaxTrackedRootParams) {
                        max_table_idx = static_cast<std::int32_t>(i);
                    }
                }
                if (i < n_params) {
                    RootParamSummary sum{};
                    sum.type = p.ParameterType;
                    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        sum.is_sampler_table = (p.DescriptorTable.NumDescriptorRanges > 0u &&
                                                p.DescriptorTable.pDescriptorRanges &&
                                                p.DescriptorTable.pDescriptorRanges[0].RangeType ==
                                                    D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER);
                    } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                        sum.num_32bit_values = static_cast<std::uint16_t>(p.Constants.Num32BitValues);
                        sum.shader_register = p.Constants.ShaderRegister;
                        sum.register_space = p.Constants.RegisterSpace;
                    } else {
                        sum.shader_register = p.Descriptor.ShaderRegister;
                        sum.register_space = p.Descriptor.RegisterSpace;
                    }
                    xrs->params[i] = sum;
                }
            }

            if (max_table_idx >= 0 && dword_cost < 64u) {
                const std::uint32_t needed = static_cast<std::uint32_t>(max_table_idx) + 1u;
                const std::uint32_t avail = 64u - dword_cost;
                if (needed <= avail) {
                    const std::uint32_t alloc_dwords = (std::max)(needed, (std::min<std::uint32_t>)(16u, avail));
                    D3D12_ROOT_PARAMETER1 tbl_cb{};
                    tbl_cb.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                    tbl_cb.Constants.ShaderRegister = kSyntheticRootTablesRegister;
                    tbl_cb.Constants.RegisterSpace = kSyntheticRootTablesSpace;
                    tbl_cb.Constants.Num32BitValues = alloc_dwords;
                    tbl_cb.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    xrs->table_base_root_param_idx = static_cast<std::uint32_t>(aug_params.size());
                    xrs->table_base_num_dwords = alloc_dwords;
                    aug_params.push_back(tbl_cb);
                }
            }

            constexpr UINT kBindlessHeapFlags = 0x400u | 0x800u; // CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC out_vdesc{};
            out_vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            out_vdesc.Desc_1_1.NumParameters = static_cast<UINT>(aug_params.size());
            out_vdesc.Desc_1_1.pParameters = aug_params.empty() ? nullptr : aug_params.data();
            out_vdesc.Desc_1_1.NumStaticSamplers = src.NumStaticSamplers;
            out_vdesc.Desc_1_1.pStaticSamplers = src.pStaticSamplers;
            out_vdesc.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
                static_cast<UINT>(src.Flags) | kBindlessHeapFlags);

            ID3DBlob* aug_blob = nullptr;
            ID3DBlob* err_blob = nullptr;
            if (SUCCEEDED(SerializeRootSignatureWithAgility(&out_vdesc, &aug_blob, &err_blob)) && aug_blob) {
                if (SUCCEEDED(native_dev->CreateRootSignature(
                        node_mask, aug_blob->GetBufferPointer(), aug_blob->GetBufferSize(),
                        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&xrs->native))) &&
                    xrs->native) {
                    xrs->has_directly_indexed_heaps = true;
                }
            }
            if (aug_blob) aug_blob->Release();
            if (err_blob) err_blob->Release();
        }
        deser->Release();
    }

    // 2. Fallback: unveraenderten Blob direkt erzeugen, falls Augmentation nicht griff
    HRESULT hr = S_OK;
    if (!xrs->native) {
        xrs->table_base_root_param_idx = 0xFFFFFFFFu;
        xrs->table_base_num_dwords = 0u;
        hr = native_dev->CreateRootSignature(node_mask, blob, blob_size,
                                             __uuidof(ID3D12RootSignature),
                                             reinterpret_cast<void**>(&xrs->native));
    }

    if (FAILED(hr) || !xrs->native) {
        delete xrs;
        return FAILED(hr) ? hr : E_FAIL;
    }

    const HRESULT qhr = XboxRootSignature::Qi(xrs, riid, ppv);
    XboxRootSignature::Release(xrs);
    return qhr;
}

HRESULT WrapFallbackRootSignatureAsGame(ID3D12RootSignature* fallback_nat,
                                        REFIID riid,
                                        void** ppv) noexcept {
    if (!fallback_nat || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto* xrs = new XboxRootSignature();
    xrs->vtable = kRootSigVtable;
    xrs->is_game_rs = true;
    fallback_nat->AddRef();
    xrs->native = fallback_nat;
    const HRESULT qhr = XboxRootSignature::Qi(xrs, riid, ppv);
    XboxRootSignature::Release(xrs);
    return qhr;
}

} // namespace xsx::d3d
