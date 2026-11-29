#include "shims/d3d12_xs/texture_upload_config.h"
#include "common/logger.h"

#include <windows.h>
#include <cwchar>
#include <iterator>
#include <string>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace xsx::d3d {
std::uint32_t ReadMaxTextureDimension() noexcept {
    // PKT-31 (C-08): on the heap; the first texture upload runs on a title thread.
    std::wstring path_buffer(32768, L'\0');
    wchar_t* const path = path_buffer.data();
    const DWORD count = GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, static_cast<DWORD>(path_buffer.size()));
    if (!count || count >= path_buffer.size()) return 0;
    wchar_t* filename = std::wcsrchr(path, L'\\');
    if (!filename) return 0;
    ++filename;
    constexpr wchar_t config[] = L"xsx.ini";
    if (std::size(config) > path_buffer.size() - static_cast<std::size_t>(filename - path)) return 0;
    std::wmemcpy(filename, config, std::size(config));

    wchar_t value[32];
    const DWORD length = GetPrivateProfileStringW(L"graphics", L"MaxTextureDimension", L"0", value,
                                                  static_cast<DWORD>(std::size(value)), path);
    std::uint32_t dimension = 0;
    if (length && length < std::size(value) - 1) {
        for (DWORD i = 0; i < length; ++i) {
            if (value[i] < L'0' || value[i] > L'9') break;
            dimension = dimension * 10 + static_cast<unsigned>(value[i] - L'0');
            if (dimension > 16384) break;
            if (i + 1 == length) return dimension;
        }
    }
    XSX_LOG_WARN("d3d12_xs.dll", "Invalid MaxTextureDimension in xsx.ini, using original texture quality");
    return 0;
}
}
