# Kirrautomat

Fernsteuerbarer Streuer für die Kirrung: LilyGO T-SIM7000G mit LTE-M/NB-IoT (Things Mobile),
Motor über XY-MOS-Modul, später angebunden an Firebase und die Boarlytics-App.

## Aufbau

| Ordner | Inhalt |
|---|---|
| `firmware/` | Firmware für den Regler (PlatformIO, Arduino) |
| `web/flash/` | Seite zum Aufspielen der Firmware im Browser |
| `.github/workflows/` | baut die Firmware bei jeder Änderung automatisch |

Geheimnisse (Schlüssel, Passwörter) kommen nie in dieses Repo. Es ist öffentlich.

## Hardware (Stand Inbetriebnahme)

| Funktion | Anschluss |
|---|---|
| Motor-Steuerung (XY-MOS TRIG/PWM) | GPIO 21 + GND |
| Motor-Akku-Messung (Spannungssensor 0–25 V, S) | GPIO 34 (zu bestätigen) |
| 18650-Akku | intern GPIO 35 |
| Modem SIM7000G | TX 27, RX 26, PWRKEY 4 |
| Motor und Motor-Akku | 6 V |
| APN | `TM` (Things Mobile, Roaming) |

## Firmware aufspielen

1. Einmalig: Repo → *Settings* → *Pages* → *Source*: **GitHub Actions**.
2. Nach jeder Änderung baut GitHub die Firmware (Reiter *Actions*, grüner Haken).
3. Flash-Seite in Chrome oder Edge öffnen: https://wildlytics.github.io/Kirrautomat/
4. Board per USB anschließen, **Firmware installieren**, danach **Logs & Console**.

## Inbetriebnahme-Firmware

- Netztest beim Start: APN vor der Anmeldung gesetzt; Versuch 1 nur LTE-M (bis 10 min, Bänder 3/20), bei Fehlschlag Netzliste, Versuch 2 NB-IoT (bis 5 min), Versuch 3 2G. Danach Datenverbindung und Testabruf.
- Statuszeile alle 10 s: 18650, Solar, Motor-Akku und die möglichen Messpins 32/33/34/39.
- BOOT-Taste kurz oder `m`: Motortest mit 40/70/100 % (ca. 6 s).
- BOOT-Taste 3 s halten oder `n`: Netztest neu starten.
- Die BOOT-Taste reagiert ab ca. 3 s nach dem Start, auch während der Netztest läuft.
- LED: schnell blinken = Netz arbeitet, langsam blinken = bereit, flackern = Motor läuft.

### Protokoll ohne PC

- **Handy:** Nach Netztest und nach jedem Motortest schickt das Board sein Protokoll an
  `https://ntfy.sh/kirrautomat-<Chip-Nummer>` (Adresse steht beim Start in der USB-Konsole).
  Öffnen im Handy-Browser oder in der App „ntfy“. Unverschlüsselt, nur für die Inbetriebnahme;
  SIM-Nummer und Schlüssel werden nicht gesendet.
- **Speicher:** Alles wird zusätzlich im Flash des Boards abgelegt, auch über Neustarts und
  Unterspannung hinweg. Am PC `d` tippen zum Auslesen, `x` zum Löschen.
- Beim Start steht der Neustart-Grund im Protokoll (z. B. Unterspannung durch den Motor).

## Cloud (Firebase-Projekt `kirrautomat`, Region Frankfurt)

| Teil | Ort |
|---|---|
| Check-in des Automaten | `https://europe-west3-kirrautomat.cloudfunctions.net/checkin` (HTTPS, eigener Geräteschlüssel) |
| Testseite | `https://kirrautomat.web.app` (Google-Anmeldung, nur eigene Automaten) |
| Daten | Firestore: `devices/{id}` mit `commands` und `events`; `devicesPrivate` ist von außen gesperrt |

- **Koppeln:** Beim ersten Kontakt erzeugt der Automat einen eigenen Schlüssel (bleibt im Board) und bekommt
  einen 6-stelligen Kopplungscode. Der steht im Protokoll (USB und Handy). Auf der Testseite
  „Automat hinzufügen“ → Code eingeben.
- **Neu geflasht und Speicher gelöscht?** Auf der Testseite „Automat entfernen“, dann neu koppeln.
- **Streuweite:** Stufe 1–10 = Motor 50–100 % (ermittelt im Drehzahltest), jeder Start mit 0,3 s Anlauf auf 100 %.
- **Bereitstellen:** automatisch bei jeder Änderung in `backend/` (`.github/workflows/backend.yml`),
  vorher laufen Ende-zu-Ende-Tests gegen die Firebase-Emulatoren. Zugang ohne Schlüsseldatei über
  Workload Identity Federation (einmalig eingerichtet mit `backend/setup-gcp.sh` in der Cloud Shell).
- **Zertifikate:** Die Firmware prüft das Server-Zertifikat gegen die Stammzertifikate von Google Trust
  Services; `firmware/include/roots.h` wird beim Bauen aus `https://pki.goog/roots.pem` erzeugt.
