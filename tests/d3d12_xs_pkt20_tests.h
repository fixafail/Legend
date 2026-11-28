#pragma once

#include <filesystem>

namespace xsx::shader {

// End-to-End-GPU-Orakel fuer Phase F (PKT-20) auf der RTX 4080:
// 1. DI_PT_RECTLIST (0x11) Post-VS gs_6_6-Expander (alle 3 Eck-Permutationen k=0/1/2 + Backface-Culling +
//    affine UV-Interpolation + nointerpolation v_interp_mov_f32 Provoking-Vertex v[0] + SV_VertexID RootSRV)
// 2. XboxResource::Map / Unmap GPU-Upload fuer D3D12_HEAP_TYPE_DEFAULT-Texturen + CaptureTextureToBmp BMP-Export
// 3. Dev_CreateCommandSignature Pre-Translation fuer Xbox-Argumenttyp 105 (stride=12) ohne _com_error
// 4. Stufenweise PSO-Allowlist (Stage 0 -> Stage 1 UiBlitClear -> Stage 2 Compute -> Stage 3 Scene3D)
bool TestPkt20AllowlistRectListAndUnmap(const std::filesystem::path& bin_dir);
// DEC-196: OMSetSampleMaskX with a guest pixel shader that writes memory, all 16 quad patterns.
bool TestQuadMaskWritingGuestPixels();

} // namespace xsx::shader
