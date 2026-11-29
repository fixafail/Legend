#pragma once

#include <filesystem>

namespace xsx::shader {

// PKT-33 shader bundle (RA N-01, N-02, P0-01..P0-04, P1-10..P1-13, P1-17, S-01..S-09, K-04, H-01, W-01, P1-05/06):
// emitter output, decoder fields, interpreter results and the root-pointer analysis, without GPU access.
bool TestPkt33ShaderBundle(const std::filesystem::path& bin_dir);

} // namespace xsx::shader
