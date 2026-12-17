# FLAtimer – Projektübersicht

**Ziel:** Zeitnehmung für den Feuerwehrleistungsbewerb (FLA).

Diese Seite fasst die Projektinformationen zusammen, die bisher außerhalb des
Repositories gesammelt wurden. Technische Details zu Hardware, Firmware und
Protokoll stehen im [README](../README.md) und in den übrigen Dateien unter
`docs/` und `firmware/`.

Stand: 17.12.2026

---

## Ablage der Projektdokumente

Begleitende Unterlagen (Regelwerk, Organisation usw.) liegen in einer separaten
Projektablage mit folgender Struktur:

| Ordner | Inhalt |
|--------|--------|
| `01_Anforderungen` | Was die Zeitnehmung können muss (Bewerbsart, Bahnen, Genauigkeit, Ablauf) |
| `02_Regelwerk` | Bewerbsbestimmungen, Zeit- und Fehlerpunkte, Wertung |
| `03_Technik` | Hardware (Start/Stopp, Sensoren, Funk), Software, Schaltpläne |
| `04_Auswertung` | Ergebnislisten, Ranglisten, Export |
| `05_Organisation` | Termine, Kontakte, Bewerbe, Protokolle |

Technische Inhalte (`03_Technik`) werden bevorzugt hier im Repository gepflegt.

---

## Offene Fragen

| Frage | Stand |
|-------|-------|
| Welcher Bewerb genau (z. B. Bronze/Silber, Jugend, Funk, Technische Hilfeleistung)? | offen |
| Welche Lösungsform (App, Webseite, Hardware mit Lichtschranken)? | Laut Repository: eigene Hardware mit ESP8266-Master, ESP-NOW-Slaves (Start, Zwischenzeit, Ziel) und ESP32-Anzeige, Bedienung über Weboberfläche am Smartphone |
| Gibt es ein bestehendes System, das ersetzt oder ergänzt werden soll? | offen |

---

## Weitere Dokumente im Repository

- [Architektur](architecture.md)
- [ESP-NOW-Protokoll](espnow_protocol.md)
- [Einrichtung](setup.md)
- Verdrahtung: [Master](wiring_master.md), [Slave](wiring_slave.md), [Anzeige](wiring_display.md)
- [Projektstand Master (26.10.2026)](../firmware/master/FLA_Projektstand_2026-10-26.md)
