#pragma once

// ---------------------------------------------------------------------------
// Kirrautomat – Konfiguration
// Board: LilyGO T-SIM7000G (ESP32-WROVER-B), Pins laut LilyGO-Wiki
// ---------------------------------------------------------------------------

#define FW_VERSION "0.3.3-rueckmeldung"

// Modem SIM7000G
#define UART_BAUD      115200
#define PIN_MODEM_TX   27   // ESP32 -> Modem
#define PIN_MODEM_RX   26   // Modem -> ESP32
#define PIN_MODEM_PWR  4    // PWRKEY (über Transistor: HIGH-Puls schaltet)
#define PIN_MODEM_DTR  25

// Messeingänge auf dem Board
#define PIN_BAT_ADC    35   // 18650-Akku
#define PIN_SOLAR_ADC  36   // Solareingang
#define BAT_DIVIDER    2.0f // Annahme: Teiler 1:2 auf dem Board – wird mit Multimeter geprüft

// Taster
#define PIN_BOOT       0    // BOOT-Taste: startet den Motortest

// Streuer
#define PIN_MOTOR      21   // TRIG/PWM des XY-MOS-Moduls
#define PIN_MOTOR_ADC  34   // Spannungssensor S – Pin noch zu bestätigen
#define MOTOR_SENSOR_INSTALLED 0  // 1, sobald der Spannungssensor angeschlossen ist
#define MOTOR_DIVIDER  5.0f // Spannungssensor 30 kOhm / 7,5 kOhm

// PWM für die Motordrehzahl
#define PWM_CHANNEL    0
#define PWM_FREQ_HZ    1000
#define PWM_RES_BITS   8
#define KICK_MS        300  // Anlauf mit 100 %
#define STEP_MS        2000 // Dauer je Stufe im Motortest

// Mobilfunk (Things Mobile: APN "TM", ohne Benutzer/Passwort, Roaming)
#define APN            "TM"
#define LTE_WAIT_MS    600000UL  // Versuch 1: nur LTE-M, bis 10 min (erste Anmeldung im Roaming dauert)
#define NBIOT_WAIT_MS  300000UL  // Versuch 2: nur NB-IoT, bis 5 min
#define AUTO_WAIT_MS   120000UL  // Versuch 3: 2G-Rückfall, bis 2 min
#define LONG_PRESS_MS  3000      // BOOT-Taste so lange halten = Netztest neu

// LTE-M in Deutschland: Telekom B20 + B3, Vodafone und O2 B20; NB-IoT: Telekom B8, O2 B20
#define LTEM_BANDS     "+CBANDCFG=\"CAT-M\",3,20"
#define NBIOT_BANDS    "+CBANDCFG=\"NB-IOT\",8,20"

// Test-Adresse für den Datenabruf (unverschlüsselt, nur zur Inbetriebnahme)
#define TEST_HOST      "example.com"
#define TEST_PATH      "/"

// --- Protokoll (Inbetriebnahme) ---
#define PIN_LED 12                // LED auf dem Board
#define NTFY_HOST "ntfy.sh"       // Handy-Protokoll; Thema = kirrautomat-<Chip-Nummer>
#define REMOTE_BUF_MAX 12000      // max. Zeichen je Handy-Meldung (danach gekürzt)
#define REMOTE_CHUNK 3500         // Teilgröße je ntfy-Nachricht
#define LOG_MAX_BYTES 65536       // Flash-Protokoll: 2 Dateien à 64 KB
#define SEND_PIECE 1000          // Bytes je Sendebefehl ans Modem
#define FULL_MS 10000            // Motortest: Dauer Vollgas zum Nachmessen
#define AUTO_MOTOR_RUNS 0        // Messmodus aus
#define AUTO_FIRST_MS 30000UL    // erster automatischer Test 30 s nach dem Start
#define AUTO_EVERY_MS 30000UL    // Pause zwischen den Messphasen
#define HOLD_MS 60000UL          // Messphase: Ausgang 60 s fest an
#define SWEEP_FROM 20             // Drehzahltest: erste Stufe in %
#define SWEEP_INC 10              // Schrittweite in %
#define SWEEP_STEP_MS 3000UL      // Dauer je Stufe
#define SWEEP_PAUSE_MS 1500UL     // Stillstand zwischen den Stufen
#define SWEEP_TOTAL_MS (((100 - SWEEP_FROM) / SWEEP_INC + 1) * (KICK_MS + SWEEP_STEP_MS + SWEEP_PAUSE_MS))

// --- Cloud (Firebase, Projekt kirrautomat) ---
#define CLOUD_HOST "europe-west3-kirrautomat.cloudfunctions.net"
#define CLOUD_PATH "/checkin"
#define CHECKIN_DEFAULT_MIN 2     // bis der Server etwas anderes sagt
#define SPREAD_MAX_S 60           // längste Streudauer pro Befehl
#define LEVEL_MIN_PCT 50          // Streuweite Stufe 1 (Test: ab 50 % läuft der Motor sauber)
#define LEVEL_MAX_PCT 100         // Streuweite Stufe 10

// --- Pünktlichkeit der Zeitpläne ---
#define PRESYNC_AFTER_S 1800      // letzter Uhr-Abgleich älter als 30 min -> vor dem Termin extra abgleichen
#define PRESYNC_LEAD_S 240        // Vorlauf für den Abgleich-Kontakt (Modem an, Netz, Server: typ. 30-90 s)
#define CLOCK_TOL 0.02            // angenommene Restungenauigkeit der Board-Uhr (2 %), bis die Messung greift
#define CATCHUP_S 900             // verpasste Fütterung bis 15 min später nachholen
#define NEWPLAN_GRACE_S 300       // gerade erst empfangener Plan: höchstens 5 min rückwirkend
#define PLAN_FIRST_S 120          // Fütterung in höchstens 2 min: erst streuen, dann Kontakt
#define NET_ABORT_S 30            // Netzsuche 30 s vor der Fütterung abbrechen
#define RETRY_MIN 10              // erster neuer Versuch nach fehlgeschlagenem Kontakt
#define REPORT_MAX_MIN 60         // solange eine Rückmeldung offen ist, spätestens nach 60 min erneut versuchen
