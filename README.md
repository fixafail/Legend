<div align="center">

# `xsx_emulator` · Xbox Series X High-Level Compatibility Layer

**Eigenständiger C++20-Kompatibilitätslayer und RDNA2-zu-DXIL-Shader-Recompiler für _Grand Theft Auto VI_ (`game_scarlett_master.exe`, Xbox Series X Build `1.0.2.1`)**

![Language](https://img.shields.io/badge/C%2B%2B-20%20%2F%20MSVC-00599C?style=flat-square&logo=cplusplus)
![Graphics](https://img.shields.io/badge/Direct3D%2012-Agility%20SDK%201.614.1%20%28SM%206.7%29-107C10?style=flat-square)
![Shaders](https://img.shields.io/badge/Shaders-RDNA2%20%E2%86%92%20SSA--IR%20%E2%86%92%20DXIL-76B900?style=flat-square)
![Status](https://img.shields.io/badge/Status-PKT--25%20%C2%B7%20World%20Bring--Up-D97706?style=flat-square)
![Visibility](https://img.shields.io/badge/Repo-Private%20Research-374151?style=flat-square)

</div>

---

`xsx_emulator` führt die originale x86-64-Konsolen-Executable (`game_scarlett_master.exe`) unverändert in einem kontrollierten Windows-Prozess aus. Sämtliche Xbox-System-, Speicher-, Streaming-, Eingabe-, Audio- und Direct3D-12XS-Schnittstellen werden durch eigene C++20-Shims und Middleware-Replacements bereitgestellt; RDNA2-(`gfx10`)-Konsolenshader werden über einen zweistufigen SSA/CFG-Recompiler in Desktop-DXIL (Shader Model `6.6` Bindless) übersetzt. Ziel ist eine originalgetreue Ausführung ohne Shader- oder Draw-Skipping.

**Dieses Repository enthält keine Spieldateien, keinen Spielcode und keine geschützten Assets.** Der gesamte Spieldaten-Ordner bleibt strikt schreibgeschützt (`VFS-Sandbox`); Laufzeitdaten, Speicherstände und Shader-Caches liegen vollständig getrennt.

---

## Grundlagen & Referenzen

* **Eigenständige C++20/CMake-Clean-Room-Codebasis:** Alle Loader-, Shim-, Memory-, Streaming- und Shader-Recompiler-Komponenten wurden von Grund auf neu in C++20 entwickelt ([CMakeLists.txt](CMakeLists.txt)) und mittels Ghidra-Binäranalyse direkt gegen `game_scarlett_master.exe` verifiziert.
* **Eingebundene Open-Source-Bibliotheken & SDKs:** Microsoft DirectX 12 Agility SDK `1.614.1`, DirectX Shader Compiler (`dxcompiler.dll` / `dxil.dll`), `libdeflate` (`v1.26`) und BCPack-Dekompression (`cmake/BCPack.cmake`).
* **Primärspezifikationen:** AMD RDNA 2 Shader Instruction Set Architecture, Microsoft GDK / Direct3D 12 Spezifikationen (Bindless / Enhanced Barriers / Indirect Drawing).
* **Externe Verhaltens- und Hardware-Referenzen (ohne Code-Übernahme):** Analysen zur RAGE-9-/Konsolen-Hardware-Semantik stützen sich u. a. auf Erkenntnisse rund um [VIctory](https://github.com/Marvisak/VIctory), [fxceless/victory-fork](https://github.com/fxceless/victory-fork) und [XCL](https://github.com/ivall/xcl) als unabhängige Verhaltensreferenzen.

---

## Aktueller Status (27.11.2026)

**Aktuell noch nicht spielbar: Ein vollständiger, im Fenster präsentierter 3D-Weltframe steht noch aus.**

Boot, Kontoauswahl (`PlayerOne`), Einstellungen, lokale Speicherstände sowie die komplette Frontend- und Ladebildschirm-Sequenz laufen stabil bis zum Fade-to-Black unmittelbar vor dem Welteinstieg (`pkt25_m5_world_1795780018105`: `3.038` präsentierte Frames über `178,15 s`, Ø `45,79 ms` über die Ladeartworks). In isolierten Offscreen-Render-Target-Captures während des Welt-Bring-ups wurden erste Terrain-/Palmen-Pixel (`565.707` nicht-schwarze Pixel) sowie Objekt-Meshes (`305.218` Pixel) gezeichnet — noch mit offenen Geometriefehlern und vor Erreichen eines präsentierten Weltbilds.

**Referenz-Testsystem:** Windows 11 x64 · Intel Core i9-12900K · 32 GB RAM · NVIDIA GeForce RTX 4080 (16 GB VRAM) · Windows SDK `10.0.26100.0` · DirectX 12 Agility SDK `1.614.1` (`SM 6.7`, ReBAR `GPU_UPLOAD`, `Wave32`)

| Spielphase | Aktueller Stand |
| :--- | :--- |
| **Boot, EULA, rechtliche Hinweise & Startscreen** | Läuft auf Desktop-D3D12 (Kontoauswahl in `3840×2160` mit warmem Cache bis ~`664–734 PresentX/s`, `0` übersprungene Draws) |
| **Profilwahl (`PlayerOne`), Einstellungen & `XGameSave`** | Läuft persistent mit lokalem `2-GB`-Save-Container (`xgameruntime.dll`) und isolierter Kopie vorhandener Nutzereinstellungen |
| **Ladebildschirme & Charakter-Artworks** | Läuft vollständig durch bis zum Fade-to-Black vor Welteinstieg (`3.038` Frames in `pkt25_m5_world_1795780018105`, Ø `45,79 ms`) |
| **RPF9-/DirectStorage-Streaming (`XCRDAPI.dll`)** | Lädt und dekomprimiert Archive (`libdeflate` + `BCPack`) inkl. Shader-, Mesh- und Texturpaketen parallel |
| **RDNA2-Decoder & Shader-Abdeckung** | `0` Abweichungen gegen `llvm-mc` (`494.291` Insts auf `952` Basis-Shadern); `19.060 / 19.060` statische Welt-Shader (`8aef219`); im Live-Weltlauf `pkt25_m5_world_1795780018105` traten noch `10` Drops in `3` Shadern auf (`--strict`-Sperre aktiv) |
| **Isolierte Welt-Zwischenziele (Terrain / Objekte)** | Erste sichtbare Baumkronen, Palmen und Objekt-Geometrie in Offscreen-Render-Targets nachgewiesen (`565.707` bzw. `305.218` nicht-schwarze Pixel); Geometrie-Verzerrungen noch offen |
| **Offene Spielwelt (3D-Weltframe im Present)** | **Offen (`PKT-25`):** Bricht vor dem ersten Welt-Present mit `DXGI_ERROR_DEVICE_HUNG` (`0x887A0006`, z. B. Compute-`DISPATCH` ohne gebundene `_xsx_root_tables` bei losen `FSPX`-Shadern) bzw. nachgelagertem Title-Watchdog (`+0x23CF683`) ab; hohe `Address-SRV`-Kopierlast (~`884–933 MiB/Submit`) und VRAM-Spitzen (`14,7–15,7 GiB`) sind danach die primären Performance-Blocker |

> [!WARNING]
> **Hardware-, TDR- & Speicherhinweis:** Beim Übergang in die 3D-Welt treten auf echter GPU weiterhin WDDM-TDRs (`DXGI_ERROR_DEVICE_HUNG`) auf, wodurch Windows den Anzeigetreiber kurzzeitig zurücksetzt. Während des Welt-Streamings erreicht der lokale WDDM-Budgetbedarf über `14,7–15,7 GiB` bei entsprechend hohem Windows-Commit.

---

## Subsystem-Matrix

| Subsystem | Modul / DLL | Heute (Verifiziert) | Offen / Fokus (`PKT-25+`) |
| :--- | :--- | :--- | :--- |
| **Loader & Sandbox** | `xsx_launcher.exe`, `xsx_core.dll` | `DEBUG_ONLY_THIS_PROCESS \| CREATE_SUSPENDED`, `.rdata`-IAT-Umleitung, `LoadLibrary*`-Hook, schreibgeschützte VFS-Sandbox, Single-Instance-Guard, DRED-Erhalt unter Watchdog-Abbruch, `Module+0xRVA`-Crash-Symbolizer | Folgefehler nach GPU-Hängen / verbleibende Title-Abort-Pfade (`+0x23CF683`) |
| **Unified Memory & CPU** | `xmem.dll`, `zen_isa_patcher` | `VirtualAlloc2`/`MapViewOfFile3` (`64 KiB` Scatter-Gather), `16+1` Exporte, `MEM_WRITE_WATCH`, `1M`-PFN-Alias-Sharing, In-RAM-`CLZERO`-Patch, `MONITORX`/`MWAITX`-VEH, SSE4a (`INSERTQ`/`EXTRQ`) | Persistent GPU-Backed Heaps (`OpenExistingHeapFromAddress1`) & Reduktion von Full-Range-Scans |
| **Runtime Services** | `xgameruntime.dll` | `QueryApiImpl` COM-Provider + `22` C-Exporte, `XUser` (Series X `PlayerOne`), `XTaskQueue`, `XGameSave` (`2 GB`), Offline-`XStore`-Abschluss | Text-to-Speech / Speech weiter stumm |
| **Netzwerk** | `xsx_http.dll`, `xsx_whp.dll`, `xsx_ws.dll` | Strenge Offline-Isolation (`libHttpClient.GDK`, `WinHTTP`, `WinSock2`) bei Erhalt von lokalem Loopback | – |
| **Streaming & I/O** | `XCRDAPI.dll`, `xsx_decompression` | Xbox-DirectStorage-Nano-COM (`FactoryX1`/`QueueX1`/`FileX`), paralleles `OVERLAPPED`-`.rpf`-I/O, RFC-1950/1951 (`libdeflate`) + `XSXBCPK1`/`BCn` | Streaming-Residenz & Speicherschwellen für hochaufgelöste Weltressourcen |
| **Audio & Input** | `AcpHal.dll`, `xapu.dll`, `chad.dll`, `GameInput.dll` | `< 4 GiB` `ApuHeap`, SHAPE-Kommandoring, `IGameInput`/Device/Reading COM (`@1 GameInputCreate`), `XInput1_4` + Win32 KB/Maus-Mapping | Vollständiger XMA2-Bitstream-Decode (`Xma2Packet` liefert derzeit `0.0f`-Stille) |
| **GPU: D3D12XS Core** | `d3d12_xs.dll`, `xg_xs.dll` | Verschobene `Device11`/`CommandList8`/`Queue`-Vtables, State-Tracked Barriers, `PresentX`-SwapChain, `1M`-Heap-Split, RTV+UAV-Promotion, `gs_6_6`-`RECTLIST` (`3→6`), `gfx10`-`addrlib`-Detiler (`GPU_UPLOAD`), `ID3D12PipelineLibrary1`, `MaxTextureDimension`-Steuerung (`xsx.ini`) | CPU-Submit-Pipeline entkoppeln, breite `Address-SRV`-Vollkopien (`broad=1`) eliminieren, `Levels-on-Demand`-VRAM-Entlastung |
| **Shader-Recompiler** | `xsx_shader` (`gfx10 → DXIL`) | Tabellengetriebener `gfx10`-Decoder (`0` Diffs vs. `llvm-mc`), SSA/CFG-Structurizer (`0` `switch()`), Pro-Lane-`EXEC`, Wave64-auf-Wave32-Brücke, `--strict`-Validierung, GPU-Diff-Oracle (RTX 4080 & WARP) | `_xsx_root_tables`-Verdrahtung für lose `FSPX`-Compute-Shader, 2-stufiger HLSL→DXIL-Cache, strikt gleichförmige Wave64-Barriers; `PKT-26` (Wave-Masken & `> 32 KiB` LDS) |
| **Middleware** | `XboxBvhBuilder.dll`, `amd_fidelityfx_loader_xbox.dll` | `24-B`-Pimpl / `80-B`-`BATCHED_DESC2` → Desktop-DXR 1.1 `BuildRaytracingAccelerationStructure` (`xsx_bvh.dll`); FFX-Upscaler-API mit Spatial/RCAS-Compute-Fallback (`xsx_ffx.dll`) | Echte RDNA2-BVH- zu Hardware-RT-/Inline-`RayQuery`-Übersetzung & natives PC-Upscaling (DLSS / FSR) über die bereits abgefangenen Motion-Vectors |

---

## Entwicklungsverlauf & letzte Meilensteine (`PKT-25`)

* **Laufender Fokus (`PKT-25` · 27.11.2026):**
  * **Root-Cause-Analyse des Welt-TDR (`pkt25_m5_world_1795780018105`):** Nach `3.038` Frames (`178,15 s`) durch die kompletten Ladeartworks hing die RTX 4080 mit `0x887A0006` an DRED Op `#93` (`DISPATCH`). DXIL-Disassembly belegte, dass lose `FSPX`-Compute-Shader (`+0x218`) Deskriptor-Slots per Literal-Handle (`createHandleFromHeap`) statt über gebundene `_xsx_root_tables` adressieren; daneben stehen `dropped_instructions = 0` im Live-Einsatz, konservative Wave64-Barriers und ein 2-stufiger HLSL→DXIL-Shader-Cache im Fokus.
* **Vorherige Commits (`0878266`, `581df65`, `91f0821`):**
  * Korrektur des losen `FSPX`-Compute-Scopes, `PSV0`-Deskriptor-Bindung, `ClearUnorderedAccessView`-Slot-Sync und async `ExecuteIndirect`-Fallback (`0878266`).
  * `1M`-Descriptor-Heap-Split, `RTV+UAV`-Format-Promotion, Folding von Indirect-Counts `> 65535` und `xmem`-PFN-Alias-Sharing (`581df65`).
  * Live-`XboxBvhBuilder`-Runtime (`xsx_bvh.dll`), `_xsx_va_dir`, `_xsx_user_spill`, `DispatchX` und loser `FSPX`-Pfad (`+0x218`) (`91f0821`).
* **Shader-Abdeckung & Raytracing-Resolve (`8aef219`, `9ca5398`):**
  * Erweiterung auf `19.060 / 19.060` Welt-Shader im statischen Korpus (`0` Drops), `V_MUL_HI_I32` und `V_LSHRREV_B16` für Beleuchtungs-/Resolve-Shader inkl. RTX-4080- & WARP-Orakel (`DEC-160`), BVH-Ray-Stub und Float-MRT-Clamp.
* **Erste Welt-Geometrie & Speicheroptimierungen (`DEC-149`–`DEC-159`):**
  * Erste bestätigte Farbpixel im Terrain- (`audit_pkt25_orch_foldedtable_1795690878079`: `565.707` Pixel + `879.134` Tiefenwerte) und Objektpass (`305.218` Pixel), allerdings noch vor einem erfolgreichen Fenster-Present und mit offenen Geometrie-Verzerrungen.
  * Batching der `VirtualQuery`-Scans beim Address-SRV-Staging (Isolationsbenchmark: `87.382 → 11` Abfragen, `25,26–33,89 s → 0,15–0,17 s`) sowie konfigurierbares Texturlimit `[graphics] MaxTextureDimension` in `xsx.ini` (`DEC-153`).

---

## Architektur & Qualitätssicherung

```mermaid
flowchart LR
    Guest["game_scarlett_master.exe<br/>(unveränderte Xbox-Series-X-Binary)"]
    Loader["xsx_launcher + VFS-Sandbox<br/>IAT-Umleitung · VEH · Crash-Symbolizer"]
    Runtime["Plattform-Shims<br/>xmem · xgameruntime · XCRDAPI<br/>GameInput · Audio · Offline-Net"]
    Gfx["D3D12XS-Layer &amp; Middleware<br/>d3d12_xs · xg_xs · addrlib-Detiler<br/>xsx_bvh (DXR 1.1) · xsx_ffx"]
    Recompiler["Shader-Recompiler (xsx_shader)<br/>FSSM/FSPX → gfx10 Decoder → SSA-IR<br/>→ HLSL → DXC/DXIL (SM 6.6 Bindless)"]
    Host["Windows 11 x64 · Direct3D 12 Agility SDK 1.614.1<br/>NVIDIA RTX 4080 (Wave32 · ReBAR GPU_UPLOAD)"]

    Guest --> Loader
    Loader --> Runtime
    Loader --> Gfx
    Gfx --> Recompiler
    Runtime --> Host
    Gfx --> Host
    Recompiler --> Host
```

* **Zero-Shortcut-Prinzip:** Aktive Draws und Compute-Dispatches werden real übersetzt und ausgeführt (`draw_skip = 0`, `topo_approx = 0`) — keine pauschalen Shader-Drops, keine künstlich gekappten Loop-Limits und keine gedroppten Barriers als Crash-Workaround.
* **Verifizierte Test-Suiten (`CTest`, 9 Targets):** `xsx_xmem_unit_test`, `xsx_xgr_unit_test`, `xsx_xcrdapi_unit_test`, `xsx_d3d12_xs_unit_test`, `xsx_shader_unit_test` (inkl. `llvm-mc`-Decoder-Diff, CPU-Interpreter-vs.-RTX-4080-DXIL-Diff & Golden-Image-Pixelorakel), `xsx_middleware_unit_test`, `xsx_audio_input_unit_test`, `xsx_vfs_unit_test`, `xsx_smoke_tests`.

---

## Repository-Struktur & Dokumentation

| Pfad | Inhalt |
| :--- | :--- |
| [src/loader/](src/loader/) | Prozess-Launcher, Debug-/VEH-Loop (`MONITORX`/`MWAITX`), Crash-Symbolizer & Runner |
| [src/common/](src/common/) | VFS-Schreibschutz-Sandbox, PE-Inspektor, Logger, Shared-Memory-Telemetrie, Audio-Engine |
| [src/shader/](src/shader/) | `FSSM`/`FSPX`/`DXBC`-Entpacker, `gfx10`-Decoder, `llvm-mc`-Diff, `SSA-IR`, Wave64-Classifier, HLSL-Emitter, DXC-Compiler, Disk-Cache & `rdna2_interpreter` |
| [src/shims/](src/shims/) | DLL-Shims: `xmem`, `d3d12_xs`, `xg_xs`, `xcrdapi`, `xgameruntime`, `gameinput`, `audio`, `network`, `middleware` |
| [src/tools/](src/tools/) | `xsx_shader_corpus_tool` (Korpus-Analyse, `--strict`, `--llvm-diff`, `--abi-audit`) & Fingerprint-Generator |
| [tests/](tests/) | 9 CTest-Suiten inkl. GPU-Pixel-, Binding-, DirectStorage-, XMem- & Shader-Diff-Orakeln |
| [docs/REGISTER.md](docs/REGISTER.md) | Zentrales Projektregister aller Pakete (`PKT-00`–`PKT-25`), Entscheidungen (`DEC-001`–`DEC-160+`) & Exporte |
| [docs/STATUS.md](docs/STATUS.md) | Historische Kennzahlen, Workaround-Zähler & Phasenfortschritt (`Phase A`–`H`) |
| [docs/pakete/](docs/pakete/) | Spezifikationen und Abhängigkeits-Roadmap ([Roadmap](docs/pakete/paket-uebersicht-roadmap.md) · [PKT-25](docs/pakete/paket-25-weltressourcen.md)) |
| [docs/audits/](docs/audits/) | Technische Audits inkl. Messprotokollen ([AUD-23](docs/audits/audit-paket-23.md) · [AUD-24](docs/audits/audit-paket-24.md) · [AUD-25](docs/audits/audit-paket-25.md)) |
| [AGENTS.md](AGENTS.md) | Verbindliche Governance-, Dokumentations-, Ghidra-MCP- und Audit-Regeln |
