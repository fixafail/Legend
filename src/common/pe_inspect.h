#pragma once

#include "common/logger.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xsx::pe {

struct SectionInfo {
    std::string name;
    std::uint32_t virtual_address = 0;
    std::uint32_t virtual_size = 0;
    std::uint32_t raw_pointer = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t characteristics = 0;
};

struct ImportSymbol {
    bool is_ordinal = false;
    std::uint16_t ordinal = 0;
    std::string name;
};

struct ImportModule {
    std::string dll_name;
    bool is_delay_load = false;
    std::vector<ImportSymbol> symbols;
};

struct ExecutableInfo {
    bool valid = false;
    std::string error;
    std::uint64_t file_size = 0;
    std::uint16_t machine = 0;
    std::uint16_t subsystem = 0;
    std::uint32_t entry_point_rva = 0;
    std::uint64_t image_base = 0;
    std::uint32_t size_of_image = 0;
    std::vector<SectionInfo> sections;
    std::vector<ImportModule> imports;
};

struct ExportEntry {
    std::uint16_t ordinal = 0;
    std::string name;
    bool is_forwarder = false;
    std::string forwarder_target;
};

struct ExportInfo {
    bool valid = false;
    std::string error;
    std::uint32_t ordinal_base = 0;
    std::uint32_t function_count = 0;
    std::vector<ExportEntry> entries;
};

XSX_CORE_API ExecutableInfo InspectExecutable(const std::filesystem::path& path);
XSX_CORE_API ExportInfo InspectExports(const std::filesystem::path& path);

} // namespace xsx::pe
