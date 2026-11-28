#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include "common/logger.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xsx::d3d {

// UMA mappings may change between validating residency and reading the source.
bool CopyTextureSource(void* dst, const void* src, std::size_t count) noexcept {
    __try {
        std::memcpy(dst, src, count);
        return true;
    } __except ((GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                 GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

namespace {

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID pSrcData,
                                       SIZE_T SrcDataSize,
                                       LPCSTR pSourceName,
                                       const D3D_SHADER_MACRO* pDefines,
                                       ID3DInclude* pInclude,
                                       LPCSTR pEntrypoint,
                                       LPCSTR pTarget,
                                       UINT Flags1,
                                       UINT Flags2,
                                       ID3DBlob** ppCode,
                                       ID3DBlob** ppErrorMsgs);

using PfnSerializeRootSig = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,
                                             D3D_ROOT_SIGNATURE_VERSION,
                                             ID3DBlob**,
                                             ID3DBlob**);

constexpr char kUntileHlsl[] = R"hlsl(
cbuffer UntileParams : register(b0)
{
    uint ElemWidth;
    uint ElemHeight;
    uint BytesPerElement;
    uint DstRowPitch;
    uint TilesPerRow;
    uint Reserved0;
    uint Reserved1;
    uint Reserved2;
};

ByteAddressBuffer TiledSrc : register(t0);
RWByteAddressBuffer LinearDst : register(u0);

uint EncodeMorton8x8(uint x, uint y)
{
    x &= 7u;
    y &= 7u;
    uint r = 0u;
    [unroll]
    for (uint b = 0u; b < 3u; ++b)
    {
        r |= ((x >> b) & 1u) << (2u * b);
        r |= ((y >> b) & 1u) << (2u * b + 1u);
    }
    return r;
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= ElemWidth || dtid.y >= ElemHeight)
    {
        return;
    }
    uint tileIdx = (dtid.y >> 3) * TilesPerRow + (dtid.x >> 3);
    uint morton = EncodeMorton8x8(dtid.x, dtid.y);
    uint srcByte = (tileIdx * 64u + morton) * BytesPerElement;
    uint dstByte = dtid.y * DstRowPitch + dtid.x * BytesPerElement;

    if (BytesPerElement == 16u)
    {
        LinearDst.Store4(dstByte, TiledSrc.Load4(srcByte));
    }
    else if (BytesPerElement == 8u)
    {
        LinearDst.Store2(dstByte, TiledSrc.Load2(srcByte));
    }
    else if (BytesPerElement == 4u)
    {
        LinearDst.Store(dstByte, TiledSrc.Load(srcByte));
    }
    else
    {
        uint wordAddr = dstByte & ~3u;
        uint srcWord = TiledSrc.Load(srcByte & ~3u);
        uint bitMask = (BytesPerElement == 2u) ? 0xFFFFu : 0xFFu;
        uint val = (srcWord >> ((srcByte & 3u) * 8u)) & bitMask;
        uint shiftDst = (dstByte & 3u) * 8u;
        LinearDst.InterlockedAnd(wordAddr, ~(bitMask << shiftDst));
        LinearDst.InterlockedOr(wordAddr, val << shiftDst);
    }
}
)hlsl";

constexpr char kGfx10DetileHlsl[] = R"hlsl(
cbuffer Gfx10DetileConsts : register(b0)
{
    uint ElemWidth;
    uint ElemHeight;
    uint BytesPerElement;
    uint DstRowPitch;

    uint BlkWidthLog2;
    uint BlkHeightLog2;
    uint BlkSizeLog2;
    uint BlocksPerRow;

    uint MipTailCoordX;
    uint MipTailCoordY;
    uint SliceBaseOffset;
    uint SliceXor;

    uint PackedMaskX0;
    uint PackedMaskX1;
    uint PackedMaskX2;
    uint PackedMaskX3;
    uint PackedMaskX4;
    uint PackedMaskX5;

    uint PackedMaskY0;
    uint PackedMaskY1;
    uint PackedMaskY2;
    uint PackedMaskY3;
    uint PackedMaskY4;
    uint PackedMaskY5;
    uint PackedMaskZ0, PackedMaskZ1, PackedMaskZ2, PackedMaskZ3, PackedMaskZ4, PackedMaskZ5;
    uint BlkDepthLog2;
    uint DepthGroupStride;
};

ByteAddressBuffer   TiledSrc  : register(t0);
RWByteAddressBuffer LinearDst : register(u0);

uint EvalMaskPair(uint r, uint coord, uint bit0, uint pair)
{
    if ((coord & (1u << bit0)) != 0u)        r ^= (pair & 0xFFFFu);
    if ((coord & (1u << (bit0 + 1u))) != 0u) r ^= (pair >> 16);
    return r;
}

uint EvalMaskX(uint x)
{
    uint r = 0u;
    r = EvalMaskPair(r, x, 0u,  PackedMaskX0);
    r = EvalMaskPair(r, x, 2u,  PackedMaskX1);
    r = EvalMaskPair(r, x, 4u,  PackedMaskX2);
    r = EvalMaskPair(r, x, 6u,  PackedMaskX3);
    r = EvalMaskPair(r, x, 8u,  PackedMaskX4);
    r = EvalMaskPair(r, x, 10u, PackedMaskX5);
    return r;
}

uint EvalMaskY(uint y)
{
    uint r = 0u;
    r = EvalMaskPair(r, y, 0u,  PackedMaskY0);
    r = EvalMaskPair(r, y, 2u,  PackedMaskY1);
    r = EvalMaskPair(r, y, 4u,  PackedMaskY2);
    r = EvalMaskPair(r, y, 6u,  PackedMaskY3);
    r = EvalMaskPair(r, y, 8u,  PackedMaskY4);
    r = EvalMaskPair(r, y, 10u, PackedMaskY5);
    return r;
}

uint ComputeGfx10SrcByte(uint x, uint y, uint yXorTerm, uint zBase)
{
    uint xEff   = x + MipTailCoordX;
    uint xb     = x >> BlkWidthLog2;
    uint yb     = y >> BlkHeightLog2;
    uint blkIdx = yb * BlocksPerRow + xb;
    uint inBlk  = EvalMaskX(xEff) ^ yXorTerm ^ SliceXor;
    return SliceBaseOffset + zBase + (blkIdx << BlkSizeLog2) + inBlk;
}

uint LoadByteAt(uint byteAddr)
{
    uint w = TiledSrc.Load(byteAddr & ~3u);
    return (w >> ((byteAddr & 3u) * 8u)) & 0xFFu;
}

uint LoadU16At(uint byteAddr)
{
    uint w = TiledSrc.Load(byteAddr & ~3u);
    return (w >> ((byteAddr & 2u) * 8u)) & 0xFFFFu;
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.y >= ElemHeight)
        return;

    uint yEff     = dtid.y + MipTailCoordY;
    uint yXorTerm = EvalMaskY(yEff);
    uint zBase = (dtid.z >> BlkDepthLog2) * DepthGroupStride;
    if (dtid.z != 0) {
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 0u, PackedMaskZ0);
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 2u, PackedMaskZ1);
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 4u, PackedMaskZ2);
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 6u, PackedMaskZ3);
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 8u, PackedMaskZ4);
        yXorTerm = EvalMaskPair(yXorTerm, dtid.z, 10u, PackedMaskZ5);
    }
    uint rowBase = (dtid.z * ElemHeight + dtid.y) * DstRowPitch;

    if (BytesPerElement == 16u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm, zBase);
        uint dstByte = rowBase + (dtid.x << 4);
        LinearDst.Store4(dstByte, TiledSrc.Load4(srcByte));
    }
    else if (BytesPerElement == 8u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm, zBase);
        uint dstByte = rowBase + (dtid.x << 3);
        LinearDst.Store2(dstByte, TiledSrc.Load2(srcByte));
    }
    else if (BytesPerElement == 4u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm, zBase);
        uint dstByte = rowBase + (dtid.x << 2);
        LinearDst.Store(dstByte, TiledSrc.Load(srcByte));
    }
    else if (BytesPerElement == 2u)
    {
        uint x0 = dtid.x << 1;
        if (x0 >= ElemWidth) return;
        uint v0 = LoadU16At(ComputeGfx10SrcByte(x0, dtid.y, yXorTerm, zBase));
        uint v1 = (x0 + 1u < ElemWidth) ? LoadU16At(ComputeGfx10SrcByte(x0 + 1u, dtid.y, yXorTerm, zBase)) : 0u;
        uint dstByte = rowBase + (x0 << 1);
        LinearDst.Store(dstByte, v0 | (v1 << 16));
    }
    else
    {
        uint x0 = dtid.x << 2;
        if (x0 >= ElemWidth) return;
        uint b0 = LoadByteAt(ComputeGfx10SrcByte(x0, dtid.y, yXorTerm, zBase));
        uint b1 = (x0 + 1u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 1u, dtid.y, yXorTerm, zBase)) : 0u;
        uint b2 = (x0 + 2u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 2u, dtid.y, yXorTerm, zBase)) : 0u;
        uint b3 = (x0 + 3u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 3u, dtid.y, yXorTerm, zBase)) : 0u;
        uint dstByte = rowBase + x0;
        LinearDst.Store(dstByte, b0 | (b1 << 8) | (b2 << 16) | (b3 << 24));
    }
}
)hlsl";

constexpr std::uint64_t kStagingPageBytes = 2ULL << 20;
constexpr std::uint64_t kFreePageBudget = 32ULL << 20;

std::uint32_t AlignUpU32(std::uint32_t val, std::uint32_t align) noexcept {
    return (align <= 1u) ? val : ((val + align - 1u) & ~(align - 1u));
}

std::uint64_t AlignUpU64(std::uint64_t val, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? val : ((val + align - 1ULL) & ~(align - 1ULL));
}

ID3D12Resource* CreateCommittedBuffer(ID3D12Device* dev,
                                      D3D12_HEAP_TYPE heap_type,
                                      std::uint64_t bytes,
                                      D3D12_RESOURCE_FLAGS flags,
                                      D3D12_RESOURCE_STATES initial_state) noexcept {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Alignment = 0;
    rd.Width = (bytes + 255ULL) & ~255ULL;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.SampleDesc.Quality = 0;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;

    ID3D12Resource* res = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initial_state, nullptr,
                                            IID_PPV_ARGS(&res)))) {
        return nullptr;
    }
    TraceGpuResource(dev, res, "detiler.buffer");
    return res;
}

bool ProbeGpuUploadHeapSupport(ID3D12Device* dev) noexcept {
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 features{};
    return SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &features, sizeof(features))) &&
           features.GPUUploadHeapSupported;
}

} // namespace

// ===========================================================================
// Bestehender D3D12ComputeUntiler (PKT-05)
// ===========================================================================
D3D12ComputeUntiler::~D3D12ComputeUntiler() {
    Shutdown();
}

void D3D12ComputeUntiler::Shutdown() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cmd_list_) { cmd_list_->Release(); cmd_list_ = nullptr; }
    if (allocator_) { allocator_->Release(); allocator_ = nullptr; }
    if (pso_) { pso_->Release(); pso_ = nullptr; }
    if (root_sig_) { root_sig_->Release(); root_sig_ = nullptr; }
    if (fence_) { fence_->Release(); fence_ = nullptr; }
    if (fence_event_) { CloseHandle(fence_event_); fence_event_ = nullptr; }
    initialized_ = false;
}

HRESULT D3D12ComputeUntiler::Initialize(ID3D12Device* native_device) noexcept {
    if (!native_device) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return S_OK;

    HMODULE h_d3dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h_d3dc || !h_d3d12) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    auto fn_compile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(h_d3dc, "D3DCompile"));
    auto fn_ser_rs = reinterpret_cast<PfnSerializeRootSig>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
    if (!fn_compile || !fn_ser_rs) {
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    ID3DBlob* cs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = fn_compile(kUntileHlsl, sizeof(kUntileHlsl) - 1, "untile_cs.hlsl", nullptr, nullptr,
                            "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &err_blob);
    if (err_blob) {
        if (FAILED(hr)) {
            XSX_LOG_ERROR("d3d12_xs.dll", std::string("Untile shader compile error: ") +
                                              static_cast<const char*>(err_blob->GetBufferPointer()));
        }
        err_blob->Release();
    }
    if (FAILED(hr) || !cs_blob) {
        return hr;
    }

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 8;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].Descriptor.RegisterSpace = 0;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = params;

    ID3DBlob* rs_blob = nullptr;
    hr = fn_ser_rs(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob, nullptr);
    if (SUCCEEDED(hr) && rs_blob) {
        hr = native_device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                                IID_PPV_ARGS(&root_sig_));
        rs_blob->Release();
    }
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root_sig_;
        pso_desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
        pso_desc.CS.BytecodeLength = cs_blob->GetBufferSize();
        hr = native_device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso_));
    }
    cs_blob->Release();

    if (SUCCEEDED(hr)) {
        hr = native_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_));
    }
    if (SUCCEEDED(hr)) {
        hr = native_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_, pso_,
                                              IID_PPV_ARGS(&cmd_list_));
        if (SUCCEEDED(hr) && cmd_list_) {
            cmd_list_->Close();
        }
    }
    if (SUCCEEDED(hr)) {
        hr = native_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event_) hr = HRESULT_FROM_WIN32(GetLastError());
    }

    if (SUCCEEDED(hr)) {
        initialized_ = true;
        XSX_LOG_INFO("d3d12_xs.dll", "GPU Compute Untiler (cs_5_0 Morton 8x8) initialized");
    } else {
        if (cmd_list_) { cmd_list_->Release(); cmd_list_ = nullptr; }
        if (allocator_) { allocator_->Release(); allocator_ = nullptr; }
        if (pso_) { pso_->Release(); pso_ = nullptr; }
        if (root_sig_) { root_sig_->Release(); root_sig_ = nullptr; }
        if (fence_) { fence_->Release(); fence_ = nullptr; }
        if (fence_event_) { CloseHandle(fence_event_); fence_event_ = nullptr; }
    }
    return hr;
}

HRESULT D3D12ComputeUntiler::Untile2D(ID3D12Device* native_device,
                                      ID3D12CommandQueue* native_queue,
                                      const void* tiled_src_bytes,
                                      std::size_t tiled_src_size,
                                      std::uint32_t elem_width,
                                      std::uint32_t elem_height,
                                      std::uint32_t bytes_per_element,
                                      std::uint32_t dst_row_pitch,
                                      void* linear_dst_out,
                                      std::size_t linear_dst_size) noexcept {
    if (!native_device || !native_queue || !tiled_src_bytes || !linear_dst_out ||
        elem_width == 0u || elem_height == 0u) {
        return E_INVALIDARG;
    }
    if (bytes_per_element != 1u && bytes_per_element != 2u && bytes_per_element != 4u &&
        bytes_per_element != 8u && bytes_per_element != 16u) {
        return E_INVALIDARG;
    }
    const std::size_t min_row_bytes = static_cast<std::size_t>(elem_width) * bytes_per_element;
    if (dst_row_pitch < min_row_bytes || (dst_row_pitch & 3u) != 0u) {
        return E_INVALIDARG;
    }
    const std::size_t required_dst = static_cast<std::size_t>(dst_row_pitch) * elem_height;
    if (linear_dst_size < required_dst) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    const std::uint32_t tiles_x = (elem_width + 7u) / 8u;
    const std::uint32_t tiles_y = (elem_height + 7u) / 8u;
    if (tiles_x > 65535u || tiles_y > 65535u) {
        return E_INVALIDARG;
    }
    const std::size_t required_src =
        static_cast<std::size_t>(tiles_x) * tiles_y * 64u * bytes_per_element;
    if (tiled_src_size < required_src) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    if (tiled_src_size > 0x7FFFFFFFULL || required_dst > 0x7FFFFFFFULL) {
        return E_INVALIDARG;
    }

    HRESULT hr = Initialize(native_device);
    if (FAILED(hr)) return hr;

    std::lock_guard<std::mutex> lock(mutex_);

    const std::uint64_t src_bytes_aligned = (std::max<std::uint64_t>)(256ULL, tiled_src_size);
    const std::uint64_t dst_bytes_aligned = (std::max<std::uint64_t>)(256ULL, required_dst);

    ID3D12Resource* upload_buf = CreateCommittedBuffer(
        native_device, D3D12_HEAP_TYPE_UPLOAD, src_bytes_aligned,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* gpu_src = CreateCommittedBuffer(
        native_device, D3D12_HEAP_TYPE_DEFAULT, src_bytes_aligned,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* gpu_dst = CreateCommittedBuffer(
        native_device, D3D12_HEAP_TYPE_DEFAULT, dst_bytes_aligned,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource* readback_buf = CreateCommittedBuffer(
        native_device, D3D12_HEAP_TYPE_READBACK, dst_bytes_aligned,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    auto cleanup_bufs = [&]() {
        if (upload_buf) upload_buf->Release();
        if (gpu_src) gpu_src->Release();
        if (gpu_dst) gpu_dst->Release();
        if (readback_buf) readback_buf->Release();
    };

    if (!upload_buf || !gpu_src || !gpu_dst || !readback_buf) {
        cleanup_bufs();
        return E_OUTOFMEMORY;
    }

    void* mapped_up = nullptr;
    D3D12_RANGE zero_range{0, 0};
    hr = upload_buf->Map(0, &zero_range, &mapped_up);
    if (FAILED(hr)) {
        cleanup_bufs();
        return hr;
    }
    std::memcpy(mapped_up, tiled_src_bytes, tiled_src_size);
    upload_buf->Unmap(0, nullptr);

    hr = allocator_->Reset();
    if (SUCCEEDED(hr)) hr = cmd_list_->Reset(allocator_, pso_);
    if (FAILED(hr)) {
        cleanup_bufs();
        return hr;
    }

    cmd_list_->CopyBufferRegion(gpu_src, 0, upload_buf, 0, tiled_src_size);

    D3D12_RESOURCE_BARRIER to_srv{};
    to_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_srv.Transition.pResource = gpu_src;
    to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    to_srv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd_list_->ResourceBarrier(1, &to_srv);

    const std::uint32_t consts[8] = {
        elem_width, elem_height, bytes_per_element, dst_row_pitch, tiles_x, 0u, 0u, 0u
    };
    cmd_list_->SetComputeRootSignature(root_sig_);
    cmd_list_->SetComputeRoot32BitConstants(0, 8, consts, 0);
    cmd_list_->SetComputeRootShaderResourceView(1, gpu_src->GetGPUVirtualAddress());
    cmd_list_->SetComputeRootUnorderedAccessView(2, gpu_dst->GetGPUVirtualAddress());
    cmd_list_->Dispatch(tiles_x, tiles_y, 1u);

    D3D12_RESOURCE_BARRIER to_copy[2]{};
    to_copy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    to_copy[0].UAV.pResource = gpu_dst;
    to_copy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy[1].Transition.pResource = gpu_dst;
    to_copy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd_list_->ResourceBarrier(2, to_copy);

    cmd_list_->CopyBufferRegion(readback_buf, 0, gpu_dst, 0, required_dst);
    hr = cmd_list_->Close();
    if (SUCCEEDED(hr)) {
        ID3D12CommandList* lists[1] = {cmd_list_};
        native_queue->ExecuteCommandLists(1, lists);
        const std::uint64_t wait_val = ++fence_value_;
        hr = native_queue->Signal(fence_, wait_val);
        if (SUCCEEDED(hr) && fence_->GetCompletedValue() < wait_val) {
            hr = fence_->SetEventOnCompletion(wait_val, fence_event_);
            if (SUCCEEDED(hr)) {
                WaitForSingleObject(fence_event_, 10000u);
            }
        }
    }

    if (SUCCEEDED(hr)) {
        void* mapped_rb = nullptr;
        D3D12_RANGE read_range{0, required_dst};
        hr = readback_buf->Map(0, &read_range, &mapped_rb);
        if (SUCCEEDED(hr) && mapped_rb) {
            std::memcpy(linear_dst_out, mapped_rb, required_dst);
            readback_buf->Unmap(0, &zero_range);
        }
    }

    cleanup_bufs();
    return hr;
}

// ===========================================================================
// D3D12Gfx10Detiler (PKT-21 / PKT-25 bounded scratch groups)
// ===========================================================================
D3D12Gfx10Detiler::~D3D12Gfx10Detiler() {
    Shutdown();
}

void D3D12Gfx10Detiler::RecyclePagesLocked(Pages& used, Pages& free) noexcept {
    if (used.empty()) return;
    std::uint64_t pooled = 0;
    for (const auto& page : free) pooled += page.capacity;
    for (auto& page : used) {
        if (page.capacity <= kFreePageBudget - pooled) {
            pooled += page.capacity;
            page.used = 0;
            free.push_back(std::move(page));
        } else if (page.local_upload) {
            local_upload_bytes_ -= page.capacity;
        }
    }
    used.clear();
}

void D3D12Gfx10Detiler::RecycleScratchPagesLocked(Pages& used) noexcept {
    if (used.empty()) return;
    const std::uint64_t window_bytes =
        (std::max<std::uint64_t>)(65536ULL, AlignUpU64(scratch_window_bytes_, 65536ULL));
    const std::uint64_t pool_budget = (std::min)(kFreePageBudget, 2ULL * window_bytes);
    std::uint64_t pooled = 0;
    for (const auto& page : free_scratch_) pooled += page.capacity;
    for (auto& page : used) {
        // Retire oversized one-off scratch buffers immediately after fence completion.
        if (page.capacity > window_bytes) continue;
        while (pooled + page.capacity > pool_budget) {
            auto smallest = std::min_element(
                free_scratch_.begin(), free_scratch_.end(),
                [](const StagingPage& a, const StagingPage& b) noexcept { return a.capacity < b.capacity; });
            if (smallest == free_scratch_.end() || smallest->capacity >= page.capacity) break;
            pooled -= smallest->capacity;
            free_scratch_.erase(smallest);
        }
        if (page.capacity <= pool_budget - pooled) {
            pooled += page.capacity;
            page.used = 0;
            free_scratch_.push_back(std::move(page));
        }
    }
    used.clear();
}

void D3D12Gfx10Detiler::MeasureScratchLiveLocked(
    const Pages* building, std::uint64_t& out_bytes, std::uint64_t& out_pages) const noexcept {
    std::uint64_t bytes = 0;
    std::uint64_t pages = 0;
    for (const auto& page : free_scratch_) {
        bytes += page.capacity;
        ++pages;
    }
    for (const auto& ctx : contexts_) {
        for (const auto& page : ctx.scratch) {
            bytes += page.capacity;
            ++pages;
        }
    }
    if (building) {
        for (const auto& page : *building) {
            bytes += page.capacity;
            ++pages;
        }
    }
    out_bytes = bytes;
    out_pages = pages;
}

void D3D12Gfx10Detiler::UpdateScratchPeakLocked(const Pages* building) noexcept {
    std::uint64_t bytes = 0;
    std::uint64_t pages = 0;
    MeasureScratchLiveLocked(building, bytes, pages);
    if (bytes > peak_scratch_bytes_) peak_scratch_bytes_ = bytes;
    if (pages > peak_scratch_pages_) peak_scratch_pages_ = pages;
}

D3D12Gfx10Detiler::ScratchTelemetry D3D12Gfx10Detiler::GetScratchTelemetry() noexcept {
    std::lock_guard lock(mutex_);
    ReclaimCompletedLocked();
    ScratchTelemetry tel{};
    MeasureScratchLiveLocked(nullptr, tel.live_bytes, tel.live_pages);
    tel.peak_live_bytes = peak_scratch_bytes_;
    tel.peak_live_pages = peak_scratch_pages_;
    tel.created_pages = created_scratch_pages_;
    return tel;
}

void D3D12Gfx10Detiler::ResetScratchPeakTelemetry() noexcept {
    std::lock_guard lock(mutex_);
    ReclaimCompletedLocked();
    MeasureScratchLiveLocked(nullptr, peak_scratch_bytes_, peak_scratch_pages_);
    created_scratch_pages_ = 0;
}

void D3D12Gfx10Detiler::ReclaimCompletedLocked() noexcept {
    for (auto& ctx : contexts_) {
        if (ctx.destinations.empty() || ctx.fence->GetCompletedValue() < ctx.submitted) continue;
        RecyclePagesLocked(ctx.uploads, free_uploads_);
        RecycleScratchPagesLocked(ctx.scratch);
        ctx.destinations.clear();
    }
}

D3D12Gfx10Detiler::StagingPage* D3D12Gfx10Detiler::ReserveUploadLocked(
    ID3D12Device* device, std::uint64_t bytes, std::uint64_t& offset) noexcept {
    if (!bytes || bytes > UINT64_MAX - 65535) return nullptr;
    const auto size = AlignUpU64(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (pending_uploads_.empty() || size > pending_uploads_.back().capacity - pending_uploads_.back().used) {
        ReclaimCompletedLocked();
        auto best = free_uploads_.end();
        for (auto it = free_uploads_.begin(); it != free_uploads_.end(); ++it) {
            if (it->capacity >= size && (best == free_uploads_.end() || it->capacity < best->capacity)) best = it;
        }
        if (best != free_uploads_.end()) {
            pending_uploads_.push_back(std::move(*best));
            free_uploads_.erase(best);
        } else {
            StagingPage page{};
            page.capacity = (std::max)(kStagingPageBytes, AlignUpU64(bytes, 65536));
            if (gpu_upload_active_ && page.capacity <= kFreePageBudget - local_upload_bytes_) {
                page.resource.Attach(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_GPU_UPLOAD,
                    page.capacity, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ));
                page.local_upload = page.resource != nullptr;
            }
            if (!page.resource) {
                page.resource.Attach(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_UPLOAD, page.capacity,
                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ));
            }
            const D3D12_RANGE no_read{0, 0};
            void* mapped = nullptr;
            if (!page.resource || FAILED(page.resource->Map(0, &no_read, &mapped)) || !mapped) return nullptr;
            page.mapped = static_cast<std::uint8_t*>(mapped);
            if (page.local_upload) local_upload_bytes_ += page.capacity;
            pending_uploads_.push_back(std::move(page));
        }
    }
    auto& page = pending_uploads_.back();
    offset = page.used;
    page.used += size;
    return &page;
}

HRESULT D3D12Gfx10Detiler::AcquireContextLocked(
    ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, CmdContext*& result) noexcept {
    result = nullptr;
    ReclaimCompletedLocked();
    for (auto& ctx : contexts_) {
        if (ctx.type == type && ctx.destinations.empty()) {
            HRESULT hr = ctx.allocator->Reset();
            if (SUCCEEDED(hr)) hr = ctx.list->Reset(ctx.allocator.Get(), type == D3D12_COMMAND_LIST_TYPE_COPY ? nullptr : pso_);
            if (FAILED(hr)) return hr;
            result = &ctx;
            return S_OK;
        }
    }
    CmdContext ctx{};
    ctx.type = type;
    HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ctx.fence));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(&ctx.allocator));
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, type, ctx.allocator.Get(), type == D3D12_COMMAND_LIST_TYPE_COPY ? nullptr : pso_, IID_PPV_ARGS(&ctx.list));
    if (FAILED(hr)) return hr;
    contexts_.push_back(std::move(ctx));
    result = &contexts_.back();
    return S_OK;
}

void D3D12Gfx10Detiler::LoseUnsubmittedJobsLocked() noexcept {
    if (next_job_serial_ > submitted_through_) lost_jobs_.emplace_back(submitted_through_ + 1, next_job_serial_);
    submitted_through_ = next_job_serial_;
}

D3D12Gfx10Detiler::JobProgress D3D12Gfx10Detiler::JobState(std::uint64_t serial) noexcept {
    std::lock_guard lock(mutex_);
    for (const auto& [first, last] : lost_jobs_)
        if (serial >= first && serial <= last) return JobProgress::lost;
    if (serial > submitted_through_) return JobProgress::pending;
    // Batches on different queues may finish out of order; the front decides, which only waits longer.
    while (!batches_.empty() && batches_.front().fence->GetCompletedValue() >= batches_.front().value) {
        completed_through_ = batches_.front().through;
        batches_.pop_front();
    }
    return serial <= completed_through_ ? JobProgress::complete : JobProgress::pending;
}

void D3D12Gfx10Detiler::DiscardUnsubmittedJobs() noexcept {
    std::lock_guard lock(mutex_);
    LoseUnsubmittedJobsLocked();
    pending_jobs_.clear();
    destination_set_.clear();
    destinations_.clear();
    for (const auto& page : pending_uploads_) if (page.local_upload) local_upload_bytes_ -= page.capacity;
    pending_uploads_.clear();
}

void D3D12Gfx10Detiler::Shutdown() noexcept {
    std::lock_guard lock(mutex_);
    for (const auto& ctx : contexts_) {
        if (ctx.submitted && ctx.fence->GetCompletedValue() < ctx.submitted)
            (void)ctx.fence->SetEventOnCompletion(ctx.submitted, nullptr);
    }
    contexts_.clear();
    LoseUnsubmittedJobsLocked();
    batches_.clear();
    completed_through_ = submitted_through_;
    lost_jobs_.clear();
    last_upload_queue_.Reset();
    last_upload_fence_.Reset();
    last_upload_value_ = last_upload_report_ = 0;
    uploaded_ = {};
    pending_jobs_.clear();
    destination_set_.clear();
    destinations_.clear();
    pending_uploads_.clear();
    free_uploads_.clear();
    free_scratch_.clear();
    local_upload_bytes_ = 0;
    peak_scratch_bytes_ = 0;
    peak_scratch_pages_ = 0;
    created_scratch_pages_ = 0;
    if (pso_) { pso_->Release(); pso_ = nullptr; }
    if (root_sig_) { root_sig_->Release(); root_sig_ = nullptr; }
    gpu_upload_active_ = false;
    submission_error_ = S_OK;
    initialized_ = false;
}

HRESULT D3D12Gfx10Detiler::Initialize(ID3D12Device* native_device) noexcept {
    if (!native_device) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return S_OK;

    HMODULE h_d3dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h_d3dc || !h_d3d12) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    auto fn_compile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(h_d3dc, "D3DCompile"));
    auto fn_ser_rs = reinterpret_cast<PfnSerializeRootSig>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
    if (!fn_compile || !fn_ser_rs) {
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    ID3DBlob* cs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = fn_compile(kGfx10DetileHlsl, sizeof(kGfx10DetileHlsl) - 1, "gfx10_detile_cs.hlsl",
                            nullptr, nullptr, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &err_blob);
    if (err_blob) {
        if (FAILED(hr)) {
            XSX_LOG_ERROR("d3d12_xs.dll", std::string("Gfx10Detiler compile error: ") +
                                              static_cast<const char*>(err_blob->GetBufferPointer()));
        }
        err_blob->Release();
    }
    if (FAILED(hr) || !cs_blob) {
        return hr;
    }

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 32;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].Descriptor.RegisterSpace = 0;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = params;

    ID3DBlob* rs_blob = nullptr;
    hr = fn_ser_rs(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob, nullptr);
    if (SUCCEEDED(hr) && rs_blob) {
        hr = native_device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                                IID_PPV_ARGS(&root_sig_));
        rs_blob->Release();
    }
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root_sig_;
        pso_desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
        pso_desc.CS.BytecodeLength = cs_blob->GetBufferSize();
        hr = native_device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso_));
    }
    cs_blob->Release();
    if (FAILED(hr)) return hr;

    gpu_upload_active_ = ProbeGpuUploadHeapSupport(native_device);
    wchar_t trace[4]{};
    trace_sizes_ = GetEnvironmentVariableW(L"XSX_TRACE_RENDER_SIZES", trace, 4) == 1 && trace[0] == L'1';
    initialized_ = true;
    XSX_LOG_INFO("d3d12_xs.dll", std::string("Gfx10 GPU Detiler initialized (heap=") +
                                     (gpu_upload_active_ ? "GPU_UPLOAD/ReBAR" : "UPLOAD") + ")");
    return S_OK;
}

bool D3D12Gfx10Detiler::HasPendingJobs() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return !pending_jobs_.empty();
}

HRESULT D3D12Gfx10Detiler::EnqueueMipDetileJob(ID3D12Device* native_device,
                                               const Gfx10MipDetileJobDesc& desc,
                                               std::uint64_t* serial) noexcept {
    if (!native_device || !desc.dst_texture || !desc.tiled_src_data || desc.tiled_src_size == 0u ||
        !desc.texel_width || !desc.texel_height || !desc.texel_depth ||
        desc.texel_width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.texel_height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.texel_depth > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
        !desc.bytes_per_element || desc.bytes_per_element > 16 || (desc.bytes_per_element & (desc.bytes_per_element - 1)) ||
        (desc.texel_depth > 1u && desc.swizzle_mode != kGfx10SwLinear &&
         (!desc.depth_group_stride || desc.depth_group_stride > UINT32_MAX))) {
        return E_INVALIDARG;
    }
    HRESULT hr = Initialize(native_device);
    if (FAILED(hr)) return hr;

    std::lock_guard<std::mutex> lock(mutex_);
    if (FAILED(submission_error_)) return submission_error_;

    QueuedJob job{};
    job.desc = desc;
    job.footprint_width = desc.is_block_compressed
                              ? (std::max)(4u, AlignUpU32(desc.texel_width, 4u))
                              : desc.texel_width;
    job.footprint_height = desc.is_block_compressed
                               ? (std::max)(4u, AlignUpU32(desc.texel_height, 4u))
                               : desc.texel_height;
    const std::uint32_t fp_elems_x = desc.is_block_compressed ? (job.footprint_width / 4u) : job.footprint_width;
    const std::uint32_t fp_elems_y = desc.is_block_compressed ? (job.footprint_height / 4u) : job.footprint_height;
    if (desc.elem_width != fp_elems_x || desc.elem_height != fp_elems_y) return E_INVALIDARG;
    job.dst_row_pitch = AlignUpU32(fp_elems_x * desc.bytes_per_element, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const std::uint64_t dst_rows = static_cast<std::uint64_t>(fp_elems_y) * desc.texel_depth;
    job.dst_bytes = AlignUpU64(static_cast<std::uint64_t>(job.dst_row_pitch) * dst_rows,
                               D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!job.dst_bytes || job.dst_bytes > UINT64_MAX - 65535ULL) return E_INVALIDARG;

    if (desc.swizzle_mode == 0u) {
        // Linearer 256B-Pitch-Upload direkt in Upload-Puffer -> CopyTextureRegion ohne Compute-Dispatch
        const std::size_t row_bytes = std::size_t(desc.elem_width) * desc.bytes_per_element;
        const std::size_t src_pitch = desc.linear_src_row_pitch ? desc.linear_src_row_pitch : job.dst_row_pitch;
        const std::size_t slice_bytes = src_pitch * (fp_elems_y - 1u) + row_bytes;
        const std::size_t src_slice = desc.depth_group_stride ? desc.depth_group_stride : src_pitch * fp_elems_y;
        if (row_bytes > src_pitch || desc.slice_base_offset > desc.tiled_src_size) return E_INVALIDARG;
        const auto available = desc.tiled_src_size - desc.slice_base_offset;
        if (slice_bytes > available || (desc.texel_depth > 1 &&
            (src_slice < slice_bytes || src_slice > (available - slice_bytes) / (desc.texel_depth - 1)))) return E_INVALIDARG;
        auto* page = ReserveUploadLocked(native_device, job.dst_bytes, job.src_offset);
        if (!page) return E_OUTOFMEMORY;
        auto* up_dst = page->mapped + job.src_offset;
        job.src_buf = page->resource.Get();
        const auto* src_base = static_cast<const std::uint8_t*>(desc.tiled_src_data) + desc.slice_base_offset;
        for (UINT z = 0; z < desc.texel_depth; ++z) {
            auto* dst = up_dst + std::size_t(z) * fp_elems_y * job.dst_row_pitch;
            const auto* src = src_base + z * src_slice;
            if (src_pitch == row_bytes && job.dst_row_pitch == row_bytes) {
                if (!CopyTextureSource(dst, src, row_bytes * fp_elems_y)) {
                    page->used = job.src_offset;
                    return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                }
            } else {
                for (UINT y = 0; y < fp_elems_y; ++y) {
                    if (!CopyTextureSource(dst + std::size_t(y) * job.dst_row_pitch, src + y * src_pitch, row_bytes)) {
                        page->used = job.src_offset;
                        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                    }
                }
            }
        }
    } else {
        // Packed tail mips of the same texture/slice share one source macro block within a snapshot,
        // even when array slices are enqueued inside the mip loop.
        const QueuedJob* shared_src = nullptr;
        if (desc.snapshot) {
            for (auto it = pending_jobs_.rbegin(); it != pending_jobs_.rend(); ++it) {
                if (it->desc.snapshot != desc.snapshot || it->desc.dst_texture != desc.dst_texture) break;
                if (it->desc.swizzle_mode != 0u &&
                    it->desc.tiled_src_data == desc.tiled_src_data &&
                    it->desc.tiled_src_size == desc.tiled_src_size) {
                    shared_src = &(*it);
                    break;
                }
            }
        }
        if (shared_src) {
            job.src_buf = shared_src->src_buf;
            job.src_offset = shared_src->src_offset;
        } else {
            auto* upload = ReserveUploadLocked(native_device, desc.tiled_src_size, job.src_offset);
            if (!upload) return E_OUTOFMEMORY;
            job.src_buf = upload->resource.Get();
            if (!CopyTextureSource(upload->mapped + job.src_offset, desc.tiled_src_data, desc.tiled_src_size)) {
                upload->used = job.src_offset;
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
        }
    }
    if (destination_set_.insert(desc.dst_texture).second) destinations_.emplace_back(desc.dst_texture);
    pending_jobs_.push_back(job);
    ++next_job_serial_;
    if (serial) *serial = next_job_serial_;
    return S_OK;
}

void D3D12Gfx10Detiler::RecordTextureCopy(ID3D12GraphicsCommandList* list, const QueuedJob& job) noexcept {
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = job.desc.dst_texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = job.desc.dst_subresource;
    D3D12_TEXTURE_COPY_LOCATION src{};
    const bool linear = job.desc.swizzle_mode == 0;
    src.pResource = linear ? job.src_buf : job.scratch_buf;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = linear ? job.src_offset : job.scratch_offset;
    src.PlacedFootprint.Footprint = {job.desc.copy_footprint_format, job.footprint_width, job.footprint_height,
        job.desc.texel_depth, job.dst_row_pitch};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

void D3D12Gfx10Detiler::DiagnoseRecordingFailure(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) const noexcept {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)))) return;
    // Replay only the recording calls. These diagnostic command lists are never executed.
    const auto validate_copies = [&](size_t begin, size_t end) {
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        HRESULT hr = device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
        if (FAILED(hr)) return hr;
        for (auto i = begin; i < end; ++i) RecordTextureCopy(list.Get(), pending_jobs_[i]);
        return list->Close();
    };
    size_t begin = 0, end = pending_jobs_.size();
    if (!end || validate_copies(begin, end) != E_INVALIDARG) {
        XSX_LOG_ERROR("D3D12", "Independent copy recording did not reproduce the batch error");
        return;
    }
    while (end - begin > 1) {
        const auto mid = begin + (end - begin) / 2;
        if (validate_copies(begin, mid) == E_INVALIDARG) end = mid;
        else begin = mid;
    }
    if (validate_copies(begin, end) != E_INVALIDARG) return;
    const auto& j = pending_jobs_[begin];
    const auto d = j.desc.dst_texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT expected{};
    UINT64 total = 0;
    device->GetCopyableFootprints(&d, j.desc.dst_subresource, 1, 0, &expected, nullptr, nullptr, &total);
    const bool linear = j.desc.swizzle_mode == 0;
    char msg[512];
    std::snprintf(msg, sizeof(msg), "Invalid GPU texture copy in isolation: job=%zu sub=%u dest=%llux%ux%u dim=%u mips=%u fmt=%u "
        "srcBuf=%llu at=%llu fmt=%u footprint=%ux%ux%u pitch=%u; native fmt=%u footprint=%ux%ux%u pitch=%u total=%llu",
        begin, j.desc.dst_subresource, d.Width, d.Height, unsigned(d.DepthOrArraySize), d.Dimension, unsigned(d.MipLevels), d.Format,
        (linear ? j.src_buf : j.scratch_buf)->GetDesc().Width, linear ? j.src_offset : j.scratch_offset,
        j.desc.copy_footprint_format, j.footprint_width, j.footprint_height, j.desc.texel_depth, j.dst_row_pitch,
        expected.Footprint.Format, expected.Footprint.Width, expected.Footprint.Height,
        expected.Footprint.Depth, expected.Footprint.RowPitch, total);
    XSX_LOG_ERROR("D3D12", msg);
}

HRESULT D3D12Gfx10Detiler::SubmitPendingJobs(ID3D12Device* device, ID3D12CommandQueue* queue, QueueFenceTrace* trace) noexcept {
    if (!device || !queue) return E_INVALIDARG;
    std::lock_guard lock(mutex_);
    if (FAILED(submission_error_)) return submission_error_;
    if (last_upload_queue_ && queue != last_upload_queue_.Get() &&
        last_upload_fence_->GetCompletedValue() < last_upload_value_) {
        const HRESULT wait = queue->Wait(last_upload_fence_.Get(), last_upload_value_);
        if (trace) trace->Observe("texture-wait", last_upload_fence_.Get(), last_upload_value_, wait);
        if (FAILED(wait)) return wait;
    }
    if (pending_jobs_.empty()) return S_OK;
    const auto type = queue->GetDesc().Type;
    const bool has_compute_jobs = std::any_of(
        pending_jobs_.begin(), pending_jobs_.end(),
        [](const QueuedJob& j) noexcept { return j.desc.swizzle_mode != 0u; });
    if (type == D3D12_COMMAND_LIST_TYPE_COPY && has_compute_jobs) return E_INVALIDARG;

    struct JobGroup {
        std::size_t begin = 0;
        std::size_t end = 0;
        bool has_compute = false;
    };
    Pages scratch_pages;
    std::vector<JobGroup> groups;
    if (!has_compute_jobs) {
        groups.push_back(JobGroup{0, pending_jobs_.size(), false});
    } else {
        ReclaimCompletedLocked();
        const std::uint64_t window_bytes =
            (std::max<std::uint64_t>)(65536ULL, AlignUpU64(scratch_window_bytes_, 65536ULL));
        const std::uint64_t min_scratch_page = (std::min)(kStagingPageBytes, window_bytes);

        // Pre-plan copy groups and per-group offsets first so the submission acquires
        // a single reusable DEFAULT buffer sized for the largest group, preventing an
        // ascending footprint sequence (e.g. 6 MiB, 7 MiB, 8 MiB) from keeping multiple
        // smaller scratch pages simultaneously resident on the same command list.
        const std::size_t total_jobs = pending_jobs_.size();
        std::size_t idx = 0;
        std::uint64_t max_group_bytes = 0;
        while (idx < total_jobs) {
            JobGroup group{};
            group.begin = idx;
            std::uint64_t group_compute_bytes = 0;
            bool group_has_compute = false;

            while (idx < total_jobs) {
                QueuedJob& job = pending_jobs_[idx];
                if (job.desc.swizzle_mode == 0u) {
                    ++idx;
                    continue;
                }
                const std::uint64_t req_bytes = job.dst_bytes;
                if (group_has_compute &&
                    (req_bytes > scratch_window_bytes_ || group_compute_bytes > scratch_window_bytes_ - req_bytes)) {
                    break;
                }
                job.scratch_offset = group_compute_bytes;
                group_compute_bytes += req_bytes;
                group_has_compute = true;
                ++idx;
            }

            group.end = idx;
            group.has_compute = group_has_compute;
            if (group_compute_bytes > max_group_bytes) {
                max_group_bytes = group_compute_bytes;
            }
            groups.push_back(group);
        }

        const std::uint64_t req_capacity = (std::max)(min_scratch_page, AlignUpU64(max_group_bytes, 65536ULL));
        auto best = free_scratch_.end();
        for (auto it = free_scratch_.begin(); it != free_scratch_.end(); ++it) {
            if (it->capacity >= req_capacity && (best == free_scratch_.end() || it->capacity < best->capacity)) {
                best = it;
            }
        }
        if (best != free_scratch_.end()) {
            StagingPage page = std::move(*best);
            free_scratch_.erase(best);
            page.used = max_group_bytes;
            scratch_pages.push_back(std::move(page));
        } else {
            // Drop smaller idle scratch buffers before allocating a larger replacement
            // so ascending submissions never accumulate a pooled size step-ladder.
            std::erase_if(free_scratch_, [req_capacity](const StagingPage& p) noexcept {
                return p.capacity < req_capacity;
            });
            StagingPage page{};
            page.capacity = req_capacity;
            page.resource.Attach(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT, page.capacity,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            if (!page.resource) return E_OUTOFMEMORY;
            page.used = max_group_bytes;
            ++created_scratch_pages_;
            scratch_pages.push_back(std::move(page));
        }
        UpdateScratchPeakLocked(&scratch_pages);

        ID3D12Resource* const shared_scratch = scratch_pages.back().resource.Get();
        for (QueuedJob& job : pending_jobs_) {
            if (job.desc.swizzle_mode != 0u) {
                job.scratch_buf = shared_scratch;
            }
        }
    }

    CmdContext* ctx = nullptr;
    HRESULT hr = AcquireContextLocked(device, type, ctx);
    if (FAILED(hr)) {
        RecycleScratchPagesLocked(scratch_pages);
        return hr;
    }
    auto* cl = ctx->list.Get();

    const auto transition = [](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = resource;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        return b;
    };

    std::vector<D3D12_RESOURCE_BARRIER> activations;
    std::unordered_set<ID3D12Resource*> activated_set;
    for (const QueuedJob& job : pending_jobs_) {
        if (job.desc.activate_destination && activated_set.insert(job.desc.dst_texture).second) {
            D3D12_RESOURCE_BARRIER activate{};
            activate.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            activate.Aliasing.pResourceAfter = job.desc.dst_texture;
            activations.push_back(activate);
        }
    }
    if (!activations.empty()) {
        cl->ResourceBarrier(static_cast<UINT>(activations.size()), activations.data());
    }

    std::vector<D3D12_RESOURCE_BARRIER> dest_barriers;
    dest_barriers.reserve(destinations_.size());
    for (const auto& tex : destinations_) {
        dest_barriers.push_back(transition(tex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST));
    }
    if (!dest_barriers.empty()) {
        cl->ResourceBarrier(static_cast<UINT>(dest_barriers.size()), dest_barriers.data());
    }

    if (has_compute_jobs) cl->SetComputeRootSignature(root_sig_);

    ID3D12Resource* const shared_scratch = scratch_pages.empty() ? nullptr : scratch_pages.back().resource.Get();
    for (const JobGroup& group : groups) {
        if (group.has_compute && shared_scratch) {
            for (std::size_t i = group.begin; i < group.end; ++i) {
                const QueuedJob& job = pending_jobs_[i];
                if (job.desc.swizzle_mode == 0u) continue;
                const std::uint32_t consts[32] = {
                    job.desc.elem_width,
                    job.desc.elem_height,
                    job.desc.bytes_per_element,
                    job.dst_row_pitch,

                    job.desc.blk_width_log2,
                    job.desc.blk_height_log2,
                    job.desc.blk_size_log2,
                    (std::max)(1u, job.desc.blocks_per_row),

                    job.desc.mip_tail_coord_x,
                    job.desc.mip_tail_coord_y,
                    job.desc.slice_base_offset,
                    job.desc.slice_xor,

                    job.desc.packed_mask_x[0], job.desc.packed_mask_x[1], job.desc.packed_mask_x[2],
                    job.desc.packed_mask_x[3], job.desc.packed_mask_x[4], job.desc.packed_mask_x[5],

                    job.desc.packed_mask_y[0], job.desc.packed_mask_y[1], job.desc.packed_mask_y[2],
                    job.desc.packed_mask_y[3], job.desc.packed_mask_y[4], job.desc.packed_mask_y[5],
                    job.desc.packed_mask_z[0], job.desc.packed_mask_z[1], job.desc.packed_mask_z[2],
                    job.desc.packed_mask_z[3], job.desc.packed_mask_z[4], job.desc.packed_mask_z[5],
                    job.desc.blk_depth_log2, static_cast<UINT>(job.desc.depth_group_stride)
                };
                cl->SetComputeRoot32BitConstants(0, 32, consts, 0);
                cl->SetComputeRootShaderResourceView(1, job.src_buf->GetGPUVirtualAddress() + job.src_offset);
                cl->SetComputeRootUnorderedAccessView(2, job.scratch_buf->GetGPUVirtualAddress() + job.scratch_offset);

                std::uint32_t threads_x = job.desc.elem_width;
                if (job.desc.bytes_per_element == 1u) {
                    threads_x = (job.desc.elem_width + 3u) >> 2;
                } else if (job.desc.bytes_per_element == 2u) {
                    threads_x = (job.desc.elem_width + 1u) >> 1;
                }
                const std::uint32_t groups_x = (std::max)(1u, (threads_x + 7u) >> 3);
                const std::uint32_t groups_y = (std::max)(1u, (job.desc.elem_height + 7u) >> 3);
                cl->Dispatch(groups_x, groups_y, job.desc.texel_depth);
            }

            const D3D12_RESOURCE_BARRIER to_copy =
                transition(shared_scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->ResourceBarrier(1, &to_copy);
        }

        for (std::size_t i = group.begin; i < group.end; ++i) {
            RecordTextureCopy(cl, pending_jobs_[i]);
        }

        if (group.has_compute && shared_scratch) {
            const D3D12_RESOURCE_BARRIER to_uav =
                transition(shared_scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cl->ResourceBarrier(1, &to_uav);
        }
    }

    if (!dest_barriers.empty()) {
        for (auto& b : dest_barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(static_cast<UINT>(dest_barriers.size()), dest_barriers.data());
    }

    const auto closed = cl->Close();
    if (FAILED(closed)) {
        XSX_LOG_ERROR("D3D12", "Detiler Close failed hr=" + std::to_string(closed) +
            " jobs=" + std::to_string(pending_jobs_.size()) + " queue=" + std::to_string(type));
        if (closed == E_INVALIDARG && SUCCEEDED(device->GetDeviceRemovedReason()))
            DiagnoseRecordingFailure(device, type);
        // This list was never executed. D3D12 cannot reset a list whose Close failed.
        ctx->list.Reset();
        LoseUnsubmittedJobsLocked();
        pending_jobs_.clear();
        destination_set_.clear();
        destinations_.clear();
        scratch_pages.clear();
        for (const auto& page : pending_uploads_) if (page.local_upload) local_upload_bytes_ -= page.capacity;
        pending_uploads_.clear();
        return submission_error_ = closed;
    }

    ctx->uploads.swap(pending_uploads_);
    ctx->scratch.swap(scratch_pages);
    ctx->destinations.swap(destinations_);
    destination_set_.clear();
    ID3D12CommandList* lists[]{cl};
    queue->ExecuteCommandLists(1, lists);
    const auto next = ctx->submitted + 1;
    submission_error_ = queue->Signal(ctx->fence.Get(), next);
    if (trace) trace->Observe("texture-submit", ctx->fence.Get(), next, submission_error_,
                              " mips=" + std::to_string(pending_jobs_.size()));
    if (FAILED(submission_error_)) LoseUnsubmittedJobsLocked(); // executed, but its completion is unobservable
    if (SUCCEEDED(submission_error_)) {
        batches_.push_back({ctx->fence, next, next_job_serial_});
        submitted_through_ = next_job_serial_;
        ctx->submitted = next;
        last_upload_fence_ = ctx->fence;
        last_upload_value_ = next;
        last_upload_queue_ = queue;
        if (trace_sizes_) {
            bool first_size = false;
            for (const auto& job : pending_jobs_) {
                const auto& d = job.desc;
                const auto edge = (std::max)(d.texel_width, d.texel_height);
                auto& size = uploaded_[edge <= 1024 ? 0 : edge <= 2048 ? 1 : edge <= 4096 ? 2 : 3];
                if (!size.copies++) {
                    XSX_LOG_INFO("D3D12", "Submitted texture mip " + std::to_string(d.texel_width) + "x" +
                        std::to_string(d.texel_height) + "x" + std::to_string(d.texel_depth) +
                        " format=" + std::to_string(d.copy_footprint_format));
                    first_size = true;
                }
                size.bytes += UINT64(d.elem_width) * d.elem_height * d.bytes_per_element * d.texel_depth;
            }
            const auto now = GetTickCount64();
            if (first_size || now - last_upload_report_ >= 3000) {
                char msg[320];
                std::snprintf(msg, sizeof(msg), "Submitted mip copies/bytes by longest edge: <=1024=%llu/%llu <=2048=%llu/%llu <=4096=%llu/%llu >4096=%llu/%llu",
                    uploaded_[0].copies, uploaded_[0].bytes, uploaded_[1].copies, uploaded_[1].bytes,
                    uploaded_[2].copies, uploaded_[2].bytes, uploaded_[3].copies, uploaded_[3].bytes);
                XSX_LOG_INFO("D3D12", msg);
                last_upload_report_ = now;
            }
        }
    }
    pending_jobs_.clear();
    return submission_error_;
}

HRESULT D3D12Gfx10Detiler::WaitForLastUpload(ID3D12CommandQueue* consumer_queue, QueueFenceTrace* trace) noexcept {
    if (!consumer_queue) return E_INVALIDARG;
    std::lock_guard lock(mutex_);
    if (!last_upload_fence_ || last_upload_queue_.Get() == consumer_queue ||
        last_upload_fence_->GetCompletedValue() >= last_upload_value_) {
        return S_OK;
    }
    const HRESULT hr = consumer_queue->Wait(last_upload_fence_.Get(), last_upload_value_);
    if (trace) trace->Observe("texture-wait", last_upload_fence_.Get(), last_upload_value_, hr);
    return hr;
}

} // namespace xsx::d3d
