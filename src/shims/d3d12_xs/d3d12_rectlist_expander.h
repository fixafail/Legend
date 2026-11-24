#pragma once

#include "shader/dxbc_container.h"

#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

namespace xsx::d3d {

// Erzeugt (mit internem Signatur-Cache) einen signierten gs_6_6-Geometry-Shader fuer Xbox DI_PT_RECTLIST (0x11):
// Nimmt 3 Post-VS-Ecken (v[0], v[1], v[2]) eines achsenparallelen/affinen Rechtecks entgegen, bestimmt ueber das
// minimale Skalarprodukt im NDC-Raum die gemeinsame Rechtwinkel-Ecke k in {0,1,2}, rekonstruiert die 4. Ecke
// v3 = va + vb - vk und gibt zwei gleichsinnig orientierte Dreiecke ([maxvertexcount(6)] + RestartStrip) aus,
// wobei nointerpolation-/Integer-Attribute stets den Provoking-Vertex v[0] bewahren.
bool GetOrBuildRectListGsDxil(const std::vector<xsx::shader::SignatureElement>& vs_outputs,
                              std::uint32_t ps_flat_reg_mask,
                              std::uint32_t max_sm_minor,
                              std::vector<std::uint8_t>& out_dxil,
                              std::string* out_err = nullptr) noexcept;

} // namespace xsx::d3d
