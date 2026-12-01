#include "shims/d3d12_xs/title_watchdog.h"

#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace xsx::d3d {
namespace {

constexpr std::size_t kTrap = 0x23CF683;
constexpr unsigned char kTrapBytes[11] = {0xC7, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x21, 0xD4, 0x8B, 0x4D};
constexpr std::size_t kQuitFlag = 0x71B6340;

bool Enabled() noexcept {
    wchar_t v[4]{};
    const DWORD n = GetEnvironmentVariableW(L"XSX_DISABLE_TITLE_WATCHDOG", v, 4);
    return n == 1u && v[0] == L'1';
}

std::size_t ImageSize(const unsigned char* base) noexcept {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0u;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0u;
    return nt->OptionalHeader.SizeOfImage;
}

bool Writable(const void* p) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect & 0xFFu;
    return prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY ||
           prot == PAGE_EXECUTE_WRITECOPY;
}

DWORD WINAPI QuitFlagThread(LPVOID flag) {
    (void)SetThreadDescription(GetCurrentThread(), L"XsxTitleWatchdogOff");
    auto* byte = static_cast<volatile char*>(flag);
    for (;;) {
        _InterlockedOr8(byte, 1);
        Sleep(500);
    }
}

}  // namespace

bool InstallTitleWatchdogOffFromEnvironment() noexcept {
    static std::once_flag once;
    static bool running = false;
    std::call_once(once, [] {
        if (!Enabled()) return;
        const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
        const std::size_t size = base ? ImageSize(base) : 0u;
        if (size == 0u || kTrap + sizeof(kTrapBytes) > size || kQuitFlag >= size) {
            XSX_LOG_WARN("d3d12_xs.dll", "XSX_DISABLE_TITLE_WATCHDOG: executable image not as expected; watchdog left alone");
            return;
        }
        if (std::memcmp(base + kTrap, kTrapBytes, sizeof(kTrapBytes)) != 0) {
            XSX_LOG_WARN("d3d12_xs.dll", "XSX_DISABLE_TITLE_WATCHDOG: the watchdog trap is not at +0x23CF683 in this "
                                         "executable (other build); watchdog left alone");
            return;
        }
        auto* flag = const_cast<unsigned char*>(base + kQuitFlag);
        if (!Writable(flag)) {
            XSX_LOG_WARN("d3d12_xs.dll", "XSX_DISABLE_TITLE_WATCHDOG: quit flag at +0x71B6340 is not writable; "
                                         "watchdog left alone");
            return;
        }
        HANDLE t = CreateThread(nullptr, 64u * 1024u, QuitFlagThread, flag, 0, nullptr);
        if (!t) {
            XSX_LOG_WARN("d3d12_xs.dll", "XSX_DISABLE_TITLE_WATCHDOG: flag thread could not start; watchdog left alone");
            return;
        }
        CloseHandle(t);
        running = true;
        XSX_LOG_INFO("d3d12_xs.dll", "XSX_DISABLE_TITLE_WATCHDOG: the title's 30 s watchdog is told to quit (bit 0 of "
                                     "+0x71B6340 every 500 ms); a long pipeline build no longer ends the run at "
                                     "+0x23CF683");
    });
    return running;
}

}  // namespace xsx::d3d
