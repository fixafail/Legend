#pragma once

#include <d3d12.h>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace xsx::d3d {

// DEC-200: how the records of a guest (Scarlett) command signature become native records. GDKX
// d3d12_xs.h packs argument data in declaration order. PADDING skips Padding.SizeInBytes (a multiple
// of 4, at most 64); PRIMITIVE_TOPOLOGY carries one topology dword that has to match the bound
// pipeline; DPBB_BREAK_BATCH one DoBreakBatch dword (a binning hint); DISPATCH_L2 (= DISPATCH_SINGLE)
// is a dispatch whose D3D12XBOX_DISPATCH_FLAGS come from the description; DISPATCHX carries them as a
// fourth dword. With D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS (0x20) the counts are threads, as
// for DispatchX. Buffer view and root view arguments hold guest GPU addresses, which only the GPU
// reads when the records are written on the GPU, so they are translated on the GPU.
enum class IndirectFieldKind : std::uint8_t {
    copy = 0,          // dwords as they are
    view_address = 1,  // vertex or index buffer view: 64-bit address, size, stride or format
    read_address = 2,  // a root CBV or SRV address
    write_address = 3, // a root UAV address
    table_address = 4, // a DISPATCH_RAYS shader table: 64-bit address and 64-bit size
    thread_counts = 5, // three thread counts that become thread groups
    dispatchx = 6,     // DISPATCHX: three counts and the flags dword become three thread groups
};
struct IndirectFieldOp {
    std::uint8_t src_dword = 0; // in the guest record
    std::uint8_t dst_dword = 0; // in the native record
    std::uint8_t dwords = 0;    // read from the guest record
    IndirectFieldKind kind = IndirectFieldKind::copy;
};
inline constexpr std::size_t kMaxIndirectFieldOps = 40;
struct IndirectSignaturePlan {
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> native;
    std::vector<IndirectFieldOp> ops;
    UINT guest_stride = 0, native_stride = 0;
    bool rewrite = false;        // the native records differ from the guest records
    bool root_signature = false; // the native signature changes root arguments
    const char* unsupported = nullptr;
    UINT unsupported_type = 0;
};
IndirectSignaturePlan PlanIndirectSignature(const D3D12_COMMAND_SIGNATURE_DESC& guest);
// The stride and every argument, e.g. "stride=28 [SRV(r3) DRAW_INDEXED]".
std::string DescribeIndirectSignature(const D3D12_COMMAND_SIGNATURE_DESC& guest);

struct IndirectProbeLayout {
    UINT stride{}, fields{}, terminal_offset{}, payload{};
    D3D12_INDIRECT_ARGUMENT_TYPE terminal{};
};
inline std::optional<UINT> IndirectArgumentBytes(const D3D12_INDIRECT_ARGUMENT_DESC& arg) {
    switch (arg.Type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return UINT{sizeof(D3D12_DRAW_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return UINT{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return UINT{sizeof(D3D12_DISPATCH_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: return UINT{sizeof(D3D12_DISPATCH_MESH_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: return UINT{sizeof(D3D12_DISPATCH_RAYS_DESC)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return UINT{sizeof(D3D12_VERTEX_BUFFER_VIEW)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return UINT{sizeof(D3D12_INDEX_BUFFER_VIEW)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: return UINT{sizeof(D3D12_GPU_VIRTUAL_ADDRESS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        if (arg.Constant.Num32BitValuesToSet > D3D12_MAX_ROOT_COST) return {};
        return arg.Constant.Num32BitValuesToSet * UINT{sizeof(UINT)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT: return 0;
    default: return {};
    }
}

inline IndirectProbeLayout DescribeIndirectProbeLayout(const D3D12_COMMAND_SIGNATURE_DESC& signature) {
    IndirectProbeLayout layout{signature.ByteStride, signature.NumArgumentDescs};
    if (!signature.pArgumentDescs || !layout.fields) return layout;
    layout.terminal = signature.pArgumentDescs[layout.fields - 1].Type;
    UINT used = 0;
    for (UINT i = 0; i < layout.fields; ++i) {
        const auto bytes = IndirectArgumentBytes(signature.pArgumentDescs[i]);
        if (!bytes || *bytes > layout.stride - used) return layout;
        if (i + 1 == layout.fields) layout.terminal_offset = used;
        used += *bytes;
    }
    layout.payload = used;
    return layout;
}

// A pure terminal consumes the already-bound inputs. Only trust matching guest
// and native layouts, since the compatibility path can also synthesize a terminal.
inline bool IndirectInheritsBindings(const D3D12_COMMAND_SIGNATURE_DESC& guest,
                                     const IndirectProbeLayout& native) noexcept {
    if (!guest.pArgumentDescs || guest.NumArgumentDescs != 1 || native.fields != 1 ||
        guest.pArgumentDescs->Type != native.terminal || native.terminal_offset != 0 ||
        guest.ByteStride != native.stride || native.stride % sizeof(UINT) != 0) return false;
    switch (native.terminal) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
        return native.payload != 0 && native.payload == IndirectArgumentBytes(*guest.pArgumentDescs) &&
               native.payload <= native.stride;
    default:
        return false;
    }
}

} // namespace xsx::d3d
