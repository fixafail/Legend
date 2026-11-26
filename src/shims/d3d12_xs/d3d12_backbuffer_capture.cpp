#include "shims/d3d12_xs/d3d12_backbuffer_capture.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <vector>

namespace xsx::d3d {

namespace {

std::atomic<bool> requested_present{false};

float HalfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            float f = std::ldexp(static_cast<float>(mant), -24);
            return (sign != 0u) ? -f : f;
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, 4u);
    return out;
}

std::uint8_t ClampByteF(float v) noexcept {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
}

bool ExecuteAndWait(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12CommandList* list,
                    std::mutex* submission_mutex = nullptr) noexcept {
    ID3D12Fence* fence = nullptr;
    if (FAILED(dev->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) {
        return false;
    }
    HRESULT hr{};
    {
        std::unique_lock<std::mutex> serial;
        if (submission_mutex) serial = std::unique_lock(*submission_mutex);
        q->ExecuteCommandLists(1, &list);
        hr = q->Signal(fence, 1);
    }
    // The upload and its signal are in queue order. Other threads can now
    // submit without waiting for this thread's CPU-visible completion.
    while (hr == E_OUTOFMEMORY && SUCCEEDED(dev->GetDeviceRemovedReason())) {
        Sleep(1);
        hr = q->Signal(fence, 1);
    }
    if (SUCCEEDED(hr) && fence->GetCompletedValue() < 1) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev || FAILED(fence->SetEventOnCompletion(1, ev)) ||
            WaitForSingleObject(ev, 10000u) != WAIT_OBJECT_0) {
            if (ev) CloseHandle(ev);
            fence->Release();
            return false;
        }
        CloseHandle(ev);
    }
    const std::uint64_t done = fence->GetCompletedValue();
    const bool ok = SUCCEEDED(hr) && done == 1ULL && SUCCEEDED(dev->GetDeviceRemovedReason());
    fence->Release();
    return ok;
}

void DecodePixelToRgb8(DXGI_FORMAT fmt, const std::uint8_t* p, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            b = p[0]; g = p[1]; r = p[2];
            return;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            std::uint32_t u = 0u;
            std::memcpy(&u, p, 4u);
            r = static_cast<std::uint8_t>(((u & 0x3FFu) * 255u + 511u) / 1023u);
            g = static_cast<std::uint8_t>(((((u >> 10) & 0x3FFu) * 255u + 511u) / 1023u));
            b = static_cast<std::uint8_t>(((((u >> 20) & 0x3FFu) * 255u + 511u) / 1023u));
            return;
        }
        case DXGI_FORMAT_R11G11B10_FLOAT: {
            std::uint32_t packed;
            std::memcpy(&packed, p, sizeof(packed));
            r = ClampByteF(HalfToFloat(static_cast<std::uint16_t>((packed & 0x7FFu) << 4)));
            g = ClampByteF(HalfToFloat(static_cast<std::uint16_t>(((packed >> 11) & 0x7FFu) << 4)));
            b = ClampByteF(HalfToFloat(static_cast<std::uint16_t>((packed >> 22) << 5)));
            return;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
            std::uint16_t h[3]{};
            std::memcpy(h, p, 6u);
            r = ClampByteF(HalfToFloat(h[0]));
            g = ClampByteF(HalfToFloat(h[1]));
            b = ClampByteF(HalfToFloat(h[2]));
            return;
        }
        case DXGI_FORMAT_R16G16B16A16_UNORM: {
            std::uint16_t u[3]{};
            std::memcpy(u, p, sizeof(u));
            r = static_cast<std::uint8_t>((u[0] + 128u) / 257u);
            g = static_cast<std::uint8_t>((u[1] + 128u) / 257u);
            b = static_cast<std::uint8_t>((u[2] + 128u) / 257u);
            return;
        }
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: {
            float v[3]{};
            std::memcpy(v, p, sizeof(v));
            r = ClampByteF(v[0]); g = ClampByteF(v[1]); b = ClampByteF(v[2]);
            return;
        }
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_TYPELESS: {
            float v[2]{};
            std::memcpy(v, p, sizeof(v));
            r = ClampByteF(v[0]); g = ClampByteF(v[1]); b = 0u;
            return;
        }
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS: {
            std::uint16_t h[2]{};
            std::memcpy(h, p, sizeof(h));
            r = ClampByteF(HalfToFloat(h[0])); g = ClampByteF(HalfToFloat(h[1])); b = 0u;
            return;
        }
        case DXGI_FORMAT_R16G16_UNORM: {
            std::uint16_t u[2]{};
            std::memcpy(u, p, sizeof(u));
            r = static_cast<std::uint8_t>((u[0] + 128u) / 257u);
            g = static_cast<std::uint8_t>((u[1] + 128u) / 257u);
            b = 0u;
            return;
        }
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS: {
            float v = 0.0f;
            std::memcpy(&v, p, sizeof(v));
            r = g = b = ClampByteF(v);
            return;
        }
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_TYPELESS: {
            std::uint16_t h = 0u;
            std::memcpy(&h, p, sizeof(h));
            r = g = b = ClampByteF(HalfToFloat(h));
            return;
        }
        case DXGI_FORMAT_R16_UNORM: {
            std::uint16_t u = 0u;
            std::memcpy(&u, p, sizeof(u));
            r = g = b = static_cast<std::uint8_t>((u + 128u) / 257u);
            return;
        }
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_TYPELESS:
            r = p[0]; g = p[1]; b = 0u;
            return;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_TYPELESS:
            r = g = b = p[0];
            return;
        default: // R8G8B8A8_UNORM / SRGB / TYPELESS
            r = p[0]; g = p[1]; b = p[2];
            return;
    }
}

std::uint32_t BytesPerPixelForReadback(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_TYPELESS:
            return 1u;
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return 2u;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_TYPELESS:
            return 8u;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return 16u;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            return 4u;
        default: return 0u;
    }
}

struct CaptureConfig {
    std::string dir;
    std::uint64_t every_n = 30ULL;
    std::uint64_t interval_ms = 0;
    std::uint64_t first_frame = 5ULL;
};

const CaptureConfig& GetCaptureConfig() noexcept {
    static const CaptureConfig cfg = []() {
        CaptureConfig c{};
        char buf[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", buf, sizeof(buf));
        if (n > 0u && n < sizeof(buf)) {
            c.dir.assign(buf, n);
            std::error_code ec;
            std::filesystem::create_directories(c.dir, ec);
        }
        char ev_buf[32]{};
        if (GetEnvironmentVariableA("XSX_SCREENSHOT_EVERY_N", ev_buf, sizeof(ev_buf)) > 0u) {
            const auto v = std::strtoull(ev_buf, nullptr, 10);
            if (v > 0ULL) c.every_n = v;
        }
        const DWORD length = GetEnvironmentVariableA("XSX_SCREENSHOT_INTERVAL_MS", ev_buf, sizeof(ev_buf));
        if (length && length < sizeof(ev_buf)) c.interval_ms = std::strtoull(ev_buf, nullptr, 10);
        return c;
    }();
    return cfg;
}

} // namespace

bool UploadUnifiedCpuSubresourceToGpu(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* dst_default_res,
                                      UINT subresource,
                                      const std::uint8_t* src_subresource_bytes,
                                      std::size_t src_avail_bytes,
                                      std::mutex* submission_mutex,
                                      UINT64 dst_buffer_offset) noexcept {
    if (!native_dev || !dst_default_res || !src_subresource_bytes || src_avail_bytes == 0u) {
        return false;
    }
    ID3D12CommandQueue* owned_temp_queue = nullptr;
    if (!direct_queue) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(native_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&owned_temp_queue))) || !owned_temp_queue) {
            return false;
        }
        direct_queue = owned_temp_queue;
    }
    struct TempQueueGuard {
        ID3D12CommandQueue* q = nullptr;
        ~TempQueueGuard() {
            if (q) q->Release();
        }
    } temp_q_guard{owned_temp_queue};
    const D3D12_RESOURCE_DESC rd = dst_default_res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0u;
    UINT64 row_size_bytes = 0ULL;
    UINT64 total_bytes = 0ULL;

    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (subresource != 0u || dst_buffer_offset >= rd.Width) return false;
        total_bytes = (std::min<UINT64>)(rd.Width - dst_buffer_offset, src_avail_bytes);
        if (total_bytes == 0ULL) return false;
    } else {
        const UINT total_subs = (std::max<UINT>)(1u, rd.MipLevels) *
                                ((rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                                     ? 1u
                                     : (std::max<UINT>)(1u, rd.DepthOrArraySize));
        if (subresource >= total_subs) return false;
        native_dev->GetCopyableFootprints(&rd, subresource, 1u, 0ULL, &fp, &num_rows, &row_size_bytes, &total_bytes);
        if (total_bytes == 0ULL || num_rows == 0u || row_size_bytes == 0ULL) return false;
    }

    D3D12_HEAP_PROPERTIES up_hp{};
    up_hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    up_hp.CreationNodeMask = 1u;
    up_hp.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC up_rd{};
    up_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    up_rd.Width = (total_bytes + 255ULL) & ~255ULL;
    up_rd.Height = 1u;
    up_rd.DepthOrArraySize = 1u;
    up_rd.MipLevels = 1u;
    up_rd.SampleDesc.Count = 1u;
    up_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* up_buf = nullptr;
    if (FAILED(native_dev->CreateCommittedResource(&up_hp, D3D12_HEAP_FLAG_NONE, &up_rd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(&up_buf))) || !up_buf) {
        return false;
    }

    std::uint8_t* mapped = nullptr;
    TraceGpuResource(native_dev, up_buf, "capture.upload");
    const D3D12_RANGE no_read{0u, 0u};
    if (FAILED(up_buf->Map(0u, &no_read, reinterpret_cast<void**>(&mapped))) || !mapped) {
        up_buf->Release();
        return false;
    }
    std::memset(mapped, 0, static_cast<std::size_t>(up_rd.Width));
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        std::memcpy(mapped, src_subresource_bytes, static_cast<std::size_t>(total_bytes));
    } else {
        const UINT slices = (std::max<UINT>)(1u, fp.Footprint.Depth);
        const std::size_t src_row_pitch = static_cast<std::size_t>(row_size_bytes);
        const std::size_t dst_row_pitch = fp.Footprint.RowPitch;
        std::size_t src_off = 0u;
        for (UINT z = 0u; z < slices; ++z) {
            std::uint8_t* dst_slice = mapped + fp.Offset + static_cast<std::size_t>(z) * dst_row_pitch * num_rows;
            for (UINT y = 0u; y < num_rows; ++y) {
                if (src_off >= src_avail_bytes) break;
                const std::size_t to_copy = (std::min)(src_row_pitch, src_avail_bytes - src_off);
                std::memcpy(dst_slice + static_cast<std::size_t>(y) * dst_row_pitch,
                            src_subresource_bytes + src_off, to_copy);
                src_off += src_row_pitch;
            }
        }
    }
    up_buf->Unmap(0u, nullptr);

    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    bool ok = false;
    if (SUCCEEDED(native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) && alloc &&
        SUCCEEDED(native_dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl))) && cl) {
        D3D12_RESOURCE_BARRIER b_in{};
        b_in.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_in.Transition.pResource = dst_default_res;
        b_in.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b_in.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b_in.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->ResourceBarrier(1u, &b_in);

        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            cl->CopyBufferRegion(dst_default_res, dst_buffer_offset, up_buf, 0ULL, total_bytes);
        } else {
            D3D12_TEXTURE_COPY_LOCATION dst_loc{};
            dst_loc.pResource = dst_default_res;
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = subresource;
            D3D12_TEXTURE_COPY_LOCATION src_loc{};
            src_loc.pResource = up_buf;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
        }

        D3D12_RESOURCE_BARRIER b_out = b_in;
        b_out.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b_out.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1u, &b_out);

        if (SUCCEEDED(cl->Close())) ok = ExecuteAndWait(native_dev, direct_queue, cl, submission_mutex);
    }
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    up_buf->Release();
    return ok;
}

TextureReadback RecordTextureReadback(ID3D12Device* device, ID3D12GraphicsCommandList* list,
    ID3D12Resource* source, D3D12_RESOURCE_STATES state, UINT subresource) noexcept {
    if (!device || !list || !source) return {};
    const auto rd = source->GetDesc();
    const UINT total_subs = (std::max<UINT>)(1u, rd.MipLevels) * (std::max<UINT>)(1u, rd.DepthOrArraySize);
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count != 1 ||
        rd.Width <= 1 || rd.Height <= 1 || subresource >= total_subs) return {};
    TextureReadback capture;
    UINT rows{};
    UINT64 total{};
    device->GetCopyableFootprints(&rd, subresource, 1, 0, &capture.layout, &rows, &capture.row_bytes, &total);
    if (!rows || rows != capture.layout.Footprint.Height || !capture.row_bytes || !total || total == UINT64_MAX) return {};

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = total;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&capture.buffer)))) return {};
    TraceGpuResource(device, capture.buffer.Get(), "capture.readback");
    const bool transition = !(state & D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (transition) list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = capture.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = capture.layout;
    src.pResource = source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = subresource;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (transition) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }
    return capture;
}

bool CaptureTexture2DToBmpFile(ID3D12Device* device, ID3D12CommandQueue* queue,
    ID3D12Resource* source, D3D12_RESOURCE_STATES state,
    const std::string& path, BackbufferCaptureStats* stats) noexcept {
    if (stats) *stats = {};
    if (!device || !queue || !source || path.empty()) return false;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) return false;
    if (!BytesPerPixelForReadback(source->GetDesc().Format)) return false;
    const auto capture = RecordTextureReadback(device, list.Get(), source, state);
    return capture.buffer && SUCCEEDED(list->Close()) && ExecuteAndWait(device, queue, list.Get()) &&
        WriteColorReadback(capture, path, stats);
}

bool WriteColorReadback(const TextureReadback& capture, const std::string& bmp_path, BackbufferCaptureStats* out_stats) noexcept {
    if (!capture.buffer || (bmp_path.empty() && !out_stats)) return false;
    auto* rb_buf = capture.buffer.Get();
    const auto& fp = capture.layout;
    const auto& rd = fp.Footprint;
    const auto bpp = BytesPerPixelForReadback(rd.Format);
    if (!bpp || capture.row_bytes != UINT64(rd.Width) * bpp) return false;

    const std::uint8_t* mapped = nullptr;
    if (FAILED(rb_buf->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))) || !mapped) {
        return false;
    }

    const auto w = static_cast<std::uint32_t>(rd.Width);
    const std::uint32_t h = rd.Height;
    const std::uint32_t bmp_stride = (w * 3u + 3u) & ~3u;
    const std::uint32_t img_bytes = bmp_stride * h;
    std::vector<std::uint8_t> bmp_pixels(img_bytes, 0u);

    BackbufferCaptureStats st{};
    st.width = w;
    st.height = h;
    st.total_pixels = static_cast<std::uint64_t>(w) * h;
    std::uint64_t sum_r = 0ULL, sum_g = 0ULL, sum_b = 0ULL;
    std::unordered_set<std::uint32_t> uniq;
    uniq.reserve(4096u);

    for (std::uint32_t y = 0u; y < h; ++y) {
        const std::uint8_t* src_row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
        // BMP Bottom-Up Zeile:
        std::uint8_t* dst_row = bmp_pixels.data() + static_cast<std::size_t>(h - 1u - y) * bmp_stride;
        for (std::uint32_t x = 0u; x < w; ++x) {
            std::uint8_t r = 0u, g = 0u, b = 0u;
            DecodePixelToRgb8(rd.Format, src_row + static_cast<std::size_t>(x) * bpp, r, g, b);
            dst_row[x * 3u + 0u] = b;
            dst_row[x * 3u + 1u] = g;
            dst_row[x * 3u + 2u] = r;
            if ((r | g | b) != 0u) ++st.non_black_pixels;
            sum_r += r; sum_g += g; sum_b += b;
            if (r > st.max_r) st.max_r = r;
            if (g > st.max_g) st.max_g = g;
            if (b > st.max_b) st.max_b = b;
            if (((x | y) & 3u) == 0u && uniq.size() < 65536u) {
                uniq.insert((static_cast<std::uint32_t>(r) << 16) |
                            (static_cast<std::uint32_t>(g) << 8) | b);
            }
        }
    }
    const D3D12_RANGE no_writes{};
    rb_buf->Unmap(0u, &no_writes);

    if (st.total_pixels > 0ULL) {
        const double inv = 1.0 / static_cast<double>(st.total_pixels);
        st.mean_r = static_cast<double>(sum_r) * inv;
        st.mean_g = static_cast<double>(sum_g) * inv;
        st.mean_b = static_cast<double>(sum_b) * inv;
    }
    st.unique_sampled_colors = static_cast<std::uint32_t>(uniq.size());
    if (out_stats) *out_stats = st;
    if (bmp_path.empty()) return true;

    #pragma pack(push, 1)
    struct BmpHeader {
        std::uint16_t bfType = 0x4D42u;
        std::uint32_t bfSize = 0u;
        std::uint16_t bfReserved1 = 0u;
        std::uint16_t bfReserved2 = 0u;
        std::uint32_t bfOffBits = 54u;
        std::uint32_t biSize = 40u;
        std::int32_t biWidth = 0;
        std::int32_t biHeight = 0;
        std::uint16_t biPlanes = 1u;
        std::uint16_t biBitCount = 24u;
        std::uint32_t biCompression = 0u;
        std::uint32_t biSizeImage = 0u;
        std::int32_t biXPelsPerMeter = 2835;
        std::int32_t biYPelsPerMeter = 2835;
        std::uint32_t biClrUsed = 0u;
        std::uint32_t biClrImportant = 0u;
    };
    #pragma pack(pop)
    static_assert(sizeof(BmpHeader) == 54u, "BMP header size");

    BmpHeader hdr{};
    hdr.bfSize = 54u + img_bytes;
    hdr.biWidth = static_cast<std::int32_t>(w);
    hdr.biHeight = static_cast<std::int32_t>(h);
    hdr.biSizeImage = img_bytes;

    std::ofstream ofs(bmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    ofs.write(reinterpret_cast<const char*>(bmp_pixels.data()), static_cast<std::streamsize>(bmp_pixels.size()));
    ofs.close();
    return ofs.good();
}

void RequestNextPresentCapture() noexcept {
    requested_present.store(true, std::memory_order_relaxed);
}

bool MaybeCapturePresentBackbufferBmp(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* src_tex,
                                      bool src_in_common_state,
                                      std::uint64_t present_frame_index) noexcept {
    const auto& cfg = GetCaptureConfig();
    if (cfg.dir.empty() || !src_tex) return false;
    const auto& telemetry = xsx::GlobalTelemetry();
    static std::atomic<bool> captured_indirect{false};
    const bool first_indirect = !captured_indirect.load(std::memory_order_relaxed) &&
        (telemetry.indirect_executed.load(std::memory_order_relaxed) ||
         telemetry.mesh_dispatches_executed.load(std::memory_order_relaxed)) &&
        !captured_indirect.exchange(true, std::memory_order_relaxed);
    static std::atomic<ULONGLONG> last_requested{0};
    static std::atomic<unsigned> requested_count{0};
    bool program_requested = false;
    if (requested_present.load(std::memory_order_relaxed) && requested_count.load(std::memory_order_relaxed) < 8) {
        auto last = last_requested.load(std::memory_order_relaxed);
        const auto now = GetTickCount64();
        if (now - last >= 1000 && last_requested.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
            program_requested = requested_present.exchange(false, std::memory_order_relaxed);
            if (program_requested) requested_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const bool forced = first_indirect || program_requested;
    if (cfg.interval_ms) {
        static std::atomic<ULONGLONG> last_capture{0};
        const ULONGLONG now = GetTickCount64();
        if (forced) {
            last_capture.store(now, std::memory_order_relaxed);
        } else {
            auto last = last_capture.load(std::memory_order_relaxed);
            if ((last && (last >= now || now - last < cfg.interval_ms)) ||
                !last_capture.compare_exchange_strong(last, now, std::memory_order_relaxed)) return false;
        }
    } else if (!forced && present_frame_index != cfg.first_frame && (present_frame_index % cfg.every_n) != 0ULL) {
        return false;
    }
    char fname[64]{};
    std::snprintf(fname, sizeof(fname), "frame_%05llu.bmp", static_cast<unsigned long long>(present_frame_index));
    const auto full_path = (std::filesystem::path(cfg.dir) / fname).string();
    BackbufferCaptureStats st{};
    const D3D12_RESOURCE_STATES cur_st = src_in_common_state ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (CaptureTexture2DToBmpFile(native_dev, direct_queue, src_tex, cur_st, full_path, &st)) {
        const double non_black_pct = (st.total_pixels > 0ULL)
                                         ? (100.0 * static_cast<double>(st.non_black_pixels) / static_cast<double>(st.total_pixels))
                                         : 0.0;
        char msg[320]{};
        std::snprintf(msg, sizeof(msg),
                      "Captured screenshot '%s' (%ux%u): non_black=%.2f%% (%llu/%llu) uniq_cols=%u mean_rgb=(%.1f,%.1f,%.1f) max_rgb=(%u,%u,%u) program_trigger=%u",
                      full_path.c_str(), st.width, st.height, non_black_pct,
                      static_cast<unsigned long long>(st.non_black_pixels),
                      static_cast<unsigned long long>(st.total_pixels),
                      st.unique_sampled_colors,
                      st.mean_r, st.mean_g, st.mean_b,
                      static_cast<unsigned>(st.max_r), static_cast<unsigned>(st.max_g), static_cast<unsigned>(st.max_b),
                      static_cast<unsigned>(program_requested));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
        return true;
    }
    return false;
}

} // namespace xsx::d3d
