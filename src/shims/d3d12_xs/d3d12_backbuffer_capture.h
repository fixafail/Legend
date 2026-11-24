#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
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
                                      std::size_t src_avail_bytes) noexcept;

// Prueft XSX_SCREENSHOT_DIR / XSX_SCREENSHOT_EVERY_N und schreibt bei Fälligkeit ein 24-Bit-BMP
// von src_tex (aus COMMON-Zustand) inkl. Log-Zeile mit quantitativer Pixelstatistik.
void MaybeCapturePresentBackbufferBmp(ID3D12Device* native_dev,
                                      ID3D12CommandQueue* direct_queue,
                                      ID3D12Resource* src_tex,
                                      bool src_in_common_state,
                                      std::uint64_t present_frame_index) noexcept;

// Direkter Readback + BMP-Export fuer Tests & gezielte Captures.
bool CaptureTexture2DToBmpFile(ID3D12Device* native_dev,
                               ID3D12CommandQueue* direct_queue,
                               ID3D12Resource* src_tex,
                               D3D12_RESOURCE_STATES current_state,
                               const std::string& bmp_path,
                               BackbufferCaptureStats* out_stats = nullptr) noexcept;

} // namespace xsx::d3d
