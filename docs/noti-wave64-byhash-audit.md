# Noti Paket 3: `emit/by_hash/`-Inventur & Generische Wave64-Uniform-`v_readfirstlane_b32`-Analyse

- **Branch:** `noti/wave64-byhash-audit` (Basis: `origin/main` @ `945a6d9`)
- **Cache-Auswirkung:** `Cache: NONE` (reiner Analyse- und Entwurfsbericht, keine Codeänderungen)
- **Plattform-Fokus:** **Wave32 (NVIDIA)** (Abbau von 2–4-Barrieren-LDS-Exchanges und `by_hash`-Gates) und **Wave64 (AMD)** (Abbau überflüssiger `waveReadLaneFirst`-Aufrufe, volle ISA-Korrektheit)

---

## Teil 1: Vollständige Inventur aller 17 Dateien unter `crates/larp-shader/src/emit/by_hash/`

Alle 17 Dateien sind reine Daten-Tabellen (`// The entries of ...`), die über [`crates/larp-shader/src/emit/by_hash.rs`](../crates/larp-shader/src/emit/by_hash.rs) eingebunden und pro Shader über `emit::rules_for` in den Cache-Key gehasht werden (nicht in `larp_shader::sources()`).

| # | Datei | Größe | Einträge / Hashes | Was die Datei tut | Kategorie / Workaround für fehlende generische Analyse? |
|---|---|---:|---:|---|---|
| 1 | `alike.rs` | 1.568 B | 3 Hashes | Schaltet `emit/alike.rs` (Greatest-Fixpoint-Uniformitätsanalyse für `v_readfirstlane` + Wave-wide-Branches) für 3 CS frei (u. a. `CS_IrradianceCache_IntegrateIrradianceSH`). | **JA — direkter Wave64-Uniformitäts-Workaround** (generische Analyse existiert bereits, ist nur per Hash gegated). |
| 2 | `whole.rs` | 21.660 B | 34 Hashes (`LanePairs`: 11, `WaveWide`: 9, `WaveWideMade`: 7, `ConsoleBranches`: 6, `LocalWaves`: 1) | Erzwingt auf Wave32-Hosts die konkrete Wave64-Emulationsform vor den generischen Retries. | **JA — zentraler Wave64-Workaround** (`WaveWideMade` = 7 und `ConsoleBranches` = 6 kompensieren direkt fehlende standardmäßig aktive Uniform-`v_readfirstlane`-Analyse; `WaveWide`/`LanePairs` kompensieren fehlende automatische Tile-/Wave-Formwahl). |
| 3 | `stripped_gone.rs` | 8.361 B | 57 Hashes | Aktiviert `gone`-Wächter-Flags bei gestrippten `s_cbranch_execz`-Early-Outs, damit leere Waves hinter entfernten Early-Outs keine Skalar-Loads/Loops bis zum Limit durchlaufen. | **JA — Wave64-Emulations-Workaround** (nur nötig, wenn Stripping für Wave64-Barrieren greift; generisch über `gone`-Erkennung abbaubar). |
| 4 | `idle_lds_reads.rs` | 4.116 B | 29 Hashes | Erlaubt `with_idle_lds_reads` (inaktive Lanes nach gestrippten Skips dürfen `ds_read` sicher ausführen). `by_hash.rs:251` bestätigt: *"only so that the other programs' translations stay as they are"*. | **JA — Wave64-Stripping-/Cache-Gate** (eigentlich generische Eigenschaft aller gestrippten LDS-Programme). |
| 5 | `batched_lane_reads.rs` | 467 B | 1 Hash (`0a5d4f9047b3dce4`) | Bündelt 27 `v_readlane_b32`-Aufrufe in einem Block zu 2 statt 54 Barrieren (`batch_slots`). | **JA — generische Wave64-Optimierung, nur per Hash gegated.** |
| 6 | `half_wave_lds.rs` | 1.308 B | 1 Hash (`0a5d4f9047b3dce4`) | Aktiviert Half-Lane-`lds_meetings` (SH-Reduktionen mit `lane < 32` bleiben in der unteren Host-Wave, keine Intra-Round-Barrieren). | **JA — generische Wave64-LDS-Analyse, nur per Hash gegated.** |
| 7 | `own_barriers.rs` | 7.557 B | 4 Hashes | Multi-Wave-CS mit LDS-Cap (`lds_dwords`) und `local_waves`: LDS zwischen `s_barrier`s wird nur atomar oder 1-lane-lokal genutzt (keine Split-Barrieren). | **TEILWEISE** (Atomic-Only-LDS-Phasen sind generisch beweisbar; die exakte `lds_dwords`-Obergrenze bleibt teils shaderspezifisch). |
| 8 | `rules.rs` | 9.810 B | 11 Code-Hashes (1× `swizzle_exec`, 16× `Unread`) | `swizzle_exec`: maskiert `ds_swizzle_b32`-Quellen außerhalb `EXEC` mit 0; `Unread`: markiert tote Phi-Eingangskanten in `live_edges`. | **TEILWEISE** (`Unread` kompensiert fehlende Pfad-Korrelations-/Dead-Edge-Analyse; `swizzle_exec` ist ein gezieltes EXEC-Semantik-Flag). |
| 9 | `chosen_samplers.rs` | 4.202 B | 40 Hashes | Erlaubt zwei konstante immediate Sampler, die über einen Skalar-Branch gejoint werden (`Lower::chosen_samplers`: beide samplen + `select`). | **NEIN (kein Wave64-Thema)** — generische Sampler-Phi-Analyse, nur aus Cache-Konservativität per Hash gegated. |
| 10 | `ordered_views.rs` | 1.622 B | 10 Hashes (`PS_PedTexturedCutOutTint_Zero`) | Deklariert UAVs als Rasterizer-Ordered Views (ROV) für POPS-Pixel-Shader. | **NEIN (kein Wave64-Thema)** — generisch aus `s_sendmsg(ORDERED_PS_DONE)` + `glc`-Image-Zugriffen ableitbar. |
| 11 | `counted_views.rs` | 765 B | 1 Hash (`CS_MinTimestepReduce`) | Ermöglicht Lesen von V#-`dword 2` (`NUM_RECORDS`) über `size / stride` bei Views ohne sonstigen Speicherzugriff. | **NEIN (kein Wave64-Thema)** — generische `descriptor_data`-Regel, nur per Hash gegated. |
| 12 | `bounded_scalar_reads.rs` | 1.012 B | 2 Hashes (Mirror-Makeup-Blur) | Erzwingt `slot_views` (exakte View-Bounds statt `BYTES_IN_HEAP`) für dynamisch indizierte `s_buffer_load_dword*`, weil der Titel bewusst hinter das View-Ende liest (`#3259`). | **NEIN — berechtigter Titel-Edge-Case** (oder generisch nur für dynamische `s_buffer_load` mit Performance-Abwägung). |
| 13 | `code.rs` | 45.385 B | 26 Einträge (23× `every_host: true`, 3× `every_host: false`) | Konkrete GFX10-Bytecode-Patches vor dem Decode (10× POPS-Wait-Patch, 2× `CS_DefragHeap` Scan, `CalcChunkOffsets` 1D-Mesh-Dispatch, Fog-Tile-Bounds-Check usw.). | **NEIN — überwiegend echte Titel-/Hardware-Patches** (Ausnahme: 3× `every_host: false`, u. a. `defrag_scan`, sind Wave32-Workarounds). |
| 14 | `defrag_scan.rs` | 4.693 B | 0 Hashes (eingebunden in `code.rs`) | Serieller Ersatz-Maschinencode für den Wave64-Scan in `CS_DefragHeap_ComputeRelocations` (`every_host: false`). | **Echter Wave32-Spezialpatch** (2 divergierende Wave64-Schleifen mit gemeinsamem LDS, nicht generisch barrierisierbar). |
| 15 | `fog_tile_bounds.rs` | 330 B | 0 Hashes (eingebunden in `code.rs`) | 3-Instruktions-Bounds-Check (`x < width && y < height`) vor Fog-Tile-Append. | **NEIN — echter Titel-Guard-Patch.** |
| 16 | `exchanged_adds.rs` | 1.412 B | 1 Hash (`CS_BeginUpdate`) | Ersetzt `atomicrmw add` auf negiertem LDS-Operanden durch CAS-Loop wegen NVIDIA-D3D12-Treiber-Refusal (`0x8007000E`). | **NEIN — echter NVIDIA-Treiber-Workaround** (sollte in `by_hash/` oder als gezielter Treiber-Guard bleiben). |
| 17 | `rounded_point_samples.rs` | 956 B | 1 Hash (`CS_MinMaxGenerateMipMaps`) | Verschiebt Point-Sample-Koordinaten um `+1/512` Texel für non-POT Shadow-Atlas (1280/1536) wegen Konsolen- vs. NVIDIA-Rundungsdifferenz. | **NEIN — echter Hardware-Sampler-Rounding-Fix.** |

**Fazit Inventur:**
- **8 von 17 Dateien** (`alike.rs`, `whole.rs`, `stripped_gone.rs`, `idle_lds_reads.rs`, `batched_lane_reads.rs`, `half_wave_lds.rs`, `own_barriers.rs`, `rules.rs`) — insgesamt **139 Hash-Einträge** — sind ganz oder überwiegend Workarounds bzw. Hash-Gates für fehlende generische Wave64-/Uniformitäts-/LDS-Analysen.
- **3 weitere Dateien** (`chosen_samplers.rs`, `ordered_views.rs`, `counted_views.rs`, 51 Hashes) sind generische Front-End-Analysen, die nur aus Cache-Konservativität per Hash gegated sind.
- **6 Dateien** (`code.rs`, `defrag_scan.rs`, `fog_tile_bounds.rs`, `exchanged_adds.rs`, `rounded_point_samples.rs`, `bounded_scalar_reads.rs`) sind legitime Titel-/Treiber-/Hardware-Einzelpatches und sollten bewusst erhalten bleiben.

---

## Teil 2: Konkreter Rust-Umsetzungsentwurf — Beweisbasierte Wave64-Uniform-`v_readfirstlane_b32`-Analyse

### Ausgangslage in `larp-shader` (`945a6d9`)
Aktuell existieren vier getrennte Pfade rund um `v_readfirstlane_b32` in [`crates/larp-shader/src/emit/lower.rs`](../crates/larp-shader/src/emit/lower.rs) (Z. 14231–14360):
1. `res.waterfall.reads` (Z. 14231): Descriptor-Waterfall → eigenes Lane.
2. `own_bits.alike` (Z. 14241): Wave-OR-Schleifenbits → eigenes Lane.
3. `made_of` (`lower::scalar_made`, Z. 3554, nur bei `Rule::ConsoleBranches`) & `scalars` (`emit/made.rs`, Z. 316, nur bei `Rule::WaveWideMade` / `MADE.get()`).
4. `alike` (`emit/alike.rs`, nur bei `by_hash::ALIKE`, 3 Hashes) vs. minimales `lane_uniform`.

Für **alle übrigen Wave64-Compute-Programme (`group > 32`) auf Wave32 (NVIDIA)** fällt ein reguläres `v_readfirstlane_b32` (das z. B. skalare Float-Arithmetik wie `v_rcp_f32`/`v_add_f32`/`v_cvt_f32_u32` zurück in SGPRs holt) in den teuren 2–4-Barrieren-LDS-Exchange (`exchange_halves_pair` / `exchange_halves`, Z. 14308–14360) — und zwingt oft den **gesamten Shader** überhaupt erst in die `exchange`-Brücke (`lower.rs:5066`, `crosses`), selbst wenn gar keine echte Cross-Half-Operation vorliegt!

Analog zu unserem bewährten C++-Clean-Room-Commit `8a17255` (`Demote proven wave64-uniform v_readfirstlane_b32 from Class C bridge`) entwerfen wir eine **strikt pessimistische, beweisbasierte Analyse** direkt auf `larp-shader`s SSA-IR (`ir::Program` + `structure::Structured`).

---

### Architektur: Neues Scoped-Modul `crates/larp-shader/src/emit/uniform_rfl.rs`

- **Cache-Disziplin:** Als `SCOPED_UNIFORM_RFL` in `larp_shader::scoped_sources()` registrieren (in `lib.rs`, `tests/sources.rs` und `emit::rules_for` nur für Wave64-Compute-Shader mit mindestens einem `v_readfirstlane_b32` gehasht → **`Cache: PARTIAL`**; alle PS/VS/MS und alle Wave32-CS behalten ihren Cache-Key unverändert!).
- **Keine globalen `fast_fp`-Kompromisse, kein neues `LARP_*`-Env-Var.**

#### Datenstrukturen
```rust
/// Proven wave64-uniform VGPR definitions and `v_readfirstlane_b32` sites
/// that need neither an LDS half-wave exchange (wave32 hosts) nor a
/// `dx.op.waveReadLaneFirst` call (wave64 hosts).
#[derive(Debug, Default)]
pub(super) struct UniformRfl {
    /// `(block, inst)` of `v_readfirstlane_b32` instructions whose source VGPR
    /// is proven wave64-uniform across all active lanes AND cannot expose an
    /// inactive lane's stale value (including `EXEC == 0` -> lane 0).
    pub demoted: HashSet<(usize, usize)>,
    /// Subset of `demoted` whose source expression must be evaluated unguarded
    /// from uniform scalars (when `st.guards[b][i]` is `Some` and non-empty
    /// EXEC is not proven via a dominating `st.wide` `wave_any` branch).
    pub free_values: HashSet<Value>,
}
```

#### Phase 1 — Pessimistischer Fixpunkt für Wave64-Uniformität (auf `ir::Program` + `structure::Structured`)

Im Gegensatz zu optimistischen Analysen (die bei Zyklen oder fehlenden Regeln still unsicher werden können) startet unsere Analyse **pessimistisch** (`uniform = ∅`) und fügt einen Wert `v` nur dann hinzu, wenn seine gesamte Herkunft lückenlos bewiesen ist:

1. **Basis-Seeds (vor Block 0):**
   - `Operand::Literal(_)` und `Operand::Const(c)` (außer `251` VCCZ, `252` EXECZ, `254` LDS_DIRECT; `253` SCC nur wenn aktuelles `Reg::Scc` uniform ist).
   - Programm-Eingabe-SGPRs aus `NativeProgram::layout` (`Constants`, `Table`, `RootCbv`, `RootSrv`, `RootUav`, `ResourceHeap`, `SamplerHeap`) sowie Workgroup-ID-SGPRs (`io::Input::GroupId`).
   - **Ausdrücklich NICHT uniform:** Alle Eingabe-VGPRs (`v0..v2` Thread-IDs), alle Lane-Masken (`st.masks.contains_key(&v) || st.highs.contains_key(&v)`), alle `res.waterfall.reads` und `own_bits.totals` (per-host-wave).

2. **Transferfunktionen je Instruktion `(b, i)` in RPO:**
   Jeder als uniform markierte VGPR-Wert trägt zusätzlich seinen **Definitions-Guard** `def_guard: Option<Bool>` (`st.guards[b][i]`), damit später exakt geprüft werden kann, ob alle lesenden Lanes den Schreibvorgang durchlaufen haben.
   - **SALU (`Fields::Sop`)**:
     - Kein Lesen/Schreiben von `EXEC`/`VCC`/Lane-Masken, kein `s_memtime`/`s_memrealtime`.
     - Alle gelesenen SGPRs (und `SCC` bei `s_cselect`/`s_cmov`/`s_addc`/`s_subb`) sind `Uniform`.
     - Ergebnis-SGPRs (und ggf. `SCC`) werden `Uniform`.
   - **SMEM (`Fields::Smem`, `s_load_*` / `s_buffer_load_*`)**:
     - Basis-Deskriptor und `soffset` sind `Uniform`.
     - Ergebnis-SGPRs werden `Uniform` (auf RDNA2 liefert SMEM ohnehin einen Skalar für die gesamte Wave).
   - **Reine deterministische 32-Bit-VALU (`Fields::Valu`)**:
     - Exakte Whitelist (analog `IsPureDeterministic32BitValu` in `8a17255` + `PLAIN` in `lower.rs:3555`): `v_mov_b32`, 32-Bit-Float-/Int-/Bit-Ops (`v_add/sub/mul/mul_legacy/fma/fmac/mad/mad_legacy/min/max/min3/max3/med3/rcp/rsq/sqrt/floor/ceil/trunc/rndne/fract/sin/cos/log/exp/cvt_*_f32`, `v_*_u32/i32/b32`).
     - **Harte Ausschlüsse:**
       - `v.dpp.is_some() || v.sdwa.is_some()` (Cross-Lane / Sub-Dword-Merge),
       - `made::partial(name)` (16-Bit/8-Bit-Teilwrites wie `v_add_f16` behalten das andere Halbwort → **darf NICHT uniform sein**, da das alte Halbwort lane-spezifisch sein kann!),
       - Cross-Lane-/Masken-Ops (`v_mbcnt_*`, `v_readlane_*`, `v_writelane_*`, `v_permlane*`, `v_cmp*`, `v_cndmask_b32` nur wenn die Selektionsmaske aus einem Uniform-Vergleich stammt, Carry-Ops `_co_`/`_ci_`),
       - Instruction liegt innerhalb einer `wave::Section` (`wave::sections(p, b)`).
     - Alle Operanden (`made::operands(p, inst)`, inkl. Akkumulator bei `v_fmac`/`v_mac`) sind `Uniform`, **und** für jeden VGPR-Operanden `x` gilt `guard_covers(def_guard[x], st.guards[b][i], b)` (keine Redefinition der Guard-Atome dazwischen, geprüft über Dominanz + `st.bools.implies`).
     - Ergebnis-VGPR `w` wird `(Uniform, st.guards[b][i])`.
   - **SSA-Phis (`block.phis`)**:
     - `phi.value` wird nur `Uniform`, wenn:
       1. **Alle** eingehenden Werte `phi.args` bereits `Uniform` sind (mit konsistentem Guard), **UND**
       2. **Keine** divergierende Lane-Verzweigung zwischen `idom[b]` und `b` die Wahl der Kante beeinflusst (d. h. jeder Branch-Block `q` in `between(b)` hat `st.wide.contains(&q)` oder eine bewiesenermaßen uniforme Branch-Bedingung — exakt dieselbe Kontrollfluss-Invariante wie in `alike.rs:318-346`, jedoch im pessimistischen Fixpunkt ohne optimistische Annahmen!).

#### Phase 2 — Formaler Sicherheitsbeweis („Keine inaktiven Lanes beobachtbar“)

Auf AMD RDNA2 gilt für `v_readfirstlane_b32 s_dst, v_src`:
- Ist `EXEC != 0`, liest die Instruktion `v_src` aus der **niedrigsten aktiven Lane** (`ctz(EXEC)`).
- Ist `EXEC == 0`, liest die Hardware auf GFX10 **`v_src` aus Lane 0** (unabhängig davon, ob Lane 0 zuvor in `EXEC` war!).

Damit die Demotion von `v_readfirstlane_b32` an `(b, i)` (kein LDS-Exchange auf Wave32, kein `waveReadLaneFirst` auf Wave64) **100 % bit-identisch** zu RDNA2 ist, müssen **alle drei** Bedingungen erfüllt sein:

1. **Uniformität über alle aktiven Lanes:** `v_src` ist im pessimistischen Fixpunkt `Uniform` mit `guard_covers(def_guard[v_src], st.guards[b][i], b)`.
   - *Folgerung:* Jede Lane `j` mit `EXEC[j] == 1` hält exakt denselben Bitwert `U` in `v_src`. Insbesondere gilt `v_src[ctz(EXEC)] == U` — unabhängig davon, ob `ctz(EXEC)` in der unteren (0..31) oder oberen (32..63) Host-Wave liegt!
2. **Schutz vor der `EXEC == 0` / Inaktive-Lane-Falle (mindestens EINE der drei Bedingungen muss gelten):**
   - **Fall 2A (`st.guards[b][i].is_none()` — unguarded):** Jede Lane, die `(b, i)` erreicht, hat `EXEC[j] == 1`, und alle Lanes schreiben `v_src = U` ohne Maske → selbst Lane 0 hält exakt `U`, `EXEC != 0` ist garantiert.
   - **Fall 2B (Dominierende `wave_any`-Kante, wie `made.rs:505-525`):** Block `b` wird von der `taken`/`not_taken`-Kante eines `st.wide`-Branches mit `st.wave_any[q] == Some(any)` dominiert, sodass `when == any` den Guard `st.guards[b][i]` impliziert → mindestens eine Lane der Konsolen-Wave ist garantiert in `EXEC` aktiv (`EXEC != 0`). Da zusätzlich alle aktiven Lanes `U` halten **und** das Ergebnis über die unguarded `free`-Kette (Fall 2C) berechnet wird, erhält auch jede inaktive Host-Wave exakt `U` (keine Lane liest einen veralteten VGPR-Wert!).
   - **Fall 2C (Unguarded-Scalar-Schattenwert `free_values` ODER `s_dst` nur unter aktivem Guard beobachtet):**
     - Entweder ist die gesamte Def-Use-Kette von `v_src` frei von Seiteneffekten und nur aus uniformen Skalaren aufgebaut (`free_values`), sodass `Lower` `v_src` ohne EXEC-Select direkt aus den Skalaren berechnet (wie `Lower::free` in `made.rs`) — dann hält **jede** Lane (aktiv oder inaktiv, inkl. Lane 0) bit-identisch `U`,
     - **oder** (für Same-Block-Fälle mit Guard ohne `free`-Kette, analog `IsSgprDeadAfterBlock` in C++ `8a17255`): Jeder transitive Leser von `s_dst` steht unter einem Guard, der `st.guards[b][i]` impliziert (kein Pfad mit `EXEC == 0` beobachtet `s_dst` jemals!).
3. **Keine Aliasing-/Side-Effect-Lücken:**
   - `s_dst` ist kein `EXEC`/`VCC`/Lane-Masken-Register.
   - `v_src` ist kein `waterfall`-Read.
   - Der CFG ist reduzibel ohne unaufgelöste indirekte Sprünge.

#### Phase 3 — Integration in `lower.rs` (2 Hebel!)

1. **Hebel 1 — Direkte Demotion an der `v_readfirstlane_b32`-Stelle (`lower.rs:14274`):**
   - Wenn `self.uniform_rfl.demoted.contains(&(self.cur_ir, self.cur_inst))`:
     - Bei `free_values`: Emittiere `int(self, self.free[&v_src])` (0 Barrieren, 0 `waveReadLaneFirst`).
     - Sonst (Fall 2A unguarded): Emittiere `int(self, a)` direkt (0 Barrieren, 0 `waveReadLaneFirst`).
   - **Auswirkung Wave32 (NVIDIA):** Spart 2–4 Gruppen-Barrieren + 2–4 LDS-Stores/Loads pro `v_readfirstlane_b32` (oft in inneren Licht-/Material-Schleifen!).
   - **Auswirkung Wave64 (AMD):** Spart unnötige `dx.op.waveReadLaneFirst`-Aufrufe (und verhindert überflüssige `s_readfirstlane`-Waterfalls im Backend).

2. **Hebel 2 — Vollständiger Ausstieg aus der Wave64-Exchange-Brücke (`lower.rs:5066`):**
   - Derzeit prüft `lower.rs:5066` `crosses` rein syntaktisch (z. B. `reads_mask_as_data`, `v_mbcnt`, `v_readlane`, `ds_permute`, `!st.wide.is_empty()`), und `lower::console_lanes` / `exchange` entsteht auch bei Shadern, deren **einzige** Cross-Half-Operation uniforme `v_readfirstlane_b32`-Aufrufe sind (insb. wenn ein `v_readfirstlane_b32` innerhalb `uniform_rfl.demoted` liegt und keine weiteren Cross-Half-Ops existieren).
   - Durch Einspeisen von `uniform_rfl.demoted` in die `crosses`-Prüfung (`lower.rs:5066`) und `branches_around` verlassen reine Uniform-`v_readfirstlane`-Shader die `exchange`-Brücke komplett → **0 Emulations-Barrieren, 0 Extra-LDS, volle Wave32-Occupancy auf NVIDIA** (identischer Effekt wie C++ `8a17255`, Class C → Class A/B!).

3. **Schrittweiser Abbau von `by_hash/`:**
   - Nach Aktivierung + GPU-Bit-Orakel können die 3 Einträge in `by_hash/alike.rs` sowie die `Rule::WaveWideMade`- (7) und `Rule::ConsoleBranches`-Einträge (6) in `by_hash/whole.rs` gezielt überprüft und schrittweise abgebaut werden, sobald die generische Analyse identische oder bessere Ergebnisse liefert.

---

### Konkreter Testplan (vor Merge verpflichtend)

| # | Testfall | Erwartetes Ergebnis |
|---|---|---|
| 1 | **Positiv (Unguarded):** `s_mov` → `v_add_f32` / `v_rcp_f32` → `v_readfirstlane_b32` (Wave64 CS `64×1×1`) | Demoted: 0 LDS-Barrieren auf Wave32, kein `waveReadLaneFirst` auf Wave64, DXIL valide (`dxil.dll`). |
| 2 | **Positiv (Guarded + `free`):** `s_cbranch_execz` (`wave_any`) → skalare Float-Kette → `v_readfirstlane_b32` | Demoted über `free_values`: 0 Barrieren, auch wenn untere Host-Wave (Lanes 0..31) inaktiv und obere (32..63) aktiv ist! |
| 3 | **Positiv (Uniform Loop-Phi):** Skalar-gesteuerte Schleife (`s_cmp` + `s_cbranch_scc`) mit uniformem VGPR-Akkumulator + `v_readfirstlane_b32` | Demoted (Phi-Bedingungen rein wave-uniform). |
| 4 | **Positiv (Bridge-Exit):** Wave64-CS `64×1×1` ohne LDS/Ballot/`v_mbcnt`, nur uniforme `v_readfirstlane_b32` | `exchange == None`, `lds_meetings == [0, 0]`, läuft als reiner Wave32-Shader auf NVIDIA. |
| 5 | **Negativ (Thread-ID):** `v_add_nc_u32 v1, v0, s0` → `v_readfirstlane_b32` | **NICHT demoted** (muss im Exchange / `waveReadLaneFirst` bleiben). |
| 6 | **Negativ (`EXEC == 0`-Falle):** `v_mov v1, v0` (lane-spezifisch) vor Guard; unter Guard `v_mov v1, s0`; nach Guard (mit `EXEC` teils leer) `v_readfirstlane_b32 s4, v1` | **NICHT demoted** (`DefGuard` deckt `HereGuard` nicht ab / Lane 0 hält alten Wert). |
| 7 | **Negativ (16-Bit Partial Write):** `v_mov v1, v0` (hohe 16 Bit lane-spezifisch) → `v_add_f16 v1, s0, s1` → `v_readfirstlane_b32 s4, v1` | **NICHT demoted** (`made::partial("v_add_f16") == true` blockiert). |
| 8 | **Negativ (Divergenter Phi):** Lane-Branch (`v_cmp` + `s_cbranch_execz`) schreibt `v1 = s0` im einen Arm, `v1 = s1` im anderen → Join-Phi → `v_readfirstlane_b32` | **NICHT demoted** (Branch zwischen `idom` und Join nicht wave-uniform). |
| 9 | **Negativ (Waterfall & `wave::Section`):** `v_readfirstlane_b32` als Descriptor-Waterfall oder auf Reduction-Ergebnis | **NICHT demoted** (bleibt im jeweiligen Spezialpfad). |
| 10 | **Regression & Orakel:** `cargo test -p larp-shader --test '*'` (`sources`, `sources_completeness`, `isa_edge_cases`), `cargo test -p larp-shader --lib`, GPU-Bit-Orakel auf Wave32 (NVIDIA) & Wave64 (AMD) inkl. der 3 `by_hash/alike.rs`- und 13 `WaveWideMade`/`ConsoleBranches`-Shader. | 0 Bit-Abweichungen, 0 DXIL-Validierungsfehler, messbare Barrieren-/PSO-Zeitersparnis. |
