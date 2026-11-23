#include "common/pe_inspect.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>

namespace xsx::pe {

namespace {

class SafeFileReader {
public:
    explicit SafeFileReader(const std::filesystem::path& path) {
        std::error_code ec;
        file_size_ = std::filesystem::file_size(path, ec);
        if (ec) {
            return;
        }
        file_.open(path, std::ios::binary);
    }

    bool IsOpen() const { return file_.is_open(); }
    std::uint64_t Size() const { return file_size_; }

    template <typename T>
    bool ReadAt(std::uint64_t offset, T& out) {
        if (!file_.is_open() || offset > file_size_ || sizeof(T) > (file_size_ - offset)) {
            return false;
        }
        file_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file_) {
            file_.clear();
            return false;
        }
        file_.read(reinterpret_cast<char*>(&out), sizeof(T));
        if (!file_) {
            file_.clear();
            return false;
        }
        return true;
    }

    std::optional<std::string> ReadCStringAt(std::uint64_t offset, std::size_t max_len = 512) {
        if (!file_.is_open() || offset >= file_size_) {
            return std::nullopt;
        }
        file_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file_) {
            file_.clear();
            return std::nullopt;
        }
        const std::size_t readable = static_cast<std::size_t>(
            (std::min<std::uint64_t>)(max_len, file_size_ - offset));
        std::string buf(readable, '\0');
        file_.read(buf.data(), static_cast<std::streamsize>(readable));
        const auto got = static_cast<std::size_t>(file_.gcount());
        if (file_.fail() && !file_.eof()) {
            file_.clear();
            return std::nullopt;
        }
        file_.clear();
        const auto nul = buf.find('\0');
        if (nul == std::string::npos || nul >= got) {
            return std::nullopt;
        }
        buf.resize(nul);
        return buf;
    }

private:
    std::ifstream file_;
    std::uint64_t file_size_ = 0;
};

struct ParsedHeaders {
    IMAGE_NT_HEADERS64 nt{};
    std::vector<SectionInfo> sections;
};

bool ParsePe64Headers(SafeFileReader& reader, ParsedHeaders& out, std::string& err) {
    IMAGE_DOS_HEADER dos{};
    if (!reader.ReadAt(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        err = "Invalid DOS header / missing MZ signature";
        return false;
    }
    if (dos.e_lfanew < 0) {
        err = "Negative e_lfanew";
        return false;
    }
    const std::uint64_t nt_off = static_cast<std::uint64_t>(dos.e_lfanew);
    if (!reader.ReadAt(nt_off, out.nt) || out.nt.Signature != IMAGE_NT_SIGNATURE) {
        err = "Invalid PE signature";
        return false;
    }
    if (out.nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        err = "Not a PE32+ (64-bit) image";
        return false;
    }

    const std::uint64_t sec_table_off =
        nt_off + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + out.nt.FileHeader.SizeOfOptionalHeader;
    const std::uint16_t num_sec = out.nt.FileHeader.NumberOfSections;
    out.sections.reserve(num_sec);

    for (std::uint16_t i = 0; i < num_sec; ++i) {
        IMAGE_SECTION_HEADER sec{};
        if (!reader.ReadAt(sec_table_off + static_cast<std::uint64_t>(i) * sizeof(IMAGE_SECTION_HEADER), sec)) {
            err = "Truncated section table";
            return false;
        }
        char name_buf[9]{};
        std::memcpy(name_buf, sec.Name, 8);
        SectionInfo info;
        info.name = name_buf;
        info.virtual_address = sec.VirtualAddress;
        info.virtual_size = sec.Misc.VirtualSize;
        info.raw_pointer = sec.PointerToRawData;
        info.raw_size = sec.SizeOfRawData;
        info.characteristics = sec.Characteristics;
        out.sections.push_back(std::move(info));
    }
    return true;
}

std::optional<std::uint64_t> RvaToOffset(const std::vector<SectionInfo>& sections, std::uint32_t rva) {
    for (const auto& sec : sections) {
        const std::uint64_t span = (std::max)(sec.virtual_size, sec.raw_size);
        const std::uint64_t start = sec.virtual_address;
        if (rva >= start && static_cast<std::uint64_t>(rva) < start + span) {
            const std::uint64_t delta = static_cast<std::uint64_t>(rva) - start;
            if (delta >= sec.raw_size) {
                return std::nullopt;
            }
            return static_cast<std::uint64_t>(sec.raw_pointer) + delta;
        }
    }
    return std::nullopt;
}

void ReadThunkList(SafeFileReader& reader,
                   const std::vector<SectionInfo>& sections,
                   std::uint32_t ilt_rva,
                   std::uint32_t iat_rva,
                   std::vector<ImportSymbol>& out_symbols) {
    const std::uint32_t table_rva = ilt_rva ? ilt_rva : iat_rva;
    if (!table_rva) {
        return;
    }
    const auto table_off = RvaToOffset(sections, table_rva);
    if (!table_off) {
        return;
    }

    constexpr std::uint32_t kMaxImportsPerModule = 16384;
    for (std::uint32_t j = 0; j < kMaxImportsPerModule; ++j) {
        std::uint64_t thunk = 0;
        if (!reader.ReadAt(*table_off + static_cast<std::uint64_t>(j) * sizeof(std::uint64_t), thunk) || thunk == 0) {
            break;
        }
        ImportSymbol sym;
        if (thunk & IMAGE_ORDINAL_FLAG64) {
            sym.is_ordinal = true;
            sym.ordinal = static_cast<std::uint16_t>(thunk & 0xFFFFu);
        } else {
            const std::uint32_t hint_name_rva = static_cast<std::uint32_t>(thunk & 0x7FFFFFFFu);
            const auto hint_off = RvaToOffset(sections, hint_name_rva);
            if (!hint_off) {
                continue;
            }
            const auto fn_name = reader.ReadCStringAt(*hint_off + sizeof(std::uint16_t), 512);
            if (!fn_name) {
                continue;
            }
            sym.is_ordinal = false;
            sym.name = *fn_name;
        }
        out_symbols.push_back(std::move(sym));
    }
}

} // namespace

XSX_CORE_API ExecutableInfo InspectExecutable(const std::filesystem::path& path) {
    ExecutableInfo info;
    SafeFileReader reader(path);
    if (!reader.IsOpen()) {
        info.error = "Unable to open file";
        return info;
    }
    info.file_size = reader.Size();

    ParsedHeaders hdr;
    if (!ParsePe64Headers(reader, hdr, info.error)) {
        return info;
    }

    info.machine = hdr.nt.FileHeader.Machine;
    info.subsystem = hdr.nt.OptionalHeader.Subsystem;
    info.entry_point_rva = hdr.nt.OptionalHeader.AddressOfEntryPoint;
    info.image_base = hdr.nt.OptionalHeader.ImageBase;
    info.size_of_image = hdr.nt.OptionalHeader.SizeOfImage;
    info.sections = hdr.sections;

    // Standard imports
    const auto& imp_dir = hdr.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress != 0 && imp_dir.Size != 0) {
        const auto imp_off = RvaToOffset(hdr.sections, imp_dir.VirtualAddress);
        if (imp_off) {
            for (std::uint32_t i = 0; i < 4096; ++i) {
                IMAGE_IMPORT_DESCRIPTOR desc{};
                if (!reader.ReadAt(*imp_off + static_cast<std::uint64_t>(i) * sizeof(desc), desc)) {
                    break;
                }
                if (desc.Name == 0 && desc.FirstThunk == 0 && desc.OriginalFirstThunk == 0) {
                    break;
                }
                const auto name_off = RvaToOffset(hdr.sections, desc.Name);
                if (!name_off) {
                    continue;
                }
                const auto dll_name = reader.ReadCStringAt(*name_off, 256);
                if (!dll_name) {
                    continue;
                }
                ImportModule mod;
                mod.dll_name = *dll_name;
                mod.is_delay_load = false;
                ReadThunkList(reader, hdr.sections, desc.OriginalFirstThunk, desc.FirstThunk, mod.symbols);
                info.imports.push_back(std::move(mod));
            }
        }
    }

    // Delay-load imports
    const auto& delay_dir = hdr.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delay_dir.VirtualAddress != 0 && delay_dir.Size != 0) {
        const auto delay_off = RvaToOffset(hdr.sections, delay_dir.VirtualAddress);
        if (delay_off) {
            for (std::uint32_t i = 0; i < 4096; ++i) {
                IMAGE_DELAYLOAD_DESCRIPTOR desc{};
                if (!reader.ReadAt(*delay_off + static_cast<std::uint64_t>(i) * sizeof(desc), desc)) {
                    break;
                }
                if (desc.DllNameRVA == 0) {
                    break;
                }
                const auto name_off = RvaToOffset(hdr.sections, desc.DllNameRVA);
                if (!name_off) {
                    continue;
                }
                const auto dll_name = reader.ReadCStringAt(*name_off, 256);
                if (!dll_name) {
                    continue;
                }
                ImportModule mod;
                mod.dll_name = *dll_name;
                mod.is_delay_load = true;
                ReadThunkList(reader, hdr.sections, desc.ImportNameTableRVA, desc.ImportAddressTableRVA, mod.symbols);
                info.imports.push_back(std::move(mod));
            }
        }
    }

    info.valid = true;
    return info;
}

XSX_CORE_API ExportInfo InspectExports(const std::filesystem::path& path) {
    ExportInfo info;
    SafeFileReader reader(path);
    if (!reader.IsOpen()) {
        info.error = "Unable to open file";
        return info;
    }

    ParsedHeaders hdr;
    if (!ParsePe64Headers(reader, hdr, info.error)) {
        return info;
    }

    const auto& exp_dir = hdr.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (exp_dir.VirtualAddress == 0 || exp_dir.Size == 0) {
        info.valid = true;
        return info;
    }

    const auto exp_off = RvaToOffset(hdr.sections, exp_dir.VirtualAddress);
    if (!exp_off) {
        info.error = "Invalid export directory RVA";
        return info;
    }

    IMAGE_EXPORT_DIRECTORY dir{};
    if (!reader.ReadAt(*exp_off, dir)) {
        info.error = "Truncated export directory";
        return info;
    }

    info.ordinal_base = dir.Base;
    info.function_count = dir.NumberOfFunctions;

    const auto funcs_off = RvaToOffset(hdr.sections, dir.AddressOfFunctions);
    const auto names_off = dir.AddressOfNames ? RvaToOffset(hdr.sections, dir.AddressOfNames) : std::nullopt;
    const auto ords_off = dir.AddressOfNameOrdinals ? RvaToOffset(hdr.sections, dir.AddressOfNameOrdinals) : std::nullopt;

    if (!funcs_off) {
        info.error = "Invalid AddressOfFunctions RVA";
        return info;
    }

    // Map ordinal index -> function name where named
    std::vector<std::string> names_by_idx(dir.NumberOfFunctions);
    if (names_off && ords_off) {
        for (std::uint32_t i = 0; i < dir.NumberOfNames; ++i) {
            std::uint32_t name_rva = 0;
            std::uint16_t ord_idx = 0;
            if (!reader.ReadAt(*names_off + static_cast<std::uint64_t>(i) * sizeof(std::uint32_t), name_rva) ||
                !reader.ReadAt(*ords_off + static_cast<std::uint64_t>(i) * sizeof(std::uint16_t), ord_idx)) {
                break;
            }
            if (ord_idx < dir.NumberOfFunctions) {
                const auto str_off = RvaToOffset(hdr.sections, name_rva);
                if (str_off) {
                    if (auto nm = reader.ReadCStringAt(*str_off, 512)) {
                        names_by_idx[ord_idx] = *nm;
                    }
                }
            }
        }
    }

    const std::uint32_t exp_start = exp_dir.VirtualAddress;
    const std::uint32_t exp_end = exp_dir.VirtualAddress + exp_dir.Size;

    for (std::uint32_t idx = 0; idx < dir.NumberOfFunctions; ++idx) {
        std::uint32_t fn_rva = 0;
        if (!reader.ReadAt(*funcs_off + static_cast<std::uint64_t>(idx) * sizeof(std::uint32_t), fn_rva) || fn_rva == 0) {
            continue;
        }
        ExportEntry entry;
        entry.ordinal = static_cast<std::uint16_t>(dir.Base + idx);
        entry.name = names_by_idx[idx];
        if (fn_rva >= exp_start && fn_rva < exp_end) {
            entry.is_forwarder = true;
            if (auto fwd_off = RvaToOffset(hdr.sections, fn_rva)) {
                if (auto fwd = reader.ReadCStringAt(*fwd_off, 256)) {
                    entry.forwarder_target = *fwd;
                }
            }
        }
        info.entries.push_back(std::move(entry));
    }

    info.valid = true;
    return info;
}

} // namespace xsx::pe
