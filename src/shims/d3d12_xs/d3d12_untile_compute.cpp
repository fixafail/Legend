#include "shims/d3d12_xs/d3d12_untile_compute.h"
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
    rd.Width = (bytes + 3ULL) & ~3ULL;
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

} // namespace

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
        return E_INVALIDARG; // SM 5.0 ByteAddressBuffer 32-Bit-Offsetgrenze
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

} // namespace xsx::d3d
