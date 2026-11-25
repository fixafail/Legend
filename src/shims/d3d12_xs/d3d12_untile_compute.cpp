#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include "common/logger.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

namespace xsx::d3d {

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

uint ComputeGfx10SrcByte(uint x, uint y, uint yXorTerm)
{
    uint xEff   = x + MipTailCoordX;
    uint xb     = xEff >> BlkWidthLog2;
    uint yb     = (y + MipTailCoordY) >> BlkHeightLog2;
    uint blkIdx = yb * BlocksPerRow + xb;
    uint inBlk  = EvalMaskX(xEff) ^ yXorTerm ^ SliceXor;
    return SliceBaseOffset + (blkIdx << BlkSizeLog2) + inBlk;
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

    if (BytesPerElement == 16u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm);
        uint dstByte = dtid.y * DstRowPitch + (dtid.x << 4);
        LinearDst.Store4(dstByte, TiledSrc.Load4(srcByte));
    }
    else if (BytesPerElement == 8u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm);
        uint dstByte = dtid.y * DstRowPitch + (dtid.x << 3);
        LinearDst.Store2(dstByte, TiledSrc.Load2(srcByte));
    }
    else if (BytesPerElement == 4u)
    {
        if (dtid.x >= ElemWidth) return;
        uint srcByte = ComputeGfx10SrcByte(dtid.x, dtid.y, yXorTerm);
        uint dstByte = dtid.y * DstRowPitch + (dtid.x << 2);
        LinearDst.Store(dstByte, TiledSrc.Load(srcByte));
    }
    else if (BytesPerElement == 2u)
    {
        uint x0 = dtid.x << 1;
        if (x0 >= ElemWidth) return;
        uint v0 = LoadU16At(ComputeGfx10SrcByte(x0, dtid.y, yXorTerm));
        uint v1 = (x0 + 1u < ElemWidth) ? LoadU16At(ComputeGfx10SrcByte(x0 + 1u, dtid.y, yXorTerm)) : 0u;
        uint dstByte = dtid.y * DstRowPitch + (x0 << 1);
        LinearDst.Store(dstByte, v0 | (v1 << 16));
    }
    else
    {
        uint x0 = dtid.x << 2;
        if (x0 >= ElemWidth) return;
        uint b0 = LoadByteAt(ComputeGfx10SrcByte(x0, dtid.y, yXorTerm));
        uint b1 = (x0 + 1u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 1u, dtid.y, yXorTerm)) : 0u;
        uint b2 = (x0 + 2u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 2u, dtid.y, yXorTerm)) : 0u;
        uint b3 = (x0 + 3u < ElemWidth) ? LoadByteAt(ComputeGfx10SrcByte(x0 + 3u, dtid.y, yXorTerm)) : 0u;
        uint dstByte = dtid.y * DstRowPitch + x0;
        LinearDst.Store(dstByte, b0 | (b1 << 8) | (b2 << 16) | (b3 << 24));
    }
}
)hlsl";

constexpr std::uint64_t kDefaultRingSizeBytes = 32ULL * 1024ULL * 1024ULL; // 32 MiB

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
    return res;
}

bool ProbeGpuUploadHeapSupport(ID3D12Device* dev) noexcept {
    // D3D12_FEATURE_D3D12_OPTIONS16 = 40, struct { BOOL DynamicDepthBiasSupported; BOOL GPUUploadHeapSupported; }
    struct Options16Compat {
        BOOL dynamic_depth_bias_supported = FALSE;
        BOOL gpu_upload_heap_supported = FALSE;
    } opt16{};
    if (SUCCEEDED(dev->CheckFeatureSupport(static_cast<D3D12_FEATURE>(40), &opt16, sizeof(opt16)))) {
        return opt16.gpu_upload_heap_supported != FALSE;
    }
    return false;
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
// D3D12Gfx10Detiler (PKT-21 / ARCH-4C)
// ===========================================================================
D3D12Gfx10Detiler::~D3D12Gfx10Detiler() {
    Shutdown();
}

void D3D12Gfx10Detiler::ReclaimCompletedLocked() noexcept {
    if (!fence_) return;
    const std::uint64_t done = fence_->GetCompletedValue();
    retired_buffers_.erase(
        std::remove_if(retired_buffers_.begin(), retired_buffers_.end(),
                       [done](const RetiredBuffer& rb) {
                           if (rb.fence_val <= done) {
                               if (rb.res) rb.res->Release();
                               return true;
                           }
                           return false;
                       }),
        retired_buffers_.end());
}

void D3D12Gfx10Detiler::Shutdown() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fence_ && fence_event_ && next_fence_val_ > 0ULL && fence_->GetCompletedValue() < next_fence_val_) {
        if (SUCCEEDED(fence_->SetEventOnCompletion(next_fence_val_, fence_event_))) {
            WaitForSingleObject(fence_event_, 2000u);
        }
    }
    for (auto& c : direct_ctx_) {
        if (c.cmd_list) { c.cmd_list->Release(); c.cmd_list = nullptr; }
        if (c.allocator) { c.allocator->Release(); c.allocator = nullptr; }
        c.fence_val = 0ULL;
    }
    for (auto& c : compute_ctx_) {
        if (c.cmd_list) { c.cmd_list->Release(); c.cmd_list = nullptr; }
        if (c.allocator) { c.allocator->Release(); c.allocator = nullptr; }
        c.fence_val = 0ULL;
    }
    for (ID3D12Resource* r : batch_ephemeral_buffers_) {
        if (r) r->Release();
    }
    batch_ephemeral_buffers_.clear();
    for (const auto& rb : retired_buffers_) {
        if (rb.res) rb.res->Release();
    }
    retired_buffers_.clear();
    pending_jobs_.clear();

    if (upload_ring_) {
        if (upload_mapped_) {
            upload_ring_->Unmap(0, nullptr);
            upload_mapped_ = nullptr;
        }
        upload_ring_->Release();
        upload_ring_ = nullptr;
    }
    if (scratch_ring_) {
        scratch_ring_->Release();
        scratch_ring_ = nullptr;
    }
    if (pso_) { pso_->Release(); pso_ = nullptr; }
    if (root_sig_) { root_sig_->Release(); root_sig_ = nullptr; }
    if (fence_) { fence_->Release(); fence_ = nullptr; }
    if (fence_event_) { CloseHandle(fence_event_); fence_event_ = nullptr; }

    last_src_ptr_ = nullptr;
    last_src_size_ = 0u;
    last_src_buf_ = nullptr;
    gpu_upload_active_ = false;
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
    params[0].Constants.Num32BitValues = 24;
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

    // Bevorzuge D3D12_HEAP_TYPE_GPU_UPLOAD (= 5, ReBAR / Agility SDK 614) mit Fallback auf UPLOAD
    gpu_upload_active_ = false;
    if (ProbeGpuUploadHeapSupport(native_device)) {
        upload_ring_ = CreateCommittedBuffer(
            native_device, static_cast<D3D12_HEAP_TYPE>(5), kDefaultRingSizeBytes,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        if (upload_ring_) {
            gpu_upload_active_ = true;
        }
    }
    if (!upload_ring_) {
        upload_ring_ = CreateCommittedBuffer(
            native_device, D3D12_HEAP_TYPE_UPLOAD, kDefaultRingSizeBytes,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    }
    scratch_ring_ = CreateCommittedBuffer(
        native_device, D3D12_HEAP_TYPE_DEFAULT, kDefaultRingSizeBytes,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!upload_ring_ || !scratch_ring_) {
        return E_OUTOFMEMORY;
    }

    D3D12_RANGE zero_range{0, 0};
    void* mapped = nullptr;
    hr = upload_ring_->Map(0, &zero_range, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    upload_mapped_ = static_cast<std::uint8_t*>(mapped);
    upload_ring_size_ = kDefaultRingSizeBytes;
    scratch_ring_size_ = kDefaultRingSizeBytes;

    for (int i = 0; i < 4; ++i) {
        direct_ctx_[i].type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = native_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   IID_PPV_ARGS(&direct_ctx_[i].allocator));
        if (SUCCEEDED(hr)) {
            hr = native_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  direct_ctx_[i].allocator, pso_,
                                                  IID_PPV_ARGS(&direct_ctx_[i].cmd_list));
            if (SUCCEEDED(hr) && direct_ctx_[i].cmd_list) {
                direct_ctx_[i].cmd_list->Close();
            }
        }
        if (FAILED(hr)) return hr;

        compute_ctx_[i].type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        hr = native_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                   IID_PPV_ARGS(&compute_ctx_[i].allocator));
        if (SUCCEEDED(hr)) {
            hr = native_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                  compute_ctx_[i].allocator, pso_,
                                                  IID_PPV_ARGS(&compute_ctx_[i].cmd_list));
            if (SUCCEEDED(hr) && compute_ctx_[i].cmd_list) {
                compute_ctx_[i].cmd_list->Close();
            }
        }
        if (FAILED(hr)) return hr;
    }

    hr = native_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr)) return hr;
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_) return HRESULT_FROM_WIN32(GetLastError());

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
                                               const Gfx10MipDetileJobDesc& desc) noexcept {
    if (!native_device || !desc.dst_texture || !desc.tiled_src_data || desc.tiled_src_size == 0u ||
        desc.elem_width == 0u || desc.elem_height == 0u || desc.texel_depth == 0u ||
        (desc.texel_depth > 1u && desc.swizzle_mode != kGfx10SwLinear)) {
        return E_INVALIDARG;
    }
    HRESULT hr = Initialize(native_device);
    if (FAILED(hr)) return hr;

    std::lock_guard<std::mutex> lock(mutex_);
    ReclaimCompletedLocked();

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
    job.dst_row_pitch = AlignUpU32(fp_elems_x * desc.bytes_per_element, 256u);
    const std::uint64_t dst_rows = static_cast<std::uint64_t>(fp_elems_y) * desc.texel_depth;
    const std::uint64_t dst_bytes = AlignUpU64(static_cast<std::uint64_t>(job.dst_row_pitch) * dst_rows, 512ULL);

    if (desc.swizzle_mode == 0u) {
        // Linearer 256B-Pitch-Upload direkt in Upload-Puffer -> CopyTextureRegion ohne Compute-Dispatch
        ID3D12Resource* up_buf = nullptr;
        std::uint8_t* up_dst = nullptr;
        std::uint64_t up_off = 0ULL;

        if (dst_bytes <= upload_ring_size_ / 2ULL) {
            if (upload_write_cursor_ + dst_bytes > upload_ring_size_) {
                upload_write_cursor_ = 0ULL;
            }
            up_buf = upload_ring_;
            up_off = upload_write_cursor_;
            up_dst = upload_mapped_ + up_off;
            upload_write_cursor_ = AlignUpU64(upload_write_cursor_ + dst_bytes, 512ULL);
        } else {
            up_buf = CreateCommittedBuffer(native_device, D3D12_HEAP_TYPE_UPLOAD, dst_bytes,
                                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!up_buf) return E_OUTOFMEMORY;
            void* m = nullptr;
            D3D12_RANGE zr{0, 0};
            if (FAILED(up_buf->Map(0, &zr, &m)) || !m) {
                up_buf->Release();
                return E_FAIL;
            }
            up_dst = static_cast<std::uint8_t*>(m);
            batch_ephemeral_buffers_.push_back(up_buf);
        }

        const std::size_t src_pitch = (desc.linear_src_row_pitch != 0u)
                                          ? static_cast<std::size_t>(desc.linear_src_row_pitch)
                                          : static_cast<std::size_t>(AlignUpU32(desc.elem_width * desc.bytes_per_element, 256u));
        const std::size_t copy_row_bytes = static_cast<std::size_t>(desc.elem_width) * desc.bytes_per_element;
        const auto* src_base = static_cast<const std::uint8_t*>(desc.tiled_src_data) + desc.slice_base_offset;
        for (std::uint64_t y = 0; y < dst_rows; ++y) {
            if (desc.slice_base_offset + static_cast<std::size_t>(y) * src_pitch + copy_row_bytes <= desc.tiled_src_size) {
                std::memcpy(up_dst + static_cast<std::size_t>(y) * job.dst_row_pitch,
                            src_base + static_cast<std::size_t>(y) * src_pitch,
                            copy_row_bytes);
            }
        }
        if (up_buf != upload_ring_) {
            up_buf->Unmap(0, nullptr);
        }
        job.src_buf = up_buf;
        job.src_offset = up_off;
        job.desc.dst_texture->AddRef();
        pending_jobs_.push_back(job);
        return S_OK;
    }

    // gfx10-gekachelte Quelle: Mip-Tail-Deduplikation falls exakt dieselbe 64-KiB-Seite wie beim Vor-Job
    if (desc.tiled_src_data == last_src_ptr_ && desc.tiled_src_size == last_src_size_ && last_src_buf_ != nullptr) {
        job.src_buf = last_src_buf_;
        job.src_offset = last_src_offset_;
    } else {
        const std::uint64_t src_aligned = AlignUpU64(desc.tiled_src_size, 256ULL);
        if (src_aligned <= upload_ring_size_ / 2ULL) {
            if (upload_write_cursor_ + src_aligned > upload_ring_size_) {
                upload_write_cursor_ = 0ULL;
            }
            job.src_buf = upload_ring_;
            job.src_offset = upload_write_cursor_;
            std::memcpy(upload_mapped_ + job.src_offset, desc.tiled_src_data, desc.tiled_src_size);
            upload_write_cursor_ = AlignUpU64(upload_write_cursor_ + src_aligned, 256ULL);
        } else {
            ID3D12Resource* eph_up = CreateCommittedBuffer(
                native_device, D3D12_HEAP_TYPE_UPLOAD, src_aligned,
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!eph_up) return E_OUTOFMEMORY;
            void* m = nullptr;
            D3D12_RANGE zr{0, 0};
            if (FAILED(eph_up->Map(0, &zr, &m)) || !m) {
                eph_up->Release();
                return E_FAIL;
            }
            std::memcpy(m, desc.tiled_src_data, desc.tiled_src_size);
            eph_up->Unmap(0, nullptr);
            batch_ephemeral_buffers_.push_back(eph_up);
            job.src_buf = eph_up;
            job.src_offset = 0ULL;
        }
        last_src_ptr_ = desc.tiled_src_data;
        last_src_size_ = desc.tiled_src_size;
        last_src_buf_ = job.src_buf;
        last_src_offset_ = job.src_offset;
    }

    if (dst_bytes <= scratch_ring_size_ / 2ULL) {
        if (scratch_write_cursor_ + dst_bytes > scratch_ring_size_) {
            scratch_write_cursor_ = 0ULL;
        }
        job.scratch_buf = scratch_ring_;
        job.scratch_offset = scratch_write_cursor_;
        scratch_write_cursor_ = AlignUpU64(scratch_write_cursor_ + dst_bytes, 512ULL);
    } else {
        ID3D12Resource* eph_sc = CreateCommittedBuffer(
            native_device, D3D12_HEAP_TYPE_DEFAULT, dst_bytes,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!eph_sc) return E_OUTOFMEMORY;
        batch_ephemeral_buffers_.push_back(eph_sc);
        job.scratch_buf = eph_sc;
        job.scratch_offset = 0ULL;
    }

    job.desc.dst_texture->AddRef();
    pending_jobs_.push_back(job);
    return S_OK;
}

ID3D12GraphicsCommandList* D3D12Gfx10Detiler::FlushPendingJobsToCommandList(
    ID3D12Device* native_device,
    D3D12_COMMAND_LIST_TYPE queue_type,
    ID3D12Fence** out_signal_fence,
    std::uint64_t* out_signal_value) noexcept {
    if (out_signal_fence) *out_signal_fence = nullptr;
    if (out_signal_value) *out_signal_value = 0ULL;
    if (!native_device) return nullptr;
    if (queue_type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        queue_type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || pending_jobs_.empty()) {
        return nullptr;
    }
    ReclaimCompletedLocked();

    CmdContext* pool = (queue_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? compute_ctx_ : direct_ctx_;
    const std::uint64_t done = fence_->GetCompletedValue();
    CmdContext* ctx = nullptr;
    for (int i = 0; i < 4; ++i) {
        if (pool[i].fence_val <= done) {
            ctx = &pool[i];
            break;
        }
    }
    if (!ctx) {
        ctx = &pool[0];
        if (ctx->fence_val > done && SUCCEEDED(fence_->SetEventOnCompletion(ctx->fence_val, fence_event_))) {
            WaitForSingleObject(fence_event_, 2000u);
        }
    }

    if (FAILED(ctx->allocator->Reset()) || FAILED(ctx->cmd_list->Reset(ctx->allocator, pso_))) {
        return nullptr;
    }
    ID3D12GraphicsCommandList* cl = ctx->cmd_list;

    // Phase A: Alle Compute-Detile-Dispatches parallel ohne Zwischen-Barrier
    bool any_compute = false;
    bool uses_scratch_ring = false;
    cl->SetComputeRootSignature(root_sig_);
    for (const QueuedJob& job : pending_jobs_) {
        if (job.desc.swizzle_mode == 0u) continue;
        any_compute = true;
        if (job.scratch_buf == scratch_ring_) {
            uses_scratch_ring = true;
        }

        const std::uint32_t consts[24] = {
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
            job.desc.packed_mask_y[3], job.desc.packed_mask_y[4], job.desc.packed_mask_y[5]
        };
        cl->SetComputeRoot32BitConstants(0, 24, consts, 0);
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
        cl->Dispatch(groups_x, groups_y, 1u);
    }

    // Dedupliziere Zieltexturen fuer COMMON <-> COPY_DEST Transitions
    std::vector<ID3D12Resource*> unique_dsts;
    unique_dsts.reserve(pending_jobs_.size());
    for (const QueuedJob& job : pending_jobs_) {
        if (std::find(unique_dsts.begin(), unique_dsts.end(), job.desc.dst_texture) == unique_dsts.end()) {
            unique_dsts.push_back(job.desc.dst_texture);
        }
    }

    // Phase B: Sammel-Barrier UNORDERED_ACCESS -> COPY_SOURCE und Zieltexturen COMMON -> COPY_DEST
    std::vector<D3D12_RESOURCE_BARRIER> pre_copy_barriers;
    if (any_compute && uses_scratch_ring) {
        D3D12_RESOURCE_BARRIER uav_b{};
        uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav_b.UAV.pResource = scratch_ring_;
        pre_copy_barriers.push_back(uav_b);

        D3D12_RESOURCE_BARRIER sc_b{};
        sc_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        sc_b.Transition.pResource = scratch_ring_;
        sc_b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        sc_b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        sc_b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        pre_copy_barriers.push_back(sc_b);
    }
    for (ID3D12Resource* eph : batch_ephemeral_buffers_) {
        if (eph->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = eph;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre_copy_barriers.push_back(b);
        }
    }
    for (ID3D12Resource* tex : unique_dsts) {
        D3D12_RESOURCE_BARRIER tb{};
        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tb.Transition.pResource = tex;
        tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        tb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        pre_copy_barriers.push_back(tb);
    }
    if (!pre_copy_barriers.empty()) {
        cl->ResourceBarrier(static_cast<UINT>(pre_copy_barriers.size()), pre_copy_barriers.data());
    }

    // Phase C: Hardware-CopyTextureRegion(PLACED_FOOTPRINT) in native BC1..BC7 / Farb-Texturen
    for (const QueuedJob& job : pending_jobs_) {
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = job.desc.dst_texture;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_loc.SubresourceIndex = job.desc.dst_subresource;

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = (job.desc.swizzle_mode == 0u) ? job.src_buf : job.scratch_buf;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint.Offset = (job.desc.swizzle_mode == 0u) ? job.src_offset : job.scratch_offset;
        src_loc.PlacedFootprint.Footprint.Format = job.desc.copy_footprint_format;
        src_loc.PlacedFootprint.Footprint.Width = job.footprint_width;
        src_loc.PlacedFootprint.Footprint.Height = job.footprint_height;
        src_loc.PlacedFootprint.Footprint.Depth = job.desc.texel_depth;
        src_loc.PlacedFootprint.Footprint.RowPitch = job.dst_row_pitch;

        cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    }

    // Phase D: Sammel-Barrier zurueck nach UNORDERED_ACCESS bzw. COMMON
    std::vector<D3D12_RESOURCE_BARRIER> post_copy_barriers;
    if (any_compute && uses_scratch_ring) {
        D3D12_RESOURCE_BARRIER sc_b{};
        sc_b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        sc_b.Transition.pResource = scratch_ring_;
        sc_b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        sc_b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        sc_b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        post_copy_barriers.push_back(sc_b);
    }
    for (ID3D12Resource* tex : unique_dsts) {
        D3D12_RESOURCE_BARRIER tb{};
        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tb.Transition.pResource = tex;
        tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        tb.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        post_copy_barriers.push_back(tb);
    }
    if (!post_copy_barriers.empty()) {
        cl->ResourceBarrier(static_cast<UINT>(post_copy_barriers.size()), post_copy_barriers.data());
    }

    if (FAILED(cl->Close())) {
        return nullptr;
    }

    const std::uint64_t sig_val = ++next_fence_val_;
    ctx->fence_val = sig_val;

    for (const QueuedJob& job : pending_jobs_) {
        retired_buffers_.push_back(RetiredBuffer{job.desc.dst_texture, sig_val});
    }
    for (ID3D12Resource* eph : batch_ephemeral_buffers_) {
        retired_buffers_.push_back(RetiredBuffer{eph, sig_val});
    }
    batch_ephemeral_buffers_.clear();
    pending_jobs_.clear();
    last_src_ptr_ = nullptr;
    last_src_size_ = 0u;
    last_src_buf_ = nullptr;

    if (out_signal_fence) *out_signal_fence = fence_;
    if (out_signal_value) *out_signal_value = sig_val;
    return cl;
}

HRESULT D3D12Gfx10Detiler::ExecutePendingJobsSync(ID3D12Device* native_device,
                                                  ID3D12CommandQueue* native_queue) noexcept {
    if (!native_device || !native_queue) return E_INVALIDARG;
    const D3D12_COMMAND_QUEUE_DESC qd = native_queue->GetDesc();
    ID3D12Fence* sig_fence = nullptr;
    std::uint64_t sig_val = 0ULL;
    ID3D12GraphicsCommandList* cl = FlushPendingJobsToCommandList(native_device, qd.Type, &sig_fence, &sig_val);
    if (!cl) return S_OK;

    ID3D12CommandList* lists[1] = {cl};
    native_queue->ExecuteCommandLists(1, lists);
    if (sig_fence && sig_val > 0ULL) {
        HRESULT hr = native_queue->Signal(sig_fence, sig_val);
        if (FAILED(hr)) return hr;
        if (sig_fence->GetCompletedValue() < sig_val) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (fence_event_ && SUCCEEDED(sig_fence->SetEventOnCompletion(sig_val, fence_event_))) {
                WaitForSingleObject(fence_event_, 10000u);
            }
            ReclaimCompletedLocked();
        }
    }
    return S_OK;
}

} // namespace xsx::d3d
