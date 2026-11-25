#include "shims/d3d12_xs/d3d12_backbuffer_capture.h"
#include "common/logger.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <vector>

namespace xsx::d3d {

namespace {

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

bool WaitQueueSyncOnce(ID3D12Device* dev, ID3D12CommandQueue* q) noexcept {
    ID3D12Fence* fence = nullptr;
    if (FAILED(dev->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) {
        return false;
    }
    HRESULT hr = q->Signal(fence, 1);
    if (SUCCEEDED(hr) && fence->GetCompletedValue() < 1) hr = fence->SetEventOnCompletion(1, nullptr);
    const bool ok = SUCCEEDED(hr) && fence->GetCompletedValue() == 1;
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
        default: // R8G8B8A8_UNORM / SRGB / TYPELESS
            r = p[0]; g = p[1]; b = p[2];
            return;
    }
}

std::uint32_t BytesPerPixelForReadback(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 8u;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
            return 16u;
        default:
            return 4u;
    }
}

struct CaptureConfig {
    std::string dir;
    std::uint64_t every_n = 30ULL;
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
                                      std::size_t src_avail_bytes) noexcept {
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
        if (subresource != 0u) return false;
        total_bytes = (std::min<UINT64>)(rd.Width, src_avail_bytes);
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
            cl->CopyBufferRegion(dst_default_res, 0ULL, up_buf, 0ULL, total_bytes);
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

        if (SUCCEEDED(cl->Close())) {
            ID3D12CommandList* lists[1] = {cl};
            direct_queue->ExecuteCommandLists(1u, lists);
            ok = WaitQueueSyncOnce(native_dev, direct_queue);
        }
    }
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    up_buf->Release();
    return ok;
}

bool CaptureTexture2DToBmpFile(ID3D12Device* native_dev,
                               ID3D12CommandQueue* direct_queue,
                               ID3D12Resource* src_tex,
                               D3D12_RESOURCE_STATES current_state,
                               const std::string& bmp_path,
                               BackbufferCaptureStats* out_stats) noexcept {
    if (out_stats) *out_stats = BackbufferCaptureStats{};
    if (!native_dev || !direct_queue || !src_tex || bmp_path.empty()) return false;

    const D3D12_RESOURCE_DESC rd = src_tex->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count != 1u ||
        rd.Width <= 1ULL || rd.Height <= 1u) {
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0u;
    UINT64 row_size = 0ULL;
    UINT64 total_bytes = 0ULL;
    native_dev->GetCopyableFootprints(&rd, 0u, 1u, 0ULL, &fp, &num_rows, &row_size, &total_bytes);
    if (total_bytes == 0ULL || num_rows == 0u) return false;

    D3D12_HEAP_PROPERTIES rb_hp{};
    rb_hp.Type = D3D12_HEAP_TYPE_READBACK;
    rb_hp.CreationNodeMask = 1u;
    rb_hp.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC rb_rd{};
    rb_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_rd.Width = (total_bytes + 255ULL) & ~255ULL;
    rb_rd.Height = 1u;
    rb_rd.DepthOrArraySize = 1u;
    rb_rd.MipLevels = 1u;
    rb_rd.SampleDesc.Count = 1u;
    rb_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* rb_buf = nullptr;
    if (FAILED(native_dev->CreateCommittedResource(&rb_hp, D3D12_HEAP_FLAG_NONE, &rb_rd,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&rb_buf))) || !rb_buf) {
        return false;
    }

    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    bool copied = false;
    if (SUCCEEDED(native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) && alloc &&
        SUCCEEDED(native_dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl))) && cl) {
        if (current_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b0{};
            b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b0.Transition.pResource = src_tex;
            b0.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b0.Transition.StateBefore = current_state;
            b0.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cl->ResourceBarrier(1u, &b0);
        }

        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = rb_buf;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = src_tex;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0u;
        cl->CopyTextureRegion(&dst_loc, 0u, 0u, 0u, &src_loc, nullptr);

        if (current_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            D3D12_RESOURCE_BARRIER b1{};
            b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b1.Transition.pResource = src_tex;
            b1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b1.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b1.Transition.StateAfter = current_state;
            cl->ResourceBarrier(1u, &b1);
        }

        if (SUCCEEDED(cl->Close())) {
            ID3D12CommandList* lists[1] = {cl};
            direct_queue->ExecuteCommandLists(1u, lists);
            copied = WaitQueueSyncOnce(native_dev, direct_queue);
        }
    }
    if (cl) cl->Release();
    if (alloc) alloc->Release();
    if (!copied) {
        rb_buf->Release();
        return false;
    }

    const std::uint8_t* mapped = nullptr;
    if (FAILED(rb_buf->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))) || !mapped) {
        rb_buf->Release();
        return false;
    }

    const auto w = static_cast<std::uint32_t>(rd.Width);
    const std::uint32_t h = rd.Height;
    const std::uint32_t bpp = BytesPerPixelForReadback(rd.Format);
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
    rb_buf->Unmap(0u, nullptr);
    rb_buf->Release();

    if (st.total_pixels > 0ULL) {
        const double inv = 1.0 / static_cast<double>(st.total_pixels);
        st.mean_r = static_cast<double>(sum_r) * inv;
        st.mean_g = static_cast<double>(sum_g) * inv;
        st.mean_b = static_cast<double>(sum_b) * inv;
    }
    st.unique_sampled_colors = static_cast<std::uint32_t>(uniq.size());
    if (out_stats) *out_stats = st;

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
    return ofs.good();
}

void MaybeCapturePresentBackbufferBmp(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* src_tex,
                                      bool src_in_common_state,
                                      std::uint64_t present_frame_index) noexcept {
    const auto& cfg = GetCaptureConfig();
    if (cfg.dir.empty() || !src_tex) return;
    if (present_frame_index != cfg.first_frame && (present_frame_index % cfg.every_n) != 0ULL) {
        return;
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
                      "Captured screenshot '%s' (%ux%u): non_black=%.2f%% (%llu/%llu) uniq_cols=%u mean_rgb=(%.1f,%.1f,%.1f) max_rgb=(%u,%u,%u)",
                      full_path.c_str(), st.width, st.height, non_black_pct,
                      static_cast<unsigned long long>(st.non_black_pixels),
                      static_cast<unsigned long long>(st.total_pixels),
                      st.unique_sampled_colors,
                      st.mean_r, st.mean_g, st.mean_b,
                      static_cast<unsigned>(st.max_r), static_cast<unsigned>(st.max_g), static_cast<unsigned>(st.max_b));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
}

} // namespace xsx::d3d
