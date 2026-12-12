# Legend[FAC] — Tiefen-Audit v0.2.1 (Astri / Astra 6.3)

> **Gesamturteil:** `REQUEST-CHANGES`  
> **Auditor:** Astri (Astra 6.3) — strikt lesendes (READ-ONLY) Tiefen-Audit ohne Alt-Logs  
> **Datum:** 2026-12-12  

Der aktuelle Performance-Branch enthält sinnvolle Optimierungen. Für eine stabile Veröffentlichung sehe ich jedoch mehrere Blocker in der GPU-Synchronisation, der Verarbeitung von Tiefentexturen und der Ressourcenlebensdauer.

Der stärkste statisch nachweisbare CPU-Befund liegt im Streaming-Pager. Der interessanteste GPU-Hebel liegt in der Synchronisation vor dem Present. Bei der Shader-Übersetzung existiert außerdem eine mathematisch nachweisbare Lücke in der Bitgleichheit von FP32-Wave-Reduktionen.

---

## 1. Prüfgrundlage

| Merkmal | Geprüfter Stand |
| --- | --- |
| Repository | `I:\1-gta6xbox\Legend-launcher` |
| Branch | `perf/v0.2.1-stutter-and-gpu-bubbles` |
| Legend[FAC] `HEAD` | `2165f1759044603319a09e426d6d378596624626` |
| Lokale LarpCity-Vergleichsbasis `main` | `cc1a33fff23b4ab407ec6835af3c293e6e908561` |
| Änderungen in den untersuchten Crates und Apps | 64 Dateien, +6.356 / −1.042 Zeilen |
| Änderungen an `larp-shader` gegenüber `main` | Keine |
| Änderungen an `larp-core` gegenüber `main` | Keine |
| Änderungen an `shaders/replace` | Keine |
| Ghidra MCP | Online, ausschließlich lesend verwendet |
| Geladenes Programm | `game_scarlett_master.exe` |
| ImageBase | `0x140000000` |
| SHA-256 laut Ghidra | `e95020b2fa4a721db3df59fdecf75621730ac559d8835252f6c3b658d5a08993` |
| Arbeitsbaum | Keine Änderungen an versionierten Dateien |

Die angegebene Spielversion `1.0.2.1` habe ich als Zuordnung des geladenen Programms übernommen. Die Versionsnummer selbst konnte ich anhand der zurückgegebenen Ghidra-Metadaten nicht unabhängig bestätigen.

**Einhaltung des Auftrags:** Keine Dateien erstellt oder verändert, keine Builds, Tests, Benchmarks oder Spielstarts, keine alten Logs oder Audit-Berichte gelesen, keine Ghidra-Daten verändert.

### Zur Beweiskraft

Ich unterscheide im Bericht drei Nachweisstufen:

- **A – Nachgewiesen.** Der Kontrollfluss oder ein mathematisches Gegenbeispiel belegt das Problem.
- **B – Bedingt nachgewiesen.** Der fehlerhafte Ablauf ist unter einer konkret angegebenen Voraussetzung möglich. Seine Häufigkeit im Spiel ist unbekannt.
- **C – Optimierungskandidat.** Der Mechanismus ist belegt. Seine praktische Rentabilität braucht eine Messung.

Die statische Analyse erlaubt exakte Aussagen über bestimmte Operationszahlen, Abhängigkeiten und Zustände. GPU-Millisekunden, reale FPS-Zuwächse, 1%-Lows und eine vollständige Xbox-Bitgleichheit lassen sich ohne Ausführung nicht seriös bescheinigen.

---

## 2. Executive Summary und Prioritäten

### 2.1 `Cache: NONE` — Performance

| Rang | Fund | Hauptwirkung | Potenzial | Nachweis |
| --- | --- | --- | --- | --- |
| 1 | [#7 Streaming-FIFO wächst trotz Limit](#fund-7) | P99, CPU, RAM | Sehr hoch bei wiederholter Seitenverwendung | A |
| 2 | [#8 Present wartet auf sämtliche ausstehenden Compute-Submissions](#fund-8) | GPU, Frame-Pacing | Sehr hoch bei unabhängiger Compute-Arbeit | A/B |
| 3 | [#9 Textur-Detiling unter dem Submission-Lock](#fund-9) | P99, CPU, GPU-Idle | Hoch bei Streaming-Spitzen | A |
| 4 | [#10 Unnötige Touch-Berechnungen beim Submit](#fund-10) | CPU, Lock-Contention | Hoch bei vielen Submissions | A |
| 5 | [#11 PSO-Speicherschutz erzeugt Abfragestürme](#fund-11) | P99, CPU | Hoch unter Speicherdruck | A |
| 6 | [#12 Doppelte Queue-Waits](#fund-12) | CPU, GPU-Submission | Klein bis mittel, sehr gut absicherbar | A |
| 7 | [#14 Heapfeed wartet aktiv auf Schreiber](#fund-14) | P99, CPU | Situationsabhängig | B |

Meine erste Performance-Implementierung wäre **#7**. Anschließend würde ich **#10** und **#12** gemeinsam vermessen. Diese Änderungen bieten eine besonders gute Möglichkeit, CPU-Arbeit einzusparen und dabei die bestehende GPU-Reihenfolge vollständig zu erhalten.

### 2.2 `Cache: FULL` — Shader-Track

| Rang | Fund | Wirkung | Status |
| --- | --- | --- | --- |
| 1 | [#6 FP32-Wave-Reduktionen verlieren die Additionsreihenfolge](#fund-6) | Bildkorrektheit, Multi-Vendor | `REQUEST-CHANGES` |
| 2 | [#16 Fehlende ganzzahlige UMin-Vereinfachung](#fund-16) | DXIL-Größe, ALU-Arbeit | `PARK` bis zur Trefferzählung |

Den Shader-Track würde ich getrennt entwickeln und anschließend in einem gemeinsamen Cache-Rebuild ausliefern. Die bestehenden RT-Replacements bleiben vollständig erhalten.

### 2.3 Korrektheit, Stabilität und Multi-Vendor

| Priorität | Fund | Risiko | Herkunft |
| --- | --- | --- | --- |
| P0 | [#1 Unvollständige Fence-Abdeckung](#fund-1) | Vorzeitiges Ressourcenrecycling, Device Removal | Neuer Tiefenpfad und bestehender Mip-Pfad |
| P0 | [#2 Tiefenpass wird hinter Compute-Verbraucher verschoben](#fund-2) | Falsche Bildinhalte, falscher Ressourcenstatus | Performance-Branch |
| P0 | [#3 Present übergeht unerfüllte Waits](#fund-3) | Falsche Ausführungsreihenfolge | Auch in LarpCity vorhanden |
| P0 | [#4 Erschöpfte Plane-Deskriptoren lassen Draws entfallen](#fund-4) | Unvollständige Tiefentexturen | Auch in LarpCity vorhanden |
| P0 | [#5 Ungültige Compute-Barrier-Kombination](#fund-5) | D3D12-Validierung, Treiberunterschiede | Performance-Branch |
| P1 | [#6 FP32-Wave-Reihenfolge](#fund-6) | Numerische Abweichungen | Auch in LarpCity vorhanden |
| P1 | [#13 Fehlerhafte Readbacks werden als erfolgreich verbucht](#fund-13) | Veraltete CPU-Daten | Auch in LarpCity vorhanden |
| P1 | [#15 Device15-Deskriptorfehler erreichen den Aufrufer nicht](#fund-15) | Falsche Ressourcenbindung | Auch in LarpCity vorhanden |
| P1 | [#17 RT-Positionspool fehlt im eingegrenzten UAV-Barrier](#fund-17) | Abhängige RT-Zugriffe | Performance-Branch |

---

## 3. Entscheidender Ghidra-Befund zur Frame-Pipeline

Eine wichtige Korrektur gegenüber den vorgegebenen Adressankern ergibt sich unmittelbar aus dem Decompiler.

### `0x1424844D0` ist der `BeginFrame`-Pfad

| Funktion | RVA | Dekompilierter Befund |
| --- | --- | --- |
| `0x1424844D0` | `0x24844D0` | Schreibt Typ 3 nach `0x1475E0E28` und übergibt den Eintrag an den Queue-Ring |
| `0x140CD7320` | `0xCD7320` | Schreibt Typ 2 nach `0x1475E0DD8` und übergibt die Present-Daten |
| `0x1401F6330` | `0x1F6330` | Ringverwaltung mit `0x60` Einträgen und `0x48` Byte Abstand |
| `0x142481E90` | `0x2481E90` | Verarbeitet die Einträge und trennt Frame-Beginn, Ausführung und Präsentation |
| `0x142482660` | `0x2482660` | Bestandteil der Ausführung des Frame-Beginns |

Der Worker bei `0x142481E90` verwendet unter anderem folgende virtuelle Methoden:

```text
Queue + 0x118  ExecuteX
Queue + 0x100  Present
Queue + 0x080  Signal
```

Das stimmt mit der neueren VTable-Anordnung in `crates/larp-gpu/src/queue.rs:1423–1455` überein.

Damit ergibt sich eine klarere Sicht auf die Frame-Pipeline:

```text
Spiel / Recording-Threads
           │
           ▼
    Queue-Ring 96 Slots
           │
           ▼
   Submission-Worker
    ├── Typ 3 ── Frame-Beginn
    ├── ExecuteX
    ├── Signal
    └── Typ 2 ── Present
           │
           ▼
   Legend[FAC] Queue
      ┌────┴─────┐
      ▼          ▼
   DIRECT     COMPUTE
      └────┬─────┘
           ▼
      Presentation
```

Dieser Befund ist insbesondere für **Fund #3** und **Fund #8** relevant. Ein Present bildet im Spiel eine konkrete Queue-Operation. Daraus lässt sich keine allgemeine Freigabe sämtlicher ausstehender Synchronisationsbedingungen ableiten.

---

## 4. Detaillierte Funde

Zur besseren Lesbarkeit verwende ich bei den folgenden Quellen diese Pfadpräfixe:

| Präfix | Vollständiger Pfad ab Repository-Wurzel |
| --- | --- |
| `G/` | `crates/larp-gpu/src/` |
| `S/` | `crates/larp-shader/src/` |
| `H/` | `crates/larp-hle/src/` |
| `A/` | `apps/larp/src/` |
| `L/` | `apps/legend-launcher/src/` |
| `T/` | `crates/larp-game/src/` |

Alle Zeilennummern beziehen sich auf den oben angegebenen Legend[FAC]-`HEAD`. Alle Ghidra-Adressen sind vollständige virtuelle Adressen mit `ImageBase = 0x140000000`.

---

<a id="fund-1"></a>

### Fund 1 — Compute-Fence deckt zusätzliche Graphics-Arbeit nicht ab

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P0** · **Nachweis A/B**

#### 1. Code- und Binärnachweis

| Stelle | Funktion |
| --- | --- |
| `G/queues.rs:82–125` | Aktivierung und Zuordnung der echten Compute-Queue |
| `G/host.rs:12071–12128` | Submission-Lock und Vergabe der Submission-Nummer |
| `G/host.rs:12765–12782` | Compute-Signal und anschließender Tiefenpass |
| `G/host.rs:8689–8737` | Aufzeichnung und Ausführung der ausstehenden Plane-Pässe |
| `G/host.rs:12823–12835` | Erstellung von `Sent` |
| `G/host.rs:11861–11875` | Übergabe an `Flight` |
| `G/host.rs:5798–5799, 7832–7848` | Entscheidung über fertiggestellte Submissions |
| `G/host.rs:11088–11107` | Veröffentlichung von `FINISHED` |
| `G/host.rs:8634–8646` | Wiederverwendung kleiner Command Lists |
| `G/allocators.rs:132–160, 248–256` | Freigabe und Reset des Allocators |

Die von Ghidra bestätigte Queue-Ausführung bei `0x142481E90` enthält getrennte `Execute`- und `Signal`-Operationen. Der entscheidende Fehler entsteht innerhalb der Host-Implementierung:

```text
Compute-Queue                      Graphics-Queue
Execute Compute
Signal C=42
                                   Wait C=42
                                   Execute Depth Plane
                                   ... GPU arbeitet noch ...
Relay erkennt C=42
FINISHED = N
Allocator / Ressourcen werden wieder freigabefähig
```

`flush_pending_plane_passes()` führt die Graphics-Arbeit nach dem vorbereiteten Compute-Signal aus. Im anschließend veröffentlichten `Sent` stehen weiterhin ausschließlich die ursprüngliche Queue und deren Fence.

#### 2. Ursache

`FINISHED` dient als übergreifender Nachweis, dass eine Submission vollständig abgearbeitet wurde. Die tatsächliche GPU-Arbeit kann inzwischen auf mehreren Queues liegen.

Eine gerichtete Abhängigkeit `Graphics.Wait(Compute)` garantiert keine Fertigstellung der danach ausgeführten Graphics-Befehle, sobald der Compute-Fence erreicht ist.

Microsoft bezeichnet einen Command-Allocator-Reset während laufender GPU-Ausführung ausdrücklich als undefiniertes Verhalten: [Microsoft Learn – ID3D12CommandAllocator::Reset](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset).

#### 3. Zweite Ausprägung im Mip-Upload

Eine verwandte Lücke existiert bereits in der LarpCity-Basis:

- `G/mips.rs:1505–1507, 1797` stellt einzelne Uploads in die Warteschlange.
- `G/mips.rs:589–605, 670–710` erlaubt Upload-Batches ohne abschließendes `Shows`.
- `G/host.rs:9702–9736, 21997–22006` erzeugt für eine bisher unsichtbare Zieltextur ohne zusätzliche Übergänge keinen notwendigen Compute-Wait und kein entsprechendes Signal.
- `G/host.rs:9822–9826` führt diese Arbeit auf Graphics aus.
- `G/host.rs:9844–9849, 21929–21940` ordnet List- und Upload-Lebensdauer der aktuellen Submission zu.

Wenn eine Compute-Submission diesen Drain auslöst und keine andere Operation einen abdeckenden Graphics-Fence erzeugt, fehlt erneut der vollständige Lebensdauernachweis.

#### 4. Bitgleichheit und Sicherheit

Die Lösung darf ausschließlich die Lebensdauer und die erforderlichen Abhängigkeiten präzisieren:

- Identische Command Lists.
- Identische Upload-Daten.
- Identische Draw- und Dispatch-Reihenfolge innerhalb des jeweiligen Abhängigkeitsgraphen.
- Keine Änderung von Shadern, Formaten oder Rundungen.
- Kein pauschales Synchronisieren beider Queues für jeden Upload.

#### 5. Lösungsentwurf

Ein kleiner Rust-Typ für die Fertigstellung einer Submission wäre ausreichend:

```rust
#[derive(Clone, Copy, Default)]
struct Completion {
    graphics: u64,
    compute: u64,
}
```

Ein Objekt darf erst recycelt werden, wenn jede von ihm beanspruchte Queue ihren jeweiligen Wert erreicht hat. Dabei würde ich zwei Fälle unterscheiden:

- Sichtbare Zusatzarbeit wie Tiefenpässe wird Bestandteil der vollständigen Submission-Fertigstellung.
- Private Uploads erhalten einen Graphics-Fence für ihre Ressourcenlebensdauer. Die Compute-Queue darf unabhängig weiterarbeiten, solange kein Datenkonsument betroffen ist.

Auch `late_met()`, das Relay, die Freigabe von Plane-Slots und der Allocator-Pool müssen dieselbe Fertigstellungsdefinition verwenden.

#### 6. Wirkung und Verifikation

- **Erwartung:** Sehr hoher Stabilitätsgewinn. Bei den bisher unzureichend abgesicherten Fällen kann ein zusätzliches Signal erforderlich werden.
- Regressionstest mit künstlich angehaltener Graphics-Queue und bereits abgeschlossenem Compute-Fence:
  - Kein Allocator-Reset vor tatsächlicher Graphics-Fertigstellung.
  - Keine Wiederverwendung der Plane-Slots.
  - Keine Freigabe der letzten Upload-Referenz.
  - Keine vorzeitige Veröffentlichung einer abhängigen Spiel-Fence.
- Anschließend Debug Layer, GPU-Based Validation und DRED auf NVIDIA, AMD und Intel.

---

<a id="fund-2"></a>

### Fund 2 — Der ausgelagerte Tiefenpass kann zu spät ausgeführt werden

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P0** · **Nachweis B**

#### 1. Code- und Binärnachweis

- `G/resource.rs:352–383, 462–476, 549–570`
- `G/barriers.rs:286–294, 476–497, 883–899, 1368–1390`
- `G/host.rs:13914–13937, 13971–13994`
- `G/host.rs:8706–8723, 12781–12783`

In Ghidra erzeugt `0x144DBF3C0` die Sync-, Access- und Layoutwerte über drei separate Funktionen:

| Engine-Zustand | Layout `0x144DBFFB0` | Sync `0x144E3A780` | Access `0x144E3A820` |
| --- | --- | --- | --- |
| `5` | `3` | `0x1000` | `0x10` |
| `1` | `6` | `0x1000` | `0x80` |

Diese Werte entsprechen im Host dem Übergang zwischen Unordered Access und Shader Resource.

Bei kombinierten Depth-/Stencil-Texturen arbeitet Legend[FAC] mit zusätzlichen Texturen. Der Stencil-Anteil wird kopiert, der Tiefenanteil über einen speziellen Draw zurückgeschrieben. Auf einer Compute-Liste speichert `twin_out()` lediglich das Paar aus Tiefentextur und Hilfstextur für eine spätere Verarbeitung.

#### 2. Ursache

Eine vollständige Compute-Liste kann folgende semantische Reihenfolge enthalten:

```text
Dispatch schreibt Tiefen-Hilfstextur
UAV → SRV
Dispatch liest die eigentliche Tiefentextur
```

Der aktuelle Host kann daraus folgende Reihenfolge machen:

```text
Compute schreibt Hilfstextur
Compute verarbeitet UAV → SRV
Compute liest alte Tiefentextur
Compute endet
Graphics überträgt neue Tiefenwerte
```

Hinzu kommt ein Layoutproblem: `depth_written()` erwartet `COMMON → DEPTH_STENCIL_WRITE → COMMON`. Der eigentliche Übergang kann die Ressource bereits nach `GENERIC_READ` verschoben haben.

Die Enhanced-Barrier-Spezifikation verlangt, dass vorheriges Layout, Access und Synchronisationsbereich zum tatsächlichen Ressourcenstatus passen: [DirectX-Specs – Enhanced Barriers](https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html).

#### 3. Sicherheitsanalyse

Eine Verlängerung der Ressourcenlebensdauer aus Fund #1 allein behebt diese Reihenfolge nicht. Auch ein späterer korrekt abgeschlossener Tiefenpass kann einen bereits ausgeführten Verbraucher nicht rückwirkend korrigieren.

Die Existenz des Mechanismus ist belegt. Eine konkrete Szene mit genau dieser Compute-Abfolge wurde im Rahmen der statischen Analyse nicht nachgewiesen.

#### 4. Lösungsentwurf

Die Command List am semantisch erforderlichen Übergang aufteilen:

```text
Compute A
  ↓ Fence C1
Graphics wartet C1
  ↓ identischer Plane-Pass
Graphics signalisiert G1
  ↓ Compute B wartet G1
erster abhängiger Verbraucher
```

Der Status jeder betroffenen Subresource muss über die Aufteilung hinweg fortgeschrieben werden. Alternativ kann eine vor der Aufzeichnung als betroffen erkannte Liste vollständig für `DIRECT` aufgezeichnet werden, sofern alle Queue-Abhängigkeiten erhalten bleiben.

#### 5. Bitgleichheit

Der ursprüngliche Plane-Shader, seine Formate, die Quantisierung und seine Draw-Parameter bleiben unverändert. Wiederhergestellt wird die erforderliche Sichtbarkeit vor dem ersten Verbraucher. Besonders abzusichern sind mehrfaches Umschalten innerhalb einer Liste, paralleles Recording, Stencil-Kopien und mehrere Mip-Level.

#### 6. Wirkung und Verifikation

- **Erwartung:** Hohe Bildstabilität. Möglich sind zusätzliche lokale Queue-Abhängigkeiten. Ein FPS-Gewinn ist hier nicht anzusetzen.
- Synthetischer GPU-Test mit zwei unterschiedlichen Tiefenmustern und je einem unmittelbar anschließenden SRV-Verbraucher. Der Vergleich muss für jedes Texel und für die Stencil-Ebene erfolgen.

---

<a id="fund-3"></a>

### Fund 3 — Present erzwingt die Ausführung hinter unerfüllten Waits

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P0** · **Nachweis A**

#### 1. Code- und Binärnachweis

- `G/queue.rs:354–365` speichert Memory-Value-Waits.
- `G/queue.rs:1056–1095` speichert noch nicht erfüllte Fence-Waits.
- `G/queue.rs:400–445` überspringt deren Sperrwirkung bei `all == true`.
- `G/queue.rs:475–489` behandelt weitere Fence-Waits beim Zusammenfassen.
- `G/queue.rs:642–655` ruft beim Present `drain_held(true)` auf.
- `G/queue.rs:1240–1245, 1276` verwirft den konkreten Queue-Zeiger des Present-Aufrufs und stößt die globale Verarbeitung an.

Der Mechanismus existiert auch in `main`, dort unter anderem in `queue.rs:615–625`. Ghidra bestätigt mit `0x140CD7320` und `0x142481E90` die Einordnung des Present in die Queue-Verarbeitung.

#### 2. Ursache und reproduzierbares Gegenbeispiel

```text
Fence F = 6
Compute Queue:  Wait(F, 7) → Dispatch A
Graphics Queue: Present
```

Der normale Drain hält die Compute-Queue an. Der danach aufgerufene erzwungene Drain entfernt den Wait und kann `Dispatch A` ausführen, obwohl `F` weiterhin den Wert `6` besitzt.

Dasselbe Grundproblem besteht bei einem `Held::Value`, für den `value_met()` keine erfüllte Bedingung und keinen auflösbaren Produzenten findet. Ein D3D12-Queue-Wait verpflichtet die Queue, auf das Erreichen des angeforderten Wertes zu warten: [Microsoft Learn – ID3D12CommandQueue::Wait](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-wait).

#### 3. Sicherheitsanalyse

Eine globale Freigabe kann die Reihenfolge von GPU-Schreibzugriffen, indirekten Argumenten, Ressourcenupdates und nachfolgenden Signalen verändern. Zugleich besteht beim bloßen Entfernen des erzwungenen Drains ein Deadlock-Risiko. Der Host benötigt einen funktionierenden Weg, alle tatsächlichen Produzenten sichtbar zu machen.

#### 4. Lösungsentwurf

- Present als geordnete Operation seiner konkreten Queue behandeln.
- Plane-Parameter und erforderliche Ressourcenreferenzen kontrolliert besitzen.
- Erfüllte Fence- und Memory-Waits regulär auflösen.
- Bereits eingereichte Produzenten über ihre tatsächlichen Queue-Fences abbilden.
- Unabhängige Queues weiterhin voranschreiten lassen.
- Keinen globalen Submission-Lock während des Wartens auf einen noch kommenden Produzenten halten.

#### 5. Bitgleichheit

Jede Operation behält ihren Platz hinter ihrer ursprünglichen Bedingung. Die Optimierungsmöglichkeiten für bereits erfüllte und nachweislich abhängige Waits bleiben erhalten.

#### 6. Wirkung und Verifikation

- **Erwartung:** Sehr hoher Korrektheitsgewinn. Die P99-Wirkung ist offen, weil bislang verdeckte Synchronisationsfehler sichtbar werden können.
- Testfälle mit zwei Queues, verspätetem Producer, unerfülltem Memory-Value-Wait, mehreren Presents sowie dazwischenliegenden Signal- und PIX-Operationen. Die bestehende Testfamilie um `G/queue.rs` bietet dafür bereits eine gute Grundlage.

---

<a id="fund-4"></a>

### Fund 4 — Die Plane-Slot-Erschöpfung verursacht echte Draw-Ausfälle

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P0** · **Nachweis A**

#### 1. Code- und Binärnachweis

- `G/host.rs:3861` setzt `PLANE_VIEWS = 256`.
- `G/host.rs:3873–3901` implementiert den Slot-Ring.
- `G/host.rs:3912–3920` bindet die Freigabe an `STARTED`.
- `G/host.rs:4166–4178` beendet bei fehlendem Slot die gesamte Draw-Schleife.
- `G/host.rs:4236–4245` meldet bei bereits vorhandenen Slots dennoch eine erfolgreiche Lease zurück.
- `G/host.rs:8691–8702` entnimmt die ausstehenden Plane-Pässe vor erfolgreicher Beschaffung einer kleinen Command List.

Die Engine-Seite benutzt die von `0x144DBF3C0` aufgebauten gemeinsamen Depth-/Stencil-Übergänge.

#### 2. Ursache

Für jede Kombination aus Slice und Mip wird ein eigener Deskriptor benötigt. Sobald die globalen 256 Einträge belegt sind, endet die Verarbeitung über `break 'draws`. Ein teilweise aufgezeichneter Pass kann somit als verarbeitet gelten.

Ein weiterer Fehlerpfad tritt auf, wenn nach dem Entnehmen der ausstehenden Pässe `small_list()` scheitert. Dann gehen die entnommenen Anforderungen verloren.

#### 3. Sicherheitsanalyse

Das widerspricht unmittelbar der geforderten vollständigen Draw-Ausführung. 256 Slots können auch durch mehrere gleichzeitig aufgezeichnete oder noch laufende Listen erschöpft werden. Eine einzelne Textur muss dafür keine 257 Subresources besitzen.

#### 4. Lösungsentwurf

- Deskriptoren vor Beginn der Aufzeichnung reservieren.
- Bedarf mit geprüfter Multiplikation aus `slices × mips` bestimmen.
- Bei erschöpftem Ring eine zusätzliche Descriptor-Heap-Seite aus einem Pool beziehen.
- Jede Seite mit ihrer tatsächlichen GPU-Fertigstellung verknüpfen.
- Alle benötigten Referenzen vor der Aufzeichnung sichern.
- Erst nach erfolgreicher Fertigstellung die ausstehende Anforderung entfernen.
- Bei mehreren Heap-Seiten muss das erneute Binden der passenden Descriptor-Tabelle berücksichtigt werden.

#### 5. Bitgleichheit

Alle bisherigen Draws bleiben identisch. Die bislang ausgelassenen Draws werden vollständig ausgeführt. Eine geringere Auflösung oder Ersatztextur ist ausgeschlossen.

#### 6. Wirkung und Verifikation

- Testmatrix mit `255`, `256`, `257` und `512` gleichzeitig benötigten Slots sowie mehreren parallelen Recordern.
- Für jeden Fall muss gelten: `aufgezeichnete Draws = Summe aller erforderlichen Slices × Mips`.
- Der zusätzliche Speicherbedarf beschränkt sich auf weitere Descriptor-Seiten bei tatsächlichem Bedarf.

---

<a id="fund-5"></a>

### Fund 5 — Compute-Barrier-Sanitizer akzeptiert eine ungültige Layout-/Access-Kombination

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P0** · **Nachweis A/B**

#### 1. Code- und Binärnachweis

- `G/barriers.rs:1163–1199` übersetzt Graphics-spezifische Layouts.
- `G/barriers.rs:1205–1249` bildet die zulässigen Access-Masken nach.
- `G/barriers.rs:1260–1266` erstellt die endgültige Texture-Barrier.
- `G/barriers.rs:1283–1307` reicht sie an D3D12 weiter.
- `G/barriers.rs:2143–2154` enthält den vorhandenen Regressionstest.

Der Test erwartet bei einem übersetzten Eingangszustand explizit die Kombination aus `LAYOUT_COMMON` und `ACCESS_UNORDERED_ACCESS`.

#### 2. Ursache

Der aktuelle Code behandelt das allgemeine `COMMON` und `COMPUTE_QUEUE_COMMON` im selben Maskenzweig. Die offizielle Enhanced-Barrier-Tabelle unterscheidet diese Layouts:

| Layout | SRV | Copy Source | Copy Dest | UAV |
| --- | --- | --- | --- | --- |
| `COMMON` | Ja | Ja | Ja | **Nein** |
| `DIRECT_QUEUE_COMMON` | Ja | Ja | Ja | Ja |
| `COMPUTE_QUEUE_COMMON` | Ja | Ja | Ja | Ja |

Quelle: [Microsoft DirectX-Specs – Layout Access Compatibility](https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html).

Damit ist die aktuelle Erwartung im Unit-Test fehlerhaft. Der konkrete Test verwendet bereits einen ungewöhnlichen Eingangszustand. Dass das Spiel exakt diesen Eingang liefert, ist ungeklärt. Der Sanitizer kann die ungültige Ausgabe jedoch nachweislich produzieren.

#### 3. Sicherheitsanalyse

Einfach entfernte UAV-Bits würden möglicherweise notwendige Sichtbarkeitsanforderungen verlieren. Ebenso ist ein blindes Ersetzen jedes `COMMON` durch `COMPUTE_QUEUE_COMMON` problematisch, weil das tatsächliche vorherige Ressourcenlayout und spätere Queue-Wechsel berücksichtigt werden müssen.

#### 4. Lösungsentwurf

Die Normalisierung als getrennte, testbare Schritte implementieren:

1. Tatsächlich bekanntes vorheriges Layout bestimmen.
2. Zulässige Queue-Layouts auswählen.
3. Access-Maske gegen das konkrete Layout prüfen.
4. Erforderlichen Sync-Bereich aus den verbleibenden Zugriffen ableiten.
5. Bei nicht darstellbaren Übergängen eine gültige Brücke über die zuständige Queue erzeugen.

#### 5. Bitgleichheit

Die ursprünglichen Datenabhängigkeiten und Sichtbarkeitsanforderungen bilden die Referenz. Die Normalisierung darf keine erforderliche Lese- oder Schreibabhängigkeit verlieren.

#### 6. Wirkung und Verifikation

Tabellengetriebene Tests für sämtliche unterstützten Layout-, Access- und Sync-Kombinationen sowie echte D3D12-Tests mit Debug Layer und GPU-Based Validation. Multi-Vendor-Priorität besonders hoch, da eine von einem Treiber tolerierte Kombination keine portable D3D12-Garantie darstellt.

---

<a id="fund-6"></a>

### Fund 6 — FP32-Wave-Reduktionen verlieren die ursprüngliche Additionsreihenfolge

`[Bug/Spec/Multi-Vendor]` `[Cache: FULL]` · **P1** · **Nachweis A**

Das ist der wichtigste Shader-Befund dieses Audits.

#### 1. Code-Nachweis

- `S/emit/wave.rs:40–65` erkennt `v_add_f32` als `AddF`.
- `S/emit/wave.rs:100–114` speichert Reduktionen über eine Lane-Maske.
- `S/emit/wave.rs:234–265` vereinigt die beteiligten Lanes.
- `S/emit/wave.rs:752–762` erkennt eine vollständige Wave-Reduktion.
- `S/emit/lower.rs:5753–5774` erzeugt `wavePrefixOp.f32`.
- `S/emit/lower.rs:5785–5801` erzeugt `waveActiveOp.f32`.
- `S/emit/lower.rs:5822–5845` kombiniert gegebenenfalls zwei Wave-Hälften.

Bei `AddH` prüft die symbolische Zusammenführung zusätzlich die Nachbarschaft der Teilreduktionsbäume über `buddies()`. Die vergleichbare Einschränkung fehlt für `AddF`.

#### 2. Mathematischer Gegenbeweis

Drei exakt darstellbare FP32-Eingaben reichen aus:

```text
a =  67_108_864.0
b = -67_108_864.0
c =  1.0
```

| Reihenfolge | FP32-Ergebnis | Bitmuster |
| --- | --- | --- |
| `(a + b) + c` | `1.0` | `0x3F800000` |
| `a + (b + c)` | `0.0` | `0x00000000` |

Die übrigen aktiven Lanes können den Wert null besitzen. `Sym::Red` bewahrt die Menge der beteiligten Lanes. Die ursprüngliche Baumstruktur der Additionen geht dabei verloren.

Microsoft garantiert für die Wave-Summe keine feste Reihenfolge. Auch bei der Präfixsumme kann `precise` die interne Reihenfolge nicht erzwingen: [Microsoft – WaveActiveSum](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/waveallsum) und [WavePrefixSum](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/waveprefixsum).

#### 3. Sicherheitsanalyse

Das Problem betrifft insbesondere:

- Unterschiedliche Reduktionsbäume zwischen Wave32 und Wave64.
- Die Aufteilung einer Xbox-Wave64 auf zwei physische Wave32.
- Signed Zero.
- NaNs und Unendlichkeiten.
- Denormal-Behandlung.
- Maskierte Lanes und inklusive Präfixsummen.

Ein globales Abschalten von `fast_fp` wäre dafür keine gezielte Lösung.

#### 4. Lösungsentwurf

Die Wave-Analyse sollte für FP32-Additionen die tatsächliche Struktur der Operationen erhalten:

```rust
enum ReductionOrder {
    ExactTree(TreeId),
    ProvenAssociative,
    Unknown,
}
```

Eine freie Wave-Summe bleibt nur dann zulässig, wenn eine mathematische Analyse die Reihenfolgeunabhängigkeit für sämtliche erreichbaren Eingaben nachweist. Ansonsten wird der ursprüngliche Additionsbaum mit expliziten Lane-Leseoperationen und unveränderter Reihenfolge umgesetzt. Für Wave64 auf Wave32 müssen die erforderlichen Zwischenwerte an den ursprünglichen Austauschpunkten übertragen werden.

#### 5. Bitgleichheit

Der Sicherheitsnachweis verlangt die Übereinstimmung jedes relevanten Rundungsschritts mit der Gast-ISA. Bis die Tests auch NaN-Payloads, Signed Zero, Denormals und Maskenzustände abdecken, würde ich diesen Ersatzpfad nicht freigeben. Die bewiesenen ganzzahligen Wave-Optimierungen und unabhängigen FP-Schnellpfade bleiben erhalten.

#### 6. Wirkung und Verifikation

Die Korrektur kann mehr GPU-Instruktionen erfordern. Daher ist sie ein eigener Shader-Track.

Pflichttests:

- RDNA-2-CPU-Oracle mit festem Additionsbaum.
- Differentialtests auf Wave32 und Wave64.
- Zufällige und adversarielle FP32-Vektoren.
- Separater Test für die oberen 32 Lanes.
- DXIL-Größe, VGPR-Druck, GPU-Zeit und Translator-Durchsatz.

`Cache: FULL`. Die vorhandenen Shader- und daraus abgeleiteten PSO-Caches müssen neu aufgebaut werden.

---

<a id="fund-7"></a>

### Fund 7 — Der Streaming-Pager besitzt eine potenziell quadratische FIFO-Verarbeitung

`[Mikroruckler]` `[Cache: NONE]` · **Sehr hohe Priorität** · **Nachweis A**

#### 1. Code- und Binärnachweis

- `G/pager.rs:95` definiert 64-KiB-Seiten.
- `G/pager.rs:545–553` bestimmt den RAM-abhängigen Cache.
- `G/pager.rs:594–610` enthält die Bitmaps und `evict_fifo`.
- `G/pager.rs:679–684` entfernt eine wiederverwendete Seite aus der Frei-Bitmap.
- `G/pager.rs:717–730` hängt die Seite erneut an und kompaktiert die FIFO.
- `G/pager.rs:735–765` führt die Verdrängung aus.
- `G/pager.rs:882–890, 1248–1256` zeigt den Freigabepfad und die beteiligten Sperren.

Ghidra:

| Adresse | Befund |
| --- | --- |
| `0x14014C640` | Ressourcen-Map-Allokation mit gemeinsamer Sperre `0x1471BFAD8` |
| `0x144F8ED40` | Ressourcen-Map-Freigabe unter derselben Sperre |
| Beide Funktionen | Chunk-Abstand `0x18`, Behandlung von 4-KiB- und 64-KiB-Größen |

Die Ersetzung dieser Funktionen erfolgt über `A/hooks.rs:1304–1312, 1453–1459` und `T/hooks.rs:1563–1569`.

#### 2. Ursache

`acquire()` löscht das Frei-Bit einer wiederverwendeten Seite. Der frühere Index verbleibt in der FIFO. Bei der nächsten Freigabe wird derselbe Index erneut angehängt:

```text
Freigabe Seite 17   → FIFO [17]
Wiederverwendung    → FIFO [17]
Freigabe Seite 17   → FIFO [17, 17]
Wiederverwendung    → FIFO [17, 17]
Freigabe Seite 17   → FIFO [17, 17, 17]
```

Die Kompaktierung prüft lediglich, ob die Seite aktuell frei ist. Damit bestehen sämtliche alten Einträge derselben wieder freigegebenen Seite die Prüfung.

#### 3. Exakte Kostenrechnung

Bei einem System mit 16 GiB Hauptspeicher setzt der Code 128 MiB Seiten-Cache an:

```text
128 MiB / 64 KiB = 2.048 Seiten
FIFO-Grenze      = 8.192 Einträge
```

Für 100.000 Acquire-/Release-Zyklen derselben Seite ohne zwischenzeitliche Verdrängung ergibt sich:

| Größe | Ergebnis |
| --- | --- |
| Tatsächlich freie Seiten | `1` |
| FIFO-Einträge | `100.000` |
| Erwartete FIFO-Grenze | `8.192` |
| Prüfschritte durch `retain()` | `4.966.491.472` |
| Nutzdaten der FIFO | mindestens `390,6 KiB` |

Das ist eine analytisch berechnete Operationszahl. Ein entsprechender Spielverlauf wurde nicht gemessen.

#### 4. Lösungsentwurf

Ich würde zunächst eine verlustfreie Komprimierung identischer aufeinanderfolgender FIFO-Einträge entwickeln:

```rust
struct EvictionRun {
    page: u32,
    repetitions: u32,
}
```

Die logische FIFO-Länge bleibt separat erhalten. Das Entfernen und Überspringen von Einträgen bildet die bisherige Reihenfolge exakt nach. Für beliebig wechselnde Seiten wäre danach eine generationsbasierte FIFO mit expliziter Prüfung der Verdrängungsreihenfolge sinnvoll.

#### 5. Bitgleichheit

Die erste Variante lässt sich durch Expansion der komprimierten Einträge auf die bisherige FIFO zurückführen. Wichtig sind identische:

- Verdrängungsopfer.
- Commit- und Decommit-Bereiche.
- Rückgabereihenfolgen.
- Speicherinhalte wiederverwendeter Seiten.
- Fehler- und Rollback-Pfade.

Eine einfache globale Deduplizierung würde ich erst nach einem eigenen Äquivalenznachweis übernehmen.

#### 6. Wirkung und Verifikation

- **Erwartung:** Das größte statisch belegte Potenzial gegen CPU-Spitzen in diesem Audit.
- Für den beschriebenen Ein-Seiten-Fall sinkt die Größe der physischen Warteschlange auf einen Eintrag. Der wiederholte Vollscan über immer größere Duplikatmengen entfällt.
- Regressionstests neben `G/pager.rs:1947` mit identischen und zufälligen Seitenfolgen, jeweils unter Vergleich aller Commit-/Decommit-Entscheidungen.
- Gemessen werden sollten die maximale FIFO-Länge, Zeit unter der Pager-Sperre, P99/P99.9 von `free_map()` und Streaming-Framezeiten.

---

<a id="fund-8"></a>

### Fund 8 — Der gewöhnliche Present-Pfad wartet effektiv auf die gesamte offene Compute-Arbeit

`[FPS-GPU]` `[Cache: NONE]` · **Hohe Priorität** · **Nachweis A/B**

#### 1. Code- und Binärnachweis

- `G/host.rs:19291–19303` wählt den vorausgeschickten Present-Pfad.
- `G/host.rs:19378–19383` übergibt mindestens die primäre Textur.
- `G/host.rs:11945–11964` erzeugt für diese Texturen `write: false, bracket: true`.
- `G/host.rs:6254–6264` prüft gemeinsame Texturzugriffe.
- `G/host.rs:6302–6304` prüft unbekannte Texturen.
- `G/host.rs:6345–6375` bestimmt die erforderlichen Fence-Werte.
- `G/host.rs:11660–11671` stellt die Waits ein.

Ghidra bestätigt die primäre Direct-Queue bei `0x148759FF8` und die getrennte Present-Erzeugung bei `0x140CD7320`.

#### 2. Ursache und vollständiger Fallbeweis

Betrachtet wird die jüngste noch offene Compute-Submission mit einem Fence oberhalb des bereits abgewarteten Wertes:

| Zustand dieser Compute-Submission | Entscheidung |
| --- | --- |
| Sie kennt die Present-Textur und schreibt sie | `meet()` verlangt Reihenfolge |
| Sie kennt die Textur und liest sie | `bracket` verlangt Reihenfolge |
| Sie kennt die Present-Textur nicht | `untold()` verlangt Reihenfolge |
| Keine `Touch`-Information verfügbar | Konservativer Shared-Wait |

Damit führt jeder dieser Fälle zu einer Abhängigkeit von der jüngsten offenen Compute-Submission:

```text
Compute:  [ Bild benötigt ] [ unabhängige Arbeit ........ ]
Graphics: [ Rendering ... ] [ Queue wartet               ] [Present]
```

Die Dauer der eventuell unnötigen Wartezeit entspricht höchstens dem noch offenen unabhängigen Compute-Anteil auf dem kritischen Pfad.

#### 3. Sicherheitsanalyse

Die vorsichtige Behandlung unbekannter Zugriffe ist begründet. Die Abwesenheit einer Textur in `Touch` beweist bei Bindless-Deskriptoren, Aliasing, RT-Strukturen und indirekten Zugriffen keine Unabhängigkeit. Deshalb empfehle ich ausdrücklich keine pauschale Entfernung von `untold()`.

#### 4. Lösungsentwurf

Eine Vollständigkeitsinformation in die vorhandene Zugriffsanalyse integrieren:

```rust
enum Coverage {
    Complete,
    Conservative,
}
```

Eine Abhängigkeit darf nur entfallen, wenn für die betreffende Submission alle folgenden Eigenschaften bewiesen sind:

- Vollständige Ressourcenmenge.
- Keine überlappenden Speicherbereiche.
- Keine versteckten Bindless-Zugriffe.
- Keine kollidierenden Layout- oder Mapping-Änderungen.
- Keine ausstehenden titeldefinierten Fence- oder Memory-Abhängigkeiten.
- Keine indirekte Abhängigkeit über RT-, Copy- oder Upload-Arbeit.

Als Einstieg eignen sich hosteigene, vollständig beschriebene Operationen.

#### 5. Bitgleichheit

Nur nachweislich kommutierende Operationen dürfen sich zusätzlich überlappen. In allen unbekannten Fällen bleibt die bisherige Barriere wirksam.

#### 6. Wirkung und Verifikation

- **Erwartung:** Größter identifizierter direkter GPU-FPS-Hebel. Seine tatsächliche Größe ist offen.
- Für eine GPU-Framezeit $T$ und einen nachweislich unabhängigen Warteanteil $W$ gilt als theoretische Obergrenze:

$$
\text{FPS}_{\text{neu}} \leq \frac{1000}{T - W}
$$

Beispielhafte Sensitivitätsrechnung bei `16,67 ms` Ausgangszeit:

| Tatsächlich entfernbarer Anteil | Theoretische FPS |
| --- | --- |
| `0,00 ms` | `60,0` |
| `0,25 ms` | `60,9` |
| `0,50 ms` | `61,8` |
| `1,00 ms` | `63,8` |
| `2,00 ms` | `68,2` |

Diese Tabelle ist ausdrücklich keine Prognose für das Spiel.  
**Freigabestatus:** `PARK`, bis der Anteil wirklich unabhängiger Compute-Arbeit anhand von Queue-Timestamps nachgewiesen ist.

---

<a id="fund-9"></a>

### Fund 9 — Textur-Detiling kann die gesamte Submission-Pipeline blockieren

`[Mikroruckler]` `[Cache: NONE]` · **Hohe Priorität** · **Nachweis A**

#### 1. Code-Nachweis

- `G/host.rs:12089` erwirbt die zentrale Submission-Sperre.
- `G/host.rs:12565–12589` beginnt den Texture-Drain.
- `G/host.rs:9499–9502` ruft `texevents::take()` auf.
- `G/texevents.rs:3746–3784` sammelt sämtliche offenen Uploads und wiederholt die Prüfung.
- `G/texevents.rs:870–884` wartet auf bereits bearbeitete Texturen.
- `G/texevents.rs:939–946` führt das tatsächliche Detiling aus.
- `G/texevents.rs:1034–1051` zeigt die Worker mit unterdurchschnittlicher Thread-Priorität.
- `G/texevents.rs:2793–2818` stellt weitere Uploads nach eigenen Schreibzugriffen ein.

#### 2. Ursache

Während des Texture-Drains kann der Submission-Thread entweder selbst detilen oder auf einen bereits arbeitenden Textur-Worker warten:

```text
Submission-Thread hält submitted
  └── wartet auf Bytes::Reading
        └── Textur-Worker verarbeitet Detiling
Andere Submission wartet auf submitted
```

Außerdem wiederholt `take()` die vollständige Untersuchung der Warteschlange, wenn während der Verarbeitung weitere ungelesene Einträge hinzukommen. Damit kann ein kontinuierlicher Produzent die Länge eines einzelnen Drains vergrößern.

#### 3. Sicherheitsanalyse

Ein blindes Verschieben aller Texturarbeiten vor den Submission-Lock würde den Zeitpunkt des Speicher-Snapshots verändern. Gerade bei wiederverwendeten Gastadressen und Write-Watch wäre das riskant.

#### 4. Lösungsentwurf

Zwei getrennte Optimierungsschritte:

1. **Erster Schritt:** Bereits abgearbeitete Einträge innerhalb eines laufenden Drains über einen lokalen Cursor überspringen, sofern die monotone Zustandsentwicklung und das ausschließliche Anhängen weiterer Einträge bestätigt sind.
2. **Zweiter Schritt:** Unveränderliche Upload-Snapshots bereits vor dem exklusiven Submission-Abschnitt vorbereiten. Die endgültige Veröffentlichung erfolgt weiterhin an der bisherigen Stelle. Jeder Snapshot braucht die Identität des Hosted-Objekts, den zugehörigen Adressbereich und eine überprüfbare Generation.

#### 5. Bitgleichheit

Für identische Snapshot-Bytes verwendet die Vorverarbeitung dieselbe Detiling-Funktion. Bei veränderter Generation fällt die Verarbeitung auf den bisherigen synchronen Weg zurück. Die Reihenfolge von Uploads, Mirrors und Unbind bleibt unverändert.

#### 6. Wirkung und Verifikation

- **Erwartung:** Hohe Wirkung bei Streaming-Spitzen. Die maximal unmittelbar einsparbare Submission-Zeit entspricht der tatsächlich überlappten Detiling- und Wartezeit.
- Vorhandene Messpunkte `DRAIN_WAIT_US`, `DRAIN_US` und `PREP_SUB_PEAK_US` für die A/B-Auswertung nutzen.
- Test mit konkurrierenden Nachmeldungen, Freigaben, Adresswiederverwendung und absichtlich verspäteten Workern. Die resultierenden Texelbytes müssen vollständig übereinstimmen.

---

<a id="fund-10"></a>

### Fund 10 — Der Upload-Wait berechnet teure Ressourceninformationen ausschließlich für seine Begründung

`[FPS-CPU]` `[Cache: NONE]` · **Hohe Priorität** · **Nachweis A**

#### 1. Code-Nachweis

- `G/host.rs:6059–6084` erzeugt verzögert gespeicherte `Touch`-Informationen.
- `G/host.rs:6149–6200` verarbeitet die Ressourceninformationen.
- `G/host.rs:11501–11522` sammelt die offenen Flights und materialisiert deren `Touch`.
- `G/host.rs:11532–11543` erzeugt einen weiteren Vektor und prüft Ressourcenüberschneidungen.
- `G/queues.rs:287–315` verwendet die Ergebnisbegründung für Diagnostik.
- Aufrufer unter anderem `G/host.rs:9549–9552, 9725–9728, 9883–9885`.

#### 2. Ursache

Vereinfacht enthält der aktuelle Weg folgende Entscheidung:

```text
Ressource gefunden       → Wait auf jüngsten Compute-Fence
Ressource nicht gefunden → Wait auf jüngsten Compute-Fence
```

Der Wert des Waits bleibt gleich. Dafür kann der Code jedoch verzögert angelegte Ressourcenmengen aufbauen, `HashMap`s füllen, mehrere Listen untersuchen und temporäre Vektoren anlegen. Ein Teil davon geschieht unter der `line()`-Sperre.

#### 3. Sicherheitsanalyse

Der Unterschied zwischen `WHY_SEND` und `WHY_UNTOLD` hat außerhalb der Diagnostik keine Auswirkung auf den Fence-Wert. Die Vollständigkeitsanalyse bleibt für andere Submission-Pfade erforderlich.

#### 4. Lösungsentwurf

Im regulären Release-Pfad die jüngste passende Flight rückwärts suchen:

```rust
let latest = flights
    .iter()
    .rev()
    .find_map(|flight| matching_fence(flight, queue, floor));
```

Dabei müssen dieselben Filter für bereits abgeschlossene, abgewartete und noch nicht veröffentlichte Submissions gelten. Das bisherige vollständige Verfahren kann innerhalb von `#[cfg(feature = "diagnostics")]` für die Ursachenstatistik erhalten bleiben.

#### 5. Bitgleichheit

Bei identischem Snapshot liefert der neue Weg denselben maximalen Fence-Wert. Die GPU bekommt dieselbe erforderliche Wait-Bedingung. Es entfallen ausschließlich CPU-seitige Berechnungen, die für diese Entscheidung keine funktionale Bedeutung haben.

#### 6. Wirkung und Verifikation

- Je Aufruf können zwei temporäre Vektoren und die vorzeitige Materialisierung sämtlicher offener `Touch`-Daten entfallen. Der tatsächliche Gewinn hängt davon ab, wie viele dieser Daten später ohnehin benötigt werden.
- Tests mit null, einer und vielen offenen Flights, teilweise fertigen Fences und verzögertem `Touch`-Aufbau. Alter und neuer Code müssen für jede Eingabefolge denselben Wait-Wert bestimmen.
- **Sehr empfehlenswerter erster CPU-PR.**

---

<a id="fund-11"></a>

### Fund 11 — Der PSO-Commit-Schutz kann unter Speicherdruck eine Abfrage pro Pipeline verursachen

`[Mikroruckler]` `[Cache: NONE]` · **Hohe Priorität** · **Nachweis A**

#### 1. Code-Nachweis

- `G/pipeline.rs:748–760`
- `G/pipeline/make.rs:434–440, 498–515`
- `G/pipeline/make.rs:905–920`
- `G/pipeline/make.rs:1704–1735`
- `G/pipeline/make.rs:1777–1825`
- `G/pipeline/make.rs:2131–2154`
- `G/host.rs:19776–19781`

#### 2. Ursache

Die Prüfung der verfügbaren Windows-Commit-Reserve erfolgt anhand eines Zählers erfolgreich vorgemerkter Pipelines:

```text
marked = 64
Commit-Reserve niedrig → Prüfung → Ablehnung → marked bleibt 64
```

Bei der nächsten Anfrage ist der Zähler weiterhin durch 64 teilbar. Damit wird erneut geprüft. Die Abfrage verwendet unter `GUARD_REFRESH` die Windows-Funktion `K32GetPerformanceInfo`. 1.000 aufeinanderfolgende abgelehnte Anfragen können somit 1.000 Systemabfragen erzeugen.

Zusätzlich wird der VRAM-basierte Grenzwert über `adapter_memory()` vor der Prüfung des erreichten Limits bestimmt. Diese Funktion ruft `GetDesc1()` auf.

#### 3. Betroffene Hardware

| GPU-Klasse | Aktuelles Prehydrate-Limit |
| --- | --- |
| RTX 3060 8 GB | `128` |
| Arc B580 12 GB | `256` |
| RTX 4080 16 GB | `512` |
| Unbekannte Speichergröße | `256` |

Die Commit-Reserve betrifft den Systemspeicher. Sie ist von lokalem VRAM zu unterscheiden.

#### 4. Lösungsentwurf

- Den erfolgreichen Adapter-Speicherwert pro initialisiertem Adapter zwischenspeichern.
- Den Zeitpunkt der letzten negativen Commit-Prüfung speichern.
- Während einer bestätigten Pausierung nur einen gleichzeitigen erneuten Prüfer zulassen.
- Neue Keep-Anfragen bis zur nächsten tatsächlichen Prüfung konservativ ablehnen.
- Den bestehenden Hintergrundprüfer und die 4-/6-GiB-Hysterese erhalten.

#### 5. Bitgleichheit

Betroffen ist ausschließlich die zusätzliche PSO-Residenzplanung. Eine benötigte Pipeline muss weiterhin vollständig und mit unverändertem Schlüssel hergestellt werden. Das Blob-Scoping nach Adapter, Treiber und PIX bleibt unangetastet.

#### 6. Wirkung und Verifikation

- **Erwartung:** Deutliche Verringerung wiederholter Systemabfragen unter niedrigem Commit-Headroom.
- Test mit simulierten Commit-Werten, mehreren konkurrierenden PSO-Anfragen, erneuter Freigabe nach ausreichendem Headroom und Adapter-Neuinitialisierung.
- Zielgröße ist die Anzahl der Systemabfragen pro 1.000 abgelehnten Anfragen sowie die P99-Erstellungszeit.

---

<a id="fund-12"></a>

### Fund 12 — Zwei aufeinanderfolgende Queue-Waits lassen sich auf einen reduzieren

`[FPS-CPU]` `[FPS-GPU]` `[Cache: NONE]` · **Nachweis A**

#### 1. Code-Nachweis

- `G/host.rs:6335–6375` berechnet `shared` und `untold`.
- `G/host.rs:11660–11671` ruft anschließend zweimal `order()` auf.
- `G/host.rs:11296–11315` stellt den eigentlichen Queue-Wait ein.
- `G/host.rs:11416–11422` erzeugt die monoton steigenden Host-Fence-Werte.

#### 2. Ursache

Folgende Folge ist möglich:

```text
Graphics.Wait(Compute, 7)
Graphics.Wait(Compute, 9)
ExecuteCommandLists(...)
```

Zwischen den beiden Waits befindet sich in diesem Kontrollfluss keine notwendige GPU-Arbeit.

#### 3. Sicherheitsbeweis

Für denselben monoton steigenden Host-Fence gilt:

$$
(F \geq 7) \land (F \geq 9) \iff F \geq 9
$$

Ein einziger Wait auf `9` erfüllt beide Bedingungen. Das gilt nur innerhalb derselben tatsächlichen Fence-Zeitlinie und bei unveränderter Queue-Reihenfolge. Ein Vergleich numerischer Werte unterschiedlicher Queues wäre unzulässig.

#### 4. Lösungsentwurf

Das bereits auf der Compute-Seite verwendete Maximum-Verfahren aus `G/host.rs:11694–11717` auch auf der Graphics-Seite einsetzen. Die diagnostische Ursache kann getrennt aus dem stärkeren tatsächlich erforderlichen Wert bestimmt werden.

#### 5. Bitgleichheit

Die resultierende Menge zulässiger GPU-Ausführungen bleibt unverändert. Alle Daten- und Ressourcenabhängigkeiten bleiben bestehen.

#### 6. Wirkung und Verifikation

- Pro betroffenem Aufruf entfällt maximal ein `ID3D12CommandQueue::Wait`.
- Der letzte erforderliche Fence bleibt identisch. Eine Verringerung der tatsächlichen GPU-Wartezeit ist deshalb nicht garantiert.
- Ein einfacher Test über sämtliche Kombinationen aus `shared`, `untold`, `waited` und `completed` kann die Äquivalenz vollständig prüfen.

---

<a id="fund-13"></a>

### Fund 13 — Fehlgeschlagene Readbacks können als erfolgreich abgeschlossen gelten

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P1** · **Nachweis A**

#### 1. Code- und Binärnachweis

- `G/copyback/readbacks.rs:574–621`
- `G/copyback/readbacks.rs:139–151, 683–705`
- `G/host.rs:8261–8263, 15948–15968`
- `G/watch.rs:1454–1482`
- `G/wcheap.rs:228–239, 755–762`
- `A/hooks.rs:1939–1947`

Ghidra bestätigt bei `0x145121690` die Berechnung einer Lock-Größe aus Elementanzahl und dem unteren 12-Bit-Anteil eines Stride-Feldes. `0x144E8ABE0` verarbeitet beim Unlock unter anderem den gemappten Zeiger bei Offset `+0x10` sowie Ressourceninformationen bei `+0x30`.

#### 2. Ursache

In `land()` wird der Eintrag zunächst aus `in_air` entfernt. Anschließend wird die Readback-Ressource gemappt und in den Gastadressraum geschrieben.

`write_mapped()` liefert nach fehlgeschlagenem Gesamttransfer und erfolglosen 64-KiB-/4-KiB-Wiederholungen einen booleschen Fehlerwert zurück. Dieser Rückgabewert geht in der Closure verloren. Danach werden trotzdem ausgeführt:

- `finish_land(title_hash(rb))`
- Aktualisierung von `landed_sent`
- Erhöhung von `LANDED`
- Verbuchung der übertragenen Bytes

#### 3. Sicherheitsanalyse

Bei einem teilweisen Fehler kann der neue Hash eine Mischung aus alten und neuen Daten beschreiben. Der spätere Vergleich beim Schließen kann diese Mischung anschließend als unverändert einstufen. Der Fehlerpfad bei fehlgeschlagenem `Map()` entfernt ebenfalls den Eintrag vor Abschluss der eigentlichen Übertragung.

#### 4. Lösungsentwurf

Die Fertigstellung als Transaktion behandeln:

```rust
enum Landing {
    Complete,
    ResourceGone,
    RetryRequired,
    Failed,
}
```

`our_write()` kann bereits generische Rückgabewerte transportieren. Der boolesche Rückgabewert muss daher bis zur Landing-Entscheidung erhalten bleiben.

Zusätzlich erforderlich:

- Prüfen der noch gültigen Ressourcengeneration.
- Korrektes Beenden eines begonnenen Seqlock-Schreibabschnitts.
- Kein Veröffentlichen eines erfolgreichen Hashes nach Teilfehler.
- Kein späteres Zurückschreiben in eine inzwischen anderweitig verwendete Adresse.

#### 5. Bitgleichheit

Der erfolgreiche Normalpfad kopiert exakt dieselben Bytes. Im Fehlerfall darf der Host die Daten erst dann als aktuell veröffentlichen, wenn ihre vollständige Übertragung nachgewiesen ist.

#### 6. Wirkung und Verifikation

- **Erwartung:** Hauptsächlich höhere funktionale Stabilität.
- Tests mit simulierten Schreibfehlern in der ersten, mittleren und letzten 4-KiB-Seite sowie fehlgeschlagenem `Map` und konkurrierender Ressourcenfreigabe.
- Zusätzlich muss die Seqlock-Sequenz nach jedem Ausgang wieder einen gültigen Zustand besitzen.

---

<a id="fund-14"></a>

### Fund 14 — Heapfeed kann unbegrenzt aktiv auf einen verzögerten Schreiber warten

`[Mikroruckler]` `[Cache: NONE]` · **Nachweis B**

#### 1. Code-Nachweis

- `G/heapfeed.rs:1457–1497` registriert laufende Schreibvorgänge.
- `G/heapfeed.rs:1512–1516` führt deren Kopien außerhalb des Shard-Locks aus.
- `G/heapfeed.rs:1555–1588` sammelt die aktuelle Generation.
- `G/heapfeed.rs:1637–1653` wartet über Spin und `yield_now()`.
- `G/heapfeed.rs:3109–3110, 3223–3226` wartet vor der Freigabe des Submit-Coalescers.
- `G/host.rs:12627–12640` bindet den Drain in die Submission ein.

#### 2. Ursache

Nach 64 Spin-Durchläufen wechselt der Code dauerhaft zu `yield_now()`. Wurde ein Schreiber nach seiner Anmeldung unterbrochen, kann der Submission-Thread währenddessen immer wieder zur Ausführung kommen und denselben Zustand erneut überprüfen. Die Sicherheitsbedingung ist sinnvoll; das Problem ist die Warteform.

#### 3. Sicherheitsanalyse

Ein vorzeitiges Fortschalten der Generation oder eine zeitbasierte Freigabe wäre falsch. Die Upload-Daten könnten noch unvollständig sein.

#### 4. Lösungsentwurf

Nach einer kurzen aktiven Wartephase auf eine ereignisbasierte Benachrichtigung wechseln:

- Der letzte Schreiber einer Generation veröffentlicht seinen Abschluss mit `Release`-Semantik.
- Der wartende Thread prüft die Bedingung mit `Acquire`-Semantik.
- Die Benachrichtigung erfolgt nur, wenn tatsächlich ein wartender Thread vorhanden ist.
- Die Generation bleibt währenddessen unverändert geschützt.
- Eine vorhandene Windows-Adresswartefunktion oder eine sorgfältig implementierte Bedingungsvariable wäre geeignet.

#### 5. Bitgleichheit

Unverändert bleibt die Bedingung, dass alle vorherigen Schreiber vollständig abgeschlossen sein müssen. Lediglich die CPU verbraucht während einer längeren Unterbrechung weniger aktive Rechenzeit.

#### 6. Wirkung und Verifikation

- **Erwartung:** Besonders interessant auf 6C/12T-Systemen oder bei starker CPU-Auslastung. Bei kurzen Kopien kann eine zusätzliche Benachrichtigung auch Kosten verursachen.
- Tests mit einem gezielt verzögerten Schreiber, mehreren Generationen und konkurrierenden Submit-Versuchen. Die bestehende Testfamilie ab `G/heapfeed.rs:4285` eignet sich für die Erweiterung.

---

<a id="fund-15"></a>

### Fund 15 — Device15-SRV-Fehler gehen an der Schnittstelle verloren

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P1** · **Nachweis A**

#### 1. Code-Nachweis

- `G/byteviews.rs:36–56` definiert die angepasste ABI.
- `G/byteviews.rs:81–109` prüft `Device15` und `OPTIONS22`.
- `G/byteviews.rs:119–162` erzeugt die SRV über Byte-Offset.
- `G/descriptor/host.rs:1703–1719` verwendet diesen Weg für Raw-SRVs.
- `G/descriptor/host.rs:3448–3485` verwendet ihn für weitere Buffer-Views.

Die `OPTIONS22`-Prüfung des zweiten Feldes entspricht dem offiziellen `CreateByteOffsetViewsSupported`-Feld: [Microsoft DirectX-Headers – d3d12.h](https://raw.githubusercontent.com/microsoft/DirectX-Headers/main/include/directx/d3d12.h).

#### 2. Ursache

`byteviews::srv()` erhält ein `HRESULT`. Bei einem Fehler wird einmal gewarnt. Die Funktion selbst gibt jedoch `()` zurück. Der aufrufende Descriptor-Pfad kann anschließend trotzdem `Some((on_grid, shift))` zurückgeben.

Damit besitzt der Aufrufer keinen belastbaren Nachweis, dass die gewünschte View tatsächlich angelegt wurde. Die revidierten D3D12-View-Funktionen wurden ausdrücklich um Fehlerberichte über `HRESULT` erweitert: [DirectX-Specs – Revised Create Views](https://microsoft.github.io/DirectX-Specs/d3d/D3D12RevisedCreateViews.html).

#### 3. Sicherheitsanalyse

Ein fehlgeschlagener Erstellungsaufruf darf nicht als erfolgreiche Bindung behandelt werden. Welchen Inhalt der Zielslot anschließend besitzt, sollte ausschließlich anhand des garantierten API-Verhaltens beurteilt werden. Ein bestimmter alter Inhalt ist für die Fehlerfeststellung nicht vorauszusetzen.

#### 4. Lösungsentwurf

Die Schnittstelle auf ein kontrolliertes Ergebnis umstellen:

```rust
fn srv(/* bestehende Parameter */) -> Result<(), ViewError>
```

Erst nach erfolgreicher Erstellung darf die View als hergestellt veröffentlicht werden. Bei einem alternativen Darstellungsweg müssen Bytebereich, Stride, Format, Komponentenabbildung, Alias-Beziehungen und Schreibsichtbarkeit identisch bleiben. Eine Null-View oder ein abgeschnittener Bereich wäre keine zulässige Ersatzlösung.

#### 5. Bitgleichheit

Bei korrekter Herstellung bleiben sämtliche Descriptor-Bytes und Buffer-Adressen identisch. Der Fehlerpfad verhindert lediglich die falsche Erfolgsmeldung. Eine erfolgreiche Wiederherstellung ist nur mit einer nachgewiesen äquivalenten View zulässig.

#### 6. Wirkung und Verifikation

Besonders relevant für die genannte Arc-B580-Konfiguration mit aktivierten Device15-Byteviews.

Testmatrix:

- Offset knapp unter und über 4 GiB.
- Raw-, Structured- und Typed-SRVs.
- Nichttrivialer Stride.
- Absichtlich verweigertes `HRESULT`.
- Erneute Verwendung eines vorher belegten Descriptor-Slots.

Alle erfolgreichen Wege müssen dieselben Shader-Lesewerte erzeugen.

---

<a id="fund-16"></a>

### Fund 16 — Eine beweisbar exakte ganzzahlige UMin-Optimierung fehlt

`[FPS-GPU]` `[Cache: FULL]` · **Nachweis A/C**

#### 1. Code-Nachweis

- `S/emit/bitcode/opt.rs:1896–2006` berechnet obere vorzeichenlose Schranken.
- `S/emit/bitcode/opt.rs:2052–2056` prüft überlauffreie Addition.
- `S/emit/bitcode/opt.rs:2142–2164` vereinfacht ein entsprechendes `UMax`-Muster.
- `S/emit/bitcode/opt.rs:2166–2177` behandelt bei `UMin` bislang andere Fälle.
- `S/emit/bitcode/opt.rs:3191–3255` enthält weitere Vereinfachungen.
- `S/emit/bitcode/opt.rs:747–752` entfernt tote Instruktionen.
- `S/emit/bitcode/opt.rs:7323–7375` enthält wichtige Schutztests.

#### 2. Ursache

Die bestehende Range-Analyse kann für bestimmte Werte beweisen, dass eine Addition nicht überläuft. Damit lässt sich zusätzlich dieses Muster vereinfachen:

```text
umin(x, x + y) → x
```

Voraussetzung ist eine definierte vorzeichenlose Addition ohne Überlauf.

#### 3. Mathematischer Beweis

Für `u32` gilt bei

$$
0 \leq x,\quad 0 \leq y,\quad x + y \leq 2^{32} - 1
$$

unmittelbar

$$
x + y \geq x
$$

und folglich

$$
\min(x, x + y) = x.
$$

Beispiel:

```text
x = a & 0xFFFF
y = b & 0x00FF
max(x + y) = 65_790
```

Die zulässige Obergrenze liegt weit unter dem maximalen `u32`-Wert. DXIL-Opcode `40` besitzt genau diese vorzeichenlose Minimum-Semantik: [Microsoft DirectXShaderCompiler – DXIL Specification](https://raw.githubusercontent.com/microsoft/DirectXShaderCompiler/main/docs/DXIL.rst).

#### 4. Lösungsentwurf

Im vorhandenen `INT_RANGE`-Pass die bereits für Opcode `39` verwendete Mustererkennung symmetrisch für Opcode `40` ergänzen:

- Identischer SSA-Term.
- Geprüfte Breite von 32 Bit.
- Erfolgreicher `add_cannot_wrap()`-Nachweis.
- Ausschluss undefinierter Operanden.
- Beide Argumentreihenfolgen unterstützen.

#### 5. Sicherheitsanalyse

Der wichtige Gegenfall lautet:

```text
x = 0xFFFFFFFF
y = 1
x + y = 0
umin(x, x + y) = 0
```

Hier muss die Optimierung abgelehnt werden. Die vorhandenen Schutztests für dynamische Buffer-Offsets müssen vollständig erhalten bleiben. `fast_fp`, F16 und FP32 werden nicht berührt.

#### 6. Wirkung und Verifikation

Pro erfolgreichem Treffer entfällt eine `UMin`-Operation. Bei ausschließlicher Verwendung der Summe kann zusätzlich die Addition verschwinden (1–2 DXIL-Operationen pro Treffer). Ob daraus ein messbarer GPU-Gewinn entsteht, hängt von der Trefferquote und dem Treiber-Compiler ab.

**Freigabestatus:** `PARK`, bis die Trefferquote auf einem identischen Shader-Korpus bestimmt wurde.

---

<a id="fund-17"></a>

### Fund 17 — Die eingegrenzte RT-UAV-Barriere berücksichtigt den Positionspool nicht vollständig

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **P1** · **Nachweis B**

#### 1. Code- und Binärnachweis

- `G/rt.rs:177–188` definiert den gemeinsamen Positionspool.
- `G/rt.rs:2272–2300` verarbeitet Rehydrate-Batches.
- `G/rt.rs:3420–3440` sammelt Positionsschreibvorgänge.
- `G/rt.rs:3568–3571` führt diese aus.
- `G/rt.rs:3843–3849` schreibt über eine gebundene UAV.
- `G/rt.rs:3605–3620` erzeugt die eingegrenzte Abschlussbarriere.
- `G/draw.rs:3942–3956` bindet den Positionspool für spätere Shader.
- `G/rt.rs:2431–2436` berücksichtigt ihn bereits in einem anderen Kopierpfad.

Ghidra bestätigt die Rehydrate-Aufrufstellen bei `0x140EA6C60` und `0x142490A20` (beide verwenden `RehydrateRaytracingAccelerationStructureBatched2X`).

#### 2. Ursache

Die neue gezielte Abschlussbarriere umfasst:

- Zielressourcen der Beschleunigungsstrukturen.
- Optionalen Postbuild-Buffer.
- Optionalen Scratch-Buffer.

Der durch `write_copies()` beschriebene separate Positionspool befindet sich in dieser Liste nicht. LarpCity verwendete an derselben Stelle eine globale UAV-Barriere.

#### 3. Sicherheitsanalyse

Ein tatsächlich falsches Ergebnis setzt einen abhängigen Folgezugriff ohne anderweitig ausreichende Synchronisation voraus. Einige nachfolgende Pfade besitzen bereits eigene Barrieren (z. B. `G/rt.rs:3244`). Deshalb ist hier keine pauschale Aussage über beschädigte RT-Bilder zulässig.

Die Microsoft-Spezifikation definiert den Unterschied zwischen einer globalen UAV-Barriere und einer auf eine bestimmte Ressource bezogenen Barriere eindeutig: [Microsoft Learn – D3D12_RESOURCE_UAV_BARRIER](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_resource_uav_barrier).

#### 4. Lösungsentwurf

Die tatsächlichen UAV-Schreibziele des Batches gemeinsam erfassen. Wenn `writes` nicht leer ist und der eingegrenzte Abschlussweg verwendet wird, den Positionspool einmal in die Menge der erforderlichen Abschlussbarrieren aufnehmen. Die vorhandene Deduplizierung kann dafür weiterverwendet werden.

#### 5. Bitgleichheit

Die kopierten Positionsdaten, Beschleunigungsstrukturen und RT-Shader bleiben unverändert. Der zusätzliche Barrier-Eintrag stellt lediglich die erforderliche Sichtbarkeit eines bereits ausgeführten Schreibzugriffs sicher.

#### 6. Wirkung und Verifikation

- Kosten: maximal eine weitere ressourcenbezogene UAV-Barriere je betroffenem Batch.
- Zu testen ist eine Folge aus Rehydrate, Positions-Dispatch und unmittelbar anschließendem Positionsleser mit absichtlich unterschiedlichen Datenmustern.
- Die 86 RT-Replacements bleiben unverändert.

---

## 5. Zusätzliche Ergebnisse zu Audio, HLE und Speicher

### 5.1 Audio — Der aktuelle Stock-Modus entspricht funktional nicht vollständig der Konsole

`[Bug/Spec/Multi-Vendor]` `[Cache: NONE]` · **Nachweis A**

#### Beleg

Ghidra zeigt bei `0x141E7F580`:

- Initialisierung des Feldes bei `+0xE10` mit vier Blöcken.
- Vorbefüllung über `0x145267720`.
- Eine Schleifengrenze entsprechend `Blockanzahl − 1`.

Bei `0x1443AE310` ergibt die dekompilierte Verbrauchsbedingung:

```text
4 × angeforderte Frames < verfügbare Bytes
```

Legend[FAC] verändert in `A/hooks.rs:376–415` die Blockanzahl, den Inline-Mix und die Unterlaufbedingung. Der Eintrag bei `T/hooks.rs:2156–2157` benennt den ursprünglichen Vergleich bei RVA `0x43AE4A5`.

#### Ursache und Sicherheitsanalyse

Die geänderte Vergleichsbedingung erlaubt den Verbrauch bei Gleichheit. Dieser Unterschied besteht auch dann, wenn die Blockanzahl auf vier eingestellt wird.

Zusätzlich beschreibt `L/settings_ini.rs:159–164` den automatischen Modus mit höchstens 16 GB RAM beziehungsweise sechs P-Cores. Die tatsächliche Entscheidung in `A/hooks.rs:343–346` benutzt höchstens 18 GiB RAM oder zwölf für den Titel verfügbare logische Prozessoren. `H/modules/placement.rs:304–309` bestätigt die Ermittlung über Masken beziehungsweise verfügbare Parallelität.

#### Entwurf, Wirkung und Tests

- Die Launcher-Beschreibung sollte die tatsächliche Auswahl wiedergeben. Das ist unmittelbar ohne Änderung des Audio-Outputs möglich.
- Für eine strenge Konsolenreferenz muss die ursprüngliche Verbrauchsbedingung gesondert gegen den derzeitigen Anti-Crackle-Weg geprüft werden. Einen Wechsel würde ich erst nach einem Vergleich von PCM-Daten, Ringfüllstand und Unterlaufverhalten freigeben.
- Die automatisch vergrößerten Puffer sind eine bewusst abweichende Latenzstrategie. Eine vollständige funktionale Xbox-Parität kann dafür momentan nicht bestätigt werden.

### 5.2 VRAM — 8, 12 und 16 GB werden unterschiedlich behandelt

#### Aktuelles Verhalten

`G/pager.rs:189–205, 229–267, 293–323` enthält drei wichtige Entscheidungen:

- Das automatische Absenken des Streaming-Budgets greift nur unterhalb von 10 GiB physischem Grafikspeicher.
- Bei kleineren Karten wird ungefähr ein Drittel des kleineren Wertes aus physischem Speicher und Prozessbudget angesetzt (Untergrenze `2.400 MiB`).
- Die Kategorieverteilung schützt weitere Inhaltsgruppen über eine angestrebte 85%-Grenze und eine Begrenzung ihres gemeinsamen Anteils.

| Konfiguration | Automatische Absenkung | PSO-Prehydrate | Wichtigster Prüfpunkt |
| --- | --- | --- | --- |
| RTX 3060 8 GB | Ja, bei gültigem Budget | `128` | Streaming-Spitzen, lokales DXGI-Budget |
| Arc B580 12 GB | Nein | `256` | `GPU_UPLOAD`, Byteviews, Budgetdruck |
| RTX 4080 16 GB | Nein | `512` | Queue-Überlappung, CPU-Limit |
| RDNA2/3/4 mit 8 GB | Ja, bei gültigem Budget | `128` | Streaming, Wave64, Barrier-Validierung |
| RDNA2/3/4 mit 12 GB | Nein | `256` | Wave64, Residency |
| RDNA2/3/4 mit 16+ GB | Nein | `512` | Async Compute und Queue-Überlappung |

#### Bewertung

Die physische VRAM-Größe legt das verfügbare Prozessbudget nicht fest. DXGI liefert dafür veränderliche Werte wie `Budget` und `CurrentUsage`: [Microsoft Learn – DXGI_QUERY_VIDEO_MEMORY_INFO](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/ns-dxgi1_4-dxgi_query_video_memory_info).

Ein automatisches aggressives Absenken der Spielbudgets würde die Streaming-Entscheidungen des Titels verändern. Für den verlangten 1:1-Modus würde ich zuerst die Host-Kosten der zusätzlichen Ressourcen, Uploads, PSOs und zurückgehaltenen Objekte reduzieren.

### 5.3 Intel Arc B580 — Drei voneinander unabhängige Prüfbereiche

- **`WaveLaneCountMin = 16`:** `G/host.rs:3285–3286` liest Minimum und Maximum aus und übergibt das Maximum an die Shader-Übersetzung. `S/emit/lower.rs:4749–4758` erkennt den Wave32-Host anhand des Maximums. `S/emit/lower.rs:5067, 5212–5214` behandelt die Aufteilung und gegebenenfalls die Festlegung der Wave-Größe. Damit ist ein gemeldetes Minimum von 16 allein kein Nachweis einer fehlerhaften Übersetzung. Entscheidend sind die für den konkreten Shader zugelassenen Wave-Größen sowie dessen explizite Anforderungen ([Microsoft – HLSL Wave Size](https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_WaveSize.html)). Die prioritären Tests auf Arc sind maskierte Reduktionen, Lane-Zugriffe und der Exchange-Pfad für Wave64.
- **`GPU_UPLOAD`:** `G/host.rs:20015–20027` prüft `GPUUploadHeapSupported` über `OPTIONS16` und wählt bei Unterstützung bereits den `GPU_UPLOAD`-Weg. Eine zusätzliche Intel-spezifische Erzwingung wäre überflüssig ([Microsoft – D3D12 GPU Upload Heaps](https://microsoft.github.io/DirectX-Specs/d3d/D3D12GPUUploadHeaps.html)).
- **`Device15`:** Der relevante konkrete Fehler ist **Fund #15**. Gerade bei funktionierenden Capability-Abfragen muss das Ergebnis der einzelnen View-Erstellung weitergereicht werden.

---

## 6. Sackgassen und derzeit nicht lohnende Änderungen

### 6.1 Die 25-ms-Fence-Wartezeit pauschal reduzieren — Verdikt: `DECLINE`

Ghidra zeigt bei `0x144FB0AD0` die titeltypische Vergleichslogik mit Bit 55, `monitorx` und einem alternativen Schlafpfad. `A/hooks.rs:50–110` bildet die Wrapping-Prüfung nach; `G/fence.rs:107–110, 225–229, 254–269` stellt die beobachtete Adresse und den Wake-Aufruf bereit. Die 25 ms sind eine Timeout-Grenze. Eine vorherige Benachrichtigung kann den Wartevorgang beenden. Eine pauschale Reduktion würde zusätzliche Wakeups erzeugen; für eine behauptete regelmäßige 25-ms-Blockade fehlt der Nachweis.

### 6.2 Quadratische BVH-Scratch-Suche sofort durch einen komplexen Index ersetzen — Verdikt: `PARK`

`G/rt.rs:2154–2164, 2224–2225` durchsucht für einen Scratch-Bereich sämtliche Adressen; `G/rt.rs:3582–3594, 3908–3923` untersucht bereits aktive Scratch- und Zielbereiche. Der theoretische schlimmste Fall für 4.096 vollständig disjunkte Jobs umfasst rund 33,55 Millionen Bereichsprüfungen. Ghidra relativiert die praktische Bedeutung erheblich:

| Engine-Funktion | Beobachtete Batch-Grenze |
| --- | --- |
| `0x140FE4E50` | `16` |
| `0x142490110` | `16` |
| `0x140EA6C60` | `16` |
| `0x142490A20` | `16` |

Die untersuchten Build- und Rehydrate-Schleifen reichen ihren Batch beim Überschreiten von `0xF` ein. Bei 16 disjunkten Build-Jobs ergeben sich höchstens rund 496 Vergleiche. Ein zusätzlicher sortierter Baum oder Intervallindex ist ohne Profilnachweis kaum zu rechtfertigen.

### 6.3 Mehr DirectStorage-Threads — Verdikt: `PARK`

`H/modules/dstorage.rs:608–625` skaliert die Anzahl der Worker bereits anhand verfügbarer Prozessoren und Hintergrundkerne; `H/modules/dstorage.rs:667–705` gibt den Scheduler-Lock vor der eigentlichen Verarbeitung frei. Eine pauschale Erhöhung würde die Konkurrenz zu Recording-Threads, Textur-Workern und Audio verstärken können. Für zusätzliche Worker fehlt ein belastbarer Engpassnachweis.

### 6.4 Größere globale Barrier-Deduplizierung — Verdikt: `REQUEST-CHANGES` vor weiterer Ausweitung

`G/barriers.rs:842–851` dedupliziert globale Barrieren bereits. `G/host.rs:13419–13450` sammelt globale und texturbezogene Barrieren getrennt; `G/barriers.rs:1310–1331` gibt die globalen Gruppen vor den Texture-Gruppen aus. Dadurch kann bei mehreren ursprünglich getrennten Barrier-Aufrufen die Reihenfolge unterschiedlicher Gruppentypen verändert werden. Die offizielle Spezifikation definiert die Reihenfolge anhand von API-Aufruf, Gruppenindex und Eintragsindex ([DirectX-Specs – Barrier Ordering](https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html)). Vor einer weiteren Zusammenfassung wäre ein differentieller Test auf die ursprüngliche Gruppenreihenfolge und überlappende Ressourcen erforderlich.

### 6.5 Globale Deaktivierung von `fast_fp` — Verdikt: `DECLINE`

Fund #6 erfordert die genaue Behandlung einer bestimmten Klasse von Reduktionsbäumen. Ein globaler Eingriff würde zahlreiche unabhängig sichere Shader verteuern und die interne Reihenfolge einer Wave-Summe trotzdem nicht garantieren.

### 6.6 Weitere RT-Replacements oder Software-BVH — Verdikt: `DECLINE`

In den untersuchten RT-Pfaden existieren konkrete Möglichkeiten zur Verbesserung der Synchronisation und Lebensdauer. Es gibt keinen Beleg, dass die bestehenden DXR-Replacements durch einen emulierten BVH-Weg ersetzt werden sollten.

### 6.7 DLSS-/FSR-Jitter oder Bewegungsvektoren zur FPS-Steigerung verändern — Verdikt: `DECLINE`

`G/dlss.rs:1755–1769, 1811–1815` verarbeitet Jitter, Skalierung, Exposure, Reset und die FSR-Weiterleitung getrennt; `G/fsr.rs:456–481` besitzt eine eigene Layout-Brücke für die entsprechende FFX-Bibliothek. Die Änderung der zeitlichen Eingabedaten würde den rekonstruierenden Algorithmus beeinflussen; eine Bitgleichheit wäre dafür nicht nachgewiesen.

### 6.8 `sendprep` als aktiven Standardengpass behandeln — Verdikt: `PARK`

`G/host/sendprep.rs:33–38, 444–448` zeigt, dass dieser Pfad standardmäßig deaktiviert ist. Die neue Implementierung darf deshalb ohne explizite Aktivierung nicht als Ursache eines regulären Performance-Problems gewertet werden.

---

## 7. Empfohlener Implementierungsplan

### Phase A — Korrektheit der GPU-Ausführung

| Reihenfolge | Änderung | Grobe Größenordnung | Neue Flags | Cache |
| --- | --- | --- | --- | --- |
| 1 | Vollständige Queue-Fertigstellung und Ressourcenlebensdauer (#1) | 150–300 LOC | `0` | `NONE` |
| 2 | Tiefenpass am tatsächlichen Übergang (#2) | 200–450 LOC | `0` | `NONE` |
| 3 | Vollständige Plane-Slot-Reservierung (#4) | 80–160 LOC | `0` | `NONE` |
| 4 | Compute-Barrier-Kompatibilität (#5) | 80–180 LOC | `0` | `NONE` |
| 5 | Geordnete Present- und Wait-Verarbeitung (#3) | 180–400 LOC | `0` | `NONE` |
| 6 | Readback- und Device15-Fehlerweitergabe (#13, #15) | 100–220 LOC | `0` | `NONE` |

*(Hinweis: Plus #17 RT-Positionspool im eingegrenzten UAV-Barrier — `Cache: NONE`.)*  
Die Größenordnungen sind Entwurfsschätzungen für die Produktionslogik; Regressionstests kommen zusätzlich hinzu.

### Phase B — Performance mit geringerem Risiko

| Reihenfolge | Änderung | Grobe Größenordnung | Hot-Path-Wirkung |
| --- | --- | --- | --- |
| 1 | Pager-FIFO komprimieren (#7) | 60–130 LOC | Weniger Speicher und Scans |
| 2 | Upload-Wait ohne vollständige `Touch`-Berechnung (#10) | 30–70 LOC | Weniger Allokationen und Lock-Arbeit |
| 3 | Graphics-Waits zusammenführen (#12) | 10–30 LOC | Weniger Queue-Aufrufe |
| 4 | PSO-Commit-Prüfungen zusammenfassen (#11) | 40–90 LOC | Weniger Systemaufrufe |
| 5 | Texture-Drain über bereits geprüfte Einträge fortsetzen (#9) | 40–100 LOC | Weniger wiederholte Scans |

`Cache: NONE`. Keine neue Konfigurationsvariable erforderlich.

### Phase C — Größter möglicher GPU-Hebel

Die Present-Abhängigkeit aus **Fund #8** zunächst messen und nach vollständiger Ressourcenabdeckung klassifizieren. Dafür die vorhandenen Diagnosemöglichkeiten erweitern und folgende Größe bestimmen:

> **Messgröße:** Zeit zwischen dem letzten tatsächlich benötigten Compute-Ergebnis und dem Ende des heute abgewarteten Compute-Fence.

Nur dieser Anteil kommt für eine zusätzliche sichere Überlappung infrage.

### Phase D — Gebündelter Shader-Track (`Cache: FULL`)

- FP32-Reduktionsbäume erhalten (#6).
- CPU- und GPU-Oracle erweitern.
- `UMin`-Trefferquote bestimmen (#16).
- Ausschließlich beweisbare integerbasierte Vereinfachungen übernehmen.
- Wave32, Wave64 und deren Aufteilung gemeinsam prüfen.
- Ein gemeinsamer vollständiger Shader-Cache-Rebuild.

---

## 8. Verifikationsprotokoll für eine spätere Umsetzung

### 8.1 Ein besonders wichtiger Messfehler

Der Branch verändert abhängig von der aktivierten Diagnostik seinen tatsächlich ausgeführten Code:

| Schalter bzw. Konfiguration | Einfluss |
| --- | --- |
| `LARP_GPU_TIMING=1` | Deaktiviert über `late()` den normalen vorausgeschickten Pfad |
| `--features diagnostics` | Deaktiviert Teile der Command-List-Zusammenfassung |
| `LARP_D3D12_DRED=1` | Deaktiviert ebenfalls Teile der Zusammenfassung |
| PIX-Capture | Verändert die Zulässigkeit der Zusammenfassung |
| `LARP_CARD_TIMES=1` | Aktiviert die vorhandenen GPU-Zeitmessungen |

Belege: `G/host.rs:4442–4445, 5669–5671`, `G/queues.rs:89–99`, `G/host.rs:13424–13432, 13525–13532`, `G/cardzones.rs:123–128`.

Ein ausschließlich mit `LARP_GPU_TIMING=1` ausgeführter Benchmark würde den wichtigsten neuen Async-Compute-Pfad nicht repräsentativ vermessen. Daher sind Performance- und Validierungsläufe getrennt erforderlich.

### 8.2 Hardwarematrix

| Plattform | Hauptschwerpunkte |
| --- | --- |
| RTX 4080 16 GB | Compute-Überlappung, Submission-CPU, Wave32 |
| RTX 3060 8 GB | P99, Streaming, PSO-Residenz, VRAM-Budget |
| AMD RDNA2 | Wave64-Oracle, Enhanced Barriers, Async Compute |
| AMD RDNA3 | Queue-Abhängigkeiten, FP32-Reduktionen |
| AMD RDNA4 | Shader-Korrektheit und Ressourcenstatus |
| Intel Arc B580 12 GB | Wave-Größen, Device15, `GPU_UPLOAD`, Barrier-Validierung |
| Linux/Proton | Vergleich der Queue- und Barrier-Semantik über den vorhandenen Übersetzungsweg |

### 8.3 A/B-Vergleich

Für jede Änderung werden drei identische Vergleichsstände empfohlen:

1. Lokale LarpCity-Basis `cc1a33fff23b4ab407ec6835af3c293e6e908561`.
2. Unverändertes Legend[FAC] `2165f1759044603319a09e426d6d378596624626`.
3. Legend[FAC] mit genau einer isolierten Änderung.

Pro GPU jeweils getrennte kalte und warme Caches, identische Eingaben, identische Auflösung und identische Upscaler-Einstellungen. **Frame Generation bleibt deaktiviert.**

Messgrößen:

- Native Durchschnitts-FPS.
- P50, P95, P99 und P99.9 der Framezeit.
- 1%- und 0,1%-Lows.
- Graphics- und Compute-Queue-Zeit.
- Dauer der Queue-Waits.
- Zeit unter `submitted`, `line()` und Pager-Sperren.
- GPU- und CPU-Speicherbelegung.
- Lokales DXGI-Budget und tatsächlicher Verbrauch.
- Anzahl der PSO-Systemabfragen.
- Descriptor-Fehler, Readback-Fehler und ausgelassene Plane-Draws.
- Identität der relevanten Render-Targets und Readback-Daten.

Alle Runtime-Verzeichnisse müssen getrennt vom Repository und vom Spielverzeichnis liegen.

### 8.4 Vorgesehene Build- und Test-Gates

*(Im Rahmen dieses Audits ausdrücklich nicht ausgeführt.)*

```powershell
cargo check --workspace --tests
cargo check --workspace --tests --features diagnostics
cargo check --workspace --features diagnostics
cargo test --workspace
cargo test -p larp-shader --features diagnostics
cargo test -p larp-gpu --lib legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory
cargo build --release -p larp
```

Zusätzlich für den Shader-Track:

```powershell
larp translate --jobs 8 <identischer-shader-korpus>
```

Dabei sind die offline ausgeführten Oracle-Tests, der DXIL-Bytevergleich und die vollständige Laufzeitmessung getrennt auszuwerten.

---

## 9. Abschließendes Urteil

Meine Reihenfolge für Legend[FAC] wäre:

1. Die tatsächliche Fertigstellung aller beteiligten GPU-Queues absichern (#1).
2. Tiefenpässe (#2) und Present-Waits (#3) semantisch korrekt einordnen.
3. Den quadratischen Pager-Pfad (#7) beseitigen.
4. Unnötige `Touch`-Berechnungen (#10) und doppelte Queue-Waits (#12) entfernen.
5. Die verbleibende GPU-Wartezeit vor Present (#8) vermessen und ausschließlich nachgewiesen unabhängige Arbeit überlappen.
6. FP32-Wave-Reduktionen (#6) in einem eigenen, oracle-verifizierten Shader-Track korrigieren.

Der aus meiner Sicht wertvollste neue Performance-Befund ist die Kombination aus dem wachsenden Streaming-FIFO (#7) und der praktisch vollständigen Compute-Abhängigkeit des normalen Present-Pfads (#8). Beide Probleme besitzen einen konkreten, nachprüfbaren Mechanismus und benötigen keine grafischen Qualitätseinbußen.

Der wichtigste Stabilitätsbefund bleibt jedoch die fehlende vollständige Fence-Abdeckung (#1). Solange eine Submission bereits als abgeschlossen gelten kann, während ihre zusätzliche Graphics-Arbeit noch läuft, ist eine belastbare Bewertung der neuen Async-Compute-Optimierungen schwierig.

*Audit abgeschlossen. Der Quellcode, die Spieldateien und das Ghidra-Projekt wurden unverändert belassen. Sämtliche Performance-Gewinne und die Hardwarevalidierung stehen entsprechend dem READ-ONLY-Auftrag noch aus.*
