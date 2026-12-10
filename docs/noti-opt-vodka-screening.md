# Noti Paket 2: Systematisches `opt.rs`-Screening (`Legend` vs. `VODKA`)

- **Branch:** `noti/opt-vodka-screening` (Basis: `origin/main` @ `945a6d9`)
- **Verglichene Stände:**
  - `Legend` (`origin/main` @ `945a6d9`): `crates/larp-shader/src/emit/bitcode/opt.rs` — **279.262 Bytes / 6.518 Zeilen** (Produktionscode: Z. 1–3522)
  - `VODKA` (`vodka/main` @ `9ce1d88`, rein lesend): `crates/larp-shader/src/emit/bitcode/opt.rs` — **537.820 Bytes / 13.130 Zeilen** (Produktionscode: Z. 1–8042)
  - `crates/larp-shader/src/emit/bitcode/pairs.rs`: byte-identisch (37.451 Bytes)
- **Cache-Auswirkung:** `Cache: NONE` (reiner Analysebericht, keine Codeänderungen)
- **Plattform-Fokus:** Bewertung für **Wave32 (NVIDIA)** und **Wave64 (AMD)**

---

## 1. Pipeline-Überblick

| Pass-Bit | `Legend` (`945a6d9`) | `VODKA` (`9ce1d88`) |
|---|---|---|
| `1` (`DEAD`) | `drop_dead_insts`, `drop_unused_functions`, `drop_unused_tables` | + **`dedup_barriers`** |
| `2` (`FOLD`) | `factor_select_i1`, `simplify`, `retype_float_phis`, `prune`, `simplify_cfg` | `simplify` (+ Integer-/FP-Peepholes), **`simplify_select_trees`**, **`narrow_guarded_selects`**, `prune`, `simplify_cfg`, **`fold_uniform_wave_reads`**, **`collapse_invariant_wave_waterfalls`**, **`fold_simple_diamonds`**, **`contract_non_strict_fmad`**, `merge_linear_blocks` |
| `4` (`REUSE`) | Dominator-GVN (`InstSet`), Phi-CSE | + **`heap_index_kinds`** (AMD-Crash-Guard), **`hoist_loop_invariant`** (LICM), **`hoist_heap_handles`** |
| `8` (`FACTS`) | Branch-Facts (`learn`, `compares`, `or_pairs`) | + `fold_with_facts` |
| `16` (`LOADS`) | Intra-Block Load/Wave-CSE + `coalesce_raw_loads` (`AlignedGranule16`) | Intra-Block Load/Wave-CSE + `coalesce_raw_reads` + **`narrow_raw_loads`** |
| `32` (`FIRST`) | Wave64 `readfirstlane` ohne Vorrunde | Identisch |
| `64` (`FIXED`) | Immutable-Buffer Dominator-CSE | + **`place_descriptors`** (Host-Table + Uniform-Handle Code Motion) |
| `128` (`INT_RANGE`) | *fehlt* | **`simplify_integer`**, `unsigned_max`, `add_cannot_wrap`, `low_bits_zero`, `nonwrapping_max_sum` |
| `1024` (`IDIOMS`) | *fehlt* (nur `retype_float_phis`) | **`bitfield_extract`** (`UBfe`/`IBfe`), `countbits`/`mbcnt`-Faltung, `f16`-Roundtrip (`fast_fp`), **`fold_quad_derivatives`**, `retype_float_joins` |
| `2048` (`GUARDS`) | *fehlt* | **`remove_guarded_selects`** (Demand-Analyse über Dominatorbaum) + zweiter `REUSE|FIXED`-Lauf |
| `4096` (`WIDE`) | in `LOADS` (`coalesce_raw_loads`) | separates `coalesce_raw_loads` + **`rewrite_interval_scan_loops`** |
| `8192` (`DOM_LOADS`) | *fehlt* | **`memory_regions`** + Dominator-SRV-CSE (`raw_srv_key`) |

**Bereits stärker in `Legend` (nicht überschreiben!):**
- `factor_select_i1` (existiert in `VODKA` nicht)
- `coalesce_raw_loads` mit striktem `CoalesceHandle` (`AlignedGranule16`, `known_u32_max <= 0x7fff_ffc0`, `known_align >= 16`)
- `retype_float_phis` (`#3883`) + gezieltes `host_float_bits()` statt globalem `fast_fp`
- Commit `c41a3b2`: `Legend` nutzt bewusst die bitgenaue Integer-F32→F16-Konvertierung statt `legacyF32ToF16`

---

## 2. Pass-für-Pass-Bewertungstabelle

| # | Pass / Feature in `VODKA` | Zeilen (`vodka_opt.rs`) | Komplexität | Geschätzter Gewinn (DXIL / Compile / GPU) | Semantisches Risiko (NaN / `-0` / Aliasing / Barrieren) | Wave32 (NVIDIA) / Wave64 (AMD) | Verdikt |
|---|---|---|---|---|---|---|---|
| 1 | **`heap_index_kinds`** (AMD `amdxc64` Guard) | 4216–4240 (~35 Z.) | Sehr niedrig | 0 % DXIL; verhindert echten AMD-Treiber-Crash (`+0x861b9f`, `#1723`) | **Keins** (trennt nur uniform/non-uniform Heap-Indizes in GVN/Phi-CSE) | W32: neutral / **W64 AMD: kritischer Stabilitätsfix** | **`PORTIEREN (isoliert)`** |
| 2 | **`dedup_barriers`** | 766–834 (~65 Z.) | Sehr niedrig | Mittel–hoch (GPU-Sync-Stalls in Split-Wave64-CS) | **Sehr gering** (stoppt an jeder `Load`/`Store`/`Atomic`/`Effect::Reads|Writes`; Fence-Bitmasken-Subsumption exakt) | **W32: großer Gewinn** (LDS-Split-Barrieren) / W64: kleiner Gewinn | **`PORTIEREN (isoliert)`** |
| 3 | **`INT_RANGE`** (`unsigned_max`, `add_cannot_wrap`, `low_bits_zero`, `simplify_integer`) | 1919–2147 (~230 Z.) | Mittel | **Hoch** (eliminiert Adress-Carry-Checks, Overflow-Guards, redundante `UMin`/`And`-Masken) | **Gering** (rein ganzzahlig; vor Portierung `SLOT_SHIFTS <= 12` & `CONSTANTS_REACH`-Invariante in `Legend` verifizieren) | W32 & W64: beide hoher Gewinn | **`PORTIEREN (isoliert)`** |
| 4 | **`GUARDS` (`remove_guarded_selects`)** | 843–925 (~80 Z.) | Niedrig | **Hoch** (VODKA Sprint 8 zusammen mit Post-Retype: −5,36 % DXIL-Insts; entfernt EXEC-Select-Redundanzen) | **Sehr gering** (Demand-Analyse nur durch per-lane reine Ops; `SDiv`/`UDiv`/`URem` konservativ prüfen) | W32 & W64: weniger VGPR-Druck | **`PORTIEREN (isoliert)`** |
| 5 | **`DOM_LOADS`** (`memory_regions` + `raw_srv_key`) | 3518–3550, 4477–4488 (~50 Z.) | Niedrig | Mittel–hoch (SRV-CSE über `if`-Blöcke ohne dazwischenliegende Writes/Barrieren) | **Gering** (Region bricht an jedem `Effect::Writes`, Barrieren, ungleichen Joins & Loop-Headern → Aliasing-sicher) | W32 & W64: weniger L1/Texture-Loads | **`PORTIEREN (isoliert)`** |
| 6 | **`narrow_raw_loads`** (Trailing-only) | 5889–5947 (~60 Z.) | Sehr niedrig | Mittel (schneidet tote Trailing-Komponenten breiter `rawBufferLoad`s ab → weniger VGPRs) | **Sehr gering** (schiebt Offset **nie** vor — fixt RTX-50-610.x-Bug PR #142; sperrt bei Status-Lane 4 / Non-Extract) | W32 (inkl. RTX 50) & W64: sicherer Gewinn | **`PORTIEREN (isoliert)`** |
| 7 | **`IDIOMS` (nur Integer-Teil)**: `bitfield_extract` (`UBfe`/`IBfe`), `countbits`/`mbcnt`-Faltung | 1614–1688 (~110 Z.) | Niedrig–mittel | Mittel–hoch (2–3 Shift/Mask → 1 HW-`BFE`, kompaktere `v_mbcnt`) | **Sehr gering** (prüft `unsigned_max(offset) <= 31` vor `UBfe`; keine FP-Semantik) | W32 & W64: native `BFE`-Instruktionen | **`PORTIEREN (isoliert)`** |
| 8 | **Exakte Integer-/FP-Identitäten in `simplify()`** (`IMad` 0/1, `UBfe(x<<off)`, `binary.i32` Min/Max, finite `FMax`/`FMin` ohne `±0`) | 2901–3000 (~95 Z.) | Niedrig | Klein–mittel (saubere Konstanten-/Identitätsfaltung) | **Sehr gering** (ohne `fast_fp`-Zweige 100 % bit-exakt inkl. NaN und `±0.0`) | W32 & W64: identisch sicher | **`PORTIEREN (isoliert)`** |
| 9 | **`simplify_select_trees`** (ohne Duplikat zu `factor_select_i1`) | 5584–5760 (~175 Z.) | Mittel | Mittel (bricht verschachtelte `select`-Ketten auf, legt CSE in `merge()` frei) | **Gering** (nur `Select` und Integer `And`/`Or`, keine FP-Ops) | W32 & W64: weniger Select-Bäume | **`PORTIEREN (isoliert)`** |
| 10 | **`hoist_loop_invariant`** (LICM) | 5962–6112 (~150 Z.) | Mittel | **Sehr hoch (GPU-FPS!)** (zieht `cbuffer`, uniforme Handles, Adress-Arithmetik aus RT-/Tile-Loops) | **Mittel** (Spekulation außerhalb `in_header` sorgfältig begrenzen; Registerdruck in großen Loops messen!) | W32 & W64: starker FPS-Hebel, VGPR-Check nötig | **`NUR NACH ORAKEL-GATE`** |
| 11 | **`place_descriptors`** / **`hoist_heap_handles`** | 3834–4006, 7684–7856 (~340 Z. gesamt) | Mittel–hoch | Hoch (dedupliziert `SLOT_TABLES`-/Heap-Handle-Ketten über Zweige/Schleifen) | **Mittel** (beide Passes überlappen stark → konsolidieren; OOB-Bounds-Beweis für `SLOT_TABLES`/`SLOT_STRIDES` + `nonUniform == 0` kritisch) | W32 & W64: hoher Gewinn nach Konsolidierung | **`NUR NACH ORAKEL-GATE`** |
| 12 | **`fold_simple_diamonds`** | 4595–4743 (~150 Z.) | Niedrig–mittel | Klein–mittel (branchless `select` für kleine Table-Lookup-Diamanten `<= 4` Ops) | **Gering** (nur reine Ops ohne Div/Rem; gegen `simplify_cfg` + Treiber-Backend messen) | W32 & W64: weniger Divergenz | **`NUR NACH ORAKEL-GATE`** |
| 13 | **`retype_float_joins`** (Erweiterung zu `Legend`s `retype_float_phis`) | 1792–1915 (~125 Z.) | Mittel | Klein (erfasst zusätzlich gemischte `Phi`+`Select`-Float-Zyklen) | **Gering** (prüfen, ob `select float` auf allen Treibern Bit-Identität für sNaN-Payloads wahrt) | W32 & W64: kleiner Zusatzgewinn | **`NUR NACH ORAKEL-GATE`** |
| 14 | **`fold_quad_derivatives`** | 1704–1787 (~80 Z.) | Niedrig (+ `whole_quad`-Plumbing) | Klein–mittel in Pixel-Shadern mit expliziten Quad-Differenzen | **Mittel** (Helper-Lanes / `discard` / NaN-Kantenverhalten bei `DerivFine` auf Host-GPUs testen) | W32 & W64 (PS) | **`NUR NACH ORAKEL-GATE`** |
| 15 | **`wave_uniform_set` + `fold_uniform_wave_reads`** | 6264–6537 (~275 Z.) | Hoch | Hoch (entfernt `waveReadLaneFirst` & `nonUniformIndex`, inkl. AMD-`getDimensions`-Ausnahme) | **Mittel–hoch** (optimistischer Fixpunkt `uni = true` + komplexe `Phi`-Escape-Region; falsches Clearing von `nonUniformIndex` führt zu GPU-TDR/Bildfehlern; überschneidet sich mit Paket 3 auf IR-Ebene!) | W32 & W64: hohes Risiko bei falscher Uniformität | **`NUR NACH ORAKEL-GATE`** (nach Paket 3 abgleichen!) |
| 16 | **`narrow_guarded_selects`** & **`coalesce_raw_reads`** & **`merge_linear_blocks`** | 6114–6237, 4119–4208, 4748–4795 | Mittel | Redundant zu #4 (`remove_guarded_selects`), `Legend`s `coalesce_raw_loads` und `Legend`s `simplify_cfg` | `coalesce_raw_reads` schwächer abgesichert als `Legend`s `AlignedGranule16`-Coalescer | Keine neuen Vorteile | **`ABLEHNEN`** |
| 17 | **`IDIOMS` F16-Roundtrip (`fast_fp`)**, **`fast_fp`-Peepholes in `simplify()`**, **`contract_non_strict_fmad`** | 162, 1674, 2995–3260, 5766–5876 (~400 Z.) | Hoch | Mittel bei ALU-Shadern | **SEHR HOCH** (bricht 1:1-Bitgleichheit: F16-Quantisierung/Overflow entfällt, `-0.0`/NaN verändert, 2→1 Rundung bei `FMad`; VODKA brauchte `c3fd1d4` für `SV_Position`-Invarianz) | W32 (FFMA) vs. W64 (MAD) divergieren | **`ABLEHNEN`** |
| 18 | **`collapse_invariant_wave_waterfalls`** & **`rewrite_interval_scan_loops`** | 6688–7683 (~995 Z.!) | Extrem hoch | Nur für schmale Muster bzw. einen einzelnen 176-Byte-Shader | **SEHR HOCH**: Waterfall-Collapse erlaubt `Effect::Reads` (gefährlich für non-uniforme Handles!); Interval-Scan ist fest auf **32 Lanes** verdrahtet (bricht auf Wave64 AMD / divergenter Wave) | W32: fragil / **W64 AMD: hochgradig riskant** | **`ABLEHNEN`** |

---

## 3. Empfohlene isolierte Portierungs-Reihenfolge (nach Freigabe)

Jeder Schritt als einzelner, kleiner Commit auf eigenem `noti/...`-Branch mit Unit-Tests, `dxil.dll`-Validierung und Messung auf Wave32 (NVIDIA) + Wave64 (AMD):

1. **Welle 1 — Sofortige Stabilitäts- & „Zero-Risk“-Gewinne (klein, 100 % bit-exakt):**
   - `heap_index_kinds` (AMD `amdxc64`-Crash-Fix `#1723`, ~35 Z.)
   - `dedup_barriers` (~65 Z.)
   - `narrow_raw_loads` (Trailing-only, RTX-50-sicher, ~60 Z.)
   - `DOM_LOADS` (`memory_regions` + Dominator-SRV-CSE, ~50 Z.)
2. **Welle 2 — Starke, rein ganzzahlige / struktur-exakte DXIL-Diät:**
   - `INT_RANGE` (`unsigned_max`, `add_cannot_wrap`, `low_bits_zero`, `simplify_integer`, ~230 Z.)
   - `IDIOMS` (nur Integer-Teil: `UBfe`/`IBfe` + `countbits`/`mbcnt`) + exakte Integer-Identitäten in `simplify()`
   - `remove_guarded_selects` (`GUARDS`, ~80 Z.) + `simplify_select_trees` (abgeglichen mit `factor_select_i1`)
3. **Welle 3 — Erst nach GPU-Bit-Orakel & FPS-/VGPR-Messung:**
   - `hoist_loop_invariant` (LICM) + konsolidiertes `place_descriptors`
   - Abgleich von `fold_uniform_wave_reads` mit Paket 3 (`ir.rs`-Uniformitätsanalyse)
4. **Dauerhaft NICHT übernehmen:**
   - Globales `fast_fp`, F16-Roundtrip-Elimination, `contract_non_strict_fmad`, `collapse_invariant_wave_waterfalls`, `rewrite_interval_scan_loops`, doppelte Passes (`coalesce_raw_reads`, `merge_linear_blocks`, `narrow_guarded_selects`).
