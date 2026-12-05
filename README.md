<div align="center">

# `xsx_emulator` · Xbox Series X High-Level Compatibility Layer

**Standalone C++20 compatibility layer and RDNA2-to-DXIL shader recompiler for _Grand Theft Auto VI_ (`game_scarlett_master.exe`, Xbox Series X Build `1.0.2.1`)**

![Language](https://img.shields.io/badge/C%2B%2B-20%20%2F%20MSVC%20%2FW4-00599C?style=flat-square&logo=cplusplus)
![Graphics](https://img.shields.io/badge/Direct3D%2012-Agility%20SDK%201.614.1%20%28SM%206.7%29-107C10?style=flat-square)
![Shaders](https://img.shields.io/badge/Shaders-RDNA2%20%E2%86%92%20SSA--IR%20%E2%86%92%20DXIL-76B900?style=flat-square)
![Status](https://img.shields.io/badge/Status-Neon%20%C2%B7%20NEON--24%20%28First%203D%20World%20Frame%29-D97706?style=flat-square)
![License](https://img.shields.io/badge/License-GPL--3.0-blue?style=flat-square)

</div>

---

`xsx_emulator` runs the original Xbox Series X x86-64 executable (`game_scarlett_master.exe`) unmodified inside a controlled Windows host process. Console platform, memory, streaming, input, audio, and Direct3D 12XS interfaces are provided by custom C++20 shims (~100k LOC production code + ~43k LOC automated tests); RDNA2 (`gfx10.3`) console shaders are translated through a two-stage SSA/CFG recompiler into desktop DXIL (Shader Model `6.6` / `6.7` bindless).

> [!IMPORTANT]
> **Not a `VIctory` Fork — Independent Clean-Room Implementation**
>
> `xsx_emulator` is **not** a fork of `VIctory` (Rust) or any of its community forks (e.g. Ophanim, foxhound, VIctoryUnified). Every loader, memory manager, D3D12XS wrapper, platform shim, and shader recompiler component in this repository is written independently from scratch in **C++20 / CMake** with **zero shared source code**.
>
> **How this project differs in design & engineering philosophy:**
> * **Accuracy first, no workaround switches:** One clean default execution path instead of hundreds of per-scene or per-vendor flags — no disabling the title's 30 s watchdog, no draw/dispatch or crashing-pipeline skipping, no synthetic lighting fallbacks, and no assertion skips (`draw_skip = 0`, `soft_assert = 0`).
> * **Direct GDKX & hardware contract fidelity:** Native Windows process hosting with DLL-level shims (`xmem.dll`, `d3d12_xs.dll`, `xg_xs.dll`, `XCRDAPI.dll`, `xgameruntime.dll`) that bind the title's own `__XMemAllocationHooks__`, back committed `DEFAULT` resources from title memory, preserve multi-queue D3D12 synchronization, and validate against the **D3D12 Debug Layer (`0` errors)** in automated child-process tests.
> * **Verifiable RDNA2 shader pipeline with dual oracles:** Translates `gfx10.3` via SSA/CFG to SM `6.6`/`6.7` HLSL/DXIL, cross-checked against both `llvm-mc` (`0` decoder diffs) and a built-in software RDNA2 interpreter (`rdna2_interpreter`) plus RTX 4080 / WARP GPU differential tests; runtime GPU safety nets explicitly mark any fault as `RUN INVALID` instead of silently masking it.
> * **Strict verification & audit discipline:** MSVC `/W4` (`0` warnings), 10 CTest suites (~43k LOC) with mandatory failing counter-probes, and Ghidra-verified binary contracts across independent multi-model technical audits.
>
> **Why this approach is better in the long run:** Workaround- and flag-heavy layers can reach early playable frames faster, but every game-specific shortcut (silenced watchdogs, skipped draws/pipelines, synthetic lighting fallbacks, or hundreds of interacting vendor toggles) only patches over one scene on one driver — often leaving behind missing textures, flickering objects, and fragile regressions. Solving the actual platform, memory, synchronization, and shader contracts once yields **scene-independent accuracy, predictable cross-GPU behavior, and a maintainable codebase** that holds up across the entire game and future title builds.

**This repository contains no game files, proprietary code, or copyrighted assets.** The game directory remains strictly read-only via a `VFS` write guard; saves, runtime state, and shader caches are isolated in a separate sandbox.

---

## Foundations & References

* **Standalone C++20 / CMake Clean-Room Codebase:** All loader, shim, unified memory, streaming, and shader recompiler components are written from scratch in C++20 ([CMakeLists.txt](CMakeLists.txt)), compiled cleanly with MSVC `/W4` (`0` warnings), and verified directly against `game_scarlett_master.exe` via Ghidra binary analysis.
* **Integrated Open-Source Libraries & SDKs:** Microsoft DirectX 12 Agility SDK `1.614.1`, DirectX Shader Compiler (`dxcompiler.dll` / `dxil.dll`), `libdeflate` (`v1.26`), and BCPack reference decoder (`cmake/BCPack.cmake`).
* **Primary Hardware & API Specifications:** AMD RDNA 2 (`GFX10.3`) Shader Instruction Set Architecture, Microsoft GDK / Direct3D 12 specifications (Bindless, Enhanced Barriers, Indirect Drawing, Mesh Shaders).
* **External Behavioral References (Clean-Room, No Code Reuse):** Behavioral observations on RAGE 9 and console hardware quirks also cross-reference community research around [VIctory](https://github.com/Marvisak/VIctory), [fxceless/victory-fork](https://github.com/fxceless/victory-fork), and [XCL](https://github.com/ivall/xcl) strictly as independent behavioral references without copying foreign source code.

---

## Current Status (2026-12-05 · Active Development Branch `Neon`)

> [!NOTE]
> This status reflects the active internal development branch (`Neon`, `NEON-24` part 1). The public `main` branch on GitHub currently mirrors the earlier `PKT-54b` code snapshot until the next milestone push.

**Not playable yet: no 3D world frame has been presented to the window so far.**

Boot, legal screens, profile selection (`PlayerOne`), settings, local saves, both loading-screen movies, and the transition into the **first full 3D world frame** now run with **zero workarounds** (`draw_skip = 0`, `soft_assert = 0`, title watchdog unmodified, `__XMemAllocationHooks__` bound, backbuffers allocated from the title's own pool).

The earlier multi-minute pipeline-build stalls are resolved:
* **`xsx_pso_preload`** (`NEON-09`, `NEON-12`) prebuilds the compute catalog ahead of time under a RAM-aware multi-core budget scheduler (`0` DXIL diffs).
* **`NEON-23`** canonicalizes uninitialized struct padding in title pipeline states (`BLEND`, `DEPTH_STENCIL`/`1`, `VIEW_INSTANCING`) before hashing `.plib` keys and fixes the quad-mask stage-2 verification cache. Warm world runs dropped from **25–68** expensive native rebuilds (`9–25 s` first-bind waits) down to **0** rebuilds and **`0.18 s`** max first-bind wait.

In the latest reference run (`NEON-24` part 1), the title reaches the first mesh dispatches at `124.2 s` (frame `1619`) and enters the **first full 3D world frame** at `197.9 s` (frame `1896`: `ExecuteIndirect` jumps `0 → 7,437`, mesh draws `24 → 1,181`, compute dispatches `2,048 → 9,054`, `14,766` executed draws with `0` skipped).

### What Still Blocks the First Presented 3D World Frame

1. **In active implementation (`NEON-24` — 3D correctness, 0-shader-diff):**
   * *Completed in part 1:* Scarlett 256-byte texture copy footprints with box-scoped bounce, GDKX-conformant frame API slots 78–81 (`SetFrameIntervalX`, `ScheduleFrameEventX`, `WaitFrameEventX`, `GetFrameStatisticsX` 56-byte records with real GPU present timestamps), and swapchain `DrainPresents` (`0` Debug Layer errors).
   * *In progress:* byte-exact GDKX `xg_xs` texture layout structures (`SliceSizeBytes` and slice-major layout), guest-layout-aware texture `Map`/`Unmap` uploads, and enabling device slot 71 `CreatePlacedRawUnorderedAccessViewX` by default (23 title culling/compute sites).
2. **Primary remaining world-frame blocker (world-frame compute TDR & stall):**
   * Inside that first full 3D world frame, the render thread waits in the title's serial subrender dispatcher (`0x1443C3D58`) and the run ends 11–15 s later via GPU TDR (`0x887A0006`) or `0x887A0005` before `PresentX` completes.
   * Reproducible DRED + safety-net evidence isolates compute shader `546CC9FA` (`Dispatch 64×64×1`), which hits the 65,536-iteration loop safety net (`site=0x15C8`) and reports out-of-range heap indices (`0x3F800000`, `0x200083`).
3. **Additional tracked work (post-blocker hardening):**
   * Remaining `raw_view_unresolved` cases (`1–3` per run when a compute/mesh shader's native heap read set is unknown), `.plib` segment accumulation (~1,850 files / ~3.2 GB), and planned platform/contract packages `NEON-14`–`NEON-19` (VFS overlay, XMem contracts, launcher `--inspect`, XGR shutdown races, startup checkpoints).

**Optional offline compute preload** (same build, title not running), from `build/bin`:

```powershell
xsx_pso_preload --parallel 4 --min-free-mb 6144
```

Exit code `4` means an empty catalog; `5` means the pipeline library could not be flushed to disk.

**Reference Test Machine:** Windows 10 Pro 22H2 (build 19045) x64 · Intel Core i9-12900K · 32 GB RAM · NVIDIA GeForce RTX 4080 (16 GB VRAM, driver `596.49`) · DirectX 12 Agility SDK `1.614.1` · DXC `1.9.2609.5`

| Stage | Current State |
| :--- | :--- |
| **Boot, EULA, legal screens & start screen** | Works cleanly on desktop D3D12 (title pool assertion & watchdog active and unmodified) |
| **Profile selection (`PlayerOne`), settings & `XGameSave`** | Works persistently with a local save container (`xgameruntime.dll`) |
| **Loading screens & movies** | Both loading-screen movies complete cleanly; earlier 8 s texture-cache and Address-SRV stalls eliminated (`NEON-12`, `MAUD-R2`) |
| **RPF9 / DirectStorage streaming (`XCRDAPI.dll`)** | Loads and decompresses archives (`libdeflate` + `BCPack`) in parallel, including shader, mesh, and texture packs |
| **RDNA2 decoder & shader translation** | `0` diffs vs. `llvm-mc` on the corpus, `0` dropped instructions in world runs, SM 6.6 / 6.7 (`[WaveOpsIncludeHelperLanes]`), root SRV via `_xsx_va_dir` |
| **Pipeline builds & cache** | Compute preloaded via `xsx_pso_preload`; canonicalized graphics/mesh keys give `0` warm rebuilds and `0.18 s` max first-bind wait (`NEON-23`) |
| **Open world (3D frame presented to window)** | **Open:** enters the first full 3D world frame (`7,437` indirects, `1,181` mesh draws, `9,054` dispatches), currently blocked by `NEON-24` (UAV/XG layout) and the `546CC9FA` compute TDR |

> [!WARNING]
> **Memory:** during the world load the title process reaches ~29–30 GB commit on a 32 GB machine (~12.4 GB dedicated VRAM on a 16 GB GPU). Running `xsx_pso_preload` before launch keeps large compute compiles out of the live process.

---

## Subsystem Breakdown

| Subsystem | Module / DLL | Today (Verified on `Neon`) | Open / Next Focus |
| :--- | :--- | :--- | :--- |
| **Loader & Sandbox** | `xsx_launcher.exe`, `xsx_core.dll` | `DEBUG_ONLY_THIS_PROCESS \| CREATE_SUSPENDED`, `.rdata` IAT redirection, `LoadLibrary*` hook, read-only VFS sandbox, single-instance guard, DRED + thread-stall sampling, `Module+0xRVA` crash symbolizer, `soft_assert = 0` (`NEON-13`) | Complete VFS overlay semantics (`NEON-14`), `--inspect` isolation (`NEON-16`) |
| **Unified Memory & CPU** | `xmem.dll`, `zen_isa_patcher` | `VirtualAlloc2`/`MapViewOfFile3` (`64 KiB` scatter-gather), `__XMemAllocationHooks__` bound at load (`NEON-13`), committed `DEFAULT` memory via title `XMemAlloc`, `MEM_WRITE_WATCH`, `1M` PFN alias sharing, atomic `XMemFreePhysicalPages`, remap log + VEH retry, in-RAM Zen 2 patching (`14` reviewed sites for build `1.0.2.1`), SSE4a (`INSERTQ`/`EXTRQ`) | Remaining XMem contracts (`MEM_REPLACE_PLACEHOLDER`, commit-only accounting, heap/fence `XMemAlloc` in `NEON-15`) |
| **Runtime Services** | `xgameruntime.dll` | `QueryApiImpl` COM provider + C exports matching GDKX thunks, `XUser` (Series X `PlayerOne`), `XTaskQueue` on Windows thread pool, `XGameSave` (`2 GB`), offline `XStore`, XAccessibility with SAPI speech | Shutdown refcount/timer races (`NEON-17`) |
| **Network** | `xsx_http.dll`, `xsx_whp.dll`, `xsx_ws.dll` | Strict offline isolation (`libHttpClient.GDK`, `WinHTTP`, `WinSock2`) while preserving local loopback | – |
| **Streaming & I/O** | `XCRDAPI.dll`, `xsx_decompression` | Xbox DirectStorage nano-COM (`FactoryX1`/`QueueX1`/`FileX`), parallel `OVERLAPPED` `.rpf` I/O, RFC-1950/1951 (`libdeflate`) + `XSXBCPK1`/`BCn`, manual-submit queues and status-batch error retention | DirectStorage ABI hardening (`IDStorageFileX::GetHandle`, fence refcount) |
| **Audio & Input** | `AcpHal.dll`, `xapu.dll`, `chad.dll`, `GameInput.dll` | `< 4 GiB` `ApuHeap` reserved at load, SHAPE command ring, `IGameInput`/Device/Reading COM (`@1 GameInputCreate`), `XInput1_4` + Win32 keyboard/mouse mapping | Full XMA2 bitstream decoding (`Xma2Packet` currently outputs silence) |
| **GPU: D3D12XS Core** | `d3d12_xs.dll`, `xg_xs.dll` | Shifted `Device11`/`CommandList8`/`Queue` vtables, zero-copy `OpenExistingHeapFromAddress1` placed buffers + AVX2 multi-piece `UploadMirror` (`NEON-02`/`07`/`08`), `MEM_WRITE_WATCH` `AddressUploadCache` (`NEON-05`), `25×` fast-path `SubmitAddressSrvs` (`NEON-12`), verified queue/list lock hierarchy (`NEON-20`), PSO read-set raw-slot skipping (`NEON-21`), two-lane `UnifiedUploadQueue` (`NEON-22`), canonicalized PSO keys (`NEON-23`), 256-B footprints + GDKX frame APIs + `DrainPresents` (`NEON-24` p1), `UmaTextureCache` budget trimming, `gfx10` `addrlib` detiler | `NEON-24` (`xg_xs` `SliceSizeBytes`, texture `Unmap` layout, slot 71 `CreatePlacedRawUnorderedAccessViewX`); `546CC9FA` world-frame TDR; modularizing `d3d12_xs_wrappers.cpp` & `.plib` segment cleanup |
| **Shader Recompiler** | `xsx_shader` (`gfx10 → DXIL`) | Table-driven `gfx10` decoder (`0` diffs vs. `llvm-mc`), structured SSA/CFG emitter, per-lane `EXEC`, Wave64-on-Wave32 bridge, SM 6.7 `[WaveOpsIncludeHelperLanes]` (`NEON-06`), graphics root SRV via `_xsx_va_dir`, `MSNC_VS_BakeDecorations` `[loop]` fix & `-O1` band (`NEON-11`), quad-mask stage-2 cache fix (`NEON-23`), software RDNA2 interpreter + RTX 4080/WARP GPU diff oracle | Stage-2 shader correctness bundle (including `546CC9FA` diagnosis if translator-side and long-term compile-time reduction) |
| **Middleware** | `XboxBvhBuilder.dll` (native), `xsx_bvh.dll`, `xsx_ffx.dll` | Regular runs load the native title `XboxBvhBuilder.dll` (`no xsx_bvh override`); `xsx_bvh.dll` and `xsx_ffx.dll` exist as optional fallback shims | FSR descriptor ABI alignment before enabling `ConsoleMode == 6` / PC upscalers |

---

## Recent Engineering Milestones (`Neon` · `2026-12-03`–`2026-12-05`)

* **`NEON-24` part 1 (2026-12-05):** Implemented GDKX-conformant frame API slots 78–81 (`FramePipeline`, removing handle probing in `SetFrameIntervalX` and fixing the 56-byte `GetFrameStatisticsX` layout), Scarlett 256-byte placed-footprint copies with box-scoped bounce, and `DrainPresents` before swapchain teardown/resize (`0` Debug Layer errors). `xg_xs` layout, texture `Map`/`Unmap`, and default-on slot 71 `CreatePlacedRawUnorderedAccessViewX` in progress.
* **`NEON-23` (2026-12-05):** Canonicalized uninitialized struct padding in title pipeline states (`d3d12_pipeline_padding.{h,cpp}`) and fixed `BuildQuadMaskPixelShader` to verify against `<cache>/hlsl_dxil`. Reduced warm world-phase builds from `25–68` to `0` (`first_bind_wait_max = 0.18 s`); isolated remaining world-frame stall to compute TDR `546CC9FA`.
* **`NEON-22` (2026-12-05):** Added `COPY` + `DIRECT` upload lanes to `UnifiedUploadQueue` (`XSX_UPLOAD_COPY_QUEUE=1`) with cross-lane ordering and Debug Layer verification; 15/15 world runs completed with `0` upload-path device removals.
* **`NEON-21` (2026-12-04):** Proved `raw_view_unresolved` stems from unwritten ring-table slots (`FUN_144D9EFD0`) unread by the bound PSO; implemented native DXIL read-set analysis with ISA fallback and opaque-consumer restore, eliminating `8,195+` false resolutions per run (`RUN VALID`, `0` contradictions).
* **`NEON-20` (2026-12-04):** Fixed the `Reset` ↔ `RunSubmission`/`SubmitSegment` AB-BA deadlock via strict lock hierarchy `present_mutex → state_mutex → recording`, with deterministic multi-thread regression tests and `EnsureOpen` hardening across 10 command-list methods.
* **`NEON-13` (2026-12-04):** Bound `__XMemAllocationHooks__` at DLL load, allocated committed `DEFAULT` resources (including backbuffers) from title `XMemAlloc`, and permanently removed the `0x247AF2D` pool soft-assert skip (`soft_assert = 0`).
* **`MAUD-R1` & `MAUD-R2` (2026-12-04):** Two independent 3-auditor rounds fixing `16` P0 and `24` P1 concurrency, UMA, descriptor, barrier, and ABI defects (including `XboxDevice +0x18` out-of-line flag, `SubmitAddressSrvs` TOCTOU, `UmaTextureCache` O(overlap) bucketing, and `0` D3D12 Debug Layer errors).
* **`NEON-01`–`NEON-12` (2026-12-03/04):** Removed legacy workaround switches (`XSX_DISABLE_TITLE_WATCHDOG`, `XSX_SKIP_DRAW_PROGRAM`), delivered zero-copy placed buffers + multi-piece AVX2 `UploadMirror`, `MEM_WRITE_WATCH` `AddressUploadCache`, `UmaTextureCache` trimming, bundled SM 6.7 / `_xsx_va_dir` / `MSNC_VS_BakeDecorations` shader fixes, RAM-budgeted `xsx_pso_preload`, and `25×` `SubmitAddressSrvs` fast path.

---

## Architecture & Verification

```mermaid
flowchart LR
    Guest["game_scarlett_master.exe<br/>(Unmodified Xbox Series X Binary)"]
    Loader["xsx_launcher + VFS Sandbox<br/>IAT Redirection · VEH · Crash Symbolizer"]
    Runtime["Platform Shims<br/>xmem · xgameruntime · XCRDAPI<br/>GameInput · Audio · Offline Net"]
    Gfx["D3D12XS Layer &amp; Middleware<br/>d3d12_xs · xg_xs · addrlib Detiler<br/>Native XboxBvhBuilder · Optional Shims"]
    Recompiler["Shader Recompiler (xsx_shader)<br/>FSSM/FSPX → gfx10 Decoder → SSA-IR<br/>→ HLSL → DXC/DXIL (SM 6.6/6.7 Bindless)"]
    Host["Windows 10/11 x64 · Direct3D 12 Agility SDK 1.614.1<br/>NVIDIA RTX 4080 (Wave32 · ReBAR GPU_UPLOAD)"]

    Guest --> Loader
    Loader --> Runtime
    Loader --> Gfx
    Gfx --> Recompiler
    Runtime --> Host
    Gfx --> Host
    Recompiler --> Host
```

* **Zero-Shortcut Policy:** Active draws and compute dispatches are translated and executed for real (`draw_skip = 0`, `topo_approx = 0`, `soft_assert = 0`) — no shader dropping, no capped loop workarounds, no watchdog suppression, and every safety-net trip explicitly marks a run `RUN INVALID`.
* **Automated Verification (`CTest`, 10 Suites · `/W4` 0 Warnings · D3D12 Debug Layer Child Tests):** `xsx_xmem_unit_test`, `xsx_xmem_forwarded_hooks_test`, `xsx_xgr_unit_test`, `xsx_xcrdapi_unit_test`, `xsx_d3d12_xs_unit_test`, `xsx_shader_unit_test` (including `llvm-mc` decoder diff, software RDNA2 interpreter vs. RTX 4080 DXIL diff, and golden-image pixel oracles), `xsx_middleware_unit_test`, `xsx_audio_input_unit_test`, `xsx_vfs_unit_test`, and `xsx_smoke_tests`.

---

## Repository Layout

| Path | Contents |
| :--- | :--- |
| [CMakeLists.txt](CMakeLists.txt) | C++20 / Ninja build configuration, Agility SDK `1.614.1` fetch, shims, tools, and CTest targets |
| [src/loader/](src/loader/) | Process launcher, debug/VEH loop (`MONITORX`/`MWAITX`), crash symbolizer, and controlled runner |
| [src/common/](src/common/) | Read-only VFS sandbox, PE inspector, logger, shared-memory telemetry, and audio engine |
| [src/shader/](src/shader/) | `FSSM`/`FSPX`/`DXBC` unpacker, `gfx10` decoder, `llvm-mc` diff, `SSA-IR`, Wave64 classifier, HLSL emitter, DXC compiler, disk cache, and `rdna2_interpreter` |
| [src/shims/](src/shims/) | DLL shims: `xmem`, `d3d12_xs`, `xg_xs`, `xcrdapi`, `xgameruntime`, `gameinput`, `audio`, `network`, `middleware` |
| [src/tools/](src/tools/) | `xsx_pso_preload`, `xsx_shader_corpus_tool`, `xsx_dxil_measure`, `xsx_aftermath_decode`, and fingerprint generator |
| [tests/](tests/) | CTest suites covering GPU pixel, D3D12 Debug Layer, concurrency, DirectStorage, XMem hooks, and shader diff oracles |
| [tools/](tools/) | Controlled world-run harness, profiles, and telemetry/metrics analyzers |
