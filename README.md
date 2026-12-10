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
