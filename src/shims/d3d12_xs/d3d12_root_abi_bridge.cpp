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
                if (i < n_params) xrs->param_sgpr_offset[i] = dword_cost;
                dword_cost += ComputeParamDwordCost(p);
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    p.DescriptorTable.NumDescriptorRanges > 0u && p.DescriptorTable.pDescriptorRanges) {
                    range_copies[i].assign(p.DescriptorTable.pDescriptorRanges,
                                           p.DescriptorTable.pDescriptorRanges + p.DescriptorTable.NumDescriptorRanges);
                    for (auto& rg : range_copies[i]) {
                        // Auf SM 6.6 / Tier 3 erlauben DESCRIPTORS_VOLATILE | DATA_VOLATILE dynamische Placed-Heaps
                        // ohne Validierungsfehler. Wichtig: DATA_STATIC (0x8) & STATIC_KEEPING_BOUNDS (0x10000) muessen
                        // geloescht werden, da DESCRIPTORS_VOLATILE | DATA_STATIC in RS 1.1 unzulaessig ist!
                        if (rg.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                            rg.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                                       D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
                        } else {
                            rg.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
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
                        std::uint64_t cursor = 0;
                        for (const auto& range : range_copies[i]) {
                            if (range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                                cursor = range.OffsetInDescriptorsFromTableStart;
                            cursor += range.NumDescriptors;
                            sum.table_size = (std::max)(sum.table_size, static_cast<UINT>((std::min<std::uint64_t>)(UINT_MAX, cursor)));
                        }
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
            xrs->total_game_sgprs = dword_cost;

            const UINT needed_tables = static_cast<UINT>(max_table_idx + 1);
            auto direct = std::make_shared<xsx::shader::PipelineRootLayout>();
            for (UINT i = 0; i < n_params; ++i) {
                const auto& p = xrs->params[i];
                using Kind = xsx::shader::ScarlettRootDescKind;
                Kind kind;
                switch (p.type) {
                    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: kind = Kind::RootConstants; break;
                    case D3D12_ROOT_PARAMETER_TYPE_SRV: kind = Kind::RootSrv; break;
                    case D3D12_ROOT_PARAMETER_TYPE_UAV: kind = Kind::RootUav; break;
                    case D3D12_ROOT_PARAMETER_TYPE_CBV: kind = Kind::RootCbv; break;
                    default: continue;
                }
                direct->Add({i, kind, p.shader_register, p.register_space});
            }
            // The guest's user SGPRs hold every root parameter in order, then the directly indexed
            // heap bases. Loose FSPX programs need this layout to find their heap base SGPRs.
            std::vector<std::uint16_t> param_dwords;
            param_dwords.reserve(src.NumParameters);
            for (UINT i = 0u; i < src.NumParameters; ++i)
                param_dwords.push_back(static_cast<std::uint16_t>(ComputeParamDwordCost(src.pParameters[i])));
            direct->SetUserData(std::move(param_dwords),
                                (src.Flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) != 0,
                                (src.Flags & D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) != 0);
            if (!direct->direct.empty() || direct->resource_heap_indexed || direct->sampler_heap_indexed)
                xrs->compiler_layout = std::move(direct);
            if (dword_cost + needed_tables + 2 <= D3D12_MAX_ROOT_COST) {
                D3D12_ROOT_PARAMETER1 offsets{};
                offsets.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                offsets.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                offsets.Descriptor = {999, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                xrs->raw_offsets_root_param = static_cast<UINT>(aug_params.size());
                aug_params.push_back(offsets);
                dword_cost += 2;
            }
            if (dword_cost + needed_tables + 2 <= D3D12_MAX_ROOT_COST) {
                D3D12_ROOT_PARAMETER1 meta{};
                meta.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                meta.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                meta.Descriptor = {998, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                xrs->dispatch_meta_root_param = static_cast<UINT>(aug_params.size());
                aug_params.push_back(meta);
                dword_cost += 2;
            }
            if (dword_cost + needed_tables + 2 <= D3D12_MAX_ROOT_COST) {
                D3D12_ROOT_PARAMETER1 vadir{};
                vadir.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                vadir.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                vadir.Descriptor = {998, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                xrs->va_dir_root_param = static_cast<UINT>(aug_params.size());
                aug_params.push_back(vadir);
                dword_cost += 2;
            }
            if (dword_cost + needed_tables + 2u <= D3D12_MAX_ROOT_COST) {
                D3D12_ROOT_PARAMETER1 spill{};
                spill.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                spill.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                spill.Descriptor = {997, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                xrs->user_spill_root_param = static_cast<UINT>(aug_params.size());
                aug_params.push_back(spill);
                dword_cost += 2;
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
                    dword_cost += alloc_dwords;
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
            const HRESULT ser_hr = SerializeRootSignatureWithAgility(&out_vdesc, &aug_blob, &err_blob);
            if (SUCCEEDED(ser_hr) && aug_blob) {
                const HRESULT crs_hr = native_dev->CreateRootSignature(
                    node_mask, aug_blob->GetBufferPointer(), aug_blob->GetBufferSize(),
                    __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&xrs->native));
                if (SUCCEEDED(crs_hr) && xrs->native) {
                    xrs->has_directly_indexed_heaps = true;
                    // PKT-54 (DEC-230): always attached (a few hundred bytes), not only for XSX_PSO_DIAGNOSTICS_DIR:
                    // the compute catalog stores it so xsx_pso_preload can build the pipeline outside the title.
                    xrs->native->SetPrivateData(kSerializedValidationRoot,
                        static_cast<UINT>(aug_blob->GetBufferSize()), aug_blob->GetBufferPointer());
                } else {
                    static std::atomic<int> aug_crs_warn{0};
                    if (aug_crs_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                        char wmsg[256]{};
                        std::snprintf(wmsg, sizeof(wmsg),
                                      "Augmented CreateRootSignature failed hr=0x%08lX (blob=%zu B params=%u dw=%u samps=%u)",
                                      static_cast<unsigned long>(crs_hr), static_cast<std::size_t>(blob_size),
                                      src.NumParameters, dword_cost, src.NumStaticSamplers);
                        XSX_LOG_WARN("d3d12_xs.dll", wmsg);
                    }
                }
            } else {
                static std::atomic<int> aug_ser_warn{0};
                if (aug_ser_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                    const char* emsg = (err_blob && err_blob->GetBufferPointer())
                                           ? static_cast<const char*>(err_blob->GetBufferPointer())
                                           : "";
                    char wmsg[384]{};
                    std::snprintf(wmsg, sizeof(wmsg),
                                  "SerializeRootSignatureWithAgility failed hr=0x%08lX (blob=%zu B params=%u dw=%u samps=%u): %.180s",
                                  static_cast<unsigned long>(ser_hr), static_cast<std::size_t>(blob_size),
                                  src.NumParameters, dword_cost, src.NumStaticSamplers, emsg);
                    XSX_LOG_WARN("d3d12_xs.dll", wmsg);
                }
            }
            if (max_table_idx >= 0 && xrs->table_base_root_param_idx == 0xFFFFFFFFu) {
                static std::atomic<int> full_rs_warn{0};
                if (full_rs_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                    char wmsg[256]{};
                    std::snprintf(wmsg, sizeof(wmsg),
                                  "RootSignature had no room for _xsx_root_tables (blob=%zu B params=%u dw=%u max_tbl=%d)",
                                  static_cast<std::size_t>(blob_size), src.NumParameters, dword_cost, max_table_idx);
                    XSX_LOG_WARN("d3d12_xs.dll", wmsg);
                }
            }
            {
                char hdr[160]{};
                std::snprintf(hdr, sizeof(hdr), "RS(sz=%zu,fl=0x%X,np=%u,ns=%u,dw=%u,aug=%d):",
                              static_cast<std::size_t>(blob_size), static_cast<unsigned>(src.Flags),
                              src.NumParameters, src.NumStaticSamplers, dword_cost,
                              xrs->has_directly_indexed_heaps ? 1 : 0);
                xrs->debug_summary = hdr;
                for (UINT i = 0u; i < src.NumParameters; ++i) {
                    const auto& p = src.pParameters[i];
                    char pb[128]{};
                    if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        std::snprintf(pb, sizeof(pb), " P%u[TBL vis=%u nr=%u:", i,
                                      static_cast<unsigned>(p.ShaderVisibility), p.DescriptorTable.NumDescriptorRanges);
                        xrs->debug_summary += pb;
                        const UINT cap_r = (std::min<UINT>)(p.DescriptorTable.NumDescriptorRanges, 24u);
                        for (UINT r = 0u; r < cap_r; ++r) {
                            const auto& rg = p.DescriptorTable.pDescriptorRanges[r];
                            const char rc = (rg.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV) ? 't'
                                          : (rg.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) ? 'u'
                                          : (rg.RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) ? 'b' : 's';
                            char rb[64]{};
                            std::snprintf(rb, sizeof(rb), "%c%u+%u(sp%u)", rc, rg.BaseShaderRegister,
                                          rg.NumDescriptors, rg.RegisterSpace);
                            if (r > 0u) xrs->debug_summary += ",";
                            xrs->debug_summary += rb;
                        }
                        if (p.DescriptorTable.NumDescriptorRanges > cap_r) xrs->debug_summary += ",...";
                        xrs->debug_summary += "]";
                    } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                        std::snprintf(pb, sizeof(pb), " P%u[RC b%u,sp%u,n=%u,vis=%u]", i,
                                      p.Constants.ShaderRegister, p.Constants.RegisterSpace,
                                      p.Constants.Num32BitValues, static_cast<unsigned>(p.ShaderVisibility));
                        xrs->debug_summary += pb;
                    } else {
                        const char dc = (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV) ? 't'
                                      : (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) ? 'u' : 'b';
                        std::snprintf(pb, sizeof(pb), " P%u[RD %c%u,sp%u,vis=%u]", i, dc,
                                      p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace,
                                      static_cast<unsigned>(p.ShaderVisibility));
                        xrs->debug_summary += pb;
                    }
                }
                for (UINT si = 0u; si < (std::min<UINT>)(src.NumStaticSamplers, 24u); ++si) {
                    const auto& ss = src.pStaticSamplers[si];
                    char sb[64]{};
                    std::snprintf(sb, sizeof(sb), " SS(s%u,sp%u,vis=%u,cmp=%u)",
                                  ss.ShaderRegister, ss.RegisterSpace,
                                  static_cast<unsigned>(ss.ShaderVisibility),
                                  static_cast<unsigned>(ss.ComparisonFunc));
                    xrs->debug_summary += sb;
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
        xrs->raw_offsets_root_param = UINT_MAX;
        xrs->dispatch_meta_root_param = UINT_MAX;
        xrs->va_dir_root_param = UINT_MAX;
        xrs->user_spill_root_param = UINT_MAX;
        hr = native_dev->CreateRootSignature(node_mask, blob, blob_size,
                                             __uuidof(ID3D12RootSignature),
                                             reinterpret_cast<void**>(&xrs->native));
        // PKT-54: always attached, see above.
        if (SUCCEEDED(hr) && xrs->native && blob_size <= UINT_MAX)
            xrs->native->SetPrivateData(kSerializedValidationRoot, static_cast<UINT>(blob_size), blob);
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
