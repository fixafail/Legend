# Legend[FAC] Benchmark, Capture & A/B Telemetry Toolkit (`tools/bench/`)

Dieses Verzeichnis stellt alle Mess-, Auswertungs- und Benchmark-Werkzeuge für **Legend[FAC]** direkt im Repository bereit. Alle Laufzeitdaten (Caches, Logs, Saves, Videos, Run-Ordner) werden weiterhin **strikt außerhalb** des Repositories und des schreibgeschützten Spielverzeichnisses unter `I:\1-gta6xbox\legend-run\` abgelegt.

---

## 1. Übersicht der Mess-Tools im Repository

| Tool | Pfad im Repo | Zweck |
| --- | --- | --- |
| **Runtime- & A/B-Bridge** | `tools/bench/legend_bridge.py` | Isolierte Starts, saubere `LARP_*`-Umgebung, automatischer Asset-Scan (DLSS/FSR/Streamline/Agility/Shader-Replace), RAM-Sampling, Graceful-`WM_CLOSE`-Shutdown, `summary.json`, `compare`, NVENC-`splitscreen` |
| **Standard-Benchmark (44 s)** | `tools/bench/routes/deck_orbit_44s.flight` + `deck_orbit.pad` | Native Kameradrehung um die stehende Figur auf der Terrasse. Der Spielstand bestimmt den Ort. |
| **Frame-Timing-Report** | `tools/frame-report/frame_report.py` | Aggregiert die 5-Sekunden-Fenster aus `play.log` (FPS, P50/P95/Worst, `delta-P95`, CPU-Prep, Draws, Drops, VRAM/Shared) — wird von `legend_bridge.py` automatisch eingebunden |
| **Tiefen-Log-Analyse** | `tools/measure/analyze.py` | Strukturierte JSON-/Markdown-Analyse von `play.log` (Schema in `tools/measure/report.schema.json`) |
| **Queue-Timing-Report** | `tools/queue-report/queue_timing.py` | Wertet Queue-Überlappung, Wait-Ursachen und `LARP_CARD_TIMES=1`-Zonen aus |

---

## 2. Externe Laufzeit- & Staging-Pfade (außerhalb des Repos)

- **Spielverzeichnis (100 % schreibgeschützt!):** `I:\1-gta6xbox\GTA6\game_scarlett_master.exe`
- **Isolierter Laufzeit-Root:** `I:\1-gta6xbox\legend-run\`
  - `bench-bin\Legend-FAC.exe` — gestagte Benchmark-Binary (neben `D3D12\D3D12Core.dll` Agility SDK 1.620!)
  - `cache-<tag>\` — isolierter Shader-/PSO-Cache (Standard warmer Cache: `cache-legend-v1-smoke`)
  - `data\` — isolierte Saves/Settings (read-only synchronisiert)
  - `runs\<YYYYMMDD-HHMMSS>-<label>\` — `play.log`, `summary.json`, `meta.json`, optionale Captures/Videos
- **Distributions-Ordner:** `I:\1-gta6xbox\Legend-dist\` (enthält `Legend-FAC.exe`, `D3D12\`, `dlss\`, `fsr\`, `streamline\`, `shader-replace\`, `SDL3.dll`)

> **Wichtig:** `Legend-FAC.exe` aus `target\release\Legend-FAC.exe` wird vor dem Testlauf per `Copy-Item -Force` nach `I:\1-gta6xbox\legend-run\bench-bin\Legend-FAC.exe` (und nach bestandener Abnahme identisch nach `I:\1-gta6xbox\Legend-dist\Legend-FAC.exe`, SHA-256 prüfen!) kopiert, weil in `bench-bin\D3D12\` das Agility SDK (`D3D12Core.dll`) liegt.

---

## 3. Pflicht-Workflow für saubere, vergleichbare Messungen

### Schritt 1 — Pre-Flight-Prüfung (vor jedem Live-Lauf!)

1. **Lokale Konsole prüfen (KEIN Remote Desktop!):** `query user` muss `>peacemaker console ... Aktiv` zeigen (0 aktive `rdp-tcp`-Sitzungen).
2. **Keine Alt-Prozesse und kein Hintergrund-`cargo`:** `Get-Process -Name Legend-FAC,larp,game_scarlett_master,cargo,rustc -ErrorAction SilentlyContinue` muss leer sein.
3. **Bridge-Preflight:**
   ```powershell
   python tools\bench\legend_bridge.py check --exe I:\1-gta6xbox\legend-run\bench-bin\Legend-FAC.exe
   ```

### Schritt 2 — Standard-FPS-Lauf am Haus (unverfälscht, warmer Cache, kein FG!)

```powershell
python tools\bench\legend_bridge.py run `
  --label <eindeutiges-label> `
  --exe I:\1-gta6xbox\legend-run\bench-bin\Legend-FAC.exe `
  --cache-tag legend-v1-smoke `
  --mode fps `
  --console series-x `
  --upscaler dlss `
  --display-mode borderless `
  --frame-rate 144 `
  --resolution 2560x1440 `
  --env LARP_UPSCALER_SCALE=quality `
  --env LARP_FRAME_GENERATION=off `
  --env "LARP_DATA_DIR=<isolierte Kopie des Terrassenspielstands>" `
  --bench-flight `
  --timeout 350
```

- **`--mode fps`** lässt `LARP_CARD_TIMES` und `LARP_D3D12_DRED` **aus** (keine Messverfälschung, volle Command-List-Zusammenfassung aktiv!).
- **`--mode profile`** aktiviert `LARP_CARD_TIMES=1` (für GPU-Zonen-/Bubble-Analyse — **niemals** für reine FPS-Vergleiche mit `--mode fps` mischen!).
- **8-GB-VRAM-Test:** zusätzlich `--card-budget 8192`.
- **FSR-Interop-Smoke-Test:** `--upscaler fsr` (prüft `fsr.rs` `LAYOUT_COMMON`-Brücke + `amd_fidelityfx_upscaler_dx12.dll`).
- **A/B-Vergleich zweier Läufe:**
  ```powershell
  python tools\bench\legend_bridge.py compare <run_dir_A> <run_dir_B>
  # Läufe mit verschiedenen --env-Werten werden abgelehnt, außer die Variable ist der Prüfling:
  python tools\bench\legend_bridge.py compare <run_dir_A> <run_dir_B> --vary LARP_RR
  ```
- **WICHTIG:** Niemals `LARP_GPU_TIMING=1` für normale Performance-Messungen setzen (schaltet `late()` und den Async-Compute-Pfad ab!). Niemals Frame Generation (FG) in FPS-Benchmarks aktivieren.

### Stadtkurs mit mitbewegtem Spieler

Für diesen Stadtkurs im obigen Aufruf die Routenoption durch beide folgenden Zeilen ersetzen.

~~~powershell
  --bench-flight tools\bench\routes\vice_city_player_60s.flight `
  --input-script tools\bench\routes\vice_city_camera.pad `
~~~

Der Spieler folgt der Kamera mit drei Metern Sollabstand und ausgeschalteter Kollision. Die Bridge verlangt die bestätigte Rückkehr zur Ausgangsposition und zum ursprünglichen Kollisionszustand. Für eine Bildkontrolle zusätzlich `--capture-keyframes` verwenden (0,2 s Intervall). Bei Zeitmessungen die Bildausgabe auslassen. Nur Läufe mit gleicher Route, Eingabe, Aufzeichnung und gleichem Profil direkt vergleichen. Die alte Referenzroute bewegt ausschließlich die Kamera.

Bei `player_flight` folgen Eingaben wie `b24s` und `b25s` der zuletzt gesetzten Kameraposition auf der Zeitachse der Route. Der Pad-Poller übernimmt sie bei der ersten Abfrage ab dem jeweiligen Zeitpunkt. Die Länge eines Tastendrucks in Millisekunden bleibt Echtzeit.

Bei einer reinen Streaming-Pause hält die Fluguhr bis einschließlich 2.000 ms an. Erst ein wieder aktiver Spielzustand innerhalb dieser Frist erlaubt die Fortsetzung oder den Abschluss am Ziel. Ein langer Frame bewegt die Kamera um höchstens 250 ms weiter. Die FPS-Messung zählt die tatsächlichen Framezeiten einschließlich der Pause. Für direkte FPS-Vergleiche die im Log gemeldeten Pausen und begrenzten Schritte getrennt ausweisen und Läufe ohne Eingriff der Fluguhr miteinander vergleichen.

### Selbst spielen ab einem festen Ort (nachts in der Stadt)

~~~powershell
  --bench-flight tools\bench\routes\play_night_city.flight `
  --timeout 3600 `
~~~

`mode play` misst nichts und beendet nichts. Die Route bestätigt das Startmenü, beendet die beiden
Eröffnungsskripte, stellt die Figur einmal an `spawn` ab (Position der Figur, nicht der Kamera) und die Uhr
einmal auf `time_of_day`. Bis die Umgebung geladen ist und `warmup_s` lang ohne Unterbrechung lief, hält sie die
Figur dort ohne Kollision fest. Ab `PLAY_START` im Log gehören Kamera, Uhr, Wetter und Steuerung wieder dem Spiel.
Ohne `--input-script` starten, sonst steuert die Eingabedatei mit. Nur mit einer Kopie der Spielstände in einem
eigenen `LARP_DATA_DIR` verwenden, denn das Spiel kann dort speichern.

### Kameradrehung am Haus (44 s)

`--bench-flight` ohne Pfad wählt die Terrassenroute mit der passenden Pad-Datei. Explizit entspricht das diesen Optionen.

~~~powershell
  --bench-flight tools\bench\routes\deck_orbit_44s.flight `
  --input-script tools\bench\routes\deck_orbit.pad `
~~~

Die Bewegung folgt dem rechten Stick aus Leonida Test Lab 2.0.5
(`Data/App/world-spin.txt`, GPL-3.0). Die Eingaben für das Startmenü übernimmt
Legend. Die Spielkamera bleibt aktiv, ebenso der normale Einstieg. Nach 1,5 s
Stabilisierung und 5 s Aufwärmzeit mit durchgehend aktiver Gameplay-Kamera
beginnt die Messung beim nächsten Durchgang durch die Blickrichtung +Y
(0°) mit rechtem Stick. Die zusätzliche Wartezeit hängt vom Startwinkel ab.
Das Log zeigt den tatsächlichen Winkel und die Spieluhr pro Sekunde. Ab dann
wechselt der Stick alle zehn Sekunden zwischen 0,61 und 0,60.

Der Spielstand legt den Ort fest. Für die Terrasse eine eigene Kopie des
Lab-Benchmark-Spielstands in einem isolierten `LARP_DATA_DIR` mit den eigenen
Legend-Einstellungen verwenden. Weder der Spielstand noch das Test Lab selbst
gehören zum Benchmark-Code. Eingabegeräte während des Laufs ruhen lassen.

`mode orbit` erfordert mindestens eine volle Nettodrehung, maximal einen Meter
Abstand vom Startpunkt und durchgehend die native Gameplay-Kamera. Im Endmarker
stehen der vorzeichenbehaftete Winkel `turn_deg` und `max_displacement_m`.
Nur mit demselben Spielstand, Profil und Eingabeskript vergleichen. Der
Stadtflug misst zusätzlich Streaming bei Ortswechseln und bleibt separat.
