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

enum class Interface : std::uint32_t {
    CommandList,
    Device,
    CommandQueue,
    PipelineState,
    Resource,
    Fence,
    DescriptorHeap,
    CommandAllocator,
    StateObjectProperties,
    DxgiOutput,
    DxgiAdapter,
    DxgiDevice,
};

// Scarlett function table order (ABI facts: slot index -> method name). The DXGI adapter
// and device tables continue with the public Windows SDK layout of their later revisions.
inline constexpr std::array<std::string_view, 150> kCommandListMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "GetType", "Close", "Reset", "ClearState", "DrawInstanced", "DrawIndexedInstanced", "Dispatch",
    "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource",
    "IASetPrimitiveTopology", "RSSetViewports", "RSSetScissorRects", "OMSetBlendFactor", "OMSetStencilRef",
    "SetPipelineState", "ResourceBarrier", "ExecuteBundle", "BeginQuery", "EndQuery", "ResolveQueryData",
    "SetPredication", "SetDescriptorHeaps", "SetComputeRootSignature", "SetGraphicsRootSignature",
    "SetComputeRootDescriptorTable", "SetGraphicsRootDescriptorTable", "SetComputeRoot32BitConstant",
    "SetGraphicsRoot32BitConstant", "SetComputeRoot32BitConstants", "SetGraphicsRoot32BitConstants",
    "SetComputeRootConstantBufferView", "SetGraphicsRootConstantBufferView", "SetComputeRootShaderResourceView",
    "SetGraphicsRootShaderResourceView", "SetComputeRootUnorderedAccessView", "SetGraphicsRootUnorderedAccessView",
    "IASetIndexBuffer", "IASetVertexBuffers", "SOSetTargets", "OMSetRenderTargets", "ClearDepthStencilView",
    "ClearRenderTargetView", "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat", "DiscardResource",
    "SetMarker", "BeginEvent", "EndEvent", "InsertGpuMarker", "InsertTimingMarker", "ExecuteIndirect",
    "CopyMemoryToMemoryX", "FillMemoryWith32BitValueX", "FillMemoryWith64BitValueX", "FillMemoryWith128BitValueX",
    "SetOcclusionQueryControlX", "SetPerfectOcclusionQueriesX", "SetHiStencilControlX", "FlushPipelineX",
    "OMSetDepthBoundsX", "Write32BitValueBottomOfPipeX", "Write64BitValueBottomOfPipeX", "Wait32BitValueX",
    "Wait64BitValueX", "SetPixelShaderDepthForceZOrderX", "ExecuteIndirectBundleX", "SetupOrderedAppendCounterX",
    "WriteGDSX", "ReadGDSX", "DispatchX", "SetHiStencilStateX", "RSSetMSAAParametersX", "DrawIndexedX", "NopX",
    "CopyTextureRegionX", "CopyResourceX", "Deprecated_SetPredicationBufferX", "Deprecated_AdvancePredicationX",
    "ExecuteCommandListsX", "Write32BitValueTopOfPipeX", "Write64BitValueTopOfPipeX",
    "Write32BitValueBottomOfShaderX", "GetExecutionCommandSizeX", "CloseBundleX", "KickoffX", "RSSetDepthBiasX",
    "SetGraphicsShaderLimitsX", "SetComputeShaderLimitsX", "SetResourceCompressionStateX", "DispatchMeshX",
    "DriverHintX", "StartCountersX", "SampleCountersX", "StopCountersX", "SetDeferredPrimitiveBatchBinningX",
    "DeferredPrimitiveBreakBatchX", "AtomicCopyBufferUINT", "AtomicCopyBufferUINT64", "OMSetDepthBounds",
    "SetSamplePositions", "ResolveSubresourceRegion", "SetViewInstanceMask", "WriteBufferImmediate",
    "SetProtectedResourceSession", "BeginRenderPass", "EndRenderPass", "InitializeMetaCommand",
    "ExecuteMetaCommand", "BuildRaytracingAccelerationStructure",
    "EmitRaytracingAccelerationStructurePostbuildInfo", "CopyRaytracingAccelerationStructure", "SetPipelineState1",
    "DispatchRays", "CpuValidateResultX", "BuildRaytracingAccelerationStructureFromCanonicalBVH",
    "RSSetShadingRate", "RSSetShadingRateImage", "RSSetShadingRateX", "DispatchMesh",
    "BuildRaytracingAccelerationStructureBatchedX", "SyncTopOfPipeX", "SyncBottomOfPipeX",
    "BuildRaytracingAccelerationStructureBatched2X", "DispatchRaysX", "PrefetchMemoryX", "PrefetchPipelineStateX",
    "Write32BitValueBottomOfPipe2X", "Write64BitValueBottomOfPipe2X", "ResetX", "ResourceBarrierX",
    "SetShaderScratchSpaceX", "OMSetSampleMaskX", "WritePRTLODStatisticsX", "EnableLiveDebuggingX",
    "SetComputeShaderLaunchParametersX", "Barrier", "OMSetFrontAndBackStencilRef", "AllocateFromCommandAllocatorX",
    "RehydrateRaytracingAccelerationStructureBatchedX",
};
inline constexpr std::array<std::string_view, 139> kDeviceMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetNodeCount", "CreateCommandQueue", "CreateCommandAllocator", "CreateGraphicsPipelineState",
    "CreateComputePipelineState", "CreateCommandList", "CheckFeatureSupport", "CreateDescriptorHeap",
    "GetDescriptorHandleIncrementSize", "CreateRootSignature", "CreateConstantBufferView",
    "CreateShaderResourceView", "CreateUnorderedAccessView", "CreateRenderTargetView", "CreateDepthStencilView",
    "CreateSampler", "CopyDescriptors", "CopyDescriptorsSimple", "GetResourceAllocationInfo",
    "GetCustomHeapProperties", "CreateCommittedResource", "CreateHeap", "CreatePlacedResource",
    "CreateReservedResource", "CreateSharedHandle", "OpenSharedHandle", "OpenSharedHandleByName", "MakeResident",
    "Evict", "CreateFence", "GetDeviceRemovedReason", "GetCopyableFootprints", "CreateQueryHeap",
    "SetStablePowerState", "CreateCommandSignature", "GetResourceTiling", "GetAdapterLuid", "CreatePlacedResourceX",
    "CreateComponentPlacedResourceX", "CreatePlacedShaderResourceViewX", "CreatePlacedUnorderedAccessViewX",
    "CreateCommandQueueX", "SetDriverHintX", "SetHangCallbacksX", "ReportGpuHangX", "SetDebugFlagsX",
    "GetDebugFlagsX", "SetDebugCallbackX", "CreateDerivedGraphicsPipelineStateX", "SerializeGraphicsPipelineStateX",
    "DeserializeGraphicsPipelineStateX", "EnableManualGraphicsTLBInvalidationX", "GetDefaultMSAAParametersX",
    "CreateGraphicsPipelineStateX", "CreateSamplerX", "CreateComputePipelineStateX",
    "CreateDerivedComputePipelineStateX", "RegisterCustomFenceLocationX", "UnregisterCustomFenceLocationX",
    "SerializeComputePipelineStateX", "DeserializeComputePipelineStateX", "GetGpuHardwareConfigurationX",
    "SetDebugErrorFilterX", "CreatePlacedRawShaderResourceViewX", "CreatePlacedRawUnorderedAccessViewX",
    "SetGpuMemoryPriorityX", "CreateCommandListX", "RegisterPagePoolX", "UnregisterPagePoolX",
    "CreateCommittedResourceX", "CreateComponentPlacedResourceX1", "SetFrameIntervalX", "ScheduleFrameEventX",
    "WaitFrameEventX", "GetFrameStatisticsX", "CreateCounterSetX", "CreatePipelineLibrary",
    "SetEventOnMultipleFenceCompletion", "SetResidencyPriority", "CreatePipelineState",
    "OpenExistingHeapFromAddress", "OpenExistingHeapFromFileMapping", "EnqueueMakeResident", "CreateCommandList1",
    "CreateProtectedResourceSession", "CreateCommittedResource1", "CreateHeap1", "CreateReservedResource1",
    "GetResourceAllocationInfo1", "CreateLifetimeTracker", "RemoveDevice", "EnumerateMetaCommands",
    "EnumerateMetaCommandParameters", "CreateMetaCommand", "CreateStateObject",
    "GetRaytracingAccelerationStructurePrebuildInfo", "CheckDriverMatchingIdentifier",
    "StoreDXRStateObjectDescX_DeprecatedUnused", "SetBackgroundProcessingMode", "AddToStateObject",
    "CreateProtectedResourceSession1", "GetResourceAllocationInfo2", "CreateCommittedResource2",
    "CreatePlacedResource1", "CreateSamplerFeedbackUnorderedAccessViewX", "GetCopyableFootprints1",
    "CreateMinMipShaderResourceViewX", "SerializeStateObjectX", "DeserializeStateObjectX",
    "GetRaytracingAccelerationStructurePrebuildInfoX", "GetShaderResourceViewPRTLODIndexX",
    "SetShaderResourceViewPRTLODIndexX", "AddBlobToGpuHangDumpX", "RegisterPagePool2X",
    "SetShaderRecompileCallbackX", "SetCompileTimeShaderPdbPathX", "XboxReserved1", "CreateCommandQueue1",
    "CreateShaderCacheSession", "ShaderCacheControl", "CreateCommittedResource3", "CreatePlacedResource2",
    "CreateReservedResource2", "CreateSampler2", "EnableLiveDebuggingX", "ReportGpuHaltX", "CreatePlacedResourceX1",
    "CreateComponentPlacedResourceX2", "IsLiveDebugServerActiveX", "RehydrateRaytracingAccelerationStructureX",
    "ValidateAccelerationStructureBuildDescCrc32X", "QueryBVHStatsCPUX",
};
inline constexpr std::array<std::string_view, 38> kCommandQueueMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "UpdateTileMappings", "CopyTileMappings", "ExecuteCommandLists", "SetMarker", "BeginEvent",
    "EndEvent", "InsertGpuMarker", "InsertTimingMarker", "Signal", "Wait", "GetTimestampFrequency",
    "GetClockCalibration", "PIXGpuCaptureNextFrame", "PIXGpuBeginCapture", "PIXGpuEndCapture", "SuspendX",
    "ResumeX", "SignalX", "InvalidateGraphicsTLBX", "KickoffX", "GetDesc", "CopyPageMappingsX",
    "ClearPageMappingsX", "CopyPageMappingsBatchX", "PresentX", "SetHDRToneMapperX", "Signal2X",
    "ExecuteCommandLists2X", "EnableLiveDebuggingX", "WaitX",
};
inline constexpr std::array<std::string_view, 14> kPipelineStateMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "GetCachedBlob", "GetGraphicsDesc", "GetComputeDesc", "GetInformationX", "SetOptionX",
    "PatchShadersX",
};
inline constexpr std::array<std::string_view, 20> kResourceMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "Map", "Unmap", "GetDesc", "GetGPUVirtualAddress", "WriteToSubresource", "ReadFromSubresource",
    "GetHeapProperties", "GetPlacementDescX", "GetValidationFlagsX", "SetValidationFlagsX",
    "GetProtectedResourceSession", "GetDesc1",
};
inline constexpr std::array<std::string_view, 13> kFenceMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "GetCompletedValue", "SetEventOnCompletion", "Signal", "GetCreationFlags", "GetGpuAddressX",
};
inline constexpr std::array<std::string_view, 12> kDescriptorHeapMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "GetDesc", "GetCPUDescriptorHandleForHeapStart", "GetGPUDescriptorHandleForHeapStart",
    "GetSamplerBorderColorTableX",
};
inline constexpr std::array<std::string_view, 10> kCommandAllocatorMethods = {
    "QueryInterface", "AddRef", "Release", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "SetName",
    "GetDevice", "Reset", "SetAllocatorCallbackX",
};
inline constexpr std::array<std::string_view, 8> kStateObjectPropertiesMethods = {
    "QueryInterface", "AddRef", "Release", "GetShaderIdentifier", "GetShaderStackSize", "GetPipelineStackSize",
    "SetPipelineStackSize", "GetInformationX",
};
inline constexpr std::array<std::string_view, 22> kDxgiOutputMethods = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "GetDesc", "GetDisplayModeList", "FindClosestMatchingMode", "WaitForVBlank", "TakeOwnership",
    "ReleaseOwnership", "GetGammaControlCapabilities", "SetGammaControl", "GetGammaControl", "SetDisplaySurface",
    "GetDisplaySurfaceData", "GetFrameStatistics", "GetRefreshRate", "GetAspectRatio", "GetDisplayModeListX",
};
inline constexpr std::array<std::string_view, 19> kDxgiAdapterMethods = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "EnumOutputs", "GetDesc", "CheckInterfaceSupport", "GetDesc1", "GetDesc2",
    "RegisterHardwareContentProtectionTeardownStatusEvent", "UnregisterHardwareContentProtectionTeardownStatus",
    "QueryVideoMemoryInfo", "SetVideoMemoryReservation", "RegisterVideoMemoryBudgetChangeNotificationEvent",
    "UnregisterVideoMemoryBudgetChangeNotification", "GetDesc3",
};
inline constexpr std::array<std::string_view, 20> kDxgiDeviceMethods = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "GetAdapter", "CreateSurface", "QueryResourceResidency", "SetGPUThreadPriority",
    "GetGPUThreadPriority", "SetMaximumFrameLatency", "GetMaximumFrameLatency", "OfferResources",
    "ReclaimResources", "EnqueueSetEvent", "Trim", "OfferResources1", "ReclaimResources1",
};

constexpr std::string_view InterfaceName(Interface i) noexcept {
    switch (i) {
        case Interface::CommandList: return "ID3D12GraphicsCommandList";
        case Interface::Device: return "ID3D12Device";
        case Interface::CommandQueue: return "ID3D12CommandQueue";
        case Interface::PipelineState: return "ID3D12PipelineState";
        case Interface::Resource: return "ID3D12Resource";
        case Interface::Fence: return "ID3D12Fence";
        case Interface::DescriptorHeap: return "ID3D12DescriptorHeap";
        case Interface::CommandAllocator: return "ID3D12CommandAllocator";
        case Interface::StateObjectProperties: return "ID3D12StateObjectProperties";
        case Interface::DxgiOutput: return "IDXGIOutput";
        case Interface::DxgiAdapter: return "IDXGIAdapter";
        case Interface::DxgiDevice: return "IDXGIDevice";
    }
    return "<unknown interface>";
}

constexpr std::string_view MethodName(Interface i, unsigned slot) noexcept {
    const auto pick = [slot](const auto& methods) {
        return slot < methods.size() ? methods[slot] : std::string_view("<slot beyond guest table>");
    };
    switch (i) {
        case Interface::CommandList: return pick(kCommandListMethods);
        case Interface::Device: return pick(kDeviceMethods);
        case Interface::CommandQueue: return pick(kCommandQueueMethods);
        case Interface::PipelineState: return pick(kPipelineStateMethods);
        case Interface::Resource: return pick(kResourceMethods);
        case Interface::Fence: return pick(kFenceMethods);
        case Interface::DescriptorHeap: return pick(kDescriptorHeapMethods);
        case Interface::CommandAllocator: return pick(kCommandAllocatorMethods);
        case Interface::StateObjectProperties: return pick(kStateObjectPropertiesMethods);
        case Interface::DxgiOutput: return pick(kDxgiOutputMethods);
        case Interface::DxgiAdapter: return pick(kDxgiAdapterMethods);
        case Interface::DxgiDevice: return pick(kDxgiDeviceMethods);
    }
    return "<unknown interface>";
}

// Slot of a method, for callers that invoke a guest table directly.
consteval unsigned Slot(Interface i, std::string_view method) {
    for (unsigned slot = 0; slot < 256; ++slot)
        if (MethodName(i, slot) == method) return slot;
    throw "unknown method";
}

} // namespace xsx::d3d::abi
