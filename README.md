# Legend (`Legend[FAC]`)

[![Release: v0.5.0](https://img.shields.io/badge/release-v0.5.0-brightgreen.svg)](https://github.com/fixafail/Legend/releases/tag/v0.5.0)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

**Legend `v0.5.0`** is a portable, all-in-one Xbox Series X|S compatibility layer and launcher (`Legend-FAC.exe`) for Windows x64 (and Linux/Proton), forked from **[LarpCity](https://git.larpcity.xyz/larpcity/larp)** (`larp`, originally derived from **[VIctory](https://github.com/Marvisak/VIctory)**).

> **Legal Notice:** This repository contains **no game files, game code, game assets, saves, caches, or proprietary SDK binaries.** You must supply your own lawfully obtained copy of the title. Legend never modifies your game folder - it treats it as strictly read-only. Legend is an independent project and is not affiliated with or endorsed by the title's developer, publisher, or Microsoft.

---

## What's New in `v0.5.0`

`v0.5.0` (`Cache: FULL` from `v0.4.1`) bundles the full `v0.4.2` stability wave with major shader-accuracy, 4K GPU-efficiency, and launcher improvements:

- **More accurate & faster shaders (`v0.5.0`):** Recovers neighboring quad texture coordinates in divergent compute shaders and after single-exit loops, fixes `med3` negative-zero/subnormal ordering, signed `SCC`, nearest-integer ties, conditional output modifiers, and source-free VOP1/GFX10 `CMPX` decoding, enforces strict floating-point compilation across every DXC replacement variant, and cuts NVIDIA Wave32 overhead in selected mesh and compute programs.
- **Faster 4K rendering (`v0.5.0`):** In paired warm 60-second city runs on an RTX 4080 (Series X, DLSS Quality, RT Local Shadows High, Reflex On, FG/RR Off), `v0.5.0` improved GPU-limited **4K from `30.42` to `31.93 FPS` (`+5.0%`)** and **1440p from `39.58` to `40.79 FPS` (`+3.1%`)** versus the internal `v0.4.2` baseline (with higher 1440p frame-time variance and `0.1% Low` moving from `28.15` to `26.99 FPS`; see full honest numbers below).
- **Pipeline readiness, packed PSO cache & offline warm-up (`v0.5.0`):** Exact quad-mask pipeline scheduling and draw-history sibling prewarming keep masked draws on their matching pipeline. Native Windows NVIDIA users also gain the packed PSO cache (`LARP_PACKFILE_CACHE`) and standalone offline pipeline precompilation (`larp.exe precompile`).
- **Simpler presets & cleaner launcher (`v0.5.0`):** Three clear quick presets - **Legend Balanced**, **Legend Performance** (Series S), and **Legend Quality** (Series X on 16 GB+ cards) - replace overlapping presets while keeping existing profiles readable. Hardware pre-flight checks run off the UI thread so the window never freezes on startup, custom/in-game `settings.ini` values are preserved losslessly, and optional NVIDIA DLSS libraries can be downloaded directly after accepting NVIDIA's license.
- **Benchmark & camera cooperation (`v0.5.0`):** Preserves the title's original camera turn limiter and normal-play watchdog, and automatically yields camera control when a `VIrage` benchmark module is already loaded.

---

## Why Legend?

Legend aims to preserve console rendering and keep frame times steady. The launcher shows which console profile you are using, and the changelog records both measured gains and known trade-offs.

### 1. Steady Frame Pacing, Streaming Resilience & Low Overhead
- **Packed PSO cache & offline NVIDIA warm-up (`v0.5.0`):** Combines packed pipeline storage (`LARP_PACKFILE_CACHE`), priority scheduling for requested pipelines, dense watched-page scans, and queue-pressure-aware zero-span copy uploads.
- **Eliminated 28-31 ms streaming buffer hitches (`v0.3.1` - `v0.4.0`):** Background `larp-mip-zero` priming cuts measured `28.7-31.1 ms` synchronous render-thread mip-buffer bursts down to `0.027 ms` within the existing 96 MiB cap.
- **Dedicated Async Compute & low-stutter upload pipeline:** Checksummed dirty-page buffer uploads, AVX2 texture unpacking, `libdeflate` decompression, lock-striped copy-queue batching, early DMA overlap, off-thread texture pre-creation, and post-startup shader-code unloading.
- **Long-session stability & HDD safety:** Memory-leak fixes, self-healing OOM pool recovery, automatic DirectStorage cache protection on seek-bound HDDs, and a custom SSD Cache Folder Picker.

### 2. Shader Accuracy & Rendering Fixes
Legend works to preserve the title's rendering without hidden quality shortcuts. One known exception on native Windows AMD drivers is the breakable-glass prepass, skipped because of reported driver compiler crashes (glass may look different on those cards).
- **Strict floating-point & RDNA 2 ISA accuracy (`v0.5.0`):** Strict FP across every replacement shader, divergent compute quad-input recovery, exact `med3`/signed-zero/subnormal handling, signed `SCC`, nearest-integer tie rules, and exact cascade-shadow branch rejoins.
- **Lighting, water & GI Ultra fixes (`v0.4.0` - `v0.4.1`):** Eliminated white lighting patches on affected NVIDIA cards (confirmed on RTX 3060 Ti across 332 sites), fixed GI Ultra light probes (`2,370 -> 0` out-of-cell probes at 1440p) and full-resolution GI Ultra water reflections, split oversized 4K/GI Ultra dispatches past D3D12's 65,535-group limit, eliminated thin red night-water edges on 8 GB cards (`102-150 -> 0` red pixels/frame), and kept motion vectors aligned through fast camera turns.
- **Zero DXIL validator errors (`152 -> 0` across the full title corpus):** Fixed DXIL signature declaration order (`78 -> 0`), unread packed water-shader input interpolation (`3 -> 0`), and added an in-game **native mesh-shader output linker** (`71 -> 0`, `241/241` Wave32 & Wave64 valid, `312/312` D3D12 debug-layer pipelines with `0` new errors; `25,765/25,765` offline validated modules).
- **Windows AMD RDNA 2 / 3 / 4 crash fixes (`amdxc64.dll`):** Descriptor-heap scalarization (`LARP_HEAP_FIRST_LANE`), RDNA 2 non-uniform compute protection (`LARP_HEAP_NONUNIFORM`), native Wave64 fixes (`2,682/2,682` compute shaders validated offline), and sparse geometry tile-after-copy ordering (`LARP_TILES_AFTER_COPIES`).
- **Shadows, hair, clouds & texture sharpness:** Fixed tiled shadow bitfields and 64-lights/tile classification (`8,302 -> 0` missing night shadow mappings across `1,185,571` checks), restored all `80/80` hair-strand compute pipelines on 8 GB GPUs, corrected 3D volume texture mip layouts (`2.38M -> 0` corrupted bytes), restored `MipLODBiasSecondary`, fixed `ANISO_POINT` sampler blurring, preserved explicit cube-map LOD clamps across 29 pixel shaders (248 sites), and fixed 16-bit packed typed buffer loads.

### 3. Built & Tested for Both 8 GB and 16+ GB GPUs
Legend is designed and tested for both **8 GB VRAM / 16 GB RAM** systems (Series S profile) and **16+ GB VRAM / 32 GB RAM** systems (Series X profile):
- **Quick presets (`v0.5.0`):** **Legend Balanced** follows your hardware, **Legend Performance** uses Series S with Performance upscaling, and **Legend Quality** uses Series X with high local shadows on 16 GB class cards and above. The launcher displays the active console profile on each card, and legacy saved profiles remain readable until you change them. On cards below 10 GiB, manually forcing `Series X - Original` can exhaust video memory.
- **Verified 8 GB endurance & visuals (`v0.4.0` baseline):** On an RTX 3060 Ti (8 GB VRAM, i7-7700K, 16 GB RAM), an 11.5-minute 19.0 km endurance run completed with `0` crashes, `0` in-play shader compiles, peak VRAM `6,148 / 7,250 MB`, **`500-790 MB` more free system RAM**, `0/24` red night-water edge artifacts, and fully resolved white lighting patches.

### 4. Tear-Free by Default, Modern Display Features & Built-In HUD
- **Tear-Free presentation out of the box** (with an explicit **Allow Tearing (Low Latency / VRR)** toggle for G-SYNC / FreeSync users; Frame Generation launches automatically preserve tearing as required).
- **Upscaling & Display Controls:** Supports DLSS, optional **DLSS Ray Reconstruction** (experimental, off by default on NVIDIA RTX cards), FSR, DittoSR, Frame Generation (including **3x / 4x DLSS Multi-Frame Generation** on RTX 50 Blackwell GPUs with >8 GB VRAM), NVIDIA Reflex, **HDR10 (+ Paper White nits)**, **Skip Game Intro**, optional **Disable Depth of Field**, and native **21:9 / 32:9 Ultrawide**.
- **Built-in `Legend` telemetry HUD (`F9`):** Live FPS, 1% and 0.1% lows, frametime graph, VRAM pools, and `drops / misses` integrity counters across one-line capsule, compact column, and full dashboard modes.
- **Color & LUT tab (`F10`):** Exposure, contrast, shadows, highlights, temperature, tint, sharpening, ten included CC0 `.cube` looks, and custom `.cube` loading, all defaulting cleanly to `0` (original picture).

### 5. Safe Savegame Migration & Foreign `settings.ini` Guard
- **Built-in Importer (`SYSTEM & CACHE` tab):** Safely migrate savegames, `settings.ini`, and `controls.ini` from another setup with file-by-file preview and byte-for-byte verified backups under `data\backups\`.
- **Foreign & Risky `settings.ini` Guard:** Detects leftover foreign keys and risky `[untested]` VRAM/texture overrides on `<= 8 GB` cards strictly read-only, with 1-click backed-up cleanup. Your original game folder is always strictly read-only.

### 6. One Portable Executable - Zero Setup Hassle
- **Single binary (`Legend-FAC.exe`):** Combines the native launcher (with monitor-VSync-locked C64 prestart intro), lossless `settings.ini` editor, SHA-256-verified GitHub auto-updater, and the runtime - no Electron, no WebView2, no background bloat.
- **Smart Multi-GPU Selection & Verified 2 GB NVIDIA Shader Heap:** Runs hardware pre-flight checks off the UI thread, picks your real discrete GPU, and verifies before every launch that the 2 GB NVIDIA shader heap repair is active (preventing `0x887A0005` Device Removed crashes).

---

## Quick Start (3 Steps)

**Updating from `v0.4.1` (or earlier) to `v0.5.0`?** This release is **`Cache: FULL`** - keep your cache folder and allow extra time on the first start while Legend rebuilds the shader cache automatically. The launcher can install the optional NVIDIA DLSS libraries after you accept NVIDIA's license.

1. **Download & Extract** `Legend-FAC-v0.5.0-win64.zip` from **[GitHub Releases](https://github.com/fixafail/Legend/releases/latest)** into its own folder (**outside** your original game folder).
2. **Launch `Legend-FAC.exe`** and point it to your title executable (`game_scarlett_master.exe` - your game folder stays 100% read-only).
   - *(Optional)* Moving from an existing setup? Open **`SYSTEM & CACHE` -> `Import Saves & Settings`** to import saves and controls with automatic byte-verified backup.
   - *(NVIDIA users)* Click **Apply 2 GB Shader Heap** once if prompted.
3. **Click `PLAY`:** On first launch (or after a `Cache: FULL` update), Legend pre-translates shaders once with a live progress bar. Every subsequent launch starts with **0 ms artificial delay**.

### Supported GPUs & Requirements
- **OS:** Windows 10 (22H2) or Windows 11 x64 (Linux/Proton via `vkd3d-proton` also supported)
- **RAM:** 16 GB minimum (32 GB recommended for Series X / 1440p+)
- **GPU (requires DirectX 12 SM 6.6 + hardware `SV_Barycentrics`):**
  - **NVIDIA:** RTX 20 / 30 / 40 / 50 series (8 GB+ VRAM)
  - **AMD:** Radeon RX 6000 / 7000 / 9000 series (8 GB+ VRAM)
  - **Intel:** Arc B-Series (Battlemage, experimental)
  - *(Older GPUs without hardware `SV_Barycentrics` - such as GTX 10-series, RX 5000, and Intel Arc A-Series/Alchemist - are currently not supported and display a clear pre-flight message at startup.)*

---

## Offline Pipeline Warm-Up (Native Windows NVIDIA)

To precompile D3D12 driver pipelines offline after recording your private cache (keep the game closed; the `pipelines` subdirectory must contain `created-pipelines.bin` and `created-shaders.bin`):

```powershell
.\Legend-FAC.exe precompile --cache-dir "D:\LegendBench\cache" --processes 2 --threads 2
```

- The parent verifies device identity, supervises `2-8` local workers (`2-4` threads each), and fails any worker that stalls for 120 seconds. The NVIDIA disk-cache override stays confined to the disposable workers (no driver profile edits).
- Uses the packed PSO cache while keeping existing loose blobs readable (`LARP_PACKFILE_CACHE=0` selects loose blobs, `LARP_CATALOG_MMAP=0` selects copied catalog reads, `LARP_DXCACHE_WS_TRIM=0` disables the one-shot residency pass, `LARP_IN_PLAY_WORKERS` limits background compilation after 120 presents - default `2`, `0` keeps the steady pool).
- Cache storage, root replay, and startup policies adapt selected work from `larp-more-better` `58cf4da` (`GPL-3.0-or-later`); see [CREDITS.md](CREDITS.md).

---

## Verified Measurements (`v0.5.0` & Historical Baselines)

### 1. `v0.5.0` Rendering Comparison (RTX 4080, 4K & 1440p)
> **Test System:** NVIDIA GeForce RTX 4080 16 GB / Intel Core i9-12900K / 32 GB RAM / `series-x` / DLSS Quality / Local RT Shadows High / Reflex On / Frame Generation Off / Ray Reconstruction Off / Warm Shader Cache. Four warm 60-second city runs per build and resolution comparing the `v0.5.0` rendering code against an internal `v0.4.2` baseline.

| Resolution | Internal `v0.4.2` Baseline | `v0.5.0` Release | Delta & Honest Trade-Off Note |
|---|---:|---:|---|
| **4K (`3840x2160`, GPU-limited)** | 30.42 FPS | **31.93 FPS** | **`+5.0%`** average FPS |
| **1440p (`2560x1440`)** | 39.58 FPS | **40.79 FPS** | **`+3.1%`** average FPS; frame times varied more and `0.1% Low` moved from `28.15` to `26.99 FPS` |

*Scope note: These paired runs compare `v0.5.0` against the internal `v0.4.2` baseline rather than directly against public `v0.4.1`. A fresh 1440p pacing pass and updated 8 GB live verification are tracked for the next release wave.*

<details>
<summary><strong>Click to expand: Historical <code>v0.4.0</code> endurance, mirrored city & live 8 GB RTX 3060 Ti verification</strong></summary>

> **16 GB Test System (`v0.4.0`):** NVIDIA GeForce RTX 4080 16 GB / Intel Core i9-12900K / 32 GB RAM / NVIDIA 621.47 / `series-x` / `2560x1440` Borderless / DLSS Quality (1712x960 internal) / Full Textures / RT Local Shadows High / Frame Generation Off / Reflex On / Warm Shader Cache.

#### 11.5-Minute Street-Level Endurance Traverse (`685 s` / `19.0 km` / `5 m` height / `100 km/h`)
Measured across an automated 19.0 km open-world city & road traverse (`~4,324` draws/frame avg, `0` errors, `0` stalls, `0` dropped draws, single 685 s pass per build):

| Build | Frames | Avg FPS | 1% Low | 0.1% Low | P50 | P95 | P99 | Worst Frame | Errors / Drops |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`v0.3.3` baseline (`4198693`)** | 36,396 | 53.13 FPS | 32.34 FPS | 28.80 FPS | 18.54 ms | 26.80 ms | 29.32 ms | 57.34 ms | `0 / 0` |
| **`v0.4.0-rc4` (`89a1762`)** | 38,624 | 56.39 FPS | 34.50 FPS | 31.75 FPS | 17.27 ms | 25.66 ms | 27.93 ms | 51.24 ms | `0 / 0` |
| **`v0.4.0` (`p12` / release)** | **39,932** | **58.30 FPS** (`+9.7%`) | **34.67 FPS** (`+7.2%`) | **30.13 FPS** (`+4.6%`) | **16.61 ms** | **24.88 ms** | **27.25 ms** | **49.45 ms** (`-7.89 ms`) | **`0 / 0`** |

#### Dense City Route (4 Mirrored Runs Each, `1440p` / DLSS Quality / Series X)
Measured in mirrored order on the same dense city route (`0` overlap between `v0.3.3` and `v0.4.0` runs, `0` errors / `0` dropped draws):

| Release | Runs | Avg FPS | 1% Low | 0.1% Low | P95 | P99 | Notes |
|---|---:|---:|---:|---:|---:|---:|---|
| **`v0.3.3` baseline (`4198693`)** | 4x | 37.60 FPS | 28.27 FPS | 23.37 FPS | 30.61 ms | 32.97 ms | Stock `v0.3.3` baseline |
| **`v0.4.0` (`p11`/`p12`)** | 4x | **40.14 FPS** (`+6.8%`) | **30.02 FPS** (`+6.2%`) | **26.16 FPS** (`+11.9%`) | **28.69 ms** | **30.96 ms** | `350-700 MB` less RAM, `3-5 s` faster start |
| **`v0.4.0` release (new HUD + Color/LUT)** | mirrored pairs | **40.41 FPS** (all 0) / **40.36 FPS** (LUT + all sliders) | - | - | - | - | `0` measurable FPS cost vs. pre-HUD `p12` (`39.86-40.39 FPS`), `2,475/2,475` tests passed |

#### Live 8 GB Hardware Verification (`v0.4.0`)
> **8 GB Test System:** NVIDIA GeForce RTX 3060 Ti 8 GB / Intel Core i7-7700K (4C/8T) / 16 GB RAM / NVIDIA 610.88 / `1920x1080` / DLSS Quality.

- **11.5-minute endurance traverse (`685 s`, `19.0 km`):** Completed with `0` crashes, `0` in-play shader compiles, peak VRAM `6,148 / 7,250 MB`, and **`500 to 790 MB` more free system RAM** from minute 4 onward (`1,457 MB` vs. `668 MB` free in minute 11), with no memory leak compared to `rc4`.
- **Visual fixes verified live on 8 GB:** White lighting patches fully resolved (`332` sites fixed across translation & replacements) and thin red night-water edge artifacts eliminated (`102-150 -> 0` red pixels across `24/24` captures).
- **Honest scope note:** Where an old 4-core CPU is the bottleneck (`i7-7700K`), average FPS stayed unchanged while free system RAM improved significantly. The `F9`/`F10` HUD and Color/LUT controls were verified live on the RTX 4080; AMD and Intel GPUs were checked offline via Microsoft's DXIL validator (`25,765/25,765` modules, `0` errors).

</details>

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
| **Shader Compiler** | Direct RDNA 2 -> SM 6.6 DXIL bitcode compiler (`crates/larp-shader`) with scoped cache keys & offline CPU-vs-GPU differential oracle (`rdna2_oracle`) |
| **GPU Backend** | Direct3D 12 (`crates/larp-gpu`) + Agility SDK 1.620.2 + `D3D12MA` |
| **Upscaling & Display** | DLSS, DLSS Ray Reconstruction (experimental), FSR, DittoSR, Frame Generation (Streamline / MVFG / FSR), Reflex, HDR10, Ultrawide |
| **Input & Audio** | Raw Input Mouse & Keyboard, native DualSense / DualShock 4 HID (USB & BT) + haptics, XMA2 & Opus audio |

### `v0.5.0` - Shader accuracy, faster 4K rendering and simpler presets

`Cache: FULL` from `v0.4.1`. The first launch rebuilds the shader cache automatically. This release includes the work from the internal `v0.4.2` builds.

- **Shader compiler** - Legend recovers neighboring texture coordinates in more compute shaders when only part of a group takes a branch (including overwritten inputs after single-exit loops). It also corrects `med3` negative-zero/subnormal ordering, signed `SCC`, nearest-integer tie rounding, conditional output modifiers, and source-free VOP1 / GFX10 `CMPX` decoding, requires strict floating-point compilation across every DXC replacement variant, and reduces work in selected NVIDIA Wave32 mesh and compute programs.
- **Rendering & streaming** - Masked draws wait for their matching pipeline, Legend prewarms observed masked mesh siblings and quad masks ahead of time, scans watched view pages in dense groups, sources zero spans on the copy queue under sustained pressure, retries rejected RT batches with ordered scratch reuse, preserves the title's camera turn limit, and leaves its watchdog to the title during normal play.
- **Launcher** - Balanced, Performance and Quality replace overlapping quick choices. Performance explicitly uses Series S. Existing profiles remain readable. On cards below 10 GiB, choosing `Series X - Original` can exhaust video memory.
- **VIrage** - When the module is already loaded, VIrage owns the camera. Legend leaves its depth-of-field control, benchmark flight and scout unavailable while the other picture controls remain active.
- **Measured limits** - Four warm 60-second city runs per build and resolution on an RTX 4080 compared the `v0.5.0` rendering code with an internal `v0.4.2` baseline. With Series X, DLSS Quality, local RT shadows High, Reflex on, Frame Generation and Ray Reconstruction off, GPU-limited 4K averaged `31.93` vs `30.42 FPS`. At 1440p the average rose from `39.58` to `40.79 FPS`, but frame times varied more and the `0.1%` low fell from `28.15` to `26.99 FPS`. These figures do not measure the change from public `v0.4.1`.

#### Additional changes since `v0.4.1`

- **Launcher (`apps/legend-launcher`):** the hardware check runs on a thread of its own, so the window no longer freezes at the start, and the game only starts once a check has passed. What the game's own menu wrote, and values you set by hand that the launcher cannot show, stay at every save. A preset waiting for DLSS no longer overrides an imported settings file. OptiScaler's proxy files are parked all together or not at all. The log of the run before is never written over, and two launchers never share a temporary file.
- **Stability (`crates/larp-gpu`, `apps/larp`):** the report of a lost graphics device never waits, a ray-reconstruction guide is never rewritten while the card may still read it, NVIDIA driver settings are opened one session at a time, and a mod's library path that cannot be made absolute is refused.
- **Settings (`crates/larp-game`):** ray-traced sun shadows switched in the menu take effect at the next start, as the menu says.
- **Leaner frames (`crates/larp-gpu`):** the card-clock helper threads only run when their log line is asked for, and diagnostics-only bookkeeping is left out of release builds.
- **Logs:** each 5-second window now says which phase of the slowest texture upload took the time, how long threads waited for descriptor locks, and how ended views were let go - for the next round of tuning.

### `v0.4.1` - Ray Reconstruction (Experimental) & Safer Endings
`Cache: PARTIAL` - 15 of 25,765 shaders are new, the rest of the cache stays. Figures: RTX 4080, 2560x1440, GI High, DLSS Quality, unless another card is named.
- **DLSS Ray Reconstruction (`crates/larp-gpu`, experimental, off by default):** a switch in the launcher under Graphics, for NVIDIA RTX cards. Mirrors, metal, wet pavement and water reflect more sharply, with the brightness the game gives its reflections. It cost 10 % FPS over a 32-minute flight (58.0 -> 52.4) and up to 500 MB of video memory. On an RTX 3060 Ti with 8 GB and 16 GB of RAM it ran without a crash, but left as little as 568 MB of RAM free. In shallow water reflections can show hard outlines.
- **NVIDIA's DLSS files from the launcher (`apps/legend-launcher`):** Legend ships none. The launcher says which files your card needs, shows NVIDIA's licence, downloads them from NVIDIA's GitHub once you accept it, and checks their size and SHA-256.
- **Ending and restarting from `F10` (`crates/larp-hle`):** both give the game its time to save before it ends. A restart starts exactly one new game, and only after the old one is gone.
- **Picture (`crates/larp-shader`, `apps/larp`):** motion vectors follow the camera through fast turns, and water reflections traced at full resolution (GI Ultra) are resolved at full resolution too.
- **Stability (`crates/larp-gpu`, `apps/larp`):** Reflex no longer holds up the game where its sleep hangs again and again, a fatal GPU error says how the memory stood, and the log of the run before is kept as `.prev.log`.

### `v0.4.0` - A New HUD, Your Own Colors & a Faster, Truer Picture
`Cache: FULL` - shaders and pipelines are rebuilt once on the first start after the update. All figures: RTX 4080, i9-12900K, unless another card is named.
- **New look for `F9` and `F10` (`crates/larp-gpu`, `crates/larp-hle`):** the performance panel comes as one line, a compact column or a full dashboard. The menu has tabs, preview texts and a pill that says when a change acts; `M` switches back to the classic text panel. **Exit game** is the last row of the first page.
- **Color & LUT (`F10`):** exposure, brightness, contrast, shadows, midtones, highlights, saturation, temperature, tint, sharpening and effect switches act on the game's own picture before its HUD is drawn. Ten CC0 looks come along in `luts`; own `.cube` files can be picked from any folder. Looks can be saved and loaded. Every control rests at **0**, the game's original picture.
- **Picture fixes (`crates/larp-shader`, `crates/larp-gpu`, `shaders/replace`):** white patches of light on some NVIDIA cards are gone (confirmed on an RTX 3060 Ti), GI Ultra's light probes stand where they belong (`2,370 -> 0` outside of their cell), lighting work over D3D12's 65,535-group limit is split, thin red edges on night water are gone on 8 GB cards, and dozens of further corrections bring the shader translation closer to the RDNA 2 hardware.
- **Performance (`crates/larp-gpu`, `crates/larp-formats`, `crates/larp-hle`):** about **+6 % FPS** over `v0.3.3` on the 1440p city route, 350 to 700 MB less RAM in use. Buffer uploads leave out pages the card already has, textures and game data are unpacked with AVX2 and libdeflate.
- **Launcher (`apps/legend-launcher`):** five presets with clear names (**Legend Series X Pro, Series X, Series S, Boost, Max FPS**), a verified NVIDIA heap check before every start, the right state of Windows' hardware scheduling, and a C64 intro in step with the monitor's refresh.

### `v0.3.3` - Fidelity first.
- **Vehicle & depth-edge dark shadow tile fix (`G20`, `shaders/replace/2620618869072a85.compute.hlsl`, `crates/larp-gpu`):**
  - Clean-room HLSL replacement for `CS_RTConstantCostShadowsTileClassificationNormalCones` lifts the original 16-shadow-lights/tile VGPR ceiling to **64 shadow lights/tile** in 8 KiB `groupshared` FP16 weight storage with a bounded 48/tile aggregate queue guard (`LARP_SHADOW_CLASSIFIER_EXT=0` keeps the translated control path).
  - Verified on RTX 4080 across **76 offline GPU dispatches** (`1,102,225 / 1,102,225` identical pairs on `<= 16`-light tiles, `5,925` overflow pairs recovered) and live night captures (**`8,302 -> 0`** missing shadow mappings across **`1,185,571`** checked mappings in 80 frames; `0` new D3D12 errors).
- **Ray-traced shadows, foliage cutouts & GI Ultra fidelity (`G06`-`G10`, `a3be0e2`, `crates/larp-shader`, `crates/larp-gpu`, `crates/larp-hle`, `Cache: FULL`):**
  - **Wave64->Wave32 group-uniform register-retry fix (`a3be0e2`):** Prevents half-wave desynchronization across `GroupMemoryBarrierWithGroupSync` in translated local shadow classification (`1,537,344 / 1,537,344` GPU differential values exact).
  - **Wave-wide classification, scalar-load skips & ballot lanes (`G07`, `35699f9`):** Fixes wave-wide light-list classification and ballot lane ordering (`LARP_EXEC_LOAD_SKIPS`).
  - **Local shadow atlas layout & lamp shadows (`G08`, `29b7cee`):** Fixes the `min(class,3) << 6` vs. `<< 2` shadow-atlas byte layout and lamp shadow weighting (`LARP_SHADOW_ATLAS_LAYOUT`, `LARP_LAMP_SHADOW_FIX`; **325** verified `shader-replace/` files).
  - **Sun-shadow foliage & cutout alpha test (`G09`, `2188da1`, `d1b2ab5`):** Tests cutout alpha and one-sided decals inside ray-traced sun shadow traces with stream-range bounds validation (`LARP_SUN_LEAF_ALPHA`).
  - **GI Ultra reflections, Q3 NaN guard & restart safety (`G10`, `1d9684a`, `2913e33`, `8562474`):** Fixes full-resolution reflection cache/filter layout (`LARP_GI_ULTRA_REFLECT_FIX`), guards Q3 transitions (`LARP_RT_Q3_NAN_GUARD`), and marks `global_illumination_quality` as restart-required (`When::Start`) because the title's minimum GI probe spacing (`DAT_146b4dc88`) latches one-way downward.
  - **Optional NVIDIA cascade FMA split (`G06`, `4fca146`, `d1d863d`):** Preserves default `FMad` rounding while offering explicit opt-in (`LARP_FMA_SPLIT=1`) for `ab5455fc6abb804f` on NVIDIA hosts.
- **Launcher `Fidelity first.` update (`U07`, `apps/legend-launcher`, `Cache: NONE`):**
  - Updated branding (`Legend - Fidelity first.`), first-run auto-preset (`>= 20 GB` VRAM -> `Legend Reference`), verified `rt_local_shadows = high` on `>= 16 GB` in `Legend Reference` (cleanly reset on other presets and guarded on `<= 8 GB`), versioned preset migration (`active_preset_revision`) that updates built-in preset defaults on upgrade without ever touching custom (`active_preset == None`) configs, and a targeted non-blocking warning when native 4K + multiple `ultra` overrides approach the fixed 2,048 MiB render-target pool (`ALIAS_PAGES = 0x8000`).
- **Clear SPDX / `GPL-3.0-or-later` provenance headers (`5877fa3`):** Added standardized SPDX license & attribution headers across all **54** original Legend[FAC] source files.

### `v0.3.2` - Zero DXIL Validator Errors, Streaming-Pause Sync & `settings.ini` Guard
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

### `v0.3.1` - AMD RDNA 2/3/4 Stability, Streaming Stutter Fix & Launcher QoL
- **Windows AMD RDNA 2/3/4 crash fixes (`crates/larp-shader`, `crates/larp-gpu`, `Cache: FULL`):**
  - **Pixel descriptor-heap scalarization (`LARP_HEAP_FIRST_LANE`, default ON on native Windows AMD):** Inserts `dx.op.waveReadLaneFirst.i32` ahead of the view-heap clamp on uniform dynamic pixel-shader heap indices, preventing `amdxc64.dll` `0x887A0006` GPU page faults on world entry (e.g. `pixel 59b1ba494f18c894` on RX 6000/7000). Adapted from `iceboerg00/larp-amd` (`5d7f95f`, `9fc9808`) and `larpcity/larp` (`GPL-3.0-or-later`).
  - **RDNA 2 non-uniform compute protection (`LARP_HEAP_NONUNIFORM`, PCI Device ID classification in `amdgen.rs`):** Marks `0x3e28ebd6128bd351` non-uniform on native Windows AMD RDNA 2 (`RX 6000`, with `OPTIONS22` fallback for unknown/integrated IDs) to prevent first-cutscene/damage-effect `amdxc64.dll` page faults.
  - **Native Wave64 shader fixes (`wave64_native` + `uniform_rfl` Case 2B):** Fixes the 4 previously dropped native-Wave64 compute shaders (`b22a16a178976e1b`, `a26a38d61f256901`, `6871d6e4b3ac9a10`, `926c46bab3b86bd6`) and fixes `Lower::fsrc` / `v_fmac_f32` bypassing `self.free_on` in multi-step guarded float chains. Verified offline with `dxil.dll` across all 26,503 title shader containers in Wave64 AMD RDNA 2 mode (`2,682/2,682` compute validated, `0` errors).
  - **Sparse geometry ordering & AMD pipeline worker cap:** Orders sparse geometry `UpdateTileMappings` behind pending copy-queue uploads (`LARP_TILES_AFTER_COPIES`, default ON; prevents D3D12 Debug Layer message 1047 on 8-12 GiB cards) and caps default pipeline compiler workers to 8 on native Windows AMD (`larpcity/larp #208`).
- **Windows 10 / non-`GPU_UPLOAD` & streaming stutter fixes (`crates/larp-gpu`):**
  - **Large mip read-buffer burst priming (`mips/read_buffers.rs`):** Background `larp-mip-zero` worker primes up to four 4 MiB buffers within the existing 96 MiB cap (`host_ram_ok()`-guarded), cutting a measured `28.7-31.1 ms` synchronous render-thread streaming hitch down to `0.0272 ms` (`RTX 4080` 1440p DLSS Quality final RC: `37.47 FPS`, `31.02` 1% low, `29.88` 0.1% low, `34.61 ms` worst frame, `0` errors/drops/misses).
  - **Zero-initialized upload buffers & `Held::Run` GPU-write hazard guard:** Removes `CREATE_NOT_ZEROED` from `Host::upload_buffer` for non-`GPU_UPLOAD` / Windows 10 scratch callers, and guards coalesced `Held::Run` batches against inter-batch `Step::GpuWrite` / readback / copyback hazards (`0` unnecessary splits across 165,178 RTX 4080 submissions).
  - **D3D12 & FSR stability:** Eliminates enhanced-barrier `ID 1417` (`SYNC_NONE` on concrete layouts + asymmetric compute globals), preserves per-subresource layouts across AMD FSR's `COMMON` bridge (`T1-B13`), and splits the 65,536-group TrailMap indirect dispatch cleanly at the host limit (`T1-B20`).
- **Vehicle camera, HDD safety & Launcher QoL (`apps/legend-launcher`, `crates/larp-hle`):**
  - Vehicle camera auto-center now defaults to `auto` (controller auto-follows; mouse holds free for 1.5 s) and ships a verified stock `controls.ini` via `tools/release_controls.py`.
  - Adds **HDR10** (with paper-white nits), **Skip Game Intro** (`LARP_SKIP_INTRO=1`), and binary-verified **Disable Depth of Field** (`LARP_DISABLE_DOF=1`) controls to the launcher.
  - Automatically disables the DirectStorage decoded cache store on seek-bound HDD volumes, adds an SSD **Cache Folder Picker** with strict game-folder write protection (including direct-install fallback), and caps shader prewarm memory/stack safely.

### `v0.3.0` - D3D12.X Fidelity, 8 GB Resilience & Launcher UX
- **RDNA 2 Cube-Map Gradient LOD Clamp (`ABI-39`, `crates/larp-shader`):** Preserves explicit LOD clamps on cube-map `image_sample_d_cl` instructions via native `SampleGrad` across **29 Wave64 pixel shaders (248 sites)** - verified `264/960 -> 0/960` GPU differential mismatches on RTX 4080, `25,665` untouched shaders byte-identical, `0` new validator findings.
- **Secondary mip bias** (`crates/larp-gpu`, `Cache: NONE`). The host truncates the signed 1.4 value from `CreateSamplerX` word 12 toward zero, limits its magnitude to 31/16, ignores nonfinite reset values and adds it to the primary bias. TAA2U requests `-1.5` on Series S and `0` on Series X.
- **Ray-traced shadow replacements** (`Cache: PARTIAL`). Checked against the original ISA, F4 (`4e816e1ef600ddcf`) keeps the groupshared LDS read in bounds at word zero. F2 (`559d9f0184e15fe3`) applies each nested raw SRV load's own byte offset. Both preserve the RayQuery path.
- **3D Volume Texture Mip Layout (`ABI-17`, `crates/larp-formats`):** Corrected depth-group stride & packed mip tail indexing against AMD PAL (`gfx10addrlib`) - `2,379,278 -> 0` wrong payload bytes on real `32^3 R8` & `128^3 BC5` volumes (`-0.0199 -> 0.9989` mip correlation; 4.27M coordinates verified).
- **Dynamic `ANISO_POINT` Sampler Correctness (`ABI-01`, `crates/larp-gpu`):** Fixed `CreateSamplerX` (`XY=2, MaxAnisotropy=1`) filtering 8 real title samplers as point-sampled instead of erroneously bilinear/mip-linear (`0.25/0.75/1.1875/1.5625 -> 0/1/0/1` exact GPU readback).
- **Hair-Strand Compute Pipelines (`CS_InterpolateStrands`, `crates/larp-gpu`):** Verified root-SRV binding fallback with shader bounds/alignment/lifetime checks - **`80/80`** hair pipelines created (fixing `40/80` rejections & draw drops on 8 GB GPUs), `36,556/36,556` GPU addresses exact, `0` D3D12 debug-layer messages.
- **8 GB VRAM pressure and pool counters** (`crates/larp-gpu`). The controller distinguishes a rejected budget request from an exhausted arena. The 16 GB check reproduced all 268,800 state transitions. Counter reads are synchronized with the allocator.
- **Multi-GPU Selection & Pre-Flight D3D12 Check (`ABI-26`):** `IDXGIFactory6` high-performance adapter evaluation (`SM 6.6`, Binding Tier 3, WaveSize 32, Mesh Shaders, `SV_Barycentrics`) with clear error reporting instead of silent exit.
- **Launcher UX & HUD (`apps/legend-launcher`, `crates/larp-gpu`)** - The four-tab layout fits at 1280x820. The launcher adds a savegame, settings and controls importer with byte-for-byte backup and restore checks, Tear-Free by default with VRR/FG guidance, RTX 50 3x/4x MFG, native ultrawide and an experimental 1440p override for 8 GB cards (`7.5 GiB <= VRAM < 10 GiB`). The medium `F9` HUD shows the dynamic `Legend vX.Y.Z` title bar and a live `drops / misses` integrity row. The alias-pool documentation now gives the correct `12 GiB` threshold.

### `v0.1.0 - v0.2.1` - Anti-Stutter Engine, Memory Resilience & Verified DXIL Optimizer
- **Anti-micro-stutter & copy-queue overhaul:** Off-thread `Hosted::texture()` pre-creation, `SHADER_READ | COPY_SOURCE` mip rest states, 12 MiB FIFO streaming drain pacing, background `Host::sweep()`, 8-shard lock-striped `heapfeed` + single-list sweep-line disjoint `copy_spans`, early DMA overlap, per-queue `CardClock` decoupling (`GRAPHICS` vs. `COMPUTE`), batched `root_uav` allocation, and batched write-watch guard openings.
- **30+ minute RAM/VRAM leak fixes:** Safe `PLACED_TEXTURES` & `Through` idle eviction, `memory.rs <-> shadow.rs` circular-reference break on idle 4 MiB loose windows, `SEC_RESERVE` physical pages with zeroed slice recycling, WDDM tiered residency priorities on alias-pool heaps, self-healing OOM pool recovery, bounded pipeline-blob writer queue, 8-thread parallel warm-start `DiskIndex`, and 1 s `GetDeviceRemovedReason()` TDR polling.
- **Verified DXIL Optimizer Wave 1 & Wave 2 (`crates/larp-shader`):** Uniform vs. non-uniform `createHandleFromHeap` separation (`amdxc64 #1723`), barrier deduplication (`DEAD`), RTX-50-safe `rawBufferLoad` narrowing (`LOADS`), dominator RawBuffer CSE (`DOM_LOADS`), exact integer range analysis (`INT_RANGE`), select pruning (`GUARDS`), bit-exact `Ubfe`/`Ibfe` & `countbits`/`mbcnt` idioms (`IDIOMS`), conservative `LICM` (excluding quad derivatives `83..=86`), proof-based Wave64 uniform `v_readfirstlane_b32` (`emit/uniform_rfl.rs`), tiled shadow `Ibfe` (51) vs. `Ubfe` (52) soundness fix (`6b22fac`), complete `tbuffer_load_format_d16_*` VGPR packing (`e0d3a88`), and Windows 10 Agility SDK fallback fix (`ed15613`).
- **Cumulative DXIL corpus impact across 26,084 shaders:** `-3.90 MiB` DXIL on NVIDIA Wave32 (`9,894` shaders shrunk; tiled shadow compute shaders `-7.7%` to `-9.1%`), `-3.43 MiB` on AMD Wave64 (`9,806` shaders shrunk), `-126` compute shaders exiting `WAVE_OPS`, `0` new validation errors.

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

See [graphics compatibility credits](CREDITS.md) for individual sources and revisions.

Legend stands on the work of the upstream projects and community contributors below. Full git history and authorship are preserved in this repository.

### Upstream Foundations
- **[LarpCity (`larp`)](https://git.larpcity.xyz/larpcity/larp)** ([GitHub Mirror](https://github.com/larpcity/larp), forked from `main` @ `a273b2b`, `GPL-3.0-or-later`) - direct upstream base of Legend, including scoped shader cache keys, multi-vendor NVIDIA/AMD/Arc/Linux fixes, hot pipeline residency, and test infrastructure.
- The original `larp` code at commit `1c2a608` is preserved in [LarpCity's history](https://github.com/larpcity/larp/tree/stock-original) under `GPL-3.0-or-later`.
- **[VIctory](https://github.com/Marvisak/VIctory)** by **Marvisak** and contributors (`GPL-3.0-or-later`) - original Xbox Series compatibility layer foundation.
- **TrustNo1** and contributors (`GPL-3.0-or-later`) contributed DualSense HID, button prompts, `nv-profile`, HDR10, exposure, AMD `amdxc64` fixes, phone audio, direct mouse camera and controller hold support.
- **[`iceboerg00/larp-amd`](https://github.com/iceboerg00/larp-amd)** (`GPL-3.0-or-later`) contributed Windows AMD RDNA 2/3/4 descriptor-heap scalarization, PCI Device ID generation classification (`amdgen.rs`), RDNA 2 non-uniform shader workarounds, and sparse geometry tile-after-copy ordering (`be97eb5`).
- **ivall** and contributors provided a behavioral reference (`GPL-2.0-only`).

### Upstream Community Contributors & Maintainers (via LarpCity)
Huge thanks to all upstream reviewers, developers, and testers whose PRs, debugging, DRED/RGD captures, and hardware testing built the foundation Legend forks from:

- **Core Reviewers, GPU, Shaders, Memory & Stability:** `@vanya890`, `@ZerefDragnee1l`, `@Kal0s-design`, `@weidana678-star`, `@snakeed`, `@erdtreefaithful`, `@yyc160`, `@kadiratesdev`, `@ambrosia-works`, `@Lakanya`, `@smacket-dev`, `@prikhi`, `@SteamEngineAmur`, `@ExzoTikStyle`, `@unluckiestly`, `@mikakod`, `@az1111mb`, `@HolyRoses`, `@DriifterSelf`, `@Logan1h`, `@iws322112`, `@rtho782`, `@kirksw`, `@talfour`, `@Sans0001010`, `@owsware`, `@Bud-Open`, **Mitto** (`drawn-pipelines.txt` hot-PSO residency design).
- **AMD RDNA debugging and live quads** - `@Dyll-Dot`, `@Skilletz-ttv`, `@Spo7ty`, `@iceboerg00`, `@Bov3rs`, `@Zelbrad`, `@StormicK`, `@MrStuffnStuff`.
- **Linux / SteamOS / Proton:** `@cadae`, `@r32601366`.
- **Controls, Input, Ultrawide, UI & Localisation:** `@greedtv92`, `@IndianStalker`, `@Kassadd`, `@860776819`, `@Logard0`, `@Lynat1k`, `@Wraithstalker90`, `@H-Bole`, `@Magn-coder`, `@SheppardX`, `@Omnicrash`, `@compl3xity1337`.
- **Upstream Community Moderators:** **Xinsys** (`Xinsys#6772`) and **NotPecunia** (`9soqko#7988`).

### License
Licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**. See [LICENSE](LICENSE). Any binary distribution must provide equivalent access to the complete corresponding source code under GPLv3 Section 6.
