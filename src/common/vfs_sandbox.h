#pragma once

#include "common/logger.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace xsx::vfs {

struct XsxVfsTelemetry {
    std::uint64_t read_lookups;
    std::uint64_t redirected_writes;
    std::uint64_t blocked_deletes;
    std::uint64_t console_drive_mappings;
    std::uint64_t dll_redirects;
    std::uint64_t hooked_iat_slots;
    std::uint32_t enabled;
};

XSX_CORE_API void ConfigureVfs(const std::filesystem::path& protected_game_dir,
                               const std::filesystem::path& shim_dir,
                               const std::filesystem::path& sandbox_dir) noexcept;

XSX_CORE_API void InitializeVfsFromEnvironment() noexcept;

XSX_CORE_API std::wstring ResolveVfsPath(std::wstring_view raw_path, bool for_write) noexcept;

XSX_CORE_API std::size_t InstallVfsIatHooksOnModule(HMODULE module) noexcept;

XSX_CORE_API std::size_t InstallVfsIatHooksOnProcess() noexcept;

XSX_CORE_API void GetVfsTelemetry(XsxVfsTelemetry* out) noexcept;

} // namespace xsx::vfs
