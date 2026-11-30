#pragma once

#include <cstdint>

namespace xsx::d3d {

// PKT-39: skip the title's intro movies for unattended runs (XSX_SKIP_INTRO).
//
// XSX_SKIP_INTRO=1   skips Bink movies that play once (logos, intros);
// XSX_SKIP_INTRO=all also those that loop (menu backgrounds, which stay dark);
// unset or 0         changes nothing (default).
//
// The executable imports Bink2Scarlett.dll statically. The player-loop exports in its import
// address table (in memory only; no file in the game folder changes) are bound to wrappers:
// a skipped movie is put on its last frame before its first one is shown and nothing of it is
// decoded, so the title's own end-of-movie check ends it at once. Opening, sound, frame
// buffers and decoding threads still go straight to the DLL.
//
// Idea and the movie header layout from VIctory (crates/victory-hle/src/modules/bink.rs,
// VICTORY_SKIP_BINK; there credited to C-GDev, fork PR 613, and XCL PR #1053); written anew here.
//
// Call once the executable's imports are bound (any time before the first movie); later calls
// do nothing. Returns the number of import entries rebound.
std::uint32_t InstallBinkSkipFromEnvironment() noexcept;

namespace bink_skip_testing {
// Decides the mode from a value as XSX_SKIP_INTRO would carry it: 0 off, 1 not looping, 2 all.
int ParseMode(const wchar_t* value) noexcept;
}  // namespace bink_skip_testing

}  // namespace xsx::d3d
