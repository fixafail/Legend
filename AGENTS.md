# AGENTS.md — Contributor & AI Agent Rules for **Legend** (`fixafail/Legend`)

Keep work focused, verified, and lightweight. **Legend** is an independent GPL-3.0-or-later fork of `larpcity/larp` (`upstream-main`) focused on verified RDNA 2 → DXIL shader correctness, differential oracle testing, multi-GPU stability (NVIDIA, AMD Radeon, Intel Arc, Linux/Proton), and clean upstream tracking.

All AI agents and contributors must follow these rules before modifying code, creating commits/PRs, or posting reviews.

## 1. Hard Invariants (Never Violate)

### Inherited Upstream Safety & Compatibility Invariants
- **PR #376 PSO blob scoping (`crates/larp-gpu/src/pipeline/blobs.rs`):** Never weaken native Windows per-adapter / per-driver / per-PIX scoping. `legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory` must pass.
- **Platform gating (`CONTRIBUTING.md` Rule 2):** AMD-only and Linux/Wine-only workarounds must be gated behind `is_amd()` / `on_wine()` — never break Windows NVIDIA `main`.
- **No binaries or copyrighted assets:** Never commit `.exe`, `.dll`, `.pdb`, `.zip`, archives, game files/dumps, proprietary SDKs, keys, or trademarked game titles.
- **Pure LF on `linux/*`:** Every `linux/*.sh` and `linux/*.env` file must be pure LF (`0` CR bytes) and pass `bash -n`.
- **Valid `locales/*.json`:** Every locale file must parse as valid UTF-8 JSON (checked in Hygiene CI).
- **Shader cache & source-list discipline (`crates/larp-shader/src/lib.rs`, `tests/sources.rs`):**
  - Classify every change honestly as `Cache: NONE`, `Cache: PARTIAL`, or `Cache: FULL`.
  - Every new Rust source file under `crates/larp-shader/src/` outside `emit/by_hash/*.rs` and `emit/sites/table.rs` must be explicitly registered in `larp_shader::sources()`, `scoped_sources()`, or `aux_sources()` (verified by `crates/larp-shader/tests/sources.rs`) so stale translations are never silently reused.
- **Rust formatting:** Do not run `cargo fmt --all` blindly as a routine check. Inspect `git diff --stat` and `git status --short` after formatting and restore unrelated churn.

### Legend Project Boundaries
- **Strictly read-only external directories:**
  - Original game directories (e.g., `i:\1-gta6xbox\GTA6\`) are **strictly read-only** — never modify, move, or write files inside them.
  - Legacy reference repo (`i:\1-gta6xbox\emulator\` / `fixafail/Legend_old`) is **strictly read-only** reference material — **never** modify it and **never** copy GPL code from Legend back into `emulator`.
- **Upstream cherry-pick compatibility:** Keep internal crate names (`crates/larp-*`), `LARP_*` environment variables, and `settings.ini` schema intact so fixes from `larpcity/larp` can be cleanly cherry-picked. Keep `upstream` push disabled (`upstream` is fetch-only; work lands on `origin` / `fixafail/Legend`).
- **Isolated local runtime & cache paths:** Always run local game/runtime tests with dedicated external directories (`LARP_DATA_DIR`, `LARP_CACHE_DIR`, e.g., `i:\1-gta6xbox\legend-run\`) outside the repository checkout and outside the game folder.
- **No fragile override sprawl or system hacks:** Keep the **86 stock RT replacements** (`shaders/replace/`, DXR `RayQuery`) completely intact — never regress back to emulated BVH walks. Do not add new fragile graphics/foliage shader overrides (`shaders/replace/`) or multiply `emit/by_hash/` whitelists when a general RDNA 2 ISA/analysis fix is feasible. Never introduce OS/registry hacks or undocumented host workarounds.

## 2. Legend Engineering, Performance & Verification Standards
- **Zero-FPS-loss correctness guarantee:**
  - **Offline-only oracles (0% runtime cost):** The RDNA 2 CPU reference oracle, GPU differential oracle, and ISA test matrix run strictly offline inside tests and CI — never in runtime hot paths. Their purpose is to unlock aggressive `opt.rs` and Wave64 optimizations safely without regressions.
  - **Preserve `fast_fp` & 1-op fast paths:** Never disable `fast_fp` globally. ISA edge-case guards (e.g., `v_med3` NaN fallback, FP16 destination halfword preservation, `strict_fp`) may only be emitted where finiteness/dataflow analysis cannot prove the edge case unreachable — the provably safe fast path must remain 1-op.
  - **Keep stock DXR RT replacements intact:** Preserve all 86 stock RT replacements (`shaders/replace/`, DXR `RayQuery`) without regressing to software/emulated BVH walks.
- **Oracle-verified shader work (`crates/larp-shader/`):** ISA semantics, FP16/NaN handling, `d16` packing, `tbuffer` formats, `opt.rs` passes, and generic Wave64/Mesh lowering should be backed by synthetic unit tests and, wherever applicable, RDNA 2 CPU reference oracle + GPU differential oracle checks covering both **wave32 (NVIDIA)** and **wave64 (AMD)** semantics.
- **Mandatory A/B benchmarking against `upstream-main`:** Every shader or GPU change must be verified with A/B measurements (`LARP_CARD_TIMES=1` and/or `larp translate --jobs 8 <path>`) against `upstream-main`. Target is at least LarpCity (`upstream-main`) throughput/FPS, with higher FPS plus improved visual and runtime stability via generic Wave64 demotion and oracle-verified `opt.rs` / CPU / VRAM optimizations (selectively adopted from ecosystem ideas such as VODKA / MiniXS).
- **Local Agility SDK 1.620.2 & SM 6.6 GPU tests:** On Windows 10/11, stage Microsoft-signed Agility SDK 1.620.2 (`D3D12Core.dll`, `d3d12SDKLayers.dll`) under `.gitignore`d `target/debug/deps/D3D12/` (for `larp-shader` GPU unit tests) and `target/release/D3D12/` (for `larp.exe`). Keep Agility loading in test binaries safe with automatic fallback to Windows' inbox runtime when no `D3D12\` folder is present (e.g., Windows 11 CI). Never commit SDK binaries.
- **Standard verification commands:** Run and report honestly what was executed (distinguishing unit/GPU tests from in-game hardware runs):
  - `cargo test --workspace`
  - `cargo test -p larp-shader --features diagnostics`
  - `cargo check --workspace --features diagnostics`
  - `cargo test -p larp-gpu --lib legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory`
  - `cargo build --release -p larp`
- **Selective ecosystem adoption & attribution:** Ideas studied from `larpcity/larp`, sibling forks, or legacy reference code must be cleanly re-engineered, license-compatible (`GPL-3.0-or-later`), properly attributed in `README.md` / commit messages, and verified with tests or benchmarks.

## 3. Opening Pull Requests & Commits ("Should This Land?" Gate)
- **One focused change per commit/PR:** Keep changes cleanly scoped so `git bisect` stays reliable. No mega-PR bundles or speculative refactors.
- **Explicit Non-Goals (will be declined or parked):**
  - **Env-var sprawl:** No new `LARP_*` environment variables or `settings.ini` switches unless there is a concrete plan to either promote the behavior to default or remove the flag.
  - **Game mods / DMCA risk:** Strictly a compatibility layer — no game content mods, copyrighted assets, trademarked icons/logos, or third-party repacks.
  - **Unmeasured micro-optimizations:** Performance changes that add locks, `unsafe`, or complexity require real before/after benchmarks or frame-time p99 measurements.
  - **Blind prompt-driven changes:** Require concrete reproduction steps, synthetic test cases, oracle mismatches, log evidence, or a profiler hotspot on current `main`.
- **State net cost & cache impact:** Note approximate lines added/removed, any new flags or hot-path work, and `Cache: NONE / PARTIAL / FULL`.
- **Before / After evidence for `perf`, `shader`, and `gpu` changes:** Include measured numbers against `upstream-main` (`LARP_CARD_TIMES=1`, `larp translate --jobs 8 <path>` wall time with identical inputs, DXIL byte delta, FPS / frame-time p99, or VRAM/RAM delta). For `larp-shader/`, confirm both **wave32 (NVIDIA)** and **wave64 (AMD)** impact and verify no unintended regression of `fast_fp` / 1-op fast paths. For `larp-gpu/` / RT, check D3D12/Vulkan spec validity (Debug Layer / validation / DRED).
- **Regression test required (code/bugfix changes):** Add a unit or GPU test covering the fixed edge case or invariant (not required for pure `docs/`, `locales/*.json`, or `linux/*.sh` changes).
- **Honest verification:** Only check build/test/hardware boxes actually executed.

## 4. Reviewing Pull Requests (Humans & Review Agents)
- **Step 1 — "Should This Land?" Gate (before line-by-line review):**
  Ask first: *(1) Is there a real reproduction, oracle failure, or profiled hotspot on `main`? (2) Does it add bloat, unnecessary complexity, or env-var sprawl? (3) Could a smaller targeted fix or generic ISA fix do the job? (4) Does it overlap existing work?*
  Explicit verdicts:
  - **`APPROVE`** — Passes both "Should This Land?" and correctness/safety checks (with hardware A/B evidence when required).
  - **`REQUEST-CHANGES`** — Wanted change, needs concrete fixes or missing evidence/tests.
  - **`PARK`** — Potentially useful, but missing proof, superseded, or stale.
  - **`DECLINE`** — Fails the "Should This Land?" gate (non-goal, unmeasured complexity, bloat, env-var sprawl, or duplicate).
- **Verify against exact SHA & real source lines:** Cite `file:line`, explain the exact bug or spec rule, and note if hardware/in-game checks are still pending.
- **Supply-chain & CI safety:** Never approve/run CI on an untrusted fork PR modifying `.github/workflows/`, `**/.cargo/`, `**/build.rs`, `**/Cargo.toml`, or launcher/shell scripts without inspecting every changed line first.

## 5. Upstream Sync (`larpcity/larp`), Releases & Revert-First Policy
- **Tracking `larpcity/larp`:** Fetch `upstream/main` into `upstream-main` and cherry-pick desired fixes cleanly onto `main`, preserving upstream authorship/attribution and clean bisect history.
- **If contributing directly upstream to `larpcity/larp`:** Follow upstream's issue/PR backlog and deduplication rules (`docs/backlog-maintenance.md`, `#2714`, `#2704`, `#4765`, `#4766`, and `gh issue list -R larpcity/larp --state all --search "<keywords>"`; append to matching issues with version/commit, cache state, GPU+driver, OS/Proton, profile, env vars, and `zip-logs` / `LARP_D3D12_DRED=1`).
- **Soak before tagging stable:** Validate release candidates on Windows NVIDIA, Windows AMD, and Linux/Proton before cutting stable tags.
- **Revert first on regressions:** When a merged change causes a confirmed visual, crash, or performance regression, **revert it first** cleanly instead of stacking speculative band-aids.
