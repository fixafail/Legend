#pragma once

namespace xsx::shader {

// Fuehrt den synthetischen End-to-End-VS->PS-Golden-Image-Test (PKT-18 / Phase D)
// auf der echten D3D12-GPU aus und vergleicht alle 64x64 Farb- und Tiefenpixel
// gegen einen eigenstaendigen CPU-Referenzrasterizer.
bool TestPkt18GraphicsIoAndGoldenImage();

// OMSetSampleMaskX (DEC-193): quad sample masks on translated guest pixel shaders, 1x and 4x.
bool TestQuadSampleMaskGuestPixels();

// DEC-198b: a native DXIL stage stays within its root tables unless it indexes the descriptor heap.
bool TestNativeDxilRootTableScope();

} // namespace xsx::shader
