<div align="center">

# `xsx_emulator` · Xbox Series X High-Level Compatibility Layer

**Standalone C++20 compatibility layer and RDNA2-to-DXIL shader recompiler for _Grand Theft Auto VI_ (`game_scarlett_master.exe`, Xbox Series X Build `1.0.2.1`)**

![Language](https://img.shields.io/badge/C%2B%2B-20%20%2F%20MSVC-00599C?style=flat-square&logo=cplusplus)
![Graphics](https://img.shields.io/badge/Direct3D%2012-Agility%20SDK%201.614.1%20%28SM%206.7%29-107C10?style=flat-square)
![Shaders](https://img.shields.io/badge/Shaders-RDNA2%20%E2%86%92%20SSA--IR%20%E2%86%92%20DXIL-76B900?style=flat-square)
![Status](https://img.shields.io/badge/Status-PKT--25%20%C2%B7%20World%20Bring--Up-D97706?style=flat-square)
![Visibility](https://img.shields.io/badge/Repo-Private%20Research-374151?style=flat-square)

</div>

---

`xsx_emulator` runs the original Xbox Series X x86-64 executable (`game_scarlett_master.exe`) unmodified inside a controlled Windows host process. All console platform, memory, streaming, input, audio, and Direct3D 12XS interfaces are provided by custom C++20 shims and middleware replacements; RDNA2 (`gfx10`) console shaders are translated through a two-stage SSA/CFG recompiler into desktop DXIL (Shader Model `6.6` bindless). The goal is faithful execution without shader- or draw-skipping shortcuts.

**This repository contains no game files, proprietary code, or copyrighted assets.** The game directory remains strictly read-only via a `VFS` write guard; saves, runtime state, and shader caches are kept isolated.

---

## Foundations & References

* **Standalone C++20 / CMake Clean-Room Codebase:** All loader, shim, unified memory, streaming, and shader recompiler components are written from scratch in C++20 ([CMakeLists.txt](CMakeLists.txt)) and verified directly against `game_scarlett_master.exe` via Ghidra binary analysis.
* **Integrated Open-Source Libraries & SDKs:** Microsoft DirectX 12 Agility SDK `1.614.1`, DirectX Shader Compiler (`dxcompiler.dll` / `dxil.dll`), `libdeflate` (`v1.26`), and BCPack reference decoder (`cmake/BCPack.cmake`).
* **Primary Hardware & API Specifications:** AMD RDNA 2 Shader Instruction Set Architecture, Microsoft GDK / Direct3D 12 specifications (Bindless, Enhanced Barriers, Indirect Drawing).
* **External Behavioral References (Clean-Room, No Code Reuse):** Behavioral observations on RAGE 9 and console hardware quirks also cross-reference community research around [VIctory](https://github.com/Marvisak/VIctory), [fxceless/victory-fork](https://github.com/fxceless/victory-fork), and [XCL](https://github.com/ivall/xcl) strictly as independent behavioral references without copying foreign source code.

---

## Current Status (2026-11-29)

**Not playable yet: a complete, presented 3D world frame has not reached the window backbuffer.**

**World-entry root cause found, fix not yet run:** the GPU page faults of the last world runs (`0xCA2ECF000`, `0xCEC2CF000`) were untranslated title GPU addresses that reached vertex/index and root-view bindings. Packages `PKT-27`–`PKT-31` (2026-11-29) replace every raw-address path by one resolution rule with reported safety nets and harden lifetimes, page mappings, D3D12.X/GDK slots and platform threads. They are built (`/W4`, zero warnings) but their tests and a world run are still pending (joint run after the `PKT-27`–`PKT-34` audit).

Boot, profile selection (`PlayerOne`), settings persistence, local saves, and the full frontend/loading artwork sequence run cleanly through to the fade-to-black transition right before entering the world (`pkt25_m5_world_1795780018105`: `3,038` presented frames over `178.15 s`, avg `45.79 ms` across loading artworks). Isolated offscreen render-target captures during world bring-up have already produced initial terrain/palm pixels (`565,707` non-black pixels) and object meshes (`305,218` pixels) — still exhibiting geometry distortion and occurring before a full world `PresentX`.

**Reference Test Machine:** Windows 11 x64 · Intel Core i9-12900K · 32 GB RAM · NVIDIA GeForce RTX 4080 (16 GB VRAM) · Windows SDK `10.0.26100.0` · DirectX 12 Agility SDK `1.614.1` (`SM 6.7`, ReBAR `GPU_UPLOAD`, `Wave32`)

| Stage | Current State |
| :--- | :--- |
| **Boot, EULA, legal screens & start screen** | Works on desktop D3D12 (account selection in `3840×2160` with warm cache measured up to ~`664–734 PresentX/s`, `0` skipped draws) |
| **Profile selection (`PlayerOne`), settings & `XGameSave`** | Works persistently with a local `2 GB` save container (`xgameruntime.dll`) and an isolated copy of existing user settings |
| **Loading screens & character artworks** | Runs all the way through to the fade-to-black before world entry (`3,038` frames in `pkt25_m5_world_1795780018105`, avg `45.79 ms`) |
| **RPF9 / DirectStorage streaming (`XCRDAPI.dll`)** | Loads and decompresses archives (`libdeflate` + `BCPack`) in parallel, including shader, mesh, and texture packs |
| **RDNA2 decoder & shader coverage** | `0` diffs against `llvm-mc` (`494,291` insts across `952` base shaders); `19,060 / 19,060` static world corpus coverage (`f8f3a1e`); live world run `pkt25_m5_world_1795780018105` still hit `10` dropped instructions across `3` shaders (`--strict` gate active before next run); Hydra's world/cutscene capture (`1,842` shaders, all but `1` already in the own corpus) translates `1,841 / 1,842` under `--strict` (`PKT-32`), both fixed in `PKT-33` together with the bundled shader findings (reporting loop safety net, exact `_xsx_va_dir` intervals, scalar loads through title addresses, group-decided barrier branches, all DPP16 controls, MODE/binary16, irreducible CFGs); world-corpus `--strict` rebuild after the fingerprint change pending |
| **Isolated offscreen world targets (terrain / objects)** | Initial trees, palms, and object geometry verified in offscreen render targets (`565,707` and `305,218` non-black pixels); geometry distortion still open |
| **Open world (3D frame presented to window)** | **Open:** the last runs failed at the first world frame with a GPU page fault (`DXGI_ERROR_DEVICE_HUNG`, `0x887A0006`) caused by untranslated title addresses in an Octa draw; fixed in `PKT-27` (`ef20433`), not yet verified by a run. Earlier causes: compute `DISPATCH` without bound `_xsx_root_tables` in loose `FSPX` shaders, a trailing title watchdog abort (`+0x23CF683`); heavy `Address-SRV` copy overhead (~`884–933 MiB/submit`) and peak VRAM pressure (`14.7–15.7 GiB`) remain the primary performance bottlenecks afterward |

> [!WARNING]
> **Hardware, TDR & Memory Warning:** The last world runs (#10d/#10e, 2026-11-28) ended in WDDM TDRs (`DXGI_ERROR_DEVICE_HUNG`), causing Windows to briefly reset the display driver; the causes found since are fixed in `PKT-27`–`PKT-33` but not yet verified by a world run, so expect a TDR until then. During world streaming, local WDDM budget usage spikes past `14.7–15.7 GiB` alongside heavy host memory commit.

---

## Subsystem Breakdown

| Subsystem | Module / DLL | Today (Verified) | Open / Focus (`PKT-25+`) |
| :--- | :--- | :--- | :--- |
| **Loader & Sandbox** | `xsx_launcher.exe`, `xsx_core.dll` | `DEBUG_ONLY_THIS_PROCESS \| CREATE_SUSPENDED`, `.rdata` IAT redirection, `LoadLibrary*` hook, read-only VFS sandbox, single-instance guard, DRED preservation under concurrent watchdog aborts, `Module+0xRVA` crash symbolizer | Post-TDR cleanup & remaining title abort paths (`+0x23CF683`) |
| **Unified Memory & CPU** | `xmem.dll`, `zen_isa_patcher` | `VirtualAlloc2`/`MapViewOfFile3` (`64 KiB` scatter-gather), `24` exports, `MEM_WRITE_WATCH`, `1M` PFN alias sharing, all guest memory incl. small `XMemAlloc` blocks below `2^40`, atomic `XMemFreePhysicalPages` with AWE-style unmapping, remap log for the GPU side, VEH retry of accesses that race a remap, in-RAM `CLZERO` patching (10 sites, each verified as a real instruction), guarded `CLZERO`/`MONITORX`/`MWAITX` VEH, SSE4a (`INSERTQ`/`EXTRQ`) | Persistent GPU-backed heaps (`OpenExistingHeapFromAddress1`) & cutting redundant memory scans; CPU writes through a placed buffer's title address without `Map` (M-04, audit) |
| **Runtime Services** | `xgameruntime.dll` | `QueryApiImpl` COM provider + `22` C exports, `XUser` (Series X `PlayerOne`), `XTaskQueue` on the Windows thread pool (thread-pool ports grow, serialized ports are independent), `XGameSave` (`2 GB`), offline `XStore` completion, XAccessibility incl. SAPI speech synthesis | – |
| **Network** | `xsx_http.dll`, `xsx_whp.dll`, `xsx_ws.dll` | Strict offline isolation (`libHttpClient.GDK`, `WinHTTP`, `WinSock2`) while preserving local loopback | – |
| **Streaming & I/O** | `XCRDAPI.dll`, `xsx_decompression` | Xbox DirectStorage nano-COM (`FactoryX1`/`QueueX1`/`FileX`), parallel `OVERLAPPED` `.rpf` I/O, RFC-1950/1951 (`libdeflate`) + `XSXBCPK1`/`BCn`, full manual-submit queues submit instead of blocking, status batches keep failures across fence signals | Streaming residency & memory ceilings for high-resolution world assets |
| **Audio & Input** | `AcpHal.dll`, `xapu.dll`, `chad.dll`, `GameInput.dll` | `< 4 GiB` `ApuHeap` reserved when `xsx_core.dll` loads (before guest memory fills the low range), SHAPE command ring, `IGameInput`/Device/Reading COM (`@1 GameInputCreate`), `XInput1_4` + Win32 keyboard/mouse mapping | Full XMA2 bitstream decoding (`Xma2Packet` currently outputs `0.0f` silence) |
| **GPU: D3D12XS Core** | `d3d12_xs.dll`, `xg_xs.dll` | Shifted `Device11`/`CommandList8`/`Queue` vtables, state-tracked barriers, `PresentX` swapchain, `1M` heap split, RTV+UAV format promotion, `gs_6_6` `RECTLIST` (`3→6`), `gfx10` `addrlib` detiler (`GPU_UPLOAD`), `ID3D12PipelineLibrary1`, `MaxTextureDimension` (`xsx.ini`) | Decouple CPU submit pipeline, eliminate broad `Address-SRV` full copies (`broad=1`), `Levels-on-Demand` VRAM relief |
| **Shader Recompiler** | `xsx_shader` (`gfx10 → DXIL`) | Table-driven `gfx10` decoder (`0` diffs vs. `llvm-mc`), structured SSA/CFG emitter (`0` `switch()`), per-lane `EXEC`, Wave64-on-Wave32 bridge, `--strict` validation, RTX 4080 & WARP GPU diff oracle | Wave masks outside barrier programs (`PKT-26`, B04) & `> 32 KiB` LDS; DXC time of large shaders (prewarm the cache before world runs) |
| **Middleware** | `XboxBvhBuilder.dll`, `amd_fidelityfx_loader_xbox.dll` | `24 B` pimpl / `80 B` `BATCHED_DESC2` → desktop DXR 1.1 `BuildRaytracingAccelerationStructure` (`xsx_bvh.dll`); FFX upscaler API with Spatial/RCAS compute fallback (`xsx_ffx.dll`) | Real RDNA2-BVH to hardware RT / inline `RayQuery` translation & native PC upscaling (DLSS / FSR) using captured motion vectors |

---

## Recent Engineering Log (`PKT-25`–`PKT-34`)

* **Closing audit `AUD-27`–`AUD-34` (2026-11-29/30, host side done; shader findings follow in the shader package):** eight independent reviews (PKT-22 and PKT-27–PKT-33) reported 98 findings; each was checked against the code: 81 fixed, 2 refuted or inherent, 14 belong to the bundled shader package, M-04 part 1 fixed. Test run 2026-11-30: all 9 CTest targets pass on the RTX 4080 after `AUD-F7`.
  * `AUD-F7` (test run): the test run found three more defects, all fixed. Pipeline creation (`CreateGraphicsPipelineState`, `CreateComputePipelineState`, `CreatePipelineState`) builds eager pipelines inline and had no exception guard, so a throw ended the process; it now fails with `E_OUTOFMEMORY` and counts a safety-net fault. Kernel reads of title memory during a remap retried without XMem's lock and could meet the next remap; they now repeat under the lock (`XMemReadGuestMemory`, `XMemQueryGuestRegion`). A null-view write waiting in the retirement wrote into a destroyed descriptor heap, and the driver removed the device; destroyed heaps now drop their shown slots. `incoherent_backings` is split into the known M-04 remainder (`placed_private_copies`) and everything else.
  * `AUD-F6` (PKT-33 host, M-04): placed buffers without UAV access are native upload copies that never saw the title's CPU writes (run #10e: 3,094 buffers, 21.6 MiB, read as zeros or stale bytes); before every submission each copy now takes the title's changed bytes. Placed private GPU copies over title pages are safety-net faults. `_xsx_va_dir`: import windows only fill gaps, removals restore what they covered, the directory lives in cached system memory (no torn entries), capacity failures leave empty entries, report records are counted by kind (`shader_address_faults`).
  * `AUD-F5` (PKT-27): ray-tracing instance descriptors get their bottom-level addresses translated on the GPU before a top-level build (they reached the driver as title addresses), state objects get native root signatures, `DispatchRays` without a native state object or with local root arguments is reported instead of run, the BVH middleware never receives a raw title address, unaligned root-CBV copies follow their parameter and root signature (and are reported in bundles and render passes), V# and T# resolve among buffers and textures only, vertex/index views are cut to their buffer, GPU write targets must be GPU-writable and get their state, all 32 vertex slots report unresolved inputs.
  * `AUD-F4` (PKT-29): buffers that show guest pages yield to queued page mappings (bytes are read after the mapping), remaps are processed on the submission path too, lists recorded before a remap of their slots and run after it are reported, import/remap races withdraw and re-import, kernel reads of title bytes wait for a remap in progress, XMem batches roll back on a Windows mapping failure, write-watch dirty pages shared by two descriptor heaps reach both, the first remap is guarded in the fault handler, mapping failures and alias staging are safety-net faults.
  * `AUD-F3` (PKT-28): a released queue still sends the retirement signal behind the held work it drops (its release hung and no snapshot completed again), retirement signals wait for the end of a submission, `EnqueueMakeResident` keeps the title fence word current and signals empty requests, deferred `Evict` and `MakeResident` count like the title's calls, null views of released resources reach every native slot that showed them once the GPU work is done, quadratic miss counting fixed.
  * `AUD-F2` (PKT-30, GDK slots): every GDK provider slot now matches the GDKX thunks, which the title, `XCurl.dll` and `libHttpClient.GDK.dll` contain byte for byte (160 title thunks checked). Fixed: XTaskQueue/XAsync (Terminate, SubmitDelayedCallback, Begin/GetResult, GetPort/CreateComposite were on wrong slots), XUser ID calls, XStore, XNetworking, persistent local storage (`T:\`, quota from `MicrosoftGame.config`), XPackage installation monitors, XThread time sensitivity and `XGameRuntimeIsFeatureAvailable`; bool/value APIs without an implementation stop with a report instead of reading `E_NOTIMPL` as true; speech synthesis handles are race-free and live in the MTA.
  * `AUD-F1` (PKT-22, PKT-31): exceptions in a pipeline build fail the pipeline instead of ending the process (new safety net `pso_build_exceptions`), a failed speculative build no longer blocks the real bind, the PSO pool survives a worker releasing the device's last reference, the `.plib` cache is keyed by the adapter's PCI identity (not its per-boot LUID) and obsolete files are removed, the `XSX_ASYNC_PSO_SKIP_PENDING` draw skip is gone; Zen2 trampolines are executable and carry unwind data before any site is patched, prefixed sites are left to the VEH and build 1.0.2.1 patches exactly its reviewed 14 sites; `XTaskQueueTerminate` follows the GDK's TaskQueue (items run canceled on their own port, the callback behind them, `E_ABORT` afterwards, title callbacks on a private thread pool); DirectStorage capacity counts running requests; XG `CopyMapped` checks before it writes; an APU address above 4 GiB stops the title with a report; the smoke driver waits for its launcher runs (it read `STILL_ACTIVE` after 60 s).
* **World-entry packages (`PKT-27`–`PKT-34` · 2026-11-29, built; shader, D3D12 and middleware tests green; world run pending):**
  * `PKT-27` (`ef20433`): one resolution rule for title GPU addresses (native buffer, staged CPU input or a reported null binding, never a raw address); textures registered with their real guest extent; safety-net counters in the end-of-run table (`RUN INVALID` when any fires).
  * `PKT-28` (`1afb81a`): retirement signals behind work held in user mode, null views for released descriptors, `EnqueueMakeResident`, deferred `Evict`.
  * `PKT-29` (`fc31e5e`): XMem remap log and re-import of guest-VA buffers after a remap, staging behind queued `CopyPageMappingsBatchX`, atomic physical-page frees, small blocks below `2^40`, guarded `CLZERO`.
  * `PKT-30` (`30b4632`): remaining D3D12.X/GDK slots with real semantics (GDK fallback `E_NOTIMPL`, XAccessibility with SAPI speech).
  * `PKT-32`: offline world-corpus check (`tools/import_dxbc_corpus.py`, `tools/corpus_isa_census.py`) that fixes the scope of the shader package `PKT-33`.
  * `PKT-34`: documentation and test honesty: commit hashes on `main`, current status header with corrections of earlier claims, `llvm-mc` oracle reported as `SKIP` without the tool, AST/CFG walker checked against all `1,842` world shaders (`0` mismatches).
  * `PKT-33`: bundled shader package (one compiler-fingerprint change): reporting loop safety net (report UAV in heap slot `999999`, every trip logged, `RUN INVALID`), guest descriptor indices folded like the host heap, exact `_xsx_va_dir` intervals for sub-page and unaligned buffers (loop-free block table), scalar loads through title addresses, constant pool only for PC-relative loads, barrier branches decided per guest wave or per group (all world mesh shaders), all gfx10 DPP16 controls, MODE rounding for binary16, node splitting for irreducible CFGs, root-constant pointers from a shader analysis (compute, graphics, mesh).
  * `PKT-31`: task queues on the Windows thread pool, DirectStorage manual-submit and batch-error fixes, APU arena reserved below 4 GiB at load, no 64 KiB stack buffers on title threads, throwing pipeline jobs reported instead of `std::terminate`, bounds-checked XG `CopyMapped`, first-bind wait telemetry, device-loss pipeline loads no longer counted as library refusals.
* **Earlier Focus (`PKT-25` · 2026-11-27):**
  * **Root-cause diagnosis of world TDR (`pkt25_m5_world_1795780018105`):** After running `3,038` frames (`178.15 s`) through all loading artworks, the RTX 4080 hung with `0x887A0006` at DRED Op `#93` (`DISPATCH`). DXIL disassembly confirmed that loose `FSPX` compute shaders (`+0x218`) index descriptors via literal heap handles (`createHandleFromHeap`) without bound `_xsx_root_tables`. Ongoing work targets `_xsx_root_tables` wiring, `dropped_instructions = 0` under live execution, conservative Wave64 barrier safety, and a two-level HLSL→DXIL cache.
* **Earlier Commits (`903ebac`, `215e5b6`, `081af1c`):**
  * Fixed loose `FSPX` compute scope, `PSV0` descriptor bindings, `ClearUnorderedAccessView` slot sync, and async `ExecuteIndirect` fallback (`903ebac`).
  * Added `1M` descriptor heap split, `RTV+UAV` format promotion, indirect count folding `> 65535`, and `xmem` PFN alias sharing (`215e5b6`).
  * Enabled live `XboxBvhBuilder` runtime (`xsx_bvh.dll`), `_xsx_va_dir`, `_xsx_user_spill`, `DispatchX`, and loose `FSPX` (`+0x218`) routing (`081af1c`).
* **World Shader Coverage & Raytracing Resolve (`f8f3a1e`, `8476280`):**
  * Reached `19,060 / 19,060` static world shader corpus coverage with `0` drops, `V_MUL_HI_I32` and `V_LSHRREV_B16` support for lighting/resolve passes verified on RTX 4080 & WARP (`DEC-160`), BVH ray stub, and float MRT clamping.
* **First Offscreen World Geometry & Memory Tuning (`DEC-149`–`DEC-159`):**
  * Captured initial non-black terrain/palm (`audit_pkt25_orch_foldedtable_1795690878079`: `565,707` pixels, `879,134` depth values) and object-pass (`305,218` pixels) render targets prior to window presentation (with open geometry distortion).
  * Batched `VirtualQuery` scans during Address-SRV staging (`87,382 → 11` queries, `25.26–33.89 s → 0.15–0.17 s` in isolated benchmark) and added `[graphics] MaxTextureDimension` via `xsx.ini` (`DEC-153`).

---

## Architecture & Verification

```mermaid
flowchart LR
    Guest["game_scarlett_master.exe<br/>(Unmodified Xbox Series X Binary)"]
    Loader["xsx_launcher + VFS Sandbox<br/>IAT Redirection · VEH · Crash Symbolizer"]
    Runtime["Platform Shims<br/>xmem · xgameruntime · XCRDAPI<br/>GameInput · Audio · Offline Net"]
    Gfx["D3D12XS Layer &amp; Middleware<br/>d3d12_xs · xg_xs · addrlib Detiler<br/>xsx_bvh (DXR 1.1) · xsx_ffx"]
    Recompiler["Shader Recompiler (xsx_shader)<br/>FSSM/FSPX → gfx10 Decoder → SSA-IR<br/>→ HLSL → DXC/DXIL (SM 6.6 Bindless)"]
    Host["Windows 11 x64 · Direct3D 12 Agility SDK 1.614.1<br/>NVIDIA RTX 4080 (Wave32 · ReBAR GPU_UPLOAD)"]

    Guest --> Loader
    Loader --> Runtime
    Loader --> Gfx
    Gfx --> Recompiler
    Runtime --> Host
    Gfx --> Host
    Recompiler --> Host
```

* **Zero-Shortcut Policy:** Active draws and compute dispatches are translated and executed for real (`draw_skip = 0`, `topo_approx = 0`) — no wholesale shader dropping, no capped loop iteration workarounds, and no barrier suppression inside divergent branches.
* **Automated Verification (`CTest`, 9 Suites):** `xsx_xmem_unit_test`, `xsx_xgr_unit_test`, `xsx_xcrdapi_unit_test`, `xsx_d3d12_xs_unit_test`, `xsx_shader_unit_test` (including `llvm-mc` decoder diff, CPU interpreter vs. RTX 4080 DXIL diff, and golden-image pixel oracles), `xsx_middleware_unit_test`, `xsx_audio_input_unit_test`, `xsx_vfs_unit_test`, and `xsx_smoke_tests`.

---

## Repository Layout

| Path | Contents |
| :--- | :--- |
| [CMakeLists.txt](CMakeLists.txt) | C++20 / Ninja build configuration, Agility SDK `1.614.1` fetch, shims, tools, and CTest targets |
| [src/loader/](src/loader/) | Process launcher, debug/VEH loop (`MONITORX`/`MWAITX`), crash symbolizer, and controlled runner |
| [src/common/](src/common/) | Read-only VFS sandbox, PE inspector, logger, shared-memory telemetry, and audio engine |
| [src/shader/](src/shader/) | `FSSM`/`FSPX`/`DXBC` unpacker, `gfx10` decoder, `llvm-mc` diff, `SSA-IR`, Wave64 classifier, HLSL emitter, DXC compiler, disk cache, and `rdna2_interpreter` |
| [src/shims/](src/shims/) | DLL shims: `xmem`, `d3d12_xs`, `xg_xs`, `xcrdapi`, `xgameruntime`, `gameinput`, `audio`, `network`, `middleware` |
| [src/tools/](src/tools/) | `xsx_shader_corpus_tool` (corpus audit, `--strict`, `--llvm-diff`, `--abi-audit`) and fingerprint generator |
| [tests/](tests/) | 9 CTest suites covering GPU pixel, binding, DirectStorage, XMem, and shader diff oracles |
