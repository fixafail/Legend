#pragma once

#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shader/scarlett_root_abi.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace xsx::d3d {

// Serialized native root signature for opt-in, offline pipeline validation.
inline constexpr GUID kSerializedValidationRoot = {
    0x976ab762, 0x55ec, 0x4485, {0xb1, 0xbc, 0x09, 0x96, 0x2a, 0xb1, 0x76, 0xac}};

inline constexpr std::uint32_t kSyntheticRootTablesRegister = 999u;
inline constexpr std::uint32_t kSyntheticRootTablesSpace = 31u;
inline constexpr std::uint32_t kMaxTrackedRootParams = 64u;

struct RootParamSummary {
    D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    bool is_sampler_table = false;
    std::uint32_t table_size = 0;
    std::uint16_t num_32bit_values = 0;
    std::uint32_t shader_register = 0;
    std::uint32_t register_space = 0;
};

struct XboxRootSignature {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    ID3D12RootSignature* native = nullptr;
    std::shared_ptr<const xsx::shader::PipelineRootLayout> compiler_layout;
    bool is_game_rs = false;
    bool has_directly_indexed_heaps = false;
    std::uint32_t num_game_params = 0;
    std::uint32_t table_base_root_param_idx = 0xFFFFFFFFu;
    std::uint32_t table_base_num_dwords = 0;
    std::uint32_t raw_offsets_root_param = UINT_MAX;
    std::uint32_t dispatch_meta_root_param = UINT_MAX;
    std::uint32_t va_dir_root_param = UINT_MAX;
    std::uint32_t user_spill_root_param = UINT_MAX;
    std::uint32_t total_game_sgprs = 0;
    std::array<std::uint32_t, kMaxTrackedRootParams> param_sgpr_offset{};
    std::array<RootParamSummary, kMaxTrackedRootParams> params{};
    std::string debug_summary;

    ~XboxRootSignature() {
        if (native) {
            native->Release();
            native = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxRootSignature* self, REFIID riid, void** ppv) noexcept;
    static ULONG WINAPI AddRef(XboxRootSignature* self) noexcept;
    static ULONG WINAPI Release(XboxRootSignature* self) noexcept;
    static HRESULT WINAPI GetPrivateData(XboxRootSignature* self, REFGUID guid, UINT* data_size, void* data) noexcept;
    static HRESULT WINAPI SetPrivateData(XboxRootSignature* self, REFGUID guid, UINT data_size, const void* data) noexcept;
    static HRESULT WINAPI SetPrivateDataInterface(XboxRootSignature* self, REFGUID guid, const IUnknown* data) noexcept;
    static HRESULT WINAPI SetName(XboxRootSignature* self, LPCWSTR name) noexcept;
    static HRESULT WINAPI GetDevice(XboxRootSignature* self, REFIID riid, void** ppv) noexcept;
};

const XboxRootSignature* AsXboxRootSignature(const void* rs) noexcept;
XboxRootSignature* AsXboxRootSignatureMutable(void* rs) noexcept;
ID3D12RootSignature* UnwrapRootSignature(const void* rs) noexcept;
bool IsXboxGameRootSigFast(const void* rs) noexcept;

HRESULT CreateWrappedGameRootSignature(ID3D12Device* native_dev,
                                       UINT node_mask,
                                       const void* blob,
                                       SIZE_T blob_size,
                                       REFIID riid,
                                       void** ppv) noexcept;

HRESULT WrapFallbackRootSignatureAsGame(ID3D12RootSignature* fallback_nat,
                                        REFIID riid,
                                        void** ppv) noexcept;

// Steuert, ob Spiel-RootSignatures scharf auf der nativen GPU ausgefuehrt werden
// (in PKT-19 fuer das GPU-Binding-Orakel aktivierbar; in PKT-20 per Allowlist erweitert).
void SetAllowGameRootSigExecution(bool allow) noexcept;
bool IsGameRootSigExecutionAllowed() noexcept;

} // namespace xsx::d3d
