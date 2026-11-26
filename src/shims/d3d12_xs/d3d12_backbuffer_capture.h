#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace xsx::d3d {

struct BackbufferCaptureStats {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t total_pixels = 0;
    std::uint64_t non_black_pixels = 0;
    std::uint32_t unique_sampled_colors = 0;
    double mean_r = 0.0;
    double mean_g = 0.0;
    double mean_b = 0.0;
    std::uint8_t max_r = 0;
    std::uint8_t max_g = 0;
    std::uint8_t max_b = 0;
};

// Synchronisiert eine per XboxResource::Map/Unmap beschriebene CPU-/UMA-Subresource auf eine
// native D3D12_HEAP_TYPE_DEFAULT-Ressource (Buffer oder Textur) ueber eine geordnete Queue-Kopie.
bool UploadUnifiedCpuSubresourceToGpu(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* dst_default_res,
                                      UINT subresource,
                                      const std::uint8_t* src_subresource_bytes,
                                      std::size_t src_avail_bytes,
                                      std::mutex* submission_mutex = nullptr,
                                      UINT64 dst_buffer_offset = 0) noexcept;

// XSX_SCREENSHOT_DIR enables capture. XSX_SCREENSHOT_INTERVAL_MS selects a wall-clock
// interval across loading and gameplay; otherwise XSX_SCREENSHOT_EVERY_N selects frames.
// von src_tex (aus COMMON-Zustand) inkl. Log-Zeile mit quantitativer Pixelstatistik.
void RequestNextPresentCapture() noexcept;
bool MaybeCapturePresentBackbufferBmp(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* src_tex,
                                      bool src_in_common_state,
                                      std::uint64_t present_frame_index) noexcept;

// Direkter Readback + BMP-Export fuer Tests & gezielte Captures.
struct TextureReadback {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 row_bytes{};
};

TextureReadback RecordTextureReadback(ID3D12Device* device, ID3D12GraphicsCommandList* list,
    ID3D12Resource* source, D3D12_RESOURCE_STATES state, UINT subresource = 0) noexcept;
// Requires the fence covering the recorded copy to have completed.
bool WriteColorReadback(const TextureReadback& capture, const std::string& path, BackbufferCaptureStats* stats) noexcept;

bool CaptureTexture2DToBmpFile(ID3D12Device* native_dev,
                               ID3D12CommandQueue* direct_queue,
                               ID3D12Resource* src_tex,
                               D3D12_RESOURCE_STATES current_state,
                               const std::string& bmp_path,
                               BackbufferCaptureStats* out_stats = nullptr) noexcept;

} // namespace xsx::d3d
