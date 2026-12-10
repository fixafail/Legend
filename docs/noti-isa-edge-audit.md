# Noti Paket 1: RDNA-2-ISA-Randfall-Audit in `larp-shader`

- **Branch:** `noti/isa-edge-tests` (Basis: `origin/main` @ `d75f6cb`)
- **Cache-Auswirkung:** `Cache: NONE` (ausschließlich neuer Integrationstest [`crates/larp-shader/tests/isa_edge_cases.rs`](../crates/larp-shader/tests/isa_edge_cases.rs) und dieser Bericht; `larp_shader::sources()` unverändert)
- **Plattform-Auswirkung:** Geprüft für **Wave32 (NVIDIA)** und **Wave64 (AMD)**; alle erzeugten DXIL-Container per `dxil.dll` validiert.

## Kurzurteil der 5 geprüften ISA-Randfälle

| # | ISA-Randfall | Status in `larp-shader` (`d75f6cb`) | Wave32 (NVIDIA) | Wave64 (AMD) |
|---|---|---|---|---|
| 1 | `v_med3_f32` / `v_med3_f16` mit `NaN` | **Sauber abgedeckt** | Bit-2-Fastpath (`FMin(FMax(v,lo),hi)`) nur bei 2 non-NaN-Konstanten; sonst ganzzahliges `is_nan_f32` + `V_MIN3` | Vollständiger Integer-`is_nan_f32` + `V_MIN3`-Pfad |
| 2 | FP16-Destination-Halfword-Preservation (9 Ops + `v_fma_f16` OPSEL + SDWA) | **Sauber abgedeckt** | `ir.rs` liest Ziel-VGPR implizit; `valu16_op` → `write_half` erhält die unberührte Hälfte | Identisch |
| 3 | Wave64-Small-Group (`<= 32`) & Mesh `v_mbcnt` / `s_cmp_eq_u64` / `s_bcnt1_i32_b64` | **Sauber abgedeckt / sicher abgelehnt** | CS `<= 32`: `exchange_halves` (`small=true`) setzt High-Word auf `0` ohne LDS-Barriere; Mesh: Skalar-`v_mbcnt` nutzt `mesh_thread & 63`, VOPC-Masken sauber abgelehnt (`MaskData::None`) | CS nativ Wave64 (`waveActiveBallot`); Mesh identisch |
| 4 | `d16`-Packing/Unpacking (`DST_SEL`) & `tbuffer_load_format` | **1 echte Lücke (`tbuffer_load_format_d16_*`)** + 2 dokumentierte Shortcuts | **Bug:** `tbuffer_load_format_d16_*` schreibt 32-Bit-Kanal 0 und verwirft Kanal 1+ (Details unten) | Identisch betroffen |
| 5 | `v_mul_legacy_f32` (`0 * ±Inf/NaN == +0.0`) & `v_rcp_f32`-Rundung | **Sauber abgedeckt** | `same_fsrc` prüft `abs`/`neg`; Literal `±0.0` → `+0.0`; Bit-1-Fastpath nur bei beweisbar non-zero-finiten Faktoren (keine Subnormals); `rcp_rounded` für quantisierte `v_rcp_f32` | Identisch (`bit 1 = 0` auf Non-NVIDIA) |

---

## Detailbefunde

### 1. `v_med3_f32` / `v_med3_f16` mit `NaN` (`lower.rs:7690-7721`, `lower.rs:14827`)
- RDNA-2-ISA-Soll: Bei mindestens einem `NaN`-Operanden liefert `V_MED3_F32/F16` das Ergebnis von `V_MIN3(S0, S1, S2)` (das Minimum der endlichen Operanden).
- `larp-shader` nutzt keinen globalen `fast_fp`-Schalter, sondern `host_float_bits()` (Standard `0b111` auf NVIDIA, `0` sonst; Bit 2 = `med3`-2-Konstanten-Clamp).
- **Baseline:** `median = max(min(a,b), min(max(a,b), c))`, `least = min(min(a,b), c)`, ganzzahliges `is_nan_f32` (`(bits & 0x7FFF_FFFF) > 0x7F80_0000`, immun gegen Treiber-Fast-Math-Folding von `fcmp uno`), `select(nan, least, median)`. Greift für beide: `v_med3_f32` und `v_med3_f16`.
- **Fastpath (Bit 2):** Nur für genau 1 dynamischen Operanden `v` und 2 non-NaN-Konstanten `lo <= hi` (`total_cmp`). Emittiert `FMin(FMax(v, lo), hi)`. Für `v = NaN` liefert DXIL `FMax(NaN, lo) = lo`, `FMin(lo, hi) = lo == V_MIN3(NaN, lo, hi)` — bitgleich zur ISA.
- **Testabdeckung:** Neu ergänzt in `isa_edge_cases.rs` (`med3_f32_two_const_fastpath_vs_dynamic_and_nan_baseline`, `med3_f16_emits_valid_dxil_and_preserves_other_halfword`).

### 2. FP16-Destination-Halfword-Preservation (`ir.rs:995-999`, `lower.rs:13422`, `lower.rs:14639-14910`)
- `ir.rs:995-999` fügt jedem VGPR-Schreibvorgang automatisch ein implizites Lesen von `Reg::V(dst)` hinzu.
- `lower.rs:13422` ruft `self.valu16()` **vor** dem großen `match name` auf. Alle 9 Kern-FP16-Ops (`v_add/sub/subrev/mul/max/min/fmac_f16`, `v_cvt_f16_f32`) sowie `v_fma_f16` (OPSEL[3]=0/1) und `v_med3_f16` laufen über `write_half`, das die jeweils unberührte 16-Bit-Hälfte bewahrt (und SDWA `UNUSED_PRESERVE` vs. `UNUSED_PAD` korrekt trennt).
- **Hygiene-Hinweis (kein Bug):** `lower.rs:14029-14039` (`"v_cvt_f16_f32" if v.opsel == 0 => ...`) ist unerreichbarer toter Code, da `valu16()` `"v_cvt_f16_f32"` bereits in Zeile 14735/14778 abfängt.
- **Testabdeckung:** Neu ergänzt in `isa_edge_cases.rs` (`fp16_ops_preserve_untouched_halfword_in_ir_and_dxil`, `fp16_sdwa_preserve_vs_pad_distinguishes_untouched_halfword`).

### 3. Wave64-Small-Group (`<= 32`) & Mesh `v_mbcnt` (`lower.rs:5162, 5378-5382, 7146-7211, 8063-8080, 9323-9339, 10288-10302, 15430-15555`)
- **Compute Wave64 (`group <= 32`):** Auf Wave32-Hosts setzt `exchange = Some((slot, true, all))` das Flag `small = true`; `exchange_halves` gibt `(mine, 0)` ohne LDS-Barriere zurück. `s_cmp_eq_u64 vcc, exec` und `s_bcnt1_i32_b64 vcc` sehen damit im oberen Wort exakt `0` (kein B2-Bug). Auf Wave64-Hosts liefert `waveActiveBallot` nativ `(lo, hi)`.
- **Compute Wave64 (`group = 64`):** `v_mbcnt_lo/hi` mit VOPC-Maske nutzt auf Wave32-Hosts den 64-Bit-LDS-Exchange + `console_lane()`, auf Wave64-Hosts nativ Wave64.
- **Mesh Wave64 (`MaskData::None`):** `lane_index()` berechnet `mesh_thread() & (wave - 1)` (Konsolen-Lane `0..63` auch auf Wave32-NVIDIA), sodass `v_mbcnt` mit Skalarmaske / `-1` korrekt arbeitet. VOPC-Masken in Mesh-`v_mbcnt`, `s_cmp_eq_u64 vcc, exec` und nicht-`uniform_test` `s_bcnt1_i32_b64 vcc` werden durch `mask_ok = false` sauber abgelehnt (`Err(ShaderError::Unsupported)`), statt still falsch zu übersetzen.
- **Testabdeckung:** Neu ergänzt in `isa_edge_cases.rs` (`wave64_small_group_compute_vcc_exec_cmp_and_bcnt_both_hosts`, `wave64_full_group_compute_mbcnt_vopc_mask_both_hosts`, `mesh_wave64_mbcnt_scalar_accepted_and_vopc_masks_safely_refused`).

### 4. `d16`-Packing/Unpacking & `tbuffer_load_format` (`lower.rs:177-220, 11720-11860, 17104, 17136-17153, 17553-17674`)
- **Echte ISA-Lücke #1 (stille Fehlübersetzung): `tbuffer_load_format_d16_{x,xy,xyz,xyzw}`**
  - `gfx10/opcodes.rs:1059-1062` dekodiert MTBUF `0x08..0x0B` (`tbuffer_load_format_d16_{x,xy,xyz,xyzw}`), und `gfx10/fields.rs:769-771` weist korrekt `n = count.div_ceil(2)` Ziel-VGPRs zu (1 VGPR für `_d16_x`/`_d16_xy`, 2 VGPRs für `_d16_xyz`/`_d16_xyzw`).
  - `lower.rs:17104` lässt `tbuffer_load_format_d16_*` passieren (`name.starts_with("tbuffer_load_format_")`).
  - `lower.rs:17136` setzt jedoch `let d16 = name.starts_with("buffer_") && name.contains("_format_d16_");` → **`d16` ist `false`**.
  - `lower.rs:17137` entfernt `"_d16_"` in `plain`, sodass `count = 1..4`.
  - `lower.rs:17553-17568` ruft `format_load(h, off, f, count, raw_in_bounds)` auf (liefert `count` **32-Bit**-Kanäle) und schreibt `Reg::V(reg + k)` für `k in 0..count`: `v[reg]` erhält einen ungepackten 32-Bit-Wert statt gepackter 16-Bit-Hälften `[lo16 | hi16 << 16]`, und Kanal 1 (`Reg::V(reg + 1)` bei `_d16_xy`) existiert nicht in `inst.writes` und wird still verworfen!
  - Im Test `tbuffer_load_format_d16_gap_pinned` nachgewiesen: `tbuffer_load_format_d16_xy` erzeugt derzeit byte-identisches DXIL zu `tbuffer_load_format_x`!
- **Minimalinvasiver Fix-Vorschlag (noch nicht angewendet — erst nach Freigabe, da `Cache: FULL` bei Änderung in `lower.rs`):**
  1. In `lower.rs:17136`: `let d16 = (name.starts_with("buffer_") || name.starts_with("tbuffer_")) && name.contains("_format_d16_");`
  2. Im `if let Some(f) = *format`-Zweig (`lower.rs:17553-17569`): Wenn `d16` gesetzt ist, die von `format_load` gelieferten Kanäle je nach numerischem Format (`Numeric::Uint`/`Sint` → `x & 0xFFFF`, sonst Float → `self.f16_bits(as_float(x), false)`) paarweise (`lo | (hi << 16)`) in `count.div_ceil(2)` VGPRs packen — identisch zu `lower.rs:17625-17662` (oder, falls `tbuffer_load_format_d16_*` im Spielkorpus nicht vorkommt, als Zwischenschritt in Zeile 17104 sauber ablehnen statt still fehlzuübersetzen).
- **Dokumentierte Shortcuts (keine stille Fehlfunktion im Standardfall):**
  - `buffer_load_format_d16_hi_x` / `buffer_store_format_d16_hi_x` werden in `lower.rs:17152` sauber abgelehnt (`Err(name)`).
  - Ungerade `d16`-Loads (`_d16_x`, `_d16_xyz`, auch bei `image_load` `d16`) nullen das unbenutzte obere Halbwort (`lower.rs:16926, 17626`), während GFX10-Hardware die oberen 16 Bits erhält (`GCNSubtarget` GFX10+ D16-Preservation); ein optionaler `write_half`-Merge auf dem letzten ungeraden VGPR würde 100 % GFX10-Treue herstellen.
  - `format_load` (`lower.rs:11716`) nimmt `DST_SEL = (X, Y, Z, W)` (Identitäts-Swizzle) für `tbuffer_load_format_*` an.

### 5. `v_mul_legacy_f32` & `v_rcp_f32`-Rundung (`lower.rs:7446-7548, 7786-7836, 13834-13855`)
- `v_mul_legacy_f32`: `same_fsrc` prüft Operand + `abs`/`neg`/`sdwa` (`v1 * -v1` wird nicht auf `fmul` verkürzt); Literal `±0.0` faltet auf `+0.0`; Bit-1-Fastpath reduziert nur bei beweisbar normalen/non-zero-finiten Faktoren (Subnormals wie `0x0000_0001` bleiben auf dem 2-Compare-Pfad).
- `v_rcp_f32`: Emittiert `rcp_rounded` (0.5-ULP-Korrektur für Exponenten `1..=251`) gezielt nur, wenn `rcp_quantized` innerhalb `RCP_QUANT_DEPTH = 1` Carrier einen Quantisierer (`v_ceil/floor/trunc/rndne/fract_f32`, `v_cvt_*_f32`) findet; `v_rcp_iflag_f32` bleibt bewusst auf schnellem `1/x`.
- **Testabdeckung:** Neu ergänzt in `isa_edge_cases.rs` (`legacy_mul_keeps_zero_guards_and_safe_fastpaths`, `rcp_f32_quantized_triggers_refinement_and_iflag_skips_it`).
