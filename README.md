# Legend (`Legend[FAC]`)

[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

**Legend** is a portable, all-in-one Xbox Series X|S compatibility layer and launcher (`Legend-FAC.exe`) for Windows x64 (and Linux/Proton), forked from **[LarpCity](https://git.larpcity.xyz/larpcity/larp)** (`larp`, originally derived from **[VIctory](https://github.com/Marvisak/VIctory)**).

> **Legal Notice:** This repository contains **no game files, game code, game assets, saves, caches, or proprietary SDK binaries.** You must supply your own lawfully obtained copy of the title. Legend never modifies your game folder — it treats it as strictly read-only. Legend is an independent project and is not affiliated with or endorsed by Rockstar Games, Take-Two Interactive, or Microsoft.

---

## Why Legend? (What It Improves Over Stock LarpCity)

Legend is built around one simple rule: **smoother frame pacing and higher real performance without ever cutting graphics, dropping shaders, or sneaking in visual shortcuts.**

### 1. Dramatically Less Micro-Stutter & No 1-Second Streaming Freezes
Open-world driving and flying feel noticeably smoother than stock LarpCity — even when GPU-bound with full hardware ray tracing:
- **8.2× smaller worst-frame hitches** (`1,038.6 ms` freeze → `126.1 ms`) and **10× smaller frame-time jumps**
- **~29% less frame-to-frame micro-stutter**, **+13% higher open-world FPS**, and **+30% higher minimum window FPS**
- **~30% faster warm-start pipeline loading** and **1.23 GiB less system RAM usage**
- Long-session VRAM and RAM leak fixes for 30+ minute play sessions

### 2. Unstripped Graphics — Zero Draw Drops, Zero Disabled Shaders
Higher smoothness in Legend **never** comes from turning off in-game denoisers, hiding 540p/Series-S downgrades inside Series-X presets, or dropping draw calls. Instead, Legend fixes real rendering bugs at the root:
- **Clean shadows (no blocky road shadows):** Fixed a signed/unsigned bitfield bug affecting the game's tiled shadow shaders.
- **Full hair rendering on 8 GB GPUs (`80/80` pipelines):** Fixed a host buffer-binding rejection that previously dropped up to half of all hair-strand compute pipelines on 8 GB cards.
- **Correct 3D clouds & volumetric fog:** Fixed the 3D volume texture mip layout against AMD's reference address library (2.38 million corrupted bytes → `0`).
- **Sharper roads, signs and distant textures.** Legend restores the title's secondary mip bias (`MipLODBiasSecondary`, word 12 of `CreateSamplerX`) for DLSS, FSR and Series S TAA2U. The sampler selects finer texture detail without adding a sharpening filter. This host change is `Cache: NONE`.
- **Crisper texture filtering & reflections:** Fixed `ANISO_POINT` sampler blurring (8 real title samplers) and preserved explicit cube-map LOD clamps across **29 pixel shaders (248 sites)** — verified bit-for-bit on real GPU hardware.
- **Intact 16-bit surface & lighting data:** Fixed 16-bit packed typed buffer loads across all channel widths.
- **All 86 replacement programs remain enabled.** Two ray-traced shadow shaders now use the correct memory addresses. Their inline ray queries are unchanged.

### 3. Built & Tested for Both 8 GB and 16+ GB GPUs
Every Legend release is cross-verified on **both** a real **8 GB VRAM / 16 GB RAM** system (Series S profile) and a **16 GB VRAM / 32 GB RAM** system (Series X profile) so fixes for one tier never break the other:
- **Sharper nearby textures on 8 GB cards.** In the completed Series S comparisons, time at maximum VRAM pressure fell from 63–78% to 0%. The close-range detail band stayed active throughout both runs.
- **Auto-protected hardware presets:** Automatically configures safe, crash-free defaults for your detected GPU, VRAM, RAM, and monitor — plus an optional **experimental 1440p override** for 8 GB cards.

### 4. Tear-Free by Default, Modern Display Features & Built-In HUD
- **Tear-Free presentation out of the box** (with an explicit **Allow Tearing (Low Latency · VRR)** toggle for G-SYNC / FreeSync users; Frame Generation launches automatically preserve tearing as required).
- **Upscaling & Frame Generation:** Supports DLSS, FSR, DittoSR, Frame Generation (including **3x / 4x DLSS Multi-Frame Generation** on RTX 50 Blackwell GPUs with >8 GB VRAM), NVIDIA Reflex, HDR10, and native **21:9 / 32:9 Ultrawide**.
- **Built-in `Legend` telemetry HUD (`F9`)** — Track live FPS, 1% and 0.1% lows, the frametime graph and VRAM pools. The medium panel also shows `drops / misses`, the running totals of dropped work and shader cache misses.

### 5. Safe Savegame & Settings Migration — Zero Lost Saves
- **Built-in Importer (`SYSTEM & CACHE` tab):** Safely migrate your savegames, `settings.ini`, and `controls.ini` from another installation with a file-by-file preview.
- **Byte-for-byte verified Auto-Backup:** Before anything is overwritten, Legend creates a timestamped backup under `data\backups\` and verifies **every single file byte-for-byte**. Your original source folder is strictly read-only, and Legend's built-in updater never touches your saves.

### 6. One Portable Executable — Zero Setup Hassle
- **Single binary (`Legend-FAC.exe`):** Combines the native C64/Amiga-inspired launcher, lossless `settings.ini` editor, SHA-256-verified GitHub auto-updater, and the game runtime — no Electron, no WebView2, no background bloat.
- **Smart Multi-GPU Selection & Pre-Flight Check:** Always picks your real high-performance discrete GPU (never accidentally falling back to an iGPU or virtual display) and clearly reports missing GPU capabilities instead of closing silently.
- **1-Click NVIDIA 2 GB Shader Heap Setup:** Prevents `0x887A0005` Device Removed crashes on NVIDIA GPUs without manual registry or profile editing.

---

## Quick Start (3 Steps)

1. **Download & Extract** the latest `Legend-FAC-vX.Y.Z-win64.zip` from **[GitHub Releases](https://github.com/fixafail/Legend/releases/latest)** into its own folder (**outside** your original game folder).
2. **Launch `Legend-FAC.exe`** and point it to your `game_scarlett_master.exe` (your game folder stays 100% read-only).
   - *(Optional)* Moving from an existing setup? Open **`SYSTEM & CACHE` → `Import Saves & Settings`** to pull in your saves and controls with automatic byte-verified backup.
   - *(NVIDIA users)* Click **Apply 2 GB Shader Heap** once if prompted.
3. **Click `PLAY`:** On first launch (or after a major shader update), Legend pre-translates shaders once with a live progress bar. Every subsequent launch starts with **0 ms artificial delay**.

### Supported GPUs & Requirements
- **OS:** Windows 10 (22H2) or Windows 11 x64 (Linux/Proton via `vkd3d-proton` also supported)
- **RAM:** 16 GB minimum (32 GB recommended for Series X / 1440p+)
- **GPU (requires DirectX 12 SM 6.6 + hardware `SV_Barycentrics`):**
  - **NVIDIA:** RTX 20 / 30 / 40 / 50 series (8 GB+ VRAM)
  - **AMD:** Radeon RX 6000 / 7000 / 9000 series (8 GB+ VRAM)
  - **Intel:** Arc B-Series (Battlemage, experimental)
  - *(Older GPUs without hardware `SV_Barycentrics` — such as GTX 10-series, RX 5000, and Intel Arc A-Series/Alchemist — are currently not supported and will display a clear pre-flight message at startup.)*

---

## Measured Performance: Legend vs. Stock LarpCity

Side-by-side A/B measurement on identical hardware, settings, save state, and a matched 330-second open-world 3D route (menu/loading excluded, 100% warm cache, both clean exit `0` with `0` errors and `0` dropped draws):

> **Test System:** NVIDIA GeForce RTX 4080 16 GB · Intel Core i9-12900K · 32 GB RAM · Windows 10 22H2 · `series-x` · `2560×1440` Borderless · DLSS Ultra Quality (`1968×1104` internal) · Full Hardware Ray Tracing (DXR Tier 1.2) · Frame Generation Off · Reflex On.

| Metric (Pure 3D Gameplay) | Stock LarpCity | **Legend** | **Improvement** |
|---|---:|---:|---:|
| **3D Average FPS (`≥ 500 draws`, 330 s)** | 33.46 FPS | **36.58 FPS** | **+9.3% (+3.12 FPS)** |
| **3D Median FPS** | 31.70 FPS | **36.05 FPS** | **+13.7% (+4.35 FPS)** |
| **Heavy Open-World 3D FPS (`≥ 2000 draws`)** | 31.01 FPS | **35.03 FPS** | **+13.0% (+4.02 FPS)** |
| **Minimum Window FPS** | 21.1 FPS | **27.5 FPS** | **+30.3% (+6.4 FPS)** |
| **1% Low (`P99` Frame Time)** | 55.2 ms (18.1 FPS) | **50.2 ms (19.9 FPS)** | **−5.0 ms (+9.9% FPS)** |
| **Worst Single-Frame Hitch** | 1,038.6 ms *(>1 s freeze)* | **126.1 ms** | **8.2× smaller (−87.9%)** |
| **Frame-to-Frame Micro-Stutter (Heavy 3D)** | 4.35 ms | **3.10 ms** | **−28.7% less jitter** |
| **Largest Frame-to-Frame Jump** | 1,021.6 ms | **102.6 ms** | **10× smoother (−90.0%)** |
| **Warm-Start Pipeline Load** | 21.83 s *(83,765 PSOs)* | **15.33 s *(88,688 PSOs)*** | **−29.8% faster** |
| **Peak System RAM (`WorkingSet`)** | 13,032 MiB | **11,768 MiB** | **−1.23 GiB less RAM** |
| **Errors / Dropped Draws / Crashes** | 0 / 0 / 0 | **0 / 0 / 0** | **100% clean** |

**8 GB verification · RTX 3060 Ti, 16 GB RAM, Series S.** In two completed 1080p comparison runs per version before the final sampler and shadow updates, the v0.3.0 candidate created `80/80` hair pipelines (v0.2.1 created `40/80`) and reduced dropped draws per frame from `9–15` to `0`. Time at VRAM pressure stage 4 fell from `63–78%` to `0.00%`. The close-range texture band stayed active for `100%` of each run, up from `10–36%`. Peak process RAM fell by about 500 MiB. Both scored candidate runs recorded zero errors, panics, crashes or drops. Experimental 1440p also passed a separate short test.

---

## Guides & Troubleshooting

| Guide | What It Covers |
|---|---|
| **[Setup, Quick Start & Save Migration](docs/setup-and-quickstart.md)** | Runtime folder layout, NVIDIA shader heap, Series S vs. Series X, laptop GPU selection, save migration |
| **[Troubleshooting, Exit Codes & Crash Offsets](docs/troubleshooting-and-crashes.md)** | Diagnosing exit codes (`0x887A0005`, `0xC0000005`, `0xC0000409`, `0x80000003`) and known crash offsets |
| **[Controls, Mouse & Keyboard, DualSense & Mods](docs/controls-and-input.md)** | Raw Input mouse capture, key bindings ([`controls.example.ini`](docs/controls.example.ini)), DualSense HID, `mods\` loader |
| **[FAQ](docs/faq.md)** | Architecture FAQ, UMA memory, ray tracing, resolution presets, building from source |
| **[CLI & Environment Variables Reference](docs/environment-variables.md)** | Every CLI subcommand and `LARP_*` environment variable |

---

## Technical Details & Engineering Changelog

<details>
<summary><strong>Click to expand: Architecture, D3D12.X / RDNA 2 fixes, compiler passes & verification details</strong></summary>

### Architecture & Upstream Tracking
To keep upstream fixes from `larpcity/larp` cleanly cherry-pickable with minimal merge friction, Legend keeps the internal Rust crate layout (`crates/larp-*`), `LARP_*` environment switches, and `settings.ini` format intact while tracking `upstream/main` on the `upstream-main` branch.

| Subsystem | Implementation |
|---|---|
| **Platforms & GPUs** | Windows 10/11 x64 (NVIDIA Wave32, AMD Radeon Wave64, Intel Arc) & Linux/Proton (`vkd3d-proton`) |
| **Shader Compiler** | Direct RDNA 2 → SM 6.6 DXIL bitcode compiler (`crates/larp-shader`) with scoped cache keys & offline CPU-vs-GPU differential oracle (`rdna2_oracle`) |
| **GPU Backend** | Direct3D 12 (`crates/larp-gpu`) + Agility SDK 1.620.2 + `D3D12MA` |
| **Upscaling & Display** | DLSS, FSR, DittoSR, Frame Generation (Streamline / MVFG / FSR), Reflex, HDR10, Ultrawide |
| **Input & Audio** | Raw Input Mouse & Keyboard, native DualSense / DualShock 4 HID (USB & BT) + haptics, XMA2 & Opus audio |

### `v0.3.2` — Zero DXIL Validator Errors, Streaming-Pause Sync & `settings.ini` Guard
- **Complete DXIL validator compliance (`crates/larp-shader`, `crates/larp-gpu`, `Cache: FULL`):**
  - **Stable DXIL signature declaration order (`emit/container.rs`):** Preserves original declaration order within signature rows instead of re-sorting by column, eliminating **78** DXIL validator errors without altering shader math or signature masks.
  - **Water-shader packed input interpolation (`emit/shader.rs`):** Matches four provably unread packed float inputs across three water pixel shaders to their flat-interpolated siblings, eliminating **3** interpolation errors while keeping all read inputs and disassembly math identical.
  - **Native mesh-shader output linker (`emit/mesh_link.rs`, `pipeline/host.rs`, `shader_cache.rs`, active in-game):** Links the **71** oversized mesh shaders (>32 KiB full output interface) against their paired pixel consumers, pruning only complete generic output fields unread by the pixel shader and extending cache keys with the consumer interface (**241/241** Wave32 & Wave64 variants valid, **312/312** native D3D12 debug-layer pipelines with `0` new errors).
  - **Offline compute/vertex full-interface validation (`emit/bitcode/mesh_compute.rs`):** Adds an offline compute+vertex translation path for standalone corpus validation without a paired pixel shader (**25,765/25,765** DXIL modules validated with `0` errors across Wave32 & Wave64; `6,014,000` bytes GPU readback identical; runtime keeps the native mesh linker active).
- **Streaming-pause & benchmark synchronization (`crates/larp-hle`):**
  - Keeps player-flight synchronization and scripted input playback aligned across short in-engine streaming pauses (`<= 2 s` static-bounds waits) with bounded camera advance (`<= 250 ms`), fixing two boundary edge cases.
  - Isolates extra pause-observer, DirectStorage timing, and frame-history telemetry strictly behind `--features diagnostics` (zero overhead in release builds) and removes redundant timer queries and mutex contention.
- **Foreign & risky `settings.ini` guard (`apps/legend-launcher`, `Cache: NONE`):**
  - Detects foreign `settings.ini` keys from other setups and risky `[untested]` VRAM/texture overrides on `<= 8 GB` GPUs strictly read-only, and offers safe 1-click cleanup backed by a timestamped, byte-for-byte verified backup under `data\backups\` while keeping the game folder strictly read-only.

### `v0.3.1` — AMD RDNA 2/3/4 Stability, Streaming Stutter Fix & Launcher QoL
- **Windows AMD RDNA 2/3/4 crash fixes (`crates/larp-shader`, `crates/larp-gpu`, `Cache: FULL`):**
  - **Pixel descriptor-heap scalarization (`LARP_HEAP_FIRST_LANE`, default ON on native Windows AMD):** Inserts `dx.op.waveReadLaneFirst.i32` ahead of the view-heap clamp on uniform dynamic pixel-shader heap indices, preventing `amdxc64.dll` `0x887A0006` GPU page faults on world entry (e.g. `pixel 59b1ba494f18c894` on RX 6000/7000). Adapted from `iceboerg00/larp-amd` (`5d7f95f`, `9fc9808`) and `larpcity/larp` (`GPL-3.0-or-later`).
  - **RDNA 2 non-uniform compute protection (`LARP_HEAP_NONUNIFORM`, PCI Device ID classification in `amdgen.rs`):** Marks `0x3e28ebd6128bd351` non-uniform on native Windows AMD RDNA 2 (`RX 6000`, with `OPTIONS22` fallback for unknown/integrated IDs) to prevent first-cutscene/damage-effect `amdxc64.dll` page faults.
  - **Native Wave64 shader fixes (`wave64_native` + `uniform_rfl` Case 2B):** Fixes the 4 previously dropped native-Wave64 compute shaders (`b22a16a178976e1b`, `a26a38d61f256901`, `6871d6e4b3ac9a10`, `926c46bab3b86bd6`) and fixes `Lower::fsrc` / `v_fmac_f32` bypassing `self.free_on` in multi-step guarded float chains. Verified offline with `dxil.dll` across all 26,503 GTA 6 shader containers in Wave64 AMD RDNA 2 mode (`2,682/2,682` compute validated, `0` errors).
  - **Sparse geometry ordering & AMD pipeline worker cap:** Orders sparse geometry `UpdateTileMappings` behind pending copy-queue uploads (`LARP_TILES_AFTER_COPIES`, default ON; prevents D3D12 Debug Layer message 1047 on 8–12 GiB cards) and caps default pipeline compiler workers to 8 on native Windows AMD (`larpcity/larp #208`).
- **Windows 10 / non-`GPU_UPLOAD` & streaming stutter fixes (`crates/larp-gpu`):**
  - **Large mip read-buffer burst priming (`mips/read_buffers.rs`):** Background `larp-mip-zero` worker primes up to four 4 MiB buffers within the existing 96 MiB cap (`host_ram_ok()`-guarded), cutting a measured `28.7–31.1 ms` synchronous render-thread streaming hitch down to `0.0272 ms` (`RTX 4080` 1440p DLSS Quality final RC: `37.47 FPS`, `31.02` 1% low, `29.88` 0.1% low, `34.61 ms` worst frame, `0` errors/drops/misses).
  - **Zero-initialized upload buffers & `Held::Run` GPU-write hazard guard:** Removes `CREATE_NOT_ZEROED` from `Host::upload_buffer` for non-`GPU_UPLOAD` / Windows 10 scratch callers, and guards coalesced `Held::Run` batches against inter-batch `Step::GpuWrite` / readback / copyback hazards (`0` unnecessary splits across 165,178 RTX 4080 submissions).
  - **D3D12 & FSR stability:** Eliminates enhanced-barrier `ID 1417` (`SYNC_NONE` on concrete layouts + asymmetric compute globals), preserves per-subresource layouts across AMD FSR's `COMMON` bridge (`T1-B13`), and splits the 65,536-group TrailMap indirect dispatch cleanly at the host limit (`T1-B20`).
- **Vehicle camera, HDD safety & Launcher QoL (`apps/legend-launcher`, `crates/larp-hle`):**
  - Vehicle camera auto-center now defaults to `auto` (controller auto-follows; mouse holds free for 1.5 s) and ships a verified stock `controls.ini` via `tools/release_controls.py`.
  - Adds **HDR10** (with paper-white nits), **Skip Game Intro** (`LARP_SKIP_INTRO=1`), and binary-verified **Disable Depth of Field** (`LARP_DISABLE_DOF=1`) controls to the launcher.
  - Automatically disables the DirectStorage decoded cache store on seek-bound HDD volumes, adds an SSD **Cache Folder Picker** with strict game-folder write protection (including direct-install fallback), and caps shader prewarm memory/stack safely.

### `v0.3.0` — D3D12.X Fidelity, 8 GB Resilience & Launcher UX
- **RDNA 2 Cube-Map Gradient LOD Clamp (`ABI-39`, `crates/larp-shader`):** Preserves explicit LOD clamps on cube-map `image_sample_d_cl` instructions via native `SampleGrad` across **29 Wave64 pixel shaders (248 sites)** — verified `264/960 → 0/960` GPU differential mismatches on RTX 4080, `25,665` untouched shaders byte-identical, `0` new validator findings.
- **Secondary mip bias** (`crates/larp-gpu`, `Cache: NONE`). The host truncates the signed 1.4 value from `CreateSamplerX` word 12 toward zero, limits its magnitude to 31/16, ignores nonfinite reset values and adds it to the primary bias. TAA2U requests −1.5 on Series S and 0 on Series X.
- **Ray-traced shadow replacements** (`Cache: PARTIAL`). Checked against the original ISA, F4 (`4e816e1ef600ddcf`) keeps the groupshared LDS read in bounds at word zero. F2 (`559d9f0184e15fe3`) applies each nested raw SRV load’s own byte offset. Both preserve the RayQuery path.
- **3D Volume Texture Mip Layout (`ABI-17`, `crates/larp-formats`):** Corrected depth-group stride & packed mip tail indexing against AMD PAL (`gfx10addrlib`) — `2,379,278 → 0` wrong payload bytes on real `32³ R8` & `128³ BC5` volumes (`−0.0199 → 0.9989` mip correlation; 4.27M coordinates verified).
- **Dynamic `ANISO_POINT` Sampler Correctness (`ABI-01`, `crates/larp-gpu`):** Fixed `CreateSamplerX` (`XY=2, MaxAnisotropy=1`) filtering 8 real title samplers as point-sampled instead of erroneously bilinear/mip-linear (`0.25/0.75/1.1875/1.5625 → 0/1/0/1` exact GPU readback).
- **Hair-Strand Compute Pipelines (`CS_InterpolateStrands`, `crates/larp-gpu`):** Verified root-SRV binding fallback with shader bounds/alignment/lifetime checks — **`80/80`** hair pipelines created (fixing `40/80` rejections & draw drops on 8 GB GPUs), `36,556/36,556` GPU addresses exact, `0` D3D12 debug-layer messages.
- **8 GB VRAM pressure and pool counters** (`crates/larp-gpu`). The controller distinguishes a rejected budget request from an exhausted arena. The 16 GB check reproduced all 268,800 state transitions. Counter reads are synchronized with the allocator.
- **Multi-GPU Selection & Pre-Flight D3D12 Check (`ABI-26`):** `IDXGIFactory6` high-performance adapter evaluation (`SM 6.6`, Binding Tier 3, WaveSize 32, Mesh Shaders, `SV_Barycentrics`) with clear error reporting instead of silent exit.
- **Launcher UX & HUD (`apps/legend-launcher`, `crates/larp-gpu`)** — The four-tab layout fits at 1280×820. The launcher adds a savegame, settings and controls importer with byte-for-byte backup and restore checks, Tear-Free by default with VRR/FG guidance, RTX 50 3x/4x MFG, native ultrawide and an experimental 1440p override for 8 GB cards (`7.5 GiB ≤ VRAM < 10 GiB`). The medium `F9` HUD shows the dynamic `Legend vX.Y.Z` title bar and a live `drops / misses` integrity row. The alias-pool documentation now gives the correct `12 GiB` threshold.

### `v0.1.0 – v0.2.1` — Anti-Stutter Engine, Memory Resilience & Verified DXIL Optimizer
- **Anti-micro-stutter & copy-queue overhaul:** Off-thread `Hosted::texture()` pre-creation, `SHADER_READ | COPY_SOURCE` mip rest states, 12 MiB FIFO streaming drain pacing, background `Host::sweep()`, 8-shard lock-striped `heapfeed` + single-list sweep-line disjoint `copy_spans`, early DMA overlap, per-queue `CardClock` decoupling (`GRAPHICS` vs. `COMPUTE`), batched `root_uav` allocation, and batched write-watch guard openings.
- **30+ minute RAM/VRAM leak fixes:** Safe `PLACED_TEXTURES` & `Through` idle eviction, `memory.rs ↔ shadow.rs` circular-reference break on idle 4 MiB loose windows, `SEC_RESERVE` physical pages with zeroed slice recycling, WDDM tiered residency priorities on alias-pool heaps, self-healing OOM pool recovery, bounded pipeline-blob writer queue, 8-thread parallel warm-start `DiskIndex`, and 1 s `GetDeviceRemovedReason()` TDR polling.
- **Verified DXIL Optimizer Wave 1 & Wave 2 (`crates/larp-shader`):** Uniform vs. non-uniform `createHandleFromHeap` separation (`amdxc64 #1723`), barrier deduplication (`DEAD`), RTX-50-safe `rawBufferLoad` narrowing (`LOADS`), dominator RawBuffer CSE (`DOM_LOADS`), exact integer range analysis (`INT_RANGE`), select pruning (`GUARDS`), bit-exact `Ubfe`/`Ibfe` & `countbits`/`mbcnt` idioms (`IDIOMS`), conservative `LICM` (excluding quad derivatives `83..=86`), proof-based Wave64 uniform `v_readfirstlane_b32` (`emit/uniform_rfl.rs`), tiled shadow `Ibfe` (51) vs. `Ubfe` (52) soundness fix (`6b22fac`), complete `tbuffer_load_format_d16_*` VGPR packing (`e0d3a88`), and Windows 10 Agility SDK fallback fix (`ed15613`).
- **Cumulative DXIL corpus impact across 26,084 shaders:** `−3.90 MiB` DXIL on NVIDIA Wave32 (`9,894` shaders shrunk; tiled shadow compute shaders `−7.7%` to `−9.1%`), `−3.43 MiB` on AMD Wave64 (`9,806` shaders shrunk), `−126` compute shaders exiting `WAVE_OPS`, `0` new validation errors.

</details>

---

## Building from Source

<details>
<summary><strong>Click to expand: Build instructions & CLI usage</strong></summary>

Requirements: Windows 10/11 x64, Rust (pinned in [`rust-toolchain.toml`](rust-toolchain.toml)), Visual Studio 2022 C++ Build Tools, and Windows 10/11 SDK or Vulkan SDK (`dxc.exe`).

```powershell
cargo test -p larp-shader
cargo test --workspace
cargo build --release -p legend-launcher
```

`cargo build --release -p legend-launcher` produces `target\release\Legend-FAC.exe` and compiles the replacement shaders into `target\shader-replace\`. Supply redistributable SDK runtimes (`D3D12\D3D12Core.dll` from Direct3D 12 Agility SDK 1.620.2, plus `dlss\` and/or `fsr\`) beside the executable.

For direct CLI execution with isolated data/cache folders outside your checkout and game directory:

```powershell
$env:LARP_DATA_DIR  = 'C:\path\to\legend-runtime\data'
$env:LARP_CACHE_DIR = 'C:\path\to\legend-runtime\cache'
$env:LARP_DLSS_PATH = 'C:\path\to\dlss'
$env:LARP_UPSCALER  = 'dlss'
& .\target\release\Legend-FAC.exe run "C:\path\to\game_scarlett_master.exe" --execute --console series-s
```

</details>

---

## Credits, Contributors & License

Legend stands on the work of the upstream projects and community contributors below. Full git history and authorship are preserved in this repository.

### Upstream Foundations
- **[LarpCity (`larp`)](https://git.larpcity.xyz/larpcity/larp)** ([GitHub Mirror](https://github.com/larpcity/larp), forked from `main` @ `a273b2b`, `GPL-3.0-or-later`) — direct upstream base of Legend, including scoped shader cache keys, multi-vendor NVIDIA/AMD/Arc/Linux fixes, hot pipeline residency, and test infrastructure.
- The original `larp` code at commit `1c2a608` is preserved in [LarpCity’s history](https://github.com/larpcity/larp/tree/stock-original) under `GPL-3.0-or-later`.
- **[VIctory](https://github.com/Marvisak/VIctory)** by **Marvisak** and contributors (`GPL-3.0-or-later`) — original Xbox Series compatibility layer foundation.
- **TrustNo1** and contributors (`GPL-3.0-or-later`) contributed DualSense HID, button prompts, `nv-profile`, HDR10, exposure, AMD `amdxc64` fixes, phone audio, direct mouse camera and controller hold support.
- **[`iceboerg00/larp-amd`](https://github.com/iceboerg00/larp-amd)** (`GPL-3.0-or-later`) contributed Windows AMD RDNA 2/3/4 descriptor-heap scalarization, PCI Device ID generation classification (`amdgen.rs`), RDNA 2 non-uniform shader workarounds, and sparse geometry tile-after-copy ordering (`be97eb5`).
- **ivall** and contributors provided a behavioral reference (`GPL-2.0-only`).

### Upstream Community Contributors & Maintainers (via LarpCity)
Huge thanks to all upstream reviewers, developers, and testers whose PRs, debugging, DRED/RGD captures, and hardware testing built the foundation Legend forks from:

- **Core Reviewers, GPU, Shaders, Memory & Stability:** `@vanya890`, `@ZerefDragnee1l`, `@Kal0s-design`, `@weidana678-star`, `@snakeed`, `@erdtreefaithful`, `@yyc160`, `@kadiratesdev`, `@ambrosia-works`, `@Lakanya`, `@smacket-dev`, `@prikhi`, `@SteamEngineAmur`, `@ExzoTikStyle`, `@unluckiestly`, `@mikakod`, `@az1111mb`, `@HolyRoses`, `@DriifterSelf`, `@Logan1h`, `@iws322112`, `@rtho782`, `@kirksw`, `@talfour`, `@Sans0001010`, `@owsware`, `@Bud-Open`, **Mitto** (`drawn-pipelines.txt` hot-PSO residency design).
- **AMD RDNA debugging and live quads** — `@Dyll-Dot`, `@Skilletz-ttv`, `@Spo7ty`, `@iceboerg00`, `@Bov3rs`, `@Zelbrad`, `@StormicK`, `@MrStuffnStuff`.
- **Linux / SteamOS / Proton:** `@cadae`, `@r32601366`.
- **Controls, Input, Ultrawide, UI & Localisation:** `@greedtv92`, `@IndianStalker`, `@Kassadd`, `@860776819`, `@Logard0`, `@Lynat1k`, `@Wraithstalker90`, `@H-Bole`, `@Magn-coder`, `@SheppardX`, `@Omnicrash`, `@compl3xity1337`.
- **Upstream Community Moderators:** **Xinsys** (`Xinsys#6772`) and **NotPecunia** (`9soqko#7988`).

### License
Licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**. See [LICENSE](LICENSE). Any binary distribution must provide equivalent access to the complete corresponding source code under GPLv3 Section 6.
