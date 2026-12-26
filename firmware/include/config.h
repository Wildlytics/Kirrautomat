#pragma once

// ---------------------------------------------------------------------------
// Kirrautomat – Konfiguration
// Board: LilyGO T-SIM7000G (ESP32-WROVER-B), Pins laut LilyGO-Wiki
// ---------------------------------------------------------------------------

#define FW_VERSION "0.1.0-inbetriebnahme"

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
#define MOTOR_DIVIDER  5.0f // Spannungssensor 30 kOhm / 7,5 kOhm

// PWM für die Motordrehzahl
#define PWM_CHANNEL    0
#define PWM_FREQ_HZ    1000
#define PWM_RES_BITS   8
#define KICK_MS        300  // Anlauf mit 100 %
#define STEP_MS        2000 // Dauer je Stufe im Motortest

// Mobilfunk (1NCE)
#define APN            "sensor.net"

// Test-Adresse für den Datenabruf (unverschlüsselt, nur zur Inbetriebnahme)
#define TEST_HOST      "example.com"
#define TEST_PATH      "/"
