#pragma once

#include <cstdint>
#include <filesystem>

namespace xsx::loader {

int RunControlled(const std::filesystem::path& exe_path,
                  std::uint32_t timeout_ms,
                  const std::filesystem::path& log_file = {});

} // namespace xsx::loader
