#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace xsx::d3d::abi {

// Classification of a guest vtable slot.
enum class SlotKind : std::uint32_t {
    implemented = 1, // real behaviour on the native device
    hint = 2,        // pure performance, debug or profiling hint without observable effect
    trap = 3,        // stops the title in a controlled way instead of dropping work
};

// Scarlett ID3D12GraphicsCommandList function table order (ABI facts: slot index -> method).
inline constexpr std::array<std::string_view, 150> kCommandListMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface",
    "SetName", "GetDevice", "GetType", "Close", "Reset", "ClearState",
    "DrawInstanced", "DrawIndexedInstanced", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource",
    "CopyTiles", "ResolveSubresource", "IASetPrimitiveTopology", "RSSetViewports", "RSSetScissorRects",
    "OMSetBlendFactor", "OMSetStencilRef", "SetPipelineState", "ResourceBarrier", "ExecuteBundle",
    // 28
    "BeginQuery", "EndQuery", "ResolveQueryData", "SetPredication",
    // 32
    "SetDescriptorHeaps", "SetComputeRootSignature", "SetGraphicsRootSignature",
    "SetComputeRootDescriptorTable", "SetGraphicsRootDescriptorTable",
    "SetComputeRoot32BitConstant", "SetGraphicsRoot32BitConstant",
    "SetComputeRoot32BitConstants", "SetGraphicsRoot32BitConstants",
    "SetComputeRootConstantBufferView", "SetGraphicsRootConstantBufferView",
    "SetComputeRootShaderResourceView", "SetGraphicsRootShaderResourceView",
    "SetComputeRootUnorderedAccessView", "SetGraphicsRootUnorderedAccessView",
    "IASetIndexBuffer", "IASetVertexBuffers", "SOSetTargets", "OMSetRenderTargets",
    "ClearDepthStencilView", "ClearRenderTargetView", "ClearUnorderedAccessViewUint",
    "ClearUnorderedAccessViewFloat", "DiscardResource",
    // 56
    "SetMarker", "BeginEvent", "EndEvent", "InsertGpuMarker", "InsertTimingMarker", "ExecuteIndirect",
    // 62
    "CopyMemoryToMemoryX", "FillMemoryWith32BitValueX", "FillMemoryWith64BitValueX",
    "FillMemoryWith128BitValueX", "SetOcclusionQueryControlX", "SetPerfectOcclusionQueriesX",
    "SetHiStencilControlX", "FlushPipelineX", "OMSetDepthBoundsX",
    // 71
    "Write32BitValueBottomOfPipeX", "Write64BitValueBottomOfPipeX", "Wait32BitValueX", "Wait64BitValueX",
    "SetPixelShaderDepthForceZOrderX", "ExecuteIndirectBundleX", "SetupOrderedAppendCounterX",
    "WriteGDSX", "ReadGDSX", "DispatchX",
    // 81
    "SetHiStencilStateX", "RSSetMSAAParametersX", "DrawIndexedX", "NopX", "CopyTextureRegionX",
    "CopyResourceX", "Deprecated_SetPredicationBufferX", "Deprecated_AdvancePredicationX",
    "ExecuteCommandListsX", "Write32BitValueTopOfPipeX",
    // 91
    "Write64BitValueTopOfPipeX", "Write32BitValueBottomOfShaderX", "GetExecutionCommandSizeX",
    "CloseBundleX", "KickoffX", "RSSetDepthBiasX", "SetGraphicsShaderLimitsX", "SetComputeShaderLimitsX",
    "SetResourceCompressionStateX", "DispatchMeshX",
    // 101
    "DriverHintX", "StartCountersX", "SampleCountersX", "StopCountersX",
    "SetDeferredPrimitiveBatchBinningX", "DeferredPrimitiveBreakBatchX",
    // 107 (ID3D12GraphicsCommandList1..4)
    "AtomicCopyBufferUINT", "AtomicCopyBufferUINT64", "OMSetDepthBounds", "SetSamplePositions",
    "ResolveSubresourceRegion", "SetViewInstanceMask", "WriteBufferImmediate", "SetProtectedResourceSession",
    "BeginRenderPass", "EndRenderPass", "InitializeMetaCommand", "ExecuteMetaCommand",
    // 119
    "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
    "CopyRaytracingAccelerationStructure", "SetPipelineState1", "DispatchRays", "CpuValidateResultX",
    "BuildRaytracingAccelerationStructureFromCanonicalBVH",
    // 126 (ID3D12GraphicsCommandList5..6)
    "RSSetShadingRate", "RSSetShadingRateImage", "RSSetShadingRateX", "DispatchMesh",
    "BuildRaytracingAccelerationStructureBatchedX", "SyncTopOfPipeX", "SyncBottomOfPipeX",
    "BuildRaytracingAccelerationStructureBatched2X", "DispatchRaysX", "PrefetchMemoryX",
    "PrefetchPipelineStateX", "Write32BitValueBottomOfPipe2X", "Write64BitValueBottomOfPipe2X", "ResetX",
    "ResourceBarrierX", "SetShaderScratchSpaceX", "OMSetSampleMaskX", "WritePRTLODStatisticsX",
    "EnableLiveDebuggingX", "SetComputeShaderLaunchParametersX",
    // 146 (ID3D12GraphicsCommandList7..8)
    "Barrier", "OMSetFrontAndBackStencilRef", "AllocateFromCommandAllocatorX",
    "RehydrateRaytracingAccelerationStructureBatchedX",
};

// Slots the guest table defines. Our table has room for later revisions; those slots stop the title.
inline constexpr unsigned kCommandListSlotsDefined = static_cast<unsigned>(kCommandListMethods.size());
inline constexpr unsigned kCommandListSlotCapacity = 192;

constexpr std::string_view CommandListMethod(unsigned slot) noexcept {
    return slot < kCommandListMethods.size() ? kCommandListMethods[slot] : std::string_view("<slot beyond guest table>");
}

// Slot of a method, for callers that invoke the guest table directly.
consteval unsigned CommandListSlot(std::string_view method) {
    for (unsigned slot = 0; slot < kCommandListMethods.size(); ++slot)
        if (kCommandListMethods[slot] == method) return slot;
    throw "unknown command list method";
}

} // namespace xsx::d3d::abi
