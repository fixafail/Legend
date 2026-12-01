#pragma once

namespace xsx::d3d {

// PKT-46 (DEC-228): the title's own 30 s watchdog (XSX_DISABLE_TITLE_WATCHDOG).
//
// A thread of the title counts one-second ticks without a change of the title's heartbeat and, after 30, writes
// 0x4D8BD421 to address 0 (the access violation at game_scarlett_master.exe+0x23CF683 that ended runs #10ap to
// #10ba). On this port a stall that recovers is not a hang: the first bind of a new pipeline variant can take
// 5-25 s in the NVIDIA shader compiler. Nothing is dropped or skipped to avoid it; the title just waits.
//
// XSX_DISABLE_TITLE_WATCHDOG=1 sets bit 0 of the byte at image+0x71B6340, the watchdog's quit flag, every 500 ms
// (the title may clear it while it starts) - only when the 11 trap bytes stand at image+0x23CF683, i.e. in the
// executable build this was read from; otherwise nothing is touched. Unset or 0: the watchdog runs (default).
// Real hangs are still caught by the port's own diagnostics (XSX_SAMPLE_STALL_THREADS, DRED, the shader loop
// net with its barrier loop cap).
//
// Finding from VIctory-NVIDIA #1428 as used in Ophanim (apps/victory/src/run.rs, quiet_title_watchdog);
// written anew here.
//
// Call any time after the executable is mapped; later calls do nothing. Returns true when the flag thread runs.
bool InstallTitleWatchdogOffFromEnvironment() noexcept;

}  // namespace xsx::d3d
