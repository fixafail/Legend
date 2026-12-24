# Wann ist ein Stadtflug für den Leistungsvergleich warm?

NACHGESCHAUT - Stand `46a77a96c5dd0922567d275f8035f57db5e70bb1`, Cache: NONE.
Ein geladenes Manifest bestätigt, welche Pipelines einen gespeicherten Blob haben.
Ob die ausführbare Pipeline beim ersten Draw bereitsteht, entscheidet sich getrennt
davon. Siehe [Erzeugung](../../crates/larp-gpu/src/pipeline/make.rs#L233-L253),
[erste Nutzung](../../crates/larp-gpu/src/pipeline/make.rs#L1055-L1076) und
[Vorbereitung nach dem Laden](../../crates/larp-gpu/src/pipeline/make.rs#L1784-L1792).

## Gegenprobe auf 8 GiB

GEMESSEN - FW9, RTX 3060 Ti, Treiber 610.88, 60 s Stadtfahrt, 1280x720 intern
bei 1920x1080 Ausgabe. Beide Starts verwendeten dieselbe Diagnosefassung.
Lauf 02 übernahm den unveränderten Endzustand von 01. Nur die Fahrt zwischen
den beiden Streckenmarken zählt in der Tabelle.

| Lauf | Manifest | Grafikschlüssel vor / nach | Wartefälle | Verschiedene betroffene Schlüssel | Maximum |
| --- | --- | --- | --- | --- | --- |
| FW9-01 | verworfen, Vorbereitung | 1617 / 1636 | 12 | 11 | 43,094 ms |
| FW9-02 | 83.971 Einträge geladen | 1636 / 1641 | 3 | 3 | 66,494 ms |

GEMESSEN - Alle 14 betroffenen Schlüssel fehlten jeweils vor dem Start in der
Liste früher angeforderter Grafikpipelines. Alle standen nachher darin.
Die Wartefälle betrafen gewöhnliche Grafikpipelines mit vorhandenen Blobs.
Keiner entfiel auf eine Quad-Maskenvariante. Bei der längsten Wartezeit lagen
36,193 ms im Treiberaufruf. Die übrige Zeit ist dem Treiber nicht zugeordnet.

GEMESSEN - Die Diagnose erfasste 797 und 278 Ereignisse ohne Pufferverlust.
Während der Eingabesperre vor der Fahrt fehlte in beiden Spuren jeweils
ein Warteintervall gegenüber dem Summenzähler. Diese Phase bleibt separat.
Beide Prozesse endeten mit Code 0. Die Diagnose liefert keinen FPS-Vergleich.

## Abnahmeregel

EINSCHAETZUNG - Für eine warme Leistungswertung müssen Build, Treiber, Profil,
Strecke und Cachepfad übereinstimmen, das Manifest geladen sein und die
Messstrecke ohne Pipeline-Warten oder Nachkompilierung durchlaufen.
Überlappende Wartezeiten verschiedener Threads dürfen nicht als zusätzliche
Bildzeit addiert werden. Randfenster ohne Einzelzeitstempel bleiben unklar.
Bei einem Fehlschlag den Lauf dokumentieren und den ersten Bedarf untersuchen.
Keine Schlüssel aus späteren Läufen nachtragen.

OFFEN - Die beiden Läufe zeigen die Lücke bei erstmaliger Nutzung.
Eine rechtzeitige Auswahl bisher unbekannter Pipelines innerhalb des
Speicherbudgets muss separat belegt werden. Eine größere pauschale Vorladung
lässt sich aus diesen Daten nicht begründen.
