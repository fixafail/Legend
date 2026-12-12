# Legend[FAC] · Register zur Benchmark-Authentizität

Ausgangspunkt ist c603aaa. Cache: NONE. Die 60-s-Referenzdatei bleibt unverändert. Alle Bildproben sind Diagnoseläufe. Sie zählen nicht als FPS-Abnahme.

| Paket | Nachweis | Stand |
| --- | --- | --- |
| 1 · Skripte und Szenen | Script- und Szenenidentität, Lebensdauer und Eingriffe ab Weltstart, Kontrolllauf ohne Skip | Startskripte eingegrenzt, Szenennamen offen |
| 2 · Cinemabalken | Auftreten über Zeit und Position sowie Gegenprobe bei geändertem Auslöser | Inaktivität reproduziert, Gegenprobe mit einem Schwenk |
| 3 · Bezugspunkte | Kameraposition vor und nach dem Eingriff, Spielerposition und Streaming-Fokus, nachweisbare Verbraucher | Spieler, Originalkamera und expliziter Fokus verifiziert. Einzelne Verbraucher offen |
| 4 · Fahrzeugschatten | Bildfolge mit derselben Passage und demselben Fahrzeug, dokumentierte Vergleichsgrenzen | 45 fortlaufende Presents ausgewertet, Gegenfahrt mit demselben Auto offen |
| 5 · Gameplay | Eingaben über die Spielsteuerung, natürliche Kamera, messbare Bewegung ohne Eingriffe in die Szene | Fahrzeugbewegung belegt. Gleicher Stadtkurs offen |
| 6 · Korrekturen | Kleine Änderungen mit isolierten Gegenproben und Regressionstests | Messgrenzen und Auswertung korrigiert |
| 7 · Audit | Codeprüfung, Negativfälle, Builds, Laufdaten, Restunsicherheit und Cache-Grenze | Teilprüfung, keine Gesamtfreigabe |
| 8 · Stadtkurs mit Spieler | Lage und Kollisionszustand während des Flugs sowie Rückkehr | Sichtprüfung bestanden, Rückkehr bestätigt |

Ein Flugabschluss allein belegt weder vollständige Simulation noch identische Bilder. Unbekannte Zuordnungen bleiben ausdrücklich offen.

## 1 · Skripte und Szenen

Lokale Laufnamen beginnen am 12. Dezember 2026 mit der angegebenen Uhrzeit. Bilder und die detaillierten Diagnoseprotokolle bleiben außerhalb des Repositories. Die Probe-Builds hatten zusätzliche, temporäre Beobachtungen. Die Eingriffs- und Beobachtungszähler bezeichnen verschiedene Größen.

| Lauf | Bedingung | Beobachtung |
| --- | --- | --- |
| 043023-auth-natural | Kein Skip, weiterhin versetzte Kamera | Schon bei Start Balken, lückenhafte Geometrie, trotz 0 gemeldeter Drops. Als Messung verworfen. |
| 043226-auth-old | Alte Logik, je ein Bild pro Sekunde | Sekunde 37 oben/unten 29/28 Pixel, ab Sekunde 38 je 40 Pixel bei 1280 × 720. |
| 043523-auth-pad | Alte Eingriffe instrumentiert, rechter Stick regelmäßig bewegt | 29 Änderungen der Animationsflags bei 20 verschiedenen Definitionsadressen. Der alte Logdeckel von acht Meldungen erfasste nur einen Teil. Keine dauerhaften Balken. |
| 043823-auth-observe | Beide bekannten Boot-Threads beendet, Animationszustände nur gelesen | 27 verschiedene Kombinationen aus Szene, Definition und Zustand 6/7. 25 Instanz-Definitions-Paare, 18 Definitionsadressen. Die Stadt lädt. |
| 044047-auth-late | Gleicher Beobachtungsbuild, einmaliger Schwenk nach 105 s Prozesslaufzeit | Balken bei 35 s mit 35/34 Pixeln, bei 36 s mit 40/40, bei 43 s mit 6/6 und bei 44 s mit 0/0. |

Der Name story000 ergibt mit joaat32_lower den Wert 0x5b5eeffe. Der zweite beobachtete Hash ist 0x72e73a29. Die Laufzeitadressen sind nur innerhalb eines Prozesses vergleichbar. Die Probe liest am Definitionsobjekt das Feld +0x154. Die Startsignatur 0xacc2db53 und die wiederholte Signatur 0x9dc643ef traten vor dem Flug auf. Während des Beobachtungsflugs traten unter anderem die Werte 0xe5882483, 0x8746ae33, 0xc4bd6c6a und 0x7f2c209b auf. Dies sind Unterscheidungsmerkmale, keine aufgelösten Namen. Aus dem Zustand oder dem Zeitpunkt allein lässt sich keine Zuordnung zu einzelnen Fußgängern ableiten.

Im Versuch 044349-auth-single-walk blieb nur der zweite Thread von beiden aktiv. Die Einführung lief mit Schauplatzwechseln weiter. In 044638-auth-intro-walk lief stattdessen story000 weiter. Die Originalkamera kehrte wenige Sekunden nach der Freigabe zur Einführung zurück. Ein einmal erreichter Weltstatus ist daher keine hinreichende Freigabe.

Die Korrektur lässt ausschließlich diese beiden Skripthashes im Startfenster für den expliziten Skip zu. Nach der Freigabe gibt es keine weitere Unterdrückung von Spielskripten. Der globale Eingriff in die Szenen-Updates entfällt vollständig. Der Spieler bleibt im normalen Spielbetrieb ohne Benchmark von diesen Änderungen unberührt.

## 2 · Cinemabalken

Zwischen Sekunde 35 und 40 wechselt die Originalkamera in beiden passiven Flügen mit aktiver Welt ihre Position am ruhenden Spieler. Die gerenderte Kamera setzt den Weg durch die Stadt fort. Ein später Schwenk beendet die Balken und beendet den Perspektivwechsel. Die Beobachtung passt zu einem eingabegesteuerten Inaktivitätsmodus des Titels. Sie widerspricht einem fest an diese Straße gebundenen Auslöser. Die Einführung ohne Skip kann ebenfalls Balken erzeugen.

Die optionale Datei vice_city_camera.pad enthält genau einen normalen, einsekündigen Kameraschwenk ab Messsekunde 24. Die neue Zeitbasis b...s beginnt am tatsächlichen BENCHMARK_START und gilt nur für die Messung. Die alte Route und die beiden bisherigen Zeitbasen bleiben erhalten. Die Eingabe wird explizit über --input-script gewählt. Aufnahmen und Läufe mit Schwenk gehören in eine andere Vergleichsgruppe als die alte Strecke ohne Eingabe.

Im Stadtflug 051735-auth-director wechselte der dominante Director bei 36,927 s von gameplay auf cinematic_alt. Present 7224 hatte noch 0/0 Pixel schwarze Ränder. Im unmittelbar nächsten Bild 7225 bei 36,962 s waren es 4/4, dann 8/8 und 11/11. Bei 38,149 s waren 80/80 Pixel bei 2560 × 1440 erreicht. Ein normaler Stickimpuls ab 44 s führte bei 44,038 s zurück zum Gameplay-Director, das Bild bei 45 s war wieder randfrei. Die Aufzeichnung umfasst 156 Detailbilder. Für die Present-Nummern 7204 und 7260 liegen keine PNGs vor. Die entscheidende Folge 7224 bis 7227 ist lückenlos. Die Zeitwerte bezeichnen den Kameratick, nicht die genaue Auslieferungszeit am Monitor.

## 3 · Ortsbezug und Messzeitpunkt

Auf Build 1.0.2.1 nutzt der Fokuspfad die gepackte Entitätsposition bei +0x70. Der lokale Spieler bleibt bei (-1739,30, -4256,40, 2,50). Im Versuch 044047-auth-late kam die Originalkamera bei Sekunde 20 von (-1738,90, -4257,59, 2,99). Der explizite Fokus lag schon bei (-420,61, 182,74, 5,50). Bei Sekunde 60 lag er bei (-651,63, -858,68, 5,46). Die Kamera des Titels bewegte sich unterdessen nur im Umfeld des Spielers.

Die zusätzliche Routendirektive trace_positions true protokolliert am Eintritt in CommitRenderedFrame die ankommende Ansicht, das neue Renderziel und die zuvor veröffentlichte Fokusposition. Die Zeitdifferenz eines Commits ist beabsichtigt. Nur Modus 2 entspricht einem expliziten Punkt. Bei Entitätsfokus bleibt das Feld leer. Die Probe liest über das Betriebssystem aus dem eigenen Prozess und prüft den Spielerzeiger nach dem Kopieren erneut. Eine fehlende Beobachtung wird nicht durch Nullkoordinaten ersetzt.

Eine solche Stichprobe belegt keine vollständige Liste aller Fokusverbraucher. Insbesondere fehlen Zuordnungen einzelner Fußgängeraufgaben, Navigationszellen, Sichtbarkeitsentscheidungen im Schattenpass und konkreter Mesh-LOD-Stufen. Es wird keine Spielerposition geschrieben.

Der Kontrollflug 045106-auth-positions mit beiden auf den Start beschränkten Eingriffen und einem Schwenk bei t=24 s beendete 1.666,67 m mit Exit 0, ohne Stall, Fehler und gemeldete Drops. Alle 61 Bilder blieben frei von beidseitigen Cinemabalken. Die ursprüngliche Kamera änderte beim Schwenk ihre Position. Der Spieler blieb stehen, der vorherige explizite Fokus folgte der Renderkamera.

### Geprüfte Verbraucher im Build 1.0.2.1

Die statische Prüfung mit ImageBase 0x140000000 ergab 87 Querverweise auf den Fokusleser 0x144f8c5c0, einschließlich eines Datenverweises. Drei Befunde grenzen die Behauptung ein, die gesamte Simulation sei am Spieler geblieben.

* 0x141950e10 löst in einem Zweig einen Eintrag aus dem Fahrzeugpool auf, entpackt dessen Position bei +0x70 und bildet die horizontale quadratische Entfernung zum gelesenen Fokus.
* 0x1408aa6d0 prüft einen Handle im Ped-Pool. Im Zweig mit fehlender oder ungültiger Zuordnung vergleicht der Code eine Objektposition mit dem Fokus. Auch 0x141fce6e0 enthält diesen Distanzvergleich. Daraus folgt keine Aussage über die aktive Aufgabe oder Kollisionsreaktion eines bestimmten Fußgängers.
* 0x1406b0060 und 0x145118d60 wählen unabhängig zwischen Fokus, lokalem Spieler und der gepackten Position bei 0x14a02cf70. Der zweite Pfad hat eine zusätzliche temporäre Position. Die Probe erfasst die Auswahlfelder und die gepackte Position. Sie zeigt, welchen Zweig ein Aufruf zu diesem Zeitpunkt nehmen würde. Sie zählt keine Aufrufe.

Eine statische Referenz in einem Pfad mit dem Text water_gps genügt nicht, um die Straßen- oder Fußgängernavigation zuzuordnen. Eine kameranahe Position ist ebenso wenig ein Beweis für höchste Texturqualität, vollständige Physik oder identische Schatten.

In allen 15 Stichproben von 051735-auth-director wählten beide Abfragen die gepackte Position. Zum Beispiel lag sie bei 10,001 s genau wie der vorherige explizite Fokus bei (-421,7079, 460,5474, 5,5). Auch bei 36,927 s im Moment des Wechsels zu cinematic_alt entsprachen beide der Stadtposition. Die Figur blieb mehrere Kilometer entfernt.

### Stadtverkehr

Im Lauf 052039-auth-traffic wurden bei gleicher Kamerastrecke und frühem Schwenk 301 Stichproben der beiden Entitätspools genommen. Die zusätzliche temporäre Beobachtung wurde anschließend entfernt. Bei 120 m Radius lag der Median um die Kamera bei 215 Ped- und 112 Fahrzeugeinträgen. Im Umkreis des Spielers waren es bei jeder Messung ein Ped und null Fahrzeuge. Alle 13 protokollierten Kamera-Stichproben zeigten den Gameplay-Director.

Zur Eingrenzung wurden Spuren mit mindestens zehn Beobachtungen, einer geringsten räumlichen Distanz zur Flugkamera unter 8,5 m und einer Höhe relativ zur Kamera zwischen −5,3 und +1 m beim nächsten Vorbeiflug ausgewählt. Mindestens 65 Prozent der Beobachtungen mussten über 2,6 m von den erfassten Fahrzeugzentren entfernt sein. Bei allen 20 so ausgewählten Ped-Spuren blieb der Abstand zur jeweils ersten Position unter 0,5 m. Ein Beispiel lag bei (-449,374, -59,84, 2,454) für 7,2 s an derselben Stelle. Im Fahrzeugpool bewegten sich dagegen 210 Spuren über 10 m vom ersten Messpunkt weg.

Diese Auswahl ist eine örtliche Stichprobe. Pool-Einträge belegen keine sichtbaren Fußgänger, keine bestimmten KI-Aufgaben und keinen Unfall. Die Nähe zur Kamera ist kein Fahrbahnklassifikator. Die Messung liefert einen Anlass, den Spielerabstand als Ursache zu prüfen. Dafür eignet sich eine einzelne kontrollierte Platzierung nahe der auffälligen Passage vor dem Aufwärmen. Der bisherige Flug gibt dem Spieler weder ein Ziel noch eine Bewegung. Ein fortlaufendes Überschreiben seiner Position würde die Wirkung des Abstands mit der Wirkung permanenter Ortswechsel vermischen.

## 4 · Fahrzeugschatten

Die bisherigen PNGs lassen jede zweite Zeile und Spalte aus. Bruchteile von Sekunden konnten bei der Benennung auf dieselbe Sekunde gerundet werden. capture_window_s fordert in einem halboffenen Zeitfenster pro Kameratick ein Bild mit eigenem Namen an. Die Dateien tragen Kameratick, Zeit in Mikrosekunden und die Present-Nummer. Nur diese Detailbilder behalten das volle Raster. Es gibt keine Garantie für eine Eins-zu-eins-Zuordnung von Ticks zu Presents. Die tatsächlichen Nummern müssen auf Lücken geprüft werden. Der Capture-Pfad wartet auf die GPU und verändert die Timings.


Im Lauf 045753-auth-detail umfasste das Fenster 28,1 bis 29,8 s die Kameraticks 998 bis 1042 und Presents 6815 bis 6859 ohne Nummernlücken, bei 2560 × 1440. Ein weißer Wagen rechts auf der Parkspur verließ das Bild nach links unten. Sein blaues Heckmerkmal war von Present 6827 bis 6842 im Messfenster verfolgbar. Die geschätzte Position lief von (813, 918) bis (9, 1316). Für jede Zeile bis 71 Pixel unterhalb der Marke wurde der Mittelwert aller RGB-Komponenten in einem bis zu 37 Pixel breiten Streifen gebildet. Das dunkelste Zeilenmittel blieb in allen 16 Bildern zwischen 2,98 und 4,72 von 255. Die Zuordnung der Marke basiert auf einer blauen Farbfläche im Bereich x < 935 und y ≥ 910, deren Blauwert über 38 und über dem 1,35-Fachen von Rot und Grün liegt.

Das belegt eine dunkle Zone direkt am Heck bis an den Rand. Unterboden, Kontaktschatten und seitlicher Schlagschatten lassen sich mit diesem Messwert allein nicht trennen. Wegen Gebäudeschatten, wechselnder Fahrzeuge und fehlender gemeinsamer Aufnahme mit der normalen Kamera ist diese Stichprobe kein Ausschluss des gemeldeten Phänomens. Keine Änderung an Sichtbarkeit, LOD, Schatten oder Shadern.

## 5 · Gameplay-Kontrolle

Im Pilotlauf 045511-auth-walk bewegten die normalen Sticks die Spielfigur durch Vegetation und Wasser. In 60,023 s wurden 71,30 m abgetasteter Pfad und 69,67 m maximale Entfernung vom Start gemessen. Die Originalkamera und die gerenderte Position stimmten überein. Das Überspringen der Einführung war in diesem Versuch ausdrücklich eingeschaltet. Dieser Weg ist eine Funktionskontrolle außerhalb der Innenstadt.

Der Gegenversuch 050005-auth-native ohne Skripteingriffe mit drei A-Tastendrücken zeigte die Einführung. Der Titel versetzte die Figur um 96,46 m. Die Sprungerkennung verwarf den Lauf, obwohl der Prozess mit Code 0 endete. Die damalige Bridge gab fälschlich Erfolg zurück. Für die endgültige Messung muss vor dem Aufwärmen der Gameplay-Director dominant sein. Die Erkennung verwendet die gleichen vier Zeigerfelder wie die vorhandene Fahrzeugsteuerung. Fehlende Werte gelten als unbekannt.


Im Versuch 050308-auth-story lief die Einführung vollständig und ohne Skripteingriff auf einer eigenen Kopie der Testdaten. Die Kamera war zunächst einem anderen Director zugeordnet. Die Zeitmessung begann rund 327 s nach Prozessstart auf einem Boot. Lenkung allein erzeugte keinen nennenswerten Vortrieb. Die Bewegung durch Wellengang ergab 7,41 m aufsummierten Weg, aber nur 0,23 m maximale Entfernung vom Start in 60,010 s. Alle Stichproben blieben bei der Gameplay-Kamera. Die Prüfung verwirft den Stillstand korrekt, auch wenn durch viele kleine Bewegungen eine große Wegsumme entstehen kann. Der einzige ERROR war die beabsichtigte Zurückweisung. Prozessende 0, Bridge 2.


In 050945-auth-boat lief der Story-Einstieg mit aktiven Skripten. Die Bridge übersprang wie in den anderen Läufen ein Startvideo vor dem Menü. Bei 0,65 Gas zwischen Sekunde 1 und 53 bewegte sich die Figur über 788,18 m mit 782,64 m größtem Abstand zum Start. Die 61 Kamera-Samples waren deckungsgleich mit der Originalkamera. Die Fahrt berührte bei etwa 55 s das Ufer. Dieser Versuch ist ein funktionaler Nachweis für die Steuerung und eine Kontrolle des Stillstandstests. Er ist als Stadtvergleich ungeeignet. Seine Eingabedateien bleiben neben den übrigen lokalen Proben.

## 6 · Auswertung

Die Bridge hält SHA-256 für die effektive Routendatei und das Eingabeskript vor dem Start fest. Vergleichbare Messungen brauchen dieselben Eingaben, Kameramodi, Aufzeichnungs- und Anzeigeparameter. Unterschiedliche Builds sind für A/B ausdrücklich erlaubt. Bei historischen Logs ohne beide Prüfsummen bleiben gleiche Routennamen mit Warnhinweis vergleichbar. Die Builds d6d07c8 und 2165f17 lassen sich so weiterhin anhand der beiden alten Tageslichtläufe vergleichen. Eine Paarung von 045511-auth-walk mit 045753-auth-detail wurde abgewiesen, ebenso 050308-auth-story mit sich selbst.

Eine zeitgesteuerte Route setzt passende Start-, Metrik- und Endmarker mit positiver Frameanzahl und erreichter Dauer voraus. Der Spielprozess kann nach einer zurückgewiesenen Messung sauber schließen. Bei Routen ist der Status der Bridge dann 2, bei Timeout 124. Der Exitcode des eigentlichen Prozesses bleibt im Metadatensatz erhalten. Zeitgesteuerte Aufnahmen ohne Route behalten das bisherige Verhalten. Ein erfolgreicher Abschluss bescheinigt weder Cachewärme noch Bildgleichheit oder Fehlerfreiheit des Renderers.


## 7 · Teilprüfung und Grenzen

Die Prüfung fand einen Rundungsfehler an periodischen Bildterminen. Bei einem Intervall von 0,1 s konnte der Zeitpunkt 4,3 s zweimal angefordert werden. Die Korrektur deckt 600 aufeinanderfolgende Termine und einen verspäteten Tick ab. Die letzten fokussierten Tests bestanden mit zwölf Rust-Tests im Bereich benchflight sowie sieben Offline-Tests der Bridge. Die Änderungen an der Bildausgabe betreffen benannte Diagnoseaufnahmen. Die unveränderte Standardroute braucht weiterhin die explizite Option --input-script tools/bench/routes/vice_city_camera.pad für die Gegenprobe mit Schwenk. Kein neuer Umgebungsschalter. Keine Änderung an Shadern oder Spielerdaten.

Die Daten je Lauf liegen außerhalb des Repositories unter legend-run/reports/20261212-authenticity. Die zusätzlichen Diagnoseproben sind keine Abnahme der Performance. Eine vollständige Workspace-Abnahme, die Zuordnung aller Szenennamen und der Nachweis derselben Fahrzeugpassage mit Originalkamera stehen aus.

## 8 · Stadtkurs mit Spieler

Die ursprüngliche Kamera entfernte sich vom Spieler. Die separate Route vice_city_player_60s.flight bewegt den Spieler auf demselben Stadtkurs mit. Das Eingabeskript vice_city_camera.pad bewahrt den Schwenk gegen die automatische Inaktivitätskamera. Zielpunkt ist jeweils drei Meter hinter der Kamera entlang der Blickachse. Der Skriptthread überprüft Identität und Fußgängerzustand, schaltet die Kollision über die Spielfunktion ab und versetzt die Figur. Für die Abnahme sind pro Messpunkt mindestens ein Meter Abstand hinter der Kamera und maximal zwölf Meter räumlicher Abstand erforderlich. Die Bridge prüft die Zahl der Proben und die bestätigte Rückkehr.

Beim ersten Versuch 053532-auth-player-city löste der Ortswechsel ein erneutes Laden der Welt aus. Der Lauf wurde im Warmup mit Exit 2 abgelehnt. Position und Kollisionsbits kehrten zum Ausgangswert zurück. Die korrigierte Variante wartet die erneute Weltfreigabe ab und beginnt dann die vollen zehn Sekunden Warmup.

In 053814-auth-player-reload dauerten 1.666,67 m mit 100 km/h insgesamt 60,016 s. Die 2.018 Proben ergaben mindestens 3,000 m hinter der Kamera und maximal 4,836 m räumlichen Abstand. Der Rücklesefehler der Position betrug 0,0000 m. Die Kollisionsbits wechselten von 0 auf 3 und zurück auf 0. Exit 0, vier Warnungen, keine Fehler, Drops oder Stalls. Die Randprüfung erkannte in 301 Aufnahmen keine beidseitigen Cinemabalken. Laut Sichtprüfung des Nutzers waren die Autoschatten korrekt und es wurde kein Fußgänger überfahren. Mit Bildaufnahmen lag der Mittelwert bei 33,62 FPS. Diese Zahl dient nur der Dokumentation des Diagnoselaufs.

Die Bewegung folgt der Kamera ohne Flugzeugphysik. Aus dem Ergebnis lässt sich kein allgemeiner Nachweis für jedes LOD, die Verkehrs-KI oder die Übereinstimmung mit einem regulären Spielflug ableiten. Die Rückkehrprüfung deckt die Position und zwei Kollisionsbits desselben Spielers ab. Bei Prozessabbruch oder Spielerwechsel kann die Rückkehr ausfallen. Die isolierten Spielstände bleiben Voraussetzung.
