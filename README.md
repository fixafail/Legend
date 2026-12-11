# Legend

[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

**Legend** is an independent Xbox Series X|S compatibility layer for Windows x64 (and Linux/Proton), forked from **[LarpCity](https://git.larpcity.xyz/larpcity/larp)** (`larp`, originally derived from **[VIctory](https://github.com/Marvisak/VIctory)**).

Legend focuses on verified RDNA 2 → DXIL shader correctness, differential oracle testing, multi-GPU stability (NVIDIA, AMD Radeon, Intel Arc), and maintainable upstream tracking without fragile shader-override sprawl.

**This repository contains no game files, game code, game assets, saves, caches, or proprietary SDK binaries.** You must supply your own lawfully obtained copy of the title. Legend is an independent project and is not affiliated with or endorsed by Rockstar Games, Take-Two Interactive, or Microsoft.

---

## Architecture & Upstream Compatibility

To keep upstream fixes from `larpcity/larp` cleanly cherry-pickable with minimal merge friction, Legend intentionally keeps the internal Rust crate layout (`crates/larp-*`), `LARP_*` environment switches, and `settings.ini` format intact while tracking `upstream/main` on the `upstream-main` branch.

| Feature Area | Details |
|---|---|
| **Platforms & GPUs** | Windows 10/11 x64 (NVIDIA, AMD Radeon, Intel Arc) and Linux/Proton (`vkd3d-proton`) |
| **Shader Pipeline** | Direct RDNA 2 → SM 6.6 DXIL bitcode compiler (`crates/larp-shader`) with scoped shader cache keys |
| **GPU Backend** | Direct3D 12 (`crates/larp-gpu`) + Agility SDK 1.620.2 + `D3D12MA` |
| **Upscaling & Display** | DLSS, FSR, DittoSR, Frame Generation (Streamline / MVFG / FSR), Reflex, HDR10, Ultrawide |
| **Input & Audio** | Raw Input Mouse & Keyboard, native DualSense / DualShock 4 HID (USB & BT), XMA2 & Opus audio |

---

## Verified In-Game A/B Benchmarks (Legend vs. Upstream `larpcity/larp`)

Measured side-by-side on identical hardware, settings, save state, and a matched 330-second 3D gameplay route (66 five-second windows, menu/loading excluded, both 100% warm cache, both clean exit `0` with `0` errors and `0` dropped draws):

> **Test System & Parity:** NVIDIA GeForce RTX 4080 16 GB (Driver 596.49, both binaries on 2048 MiB shader heap) · Intel Core i9-12900K · 32 GB RAM · Windows 10 22H2 · `series-x` · `2560×1440` Borderless · DLSS Ultra Quality (`1968×1104` internal, Preset M) · Full Hardware Ray Tracing (DXR Tier 1.2) · Frame Generation Off · Reflex On.

| Metric (Pure 3D Gameplay, Menu Excluded) | Upstream (`larp.exe`) | **Legend (`8351665`)** | **Delta** |
|---|---:|---:|---:|
| **3D Average FPS (`≥ 500 draws`, 66 windows / 330 s)** | 33.46 FPS | **36.58 FPS** | **+3.12 FPS (+9.3%)** |
| **3D Median FPS (`≥ 500 draws`)** | 31.70 FPS | **36.05 FPS** | **+4.35 FPS (+13.7%)** |
| **Heavy Open-World 3D FPS (`≥ 2000 draws`)** | 31.01 FPS | **35.03 FPS** | **+4.02 FPS (+13.0%)** |
| **Minimum Window FPS** | 21.1 FPS | **27.5 FPS** | **+6.4 FPS (+30.3%)** |
| **1% Low (`P99` Frame Time, Median)** | 55.2 ms (18.1 FPS) | **50.2 ms (19.9 FPS)** | **−5.0 ms (+9.9% FPS)** |
| **Worst Single-Frame Hitch (`Worst Frame`)** | 1,038.6 ms *(>1 s freeze)* | **126.1 ms** | **−87.9% (8.2× smaller)** |
| **Frame-to-Frame Micro-Stutter (`delta-Median`, Heavy 3D)** | 4.35 ms | **3.10 ms** | **−28.7% less jitter** |
| **Largest Frame-to-Frame Jump (`Max Jump`)** | 1,021.6 ms | **102.6 ms** | **−90.0% (10× smoother)** |
| **CPU Submission Prep (Heavy 3D, Mean / Peak)** | 3.47 ms / 9.7 ms | **3.08 ms / 5.9 ms** | **−11.2% mean / −39.2% peak** |
| **Warm-Start Pipeline Load (`queued → ready`)** | 21.83 s *(83,765 PSOs)* | **15.33 s *(88,688 PSOs)*** | **−29.8% faster (+5.9% more PSOs)** |
| **Warm-Start to Menu Ready** | 25.45 s | **20.00 s** | **−5.45 s (−21.4%)** |
| **Peak Host RAM (`WorkingSet`)** | 13,032 MiB | **11,768 MiB** | **−1,264 MiB (−1.23 GiB RAM)** |
| **Peak VRAM** | 9,635 MB | **9,621 MB** | ~Equal (−14 MB) |
| **Errors / Dropped Draws / Crashes** | 0 / 0 / 0 | **0 / 0 / 0** | **100% stable** |

*(Even while 90–93% GPU-bound under `1968×1104` + full DXR 1.2 hardware ray tracing, Legend delivers +13% higher open-world FPS, eliminates 1-second streaming freezes, cuts frame-to-frame micro-stutter by nearly a third, warms up 30% faster, and uses 1.23 GiB less system RAM — with zero visual compromises.)*

### Cleaner Visuals & Shadow Quality — Zero Visual Shortcuts
Higher FPS in Legend does **not** come from lowering visual fidelity — in side-by-side playtesting, **image and shadow quality are visibly cleaner** (blocky shadow artifacts observed on upstream are gone), backed by concrete shader-correctness and streaming fixes:
- **Tiled Shadow Bitfield Correctness (`6b22fac`):** Fixed an upstream bug in `bitcode.rs` (`known_u32_max`) where signed DXIL `Ibfe` (opcode `51`) was misclassified as unsigned `Ubfe` (`52`) — directly affecting the title's heavy tiled shadow compute shaders (`CS_ShadowRenderTiledCascadesAlphaPPPC`, `CS_ShadowRenderTiledMiscHairAlphaPPPC`, etc., which also shrank by **−7.7% to −9.1%**).
- **16-Bit Packed Buffer Load Correctness (`e0d3a88`):** Fixed `tbuffer_load_format_d16_*` 16-bit VGPR packing across all widths (`x`/`xy`/`xyz`/`xyzw`), eliminating silent channel corruption on packed 16-bit surface/lighting data.
- **Bit-Exact RDNA 2 Oracle + Smoother Mip Streaming:** Every shader pass is verified bit-for-bit against an offline RDNA 2 CPU-vs-GPU differential oracle (Wave32 & Wave64), all **86 hardware DXR RayQuery replacements** remain untouched, zero draws/shaders are ever dropped, and off-thread mip-handle creation + paced streaming keep high-resolution textures and shadow atlases streaming cleanly without frame stalls.

---

## What's New in Legend (Beyond Upstream `a273b2b`)

Every change in Legend follows strict correctness-first and zero-FPS-regression discipline: offline verification carries 0% runtime cost, `fast_fp` and all 86 stock DXR replacements stay intact, and every runtime change is regression-tested across NVIDIA (Wave32), AMD (Wave64), and Windows/Linux-Proton boundaries (1,700+ passing workspace tests + full GitHub Actions CI).

### Anti-Micro-Stutter, Copy-Queue & Warm-Start Engine Overhaul (`crates/larp-gpu`, `crates/larp-hle`, `Cache: NONE`)
- **Mip-streaming & frame-pacing overhaul (`cdcaa93..85fb177`):**
  - Off-thread `Hosted::texture()` pre-creation during detiling so submit-thread drains hit the fast path.
  - `SHADER_READ | COPY_SOURCE` rest state for mip handles, eliminating bidirectional Graphics↔Compute pipeline bubbles.
  - 12 MiB FIFO-preserving streaming drain pacing at `Op::Shows` boundaries (urgent/loaded handles pass immediately).
  - Offloaded 1 Hz `Host::sweep()` housekeeping onto the background `lander` thread.
- **8-Shard `heapfeed`, single-list disjoint `copy_spans` & early DMA (`ea6e641..12850b8`):**
  - Raised coalescing gap (`512 B → 2048 B`, `1 MiB` gap budget), split-block retry trim fix, and in-place staged arena extension.
  - Replaced multi-run `copy_runs` with sweep-line disjoint `copy_spans` (always 1 copy list, 0 `COPY_DEST→COPY_DEST` barriers, 0 redundant DMA).
  - 8-shard lock-striped `written_sharded` + `SubmitCoalescer`, plus early `heapfeed::send` before `ask_once` to overlap bulk DMA with CPU submission prep.
- **30+ Minute VRAM/RAM Leak Fixes & 8–12 GB GPU Polish (`3ec7ebb..2cdee96`, `a3910b8..8351665`):**
  - **Safe `PLACED_TEXTURES` & `Through` idle eviction (`a3910b8`):** Evicts unreferenced idle placed host copies and alias buffers via `host::retire` while strictly protecting GPU-written UAVs/RTs and keeping `Resource` pointers intact.
  - **`memory.rs` ↔ `shadow.rs` circular-reference fix (`998ac56`):** Breaks the 2-holder deadlock on idle 4 MiB `LOOSE` windows (`loose_only()`), preventing multi-GB accumulation while strictly preserving GPU-owned windows.
  - **`SEC_RESERVE` physical pages with zeroed slice recycling (`3ec7ebb`, `2cdee96`):** Eliminates gigabytes of upfront Windows commit charge on 16 GB RAM PCs.
  - **8–12 GB VRAM resilience (`31e8416`, `968df42..8351665`):** Non-texture category budget protection in `pager.rs`, stale alias-pool heap reclamation in `poolheap.rs`, 8 MiB small-texture pool cap in `d3d12ma/shim.cpp`, `SHARE_UNDER` raised to `12 GiB` for 12 GB GPUs (16 GB+ GPUs untouched), and 1-second `GetDeviceRemovedReason()` TDR polling in `host::cardwait` (no infinite hangs on driver reset).
  - **Parallel warm-start cache (`282c67e`):** Per-store 8-thread parallel `DiskIndex` + 2–4 sharded FIFO blob writers.

### Unified Single-Binary Launcher & Automatic Stability Guard (`Legend-FAC.exe`, `apps/legend-launcher`)
- **One portable executable (`Legend-FAC.exe`):** Combines the native C64/Amiga Workbench Launcher, lossless `settings.ini` editor, SHA-256-verified GitHub updater, compact Legend in-game telemetry HUD, and the built-in compatibility layer runtime (zero separate `larp.exe`, zero WebView2/Electron, zero GUI/OpenGL loaded in-game via `/DELAYLOAD:opengl32.dll`).
- **Zero-Config Automatic Stability Guard:** Automatically detects GPU vendor, VRAM, RAM, and monitor resolution/Hz on first run; locks crash-prone controls (`keep_graphics_pipelines`, manual VRAM caps, invalid upscalers/custom resolutions, experimental 3x–6x FG); defaults to Borderless Fullscreen; and automatically offers a 1× UAC fix to raise NVIDIA's 512 MiB default shader heap to 2048 MiB before launch to prevent `0x887A0005` Device Removed crashes.
- **Zero-Artificial-Wait 50-Hz C64 Prestart:** Pre-translates all RDNA 2 shaders offline with a live progress bar on cold cache, then launches the engine immediately with **0 ms delay** once warm.

### Earlier GPU Backend & Stability Hardening (`crates/larp-gpu`, `Cache: NONE`)
- **CPU frame-pacing & lock-contention optimizations (`5a5546e..0bb345d`):**
  - **Per-queue `CardClock` decoupling (`5a5546e`):** Split `CardClock` into per-queue mutexes (`GRAPHICS` vs. `COMPUTE`) plus a leaf shared-timing lock (keeping fence signals strictly monotonic), so a blocking `Present()` never stalls `COMPUTE` submissions or queue orderings.
  - **Batched root-UAV slot allocation (`003f319`):** Routes `root_uav` descriptor misses through `State::single()` (16-slot batches instead of hitting the heap-wide `next` mutex per miss) and preserves recycled `singles` buffer capacity across heap switches.
  - **Batched guard opening & `card_before` fast path (`0bb345d`):** Batches write-watch guard openings per shadow in `relay_card_inflight` and adds a read-only `card_dirty_hint()` early-return before `flights()` / `QUEUE_ORDER` locking.
- **8–12 GB VRAM & 16 GB RAM resilience (`f43d044`, `012b41d`, `2ff2a36`):**
  - **WDDM residency priority for alias-pool heaps (`f43d044`):** Alias-pool `ID3D12Heap`s inherit the strongest residency priority of their placed members (`Critical` for RT/DS, `Elevated` for UAV textures and pass-lifetime buffers) via `SetResidencyPriority` on the owning heap — reducing premature WDDM paging on 8–12 GB VRAM GPUs without ever setting residency on placed resources.
  - **Self-healing OOM pool recovery (`012b41d`):** Replaced the permanent `CreateHeap` refusal latch with a 5-second cooldown that resets immediately whenever a heap is released.
  - **Bounded pipeline-blob writer queue (`2ff2a36`):** Enforces `retained_cap` in folder mode as well as memory mode, preventing unbounded RAM spikes during multi-worker PSO compilation on 16 GB RAM systems.
- **Correctness, safety & crash hardening (`c6d629b`, `4f00853`, `9439cdb`, `31a4125..c30727f`):**
  - **Fenced `PlanePass` descriptor ring (`31a4125`):** Replaces the unfenced 256-slot modulo ring with a `FINISHED`-fenced `PlaneSlotRing` + `PlaneSlotsLease`, preventing wrap-around from overwriting in-flight GPU descriptors.
  - **Protected `read_backs` landing (`00a4613`):** Routes read-back copies through `watch::our_write` + `write_mapped` with an empty `Unmap` range so unmapped or guarded destination pages cannot fault the relay thread.
  - **Compile-time `retire<T: Send + 'static>` (`d832d9b`):** Removes `unsafe impl Send for Retired` in favor of a checked `Send` bound, and keeps presented/overlay textures alive on the present copy list (`c30727f`).
  - **Whole-block RT overflow guard (`4f00853`):** Enforces the `C_LARGER` bounds check on whole-block ray-tracing builds (the Wine/Proton default) when a compacted update downgrades to a full rebuild.
  - **Texture-event write ordering (`c6d629b`) & worker unwind safety (`9439cdb`):** Ensures `texevents` notifications fire strictly *after* `our_write` unlocks, and guards pipeline compiler + `shadow::wide` workers with `catch_unwind` + RAII guards so a panic never hangs waiters forever.

### Shader Compiler, Verification & Agility SDK (`crates/larp-shader`, `apps/larp`)
- **Verified DXIL Optimizer Wave 1 & Wave 2 (`77deb2c..8901e86`, `353ff90..6b22fac`):**
  - **Wave 1 (`77deb2c..8901e86`):** Uniform vs. non-uniform `createHandleFromHeap` separation (AMD `amdxc64` `#1723`), subsumed `dx.op.barrier` deduplication (`DEAD`), RTX-50-safe trailing `rawBufferLoad` narrowing (`LOADS`), and dominator RawBuffer SRV CSE (`DOM_LOADS`) with `MergeCache`.
  - **Wave 2 (`353ff90..6b22fac`):** Exact integer range analysis (`INT_RANGE`), backward-demand & dominating-branch select pruning (`GUARDS`), bit-exact integer `Ubfe`/`Ibfe` & `countbits`/`mbcnt` idioms + `simplify_select_trees` (`IDIOMS`), conservative loop-invariant code motion (`LICM`) with an idempotent VGPR live-in cap (`MAX_LOOP_LIVE_INS = 24`) and explicit quad-derivative (`83..=86`) exclusion, plus an upstream soundness fix in `bitcode.rs` (`known_u32_max`: DXIL `Ubfe` opcode `52` vs. signed `Ibfe` `51`).
- **Proof-Based Wave64 Uniform `v_readfirstlane_b32` Analysis (`015bf49`, `f112876`):**
  - Pessimistic fixed-point uniformity + full RDNA 2 `EXEC == 0` safety proofs (`emit/uniform_rfl.rs`, scoped via Tag 18 / `Cache: PARTIAL` for future edits), plus a fix to `Lower::float_of` for multi-step guarded float chains.
- **Cumulative corpus results across 26,084 title shaders (`6b22fac`, 0 new validation errors, 0 new refusals):**
  - **Wave32 / NVIDIA:** **−3.90 MiB** DXIL (`−3,899,568 B`, **9,894 shaders shrunk**, e.g. tiled shadow compute shaders down **−7.7% to −9.1%** / up to `−46.3 KB` each), **−126 compute shaders** exit `SFI0::WAVE_OPS` & `waveReadLaneFirst`, **−11** `waveReadLaneAt`.
  - **Wave64 / AMD:** **−3.43 MiB** DXIL (`−3,430,644 B`, **9,806 shaders shrunk**, e.g. `PS_MirrorReflectionDeferredTextured` & `PS_TexturedLit` down **−8.4% to −8.5%**), **−126 compute shaders** exit `SFI0::WAVE_OPS` & `waveReadLaneFirst`, **−1** `waveReadLaneAt`, with cold `--validate` time virtually unchanged (`+0.5%`).
- **Complete `tbuffer_load_format_d16_*` 16-bit VGPR packing (`e0d3a88`):** Fixes silent channel loss on packed 16-bit typed buffer loads across all widths (`x`/`xy`/`xyz`/`xyzw`), validated for Wave32 & Wave64.
- **Offline RDNA 2 CPU-vs-GPU differential oracle (`a911d07`, `889fb9e`):** Reusable test harness pairing an independent RDNA 2 CPU reference interpreter with a live SM 6.6 D3D12 GPU runner and bit-exact per-lane diffing across Wave32 & Wave64 (0% runtime overhead, full GitHub Actions CI green).
- **Windows 10 Agility SDK fallback fix (`ed15613`):** Fixed `0x887E0003` (`D3D12_ERROR_INVALID_SDK_VERSION`) on Windows 10 22H2 inbox `D3D12Core.dll` (`D3D12SDKVersion = 2`) when running without a local `D3D12\` folder or with `LARP_AGILITY=0`, and enabled local Agility SDK 1.620.2 loading in `larp-shader` GPU tests.

---

## How Legend Differs from Typical Downstream Forks

Many downstream forks chase short-term gains with single-vendor tweaks, aggressive shader overrides, driver/registry hacks, or heavy UI wrappers — often breaking AMD/Arc/Linux support, silently corrupting shader output, or drifting too far from upstream to absorb new fixes. Legend takes a deliberately disciplined engineering approach:

| Area | Typical Downstream Forks | Legend |
|---|---|---|
| **Shader Correctness** | Trial-and-error passes, global fast-math shortcuts, or growing lists of per-shader hacks | **Offline RDNA 2 CPU-vs-GPU differential oracle** (`rdna2_oracle`, 0% runtime cost) + bit-exact Wave32 & Wave64 validation on real SM 6.6 hardware |
| **Hardware & OS Scope** | Frequently NVIDIA-only or tuned solely around 16–24 GB flagship GPUs | **Multi-vendor by design** (NVIDIA Wave32, AMD RDNA Wave64, Intel Arc, Linux/Proton, Win10 & Win11) + explicit **8–12 GB VRAM / 16 GB RAM** resilience fixes |
| **Shader Cache & Compile Time** | Frequent unguarded full cache wipes or unmeasured compile-time regressions | Strict **scoped shader cache discipline** (`sources()` / `scoped_sources()` / PR #376 fail-closed PSO scoping) + measured cold-translation budgets for 6–8 core CPUs |
| **Runtime Footprint** | Heavy Electron/WebView2 launchers, flag sprawl, or invasive system/driver-profile hacks | **Zero runtime bloat**, zero registry/driver hacks, zero unnecessary `LARP_*` env-var sprawl, and all 86 stock DXR replacements kept intact |
| **Stability & Maintainability** | Monolithic patches with sparse tests that cannot absorb upstream updates | **Multi-model static audits**, 1 bisectable commit per fix with regression tests, full GitHub Actions CI, and clean `upstream-main` cherry-pick compatibility with `larpcity/larp` |

### Planned / In Progress
- **8 GB VRAM Simulated A/B & Multi-Vendor Verification:** Full side-by-side `--console series-s --card-budget 8192` endurance test and community validation across AMD RDNA 2/3/4, Intel Arc, and Linux/Proton (`vkd3d-proton`).
- **Public Release `v0.1.0` & Verified Auto-Updates:** Signed/checksummed (`SHA256SUMS.txt`) release packaging integrated directly with `Legend-FAC.exe`'s built-in updater.

---

## Documentation

The inherited technical reference guides live under `docs/`:

| Guide | What It Covers |
|---|---|
| **[Setup, Quick Start & Save Migration](docs/setup-and-quickstart.md)** | Runtime folder layout, `nv-profile`, VRAM presets (`series-s` vs `series-x`), laptop GPU selection, save migration |
| **[Troubleshooting, Exit Codes & Crash Offsets](docs/troubleshooting-and-crashes.md)** | Diagnosing exit codes (`0x887A0005`, `0xC0000005`, `0xC0000409`, `0x80000003`) and known crash offsets |
| **[Controls, Mouse & Keyboard, DualSense & Mods](docs/controls-and-input.md)** | Raw Input mouse capture, key bindings ([`controls.example.ini`](docs/controls.example.ini)), DualSense HID, `mods\` loader |
| **[FAQ](docs/faq.md)** | Architecture FAQ, UMA memory, ray tracing, resolution presets, building from source |
| **[CLI & Environment Variables Reference](docs/environment-variables.md)** | Every CLI subcommand and `LARP_*` environment variable |

---

## Building from Source

Requirements: Windows 10/11 x64, Rust (pinned in [`rust-toolchain.toml`](rust-toolchain.toml)), Visual Studio 2022 C++ Build Tools, and Windows 10/11 SDK or Vulkan SDK (`dxc.exe`).

```powershell
cargo test -p larp-shader
cargo test --workspace
cargo build --release -p larp
```

### Running a Source Build

`cargo build --release -p larp` produces `target\release\larp.exe` and compiles the replacement shaders into `target\shader-replace\`, which the executable detects automatically. Supply redistributable SDK runtimes (`D3D12\D3D12Core.dll` from Direct3D 12 Agility SDK 1.620.2, plus `dlss\` and/or `fsr\` if using those upscalers) beside the executable or via environment variables.

To keep Legend's saves and caches isolated from other builds, set dedicated directories outside your source checkout and outside your game folder:

```powershell
$env:LARP_DATA_DIR  = 'C:\path\to\legend-runtime\data'
$env:LARP_CACHE_DIR = 'C:\path\to\legend-runtime\cache'
$env:LARP_DLSS_PATH = 'C:\path\to\dlss'
$env:LARP_UPSCALER  = 'dlss'
& .\target\release\larp.exe run "C:\path\to\game_scarlett_master.exe" --execute --console series-s
```

> Never modify files inside your original game directory; treat it as strictly read-only.

---

## Credits, Contributors & License

Legend stands on the work of the upstream projects and community contributors below. Full git history and authorship are preserved in this repository.

### Upstream Foundations
- **[LarpCity (`larp`)](https://git.larpcity.xyz/larpcity/larp)** ([GitHub Mirror](https://github.com/larpcity/larp), forked from `main` @ `a273b2b`, `GPL-3.0-or-later`) — direct upstream base of Legend, including scoped shader cache keys, multi-vendor NVIDIA/AMD/Arc/Linux fixes, hot pipeline residency, and test infrastructure.
- **CNF (`larp` commit `1c2a608`, `GPL-3.0-or-later`)** — original `larp` base preserved upstream on [`stock-original`](https://github.com/larpcity/larp/tree/stock-original).
- **[VIctory](https://github.com/Marvisak/VIctory)** by **Marvisak** and contributors (`GPL-3.0-or-later`) — original Xbox Series compatibility layer foundation.
- **[Darner](https://github.com/tyr0nsur/Darner)** by **TrustNo1** and contributors (`GPL-3.0-or-later`) — DualSense HID, button prompts, `nv-profile`, HDR10, exposure, AMD `amdxc64` fixes, phone audio, direct mouse camera, and Z-ROX controller hold.
- **[XCL](https://github.com/ivall/xcl)** by **ivall** and contributors (`GPL-2.0-only`) — behavioral reference.

### Upstream Community Contributors & Maintainers (via LarpCity)
Huge thanks to all upstream reviewers, developers, and testers whose PRs, debugging, DRED/RGD captures, and hardware testing built the foundation Legend forks from:

- **Core Reviewers, GPU, Shaders, Memory & Stability:** `@vanya890`, `@ZerefDragnee1l`, `@Kal0s-design`, `@weidana678-star`, `@snakeed`, `@erdtreefaithful`, `@yyc160`, `@kadiratesdev`, `@ambrosia-works`, `@Lakanya`, `@smacket-dev`, `@prikhi`, `@SteamEngineAmur`, `@ExzoTikStyle`, `@unluckiestly`, `@mikakod`, `@az1111mb`, `@HolyRoses`, `@DriifterSelf`, `@Logan1h`, `@iws322112`, `@rtho782`, `@kirksw`, `@talfour`, `@Sans0001010`, `@owsware`, `@Bud-Open`, **Mitto** (`drawn-pipelines.txt` hot-PSO residency design).
- **AMD RDNA Debugging, Live-Quads Breakthrough & Community Forks:** `@Dyll-Dot`, `@Skilletz-ttv`, `@Spo7ty`, `@iceboerg00` (`larp-amd`), `@Bov3rs` (`larp-amd`), `@Zelbrad` (`VIda-LARP`), `@StormicK` (`larp-amd-linux`), `@MrStuffnStuff` ([`MrStuffnStuff/larp-amd-linux`](https://github.com/MrStuffnStuff/larp-amd-linux)).
- **Linux / SteamOS / Proton:** `@cadae`, `@r32601366`.
- **Controls, Input, Ultrawide, UI & Localisation:** `@greedtv92`, `@IndianStalker`, `@Kassadd`, `@860776819`, `@Logard0`, `@Lynat1k`, `@Wraithstalker90`, `@H-Bole`, `@Magn-coder`, `@SheppardX`, `@Omnicrash`, `@compl3xity1337`.
- **Upstream Community Moderators:** **Xinsys** (`Xinsys#6772`) and **NotPecunia** (`9soqko#7988`).

### License
Licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**. See [LICENSE](LICENSE). Any binary distribution must provide equivalent access to the complete corresponding source code under GPLv3 Section 6.
