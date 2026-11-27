#pragma once

#include <filesystem>

namespace xsx::shader {

// PKT-25 correctness fixes without GPU access: PSO identity, loose FSPX root map,
// wave64 split classification and the GFX10 wave64 permute semantics.
bool TestPkt25CorrectnessFixes(const std::filesystem::path& bin_dir);

} // namespace xsx::shader
