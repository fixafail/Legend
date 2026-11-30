#include "shims/d3d12_xs/bink_skip.h"

#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>

namespace xsx::d3d {
namespace {

enum Mode : int { kOff = 0, kNotLooping = 1, kAll = 2 };

// The start of the player's movie structure (HBINK points at it); layout as VIctory reads it.
struct Movie {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t frames;
    std::uint32_t frame_num;       // the frame shown now, from 1
    std::uint32_t last_frame_num;
    std::uint32_t frame_rate;
    std::uint32_t frame_rate_div;
    std::uint32_t read_error;
    std::uint32_t open_flags;
};
static_assert(offsetof(Movie, open_flags) == 0x20, "Bink movie header layout");
constexpr std::uint32_t kWillLoop = 0x80;  // open_flags: starts over after the last frame

// Every wrapped export takes the movie first and at most three integer or pointer arguments, so
// a wrapper passes all four x64 argument registers on unchanged.
using Export = std::uintptr_t (*)(Movie*, std::uintptr_t, std::uintptr_t, std::uintptr_t);

constexpr const char* kNames[] = {"BinkClose",        "BinkWait",          "BinkShouldSkip",
                                  "BinkDoFrame",      "BinkDoFrameAsync",  "BinkDoFrameAsyncMulti",
                                  "BinkDoFrameAsyncWait", "BinkNextFrame", "BinkGoto"};
constexpr std::size_t kCount = sizeof(kNames) / sizeof(kNames[0]);
constexpr std::size_t kClose = 0;

std::atomic<std::uintptr_t> g_originals[kCount]{};
std::atomic<int> g_mode{kOff};
std::mutex g_movies_mutex;
std::unordered_map<const Movie*, bool>* g_movies = nullptr;  // movie -> skipped; never freed (process lifetime)

std::uintptr_t Forward(std::size_t i, Movie* m, std::uintptr_t a, std::uintptr_t b, std::uintptr_t c) {
    const auto address = g_originals[i].load(std::memory_order_acquire);
    return address ? reinterpret_cast<Export>(address)(m, a, b, c) : 0;
}

// Whether the movie is skipped, decided at its first player call (its looping flag is final
// then; BinkSetWillLoop may change it after opening). A skipped movie is kept on its last frame.
bool Skipped(Movie* m) {
    if (!m) return false;
    bool skip = false;
    bool first = false;
    {
        std::lock_guard lock(g_movies_mutex);
        if (!g_movies) g_movies = new std::unordered_map<const Movie*, bool>();
        const auto it = g_movies->find(m);
        if (it != g_movies->end()) {
            skip = it->second;
        } else {
            const int mode = g_mode.load(std::memory_order_relaxed);
            const bool looping = (m->open_flags & kWillLoop) != 0;
            skip = mode != kOff && m->frames > 0 && (!looping || mode == kAll);
            g_movies->emplace(m, skip);
            first = true;
        }
    }
    if (first) {
        char line[160]{};
        std::snprintf(line, sizeof(line), "Bink movie %ux%u frames=%u looping=%u -> %s", m->width, m->height,
                      m->frames, (m->open_flags & kWillLoop) ? 1u : 0u, skip ? "skipped" : "played");
        XSX_LOG_INFO("d3d12_xs.dll", line);
    }
    if (skip) {
        m->frame_num = m->frames;
        m->last_frame_num = m->frames;
    }
    return skip;
}

std::uintptr_t WrapClose(Movie* m, std::uintptr_t a, std::uintptr_t b, std::uintptr_t c) {
    {
        std::lock_guard lock(g_movies_mutex);
        if (g_movies) g_movies->erase(m);
    }
    return Forward(kClose, m, a, b, c);
}

// A skipped movie: no waiting for the frame's time, nothing to skip, decoding done at once (a
// started asynchronous decode is reported started and finished), no advancing or seeking off the
// last frame. Any other movie goes to the DLL.
template <std::size_t I, std::uintptr_t SkippedResult>
std::uintptr_t Wrap(Movie* m, std::uintptr_t a, std::uintptr_t b, std::uintptr_t c) {
    if (Skipped(m)) return SkippedResult;
    return Forward(I, m, a, b, c);
}

const Export kWrappers[kCount] = {&WrapClose,     &Wrap<1, 0>, &Wrap<2, 0>, &Wrap<3, 0>, &Wrap<4, 1>,
                                  &Wrap<5, 1>,    &Wrap<6, 1>, &Wrap<7, 0>, &Wrap<8, 0>};

bool StartsWithBink(const char* dll) {
    return dll && _strnicmp(dll, "bink", 4) == 0;
}

}  // namespace

namespace bink_skip_testing {
int ParseMode(const wchar_t* value) noexcept {
    if (!value) return kOff;
    while (*value == L' ') ++value;
    std::wstring v(value);
    while (!v.empty() && v.back() == L' ') v.pop_back();
    if (v.empty() || v == L"0") return kOff;
    if (v == L"1") return kNotLooping;
    if (_wcsicmp(v.c_str(), L"all") == 0) return kAll;
    return -1;  // not understood: off, with a warning
}
}  // namespace bink_skip_testing

std::uint32_t InstallBinkSkipFromEnvironment() noexcept {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return 0;
    wchar_t value[16]{};
    const DWORD n = GetEnvironmentVariableW(L"XSX_SKIP_INTRO", value, 16);
    if (!n || n >= 16) return 0;
    const int mode = bink_skip_testing::ParseMode(value);
    if (mode <= kOff) {
        if (mode < 0) XSX_LOG_WARN("d3d12_xs.dll", "XSX_SKIP_INTRO: expected 1 or all; intro movies are not skipped");
        return 0;
    }
    g_mode.store(mode, std::memory_order_relaxed);

    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    std::uint32_t rebound = 0;
    for (auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         dir.VirtualAddress && imp->Name; ++imp) {
        if (!StartsWithBink(reinterpret_cast<const char*>(base + imp->Name)) || !imp->OriginalFirstThunk) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            for (std::size_t i = 0; i < kCount; ++i) {
                if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), kNames[i]) != 0) continue;
                std::uintptr_t expected = 0;
                // One Bink DLL: the wrappers call the first one's exports.
                if (!g_originals[i].compare_exchange_strong(expected, static_cast<std::uintptr_t>(slots->u1.Function)) &&
                    expected != slots->u1.Function) break;
                DWORD old = 0;
                if (VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &old)) {
                    slots->u1.Function = reinterpret_cast<ULONGLONG>(kWrappers[i]);
                    VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), old, &old);
                    ++rebound;
                }
                break;
            }
        }
    }
    char line[160]{};
    std::snprintf(line, sizeof(line), "XSX_SKIP_INTRO=%ls: %u Bink player imports rebound (%s)", value, rebound,
                  mode == kAll ? "all movies" : "movies that play once");
    XSX_LOG_INFO("d3d12_xs.dll", line);
    return rebound;
}

}  // namespace xsx::d3d
