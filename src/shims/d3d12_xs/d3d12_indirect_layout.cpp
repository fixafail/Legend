#include "shims/d3d12_xs/d3d12_indirect_layout.h"

#include <cstdio>

namespace xsx::d3d {
namespace {
// GDKX d3d12_xs.h, D3D12_INDIRECT_ARGUMENT_TYPE: the Xbox extensions start at 100.
constexpr UINT kPadding = 100, kPrimitiveTopology = 101, kDescriptorTable = 102, kPipelineState = 103,
               kDispatchX = 104, kDispatchL2 = 105, kDpbbBreakBatch = 106, kDispatchMeshX = 107,
               kFlushPipelineX = 108, kComputeShaderLaunchParametersX = 109;
constexpr UINT kUseThreadDimensions = 0x20; // D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS
constexpr UINT kMaxRecordDwords = 255;      // field offsets are stored in a byte

const char* TypeName(UINT type) noexcept {
    switch (type) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return "DRAW";
        case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return "DRAW_INDEXED";
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return "DISPATCH";
        case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return "VBV";
        case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return "IBV";
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: return "CONSTANT";
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: return "CBV";
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: return "SRV";
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: return "UAV";
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: return "DISPATCH_RAYS";
        case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: return "DISPATCH_MESH";
        case kPadding: return "PADDING";
        case kPrimitiveTopology: return "PRIMITIVE_TOPOLOGY";
        case kDescriptorTable: return "DESCRIPTOR_TABLE";
        case kPipelineState: return "PIPELINE_STATE";
        case kDispatchX: return "DISPATCHX";
        case kDispatchL2: return "DISPATCH_L2";
        case kDpbbBreakBatch: return "DPBB_BREAK_BATCH";
        case kDispatchMeshX: return "DISPATCH_MESH_X";
        case kFlushPipelineX: return "FLUSH_PIPELINEX";
        case kComputeShaderLaunchParametersX: return "COMPUTE_SHADER_LAUNCH_PARAMETERSX";
        default: return nullptr;
    }
}

// The first dword of the description's union: VertexBuffer.Slot, Padding.SizeInBytes and
// DispatchL2.Flags share it in the Scarlett D3D12_INDIRECT_ARGUMENT_DESC.
UINT FirstUnionDword(const D3D12_INDIRECT_ARGUMENT_DESC& arg) noexcept { return arg.VertexBuffer.Slot; }
} // namespace

IndirectSignaturePlan PlanIndirectSignature(const D3D12_COMMAND_SIGNATURE_DESC& guest) {
    IndirectSignaturePlan plan;
    plan.guest_stride = guest.ByteStride;
    const auto refuse = [&](const char* why, UINT type) {
        plan.unsupported = why;
        plan.unsupported_type = type;
        plan.native.clear();
        plan.ops.clear();
        return plan;
    };
    if (!guest.pArgumentDescs || !guest.NumArgumentDescs) return refuse("the signature has no arguments", 0);
    if (guest.ByteStride % 4u) return refuse("ByteStride is not a multiple of 4", 0);
    UINT src = 0, dst = 0; // dwords into the guest and the native record
    bool moved = false;    // a native field lies elsewhere or differs from its guest field
    const auto field = [&](UINT dwords, IndirectFieldKind kind, UINT out_dwords) {
        if (src != dst || kind != IndirectFieldKind::copy || out_dwords != dwords) moved = true;
        auto* last = plan.ops.empty() ? nullptr : &plan.ops.back();
        if (kind == IndirectFieldKind::copy && last && last->kind == IndirectFieldKind::copy &&
            UINT{last->src_dword} + last->dwords == src && UINT{last->dst_dword} + last->dwords == dst &&
            UINT{last->dwords} + dwords <= 255u) {
            last->dwords = static_cast<std::uint8_t>(last->dwords + dwords);
        } else {
            plan.ops.push_back({static_cast<std::uint8_t>(src), static_cast<std::uint8_t>(dst), static_cast<std::uint8_t>(dwords), kind});
        }
        src += dwords;
        dst += out_dwords;
    };
    // Fields after a skip move up in the native record (src != dst); a skip at the end moves nothing.
    const auto skip = [&](UINT dwords) { src += dwords; };
    for (UINT i = 0; i < guest.NumArgumentDescs; ++i) {
        const auto& arg = guest.pArgumentDescs[i];
        const UINT type = static_cast<UINT>(arg.Type);
        if (src > kMaxRecordDwords) return refuse("the record is longer than 1020 bytes", type);
        D3D12_INDIRECT_ARGUMENT_DESC native = arg;
        bool emit = true;
        switch (type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: field(4, IndirectFieldKind::copy, 4); break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: field(5, IndirectFieldKind::copy, 5); break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: field(3, IndirectFieldKind::copy, 3); break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: field(4, IndirectFieldKind::view_address, 4); break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                if (!arg.Constant.Num32BitValuesToSet || arg.Constant.Num32BitValuesToSet > 64u)
                    return refuse("a constant argument sets no or more than 64 values", type);
                field(arg.Constant.Num32BitValuesToSet, IndirectFieldKind::copy, arg.Constant.Num32BitValuesToSet);
                plan.root_signature = true;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                field(2, IndirectFieldKind::read_address, 2);
                plan.root_signature = true;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                field(2, IndirectFieldKind::write_address, 2);
                plan.root_signature = true;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
                // D3D12_DISPATCH_RAYS_DESC: ray generation range, miss, hit group and callable tables
                // (range and stride), width, height, depth.
                field(4, IndirectFieldKind::table_address, 4);
                for (int table = 0; table < 3; ++table) {
                    field(4, IndirectFieldKind::table_address, 4);
                    field(2, IndirectFieldKind::copy, 2);
                }
                field(3, IndirectFieldKind::copy, 3);
                break;
            case kPadding: {
                const UINT bytes = FirstUnionDword(arg);
                if (bytes % 4u || bytes > 64u) return refuse("padding is not a multiple of 4 up to 64 bytes", type);
                skip(bytes / 4u);
                emit = false;
                break;
            }
            case kPrimitiveTopology: // equal to the bound pipeline's topology (GDKX)
            case kDpbbBreakBatch:    // a primitive binning hint
                skip(1);
                emit = false;
                break;
            case kDispatchL2:
                field(3, (FirstUnionDword(arg) & kUseThreadDimensions) ? IndirectFieldKind::thread_counts : IndirectFieldKind::copy, 3);
                native = {};
                native.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                break;
            case kDispatchX:
                field(4, IndirectFieldKind::dispatchx, 3);
                native = {};
                native.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                break;
            case kDescriptorTable:
                return refuse("an indirect descriptor table has no desktop equivalent", type);
            case kPipelineState:
                return refuse("an indirect pipeline state has no desktop equivalent", type);
            case kDispatchMeshX:
                return refuse("DispatchMeshX payload addressing has no desktop equivalent", type);
            case kFlushPipelineX:
                return refuse("a pipeline flush between indirect commands has no desktop equivalent", type);
            case kComputeShaderLaunchParametersX:
                return refuse("indirect compute shader launch parameters have no desktop equivalent", type);
            default:
                return refuse("unknown indirect argument type", type);
        }
        if (emit) plan.native.push_back(native);
    }
    if (src * 4u > guest.ByteStride) return refuse("the arguments exceed ByteStride", 0);
    if (plan.native.empty()) return refuse("the signature has no native arguments", 0);
    if (plan.ops.size() > kMaxIndirectFieldOps) return refuse("the record has more than 40 fields", 0);
    plan.rewrite = moved;
    plan.native_stride = moved ? dst * 4u : guest.ByteStride;
    return plan;
}

std::string DescribeIndirectSignature(const D3D12_COMMAND_SIGNATURE_DESC& guest) {
    char head[48];
    std::snprintf(head, sizeof(head), "stride=%u [", guest.ByteStride);
    std::string text = head;
    for (UINT i = 0; guest.pArgumentDescs && i < guest.NumArgumentDescs; ++i) {
        const auto& arg = guest.pArgumentDescs[i];
        const UINT type = static_cast<UINT>(arg.Type);
        char item[96];
        const char* name = TypeName(type);
        switch (type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                std::snprintf(item, sizeof(item), "VBV(slot %u)", arg.VertexBuffer.Slot);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                std::snprintf(item, sizeof(item), "CONSTANT(r%u+%u x%u)", arg.Constant.RootParameterIndex,
                              arg.Constant.DestOffsetIn32BitValues, arg.Constant.Num32BitValuesToSet);
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
            case kDescriptorTable:
                std::snprintf(item, sizeof(item), "%s(r%u)", name, arg.ConstantBufferView.RootParameterIndex);
                break;
            case kPadding:
            case kDispatchL2:
                std::snprintf(item, sizeof(item), "%s(0x%X)", name, FirstUnionDword(arg));
                break;
            default:
                if (name) std::snprintf(item, sizeof(item), "%s", name);
                else std::snprintf(item, sizeof(item), "type %u", type);
                break;
        }
        if (i) text += ' ';
        text += item;
    }
    text += ']';
    return text;
}

} // namespace xsx::d3d
