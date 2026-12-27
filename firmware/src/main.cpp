// Kirrautomat – Inbetriebnahme-Firmware
// Prüft Netz, Spannungen und Motor. Alle Ausgaben auf der seriellen
// Konsole mit 115200 Baud (z. B. „Logs & Console“ auf der Flash-Seite).

#include <Arduino.h>
#include "config.h"
#include <TinyGsmClient.h>
#include <ArduinoHttpClient.h>

#define SerialMon Serial
HardwareSerial SerialAT(1);
TinyGsm modem(SerialAT);
TinyGsmClient gsmClient(modem);

static const int ADC_CANDIDATES[] = {32, 33, 34, 39};
static const int ADC_CANDIDATE_COUNT = sizeof(ADC_CANDIDATES) / sizeof(ADC_CANDIDATES[0]);

// ---------------------------------------------------------------------------
// Messen
// ---------------------------------------------------------------------------
static float readMilliVolts(int pin, int samples = 16) {
  uint32_t sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogReadMilliVolts(pin);
    delay(2);
  }
  return (float)sum / samples;
}

static float batteryVolts() { return readMilliVolts(PIN_BAT_ADC) * BAT_DIVIDER / 1000.0f; }
static float solarVolts() { return readMilliVolts(PIN_SOLAR_ADC) * BAT_DIVIDER / 1000.0f; }
static float motorBatteryVolts() { return readMilliVolts(PIN_MOTOR_ADC) * MOTOR_DIVIDER / 1000.0f; }

static void printStatus() {
  float rawBat = readMilliVolts(PIN_BAT_ADC);
  SerialMon.printf("Status | 18650: %.2f V (roh %.0f mV an GPIO%d) | Solar: %.2f V", rawBat * BAT_DIVIDER / 1000.0f,
                   rawBat, PIN_BAT_ADC, solarVolts());
#if MOTOR_SENSOR_INSTALLED
  SerialMon.printf(" | Motor-Akku (GPIO%d): %.2f V | Suche:", PIN_MOTOR_ADC, motorBatteryVolts());
  for (int i = 0; i < ADC_CANDIDATE_COUNT; i++) {
    int pin = ADC_CANDIDATES[i];
    SerialMon.printf(" G%d=%.2fV", pin, readMilliVolts(pin) * MOTOR_DIVIDER / 1000.0f);
  }
#else
  SerialMon.print(" | Motor-Akku: Sensor nicht angeschlossen");
#endif
  SerialMon.println();
}

// ---------------------------------------------------------------------------
// Motor
// ---------------------------------------------------------------------------
static void motorSetPercent(uint8_t pct) {
  if (pct > 100) pct = 100;
  uint32_t maxDuty = (1UL << PWM_RES_BITS) - 1;
  ledcWrite(PWM_CHANNEL, (uint32_t)pct * maxDuty / 100);
}

static void motorStop() { motorSetPercent(0); }

static void motorTest() {
  SerialMon.println(F("\n=== Motortest (ca. 6 s) ==="));
#if MOTOR_SENSOR_INSTALLED
  SerialMon.printf("Motor-Akku vorher: %.2f V\n", motorBatteryVolts());
#endif
  const uint8_t levels[] = {40, 70, 100};
  motorSetPercent(100);
  delay(KICK_MS);  // Anlauf mit voller Spannung
  for (uint8_t lv : levels) {
    motorSetPercent(lv);
#if MOTOR_SENSOR_INSTALLED
    float vmin = 99.0f;
    uint32_t t0 = millis();
    while (millis() - t0 < STEP_MS) {
      float v = motorBatteryVolts();
      if (v < vmin) vmin = v;
      delay(50);
    }
    SerialMon.printf("Weite %3u %%: Motor-Akku unter Last min. %.2f V\n", lv, vmin);
#else
    SerialMon.printf("Weite %3u %% (%u s)\n", lv, (unsigned)(STEP_MS / 1000));
    delay(STEP_MS);
#endif
  }
  motorStop();
  delay(300);
#if MOTOR_SENSOR_INSTALLED
  SerialMon.printf("Motor aus. Motor-Akku nachher: %.2f V\n", motorBatteryVolts());
#else
  SerialMon.println(F("Motor aus."));
#endif
}

// ---------------------------------------------------------------------------
// Modem
// ---------------------------------------------------------------------------
static void printAt(const char *cmd) {
  String res;
  modem.sendAT(cmd);
  modem.waitResponse(3000L, res);
  res.trim();
  res.replace("\r\n", " | ");
  res.replace("\n", " | ");
  SerialMon.printf("AT%s -> %s\n", cmd, res.c_str());
}

static bool modemPowerOn() {
  SerialAT.begin(UART_BAUD, SERIAL_8N1, PIN_MODEM_RX, PIN_MODEM_TX);
  if (modem.testAT(1000)) return true;  // läuft schon – kein Puls, sonst schaltet es aus
  SerialMon.println(F("Schalte Modem ein..."));
  digitalWrite(PIN_MODEM_PWR, HIGH);
  delay(1000);
  digitalWrite(PIN_MODEM_PWR, LOW);
  uint32_t t0 = millis();
  while (millis() - t0 < 20000UL) {
    if (modem.testAT(1000)) return true;
  }
  return false;
}

static void networkTest() {
  SerialMon.println(F("\n=== Netztest ==="));
  if (!modemPowerOn()) {
    SerialMon.println(F("FEHLER: Modem antwortet nicht. 18650 eingelegt und Schalter an?"));
    return;
  }
  SerialMon.println(F("OK: Modem antwortet."));
  modem.init();
  SerialMon.printf("Modem: %s\n", modem.getModemInfo().c_str());
  SerialMon.printf("IMEI: %s\n", modem.getIMEI().c_str());
  int sim = (int)modem.getSimStatus();
  SerialMon.printf("SIM-Status: %d (1 = bereit)\n", sim);
  if (sim != 1) {
    SerialMon.println(F("FEHLER: SIM nicht bereit. Steckt die SIM richtig herum?"));
    return;
  }
  SerialMon.printf("ICCID: %s\n", modem.getSimCCID().c_str());

  // Nur LTE, bevorzugt LTE-M und NB-IoT; Bänder für Deutschland
  modem.setNetworkMode(38);
  modem.setPreferredMode(3);
  printAt("+CBANDCFG=\"CAT-M\",3,8,20");
  printAt("+CBANDCFG=\"NB-IOT\",8,20");
  printAt("+CNMP?");
  printAt("+CMNB?");

  SerialMon.println(F("Warte auf LTE-M/NB-IoT (max. 3 min)..."));
  uint32_t t0 = millis();
  bool ok = modem.waitForNetwork(LTE_WAIT_MS);
  if (!ok) {
    SerialMon.println(F("Kein LTE-M/NB-IoT. Versuche automatisch mit 2G-Rückfall (max. 2 min)..."));
    printAt("+CEREG?");
    modem.setNetworkMode(2);  // automatisch: LTE oder GSM
    ok = modem.waitForNetwork(AUTO_WAIT_MS);
  }
  SerialMon.printf("%s Netz nach %lu s\n", ok ? "OK:" : "FEHLER: kein", (unsigned long)((millis() - t0) / 1000));
  SerialMon.printf("Signal (CSQ 0-31, 99 = unbekannt): %d\n", modem.getSignalQuality());
  SerialMon.printf("Betreiber: %s\n", modem.getOperator().c_str());
  printAt("+COPS?");
  printAt("+CREG?");
  printAt("+CEREG?");
  printAt("+CPSI?");
  if (!ok) {
    SerialMon.println(F("Tipp: SIM im Things-Mobile-Portal aktiv und Guthaben vorhanden? Antenne am LTE-Anschluss?"));
    return;
  }

  SerialMon.printf("Datenverbindung mit APN %s...\n", APN);
  if (!modem.gprsConnect(APN, "", "")) {
    SerialMon.println(F("FEHLER: keine Datenverbindung. APN im 1NCE-Portal prüfen."));
    return;
  }
  SerialMon.printf("OK: Datenverbindung, IP %s\n", modem.localIP().toString().c_str());

  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  float tz = 0;
  if (modem.getNetworkTime(&y, &mo, &d, &h, &mi, &s, &tz)) {
    SerialMon.printf("Netzzeit: %02d.%02d.%04d %02d:%02d:%02d (Zeitzone %+.2f h)\n", d, mo, y, h, mi, s, tz);
  } else {
    SerialMon.println(F("Hinweis: Netzzeit nicht verfügbar."));
  }

  HttpClient http(gsmClient, TEST_HOST, 80);
  uint32_t th = millis();
  int err = http.get(TEST_PATH);
  if (err == 0) {
    int status = http.responseStatusCode();
    http.skipResponseHeaders();
    String body = http.responseBody();
    SerialMon.printf("OK: Abruf von %s – Status %d, %u Zeichen, %lu ms\n", TEST_HOST, status,
                     (unsigned)body.length(), (unsigned long)(millis() - th));
  } else {
    SerialMon.printf("FEHLER: Abruf fehlgeschlagen (Code %d)\n", err);
  }
  http.stop();
  modem.gprsDisconnect();
  SerialMon.println(F("Netztest fertig."));
}

// Sucht bis zu 10 min nur nach LTE-M und listet danach die sichtbaren Netze.
static void lteDiagnose() {
  SerialMon.println(F("\n=== LTE-M-Diagnose (bis 10 min, danach Netzliste bis 3 min) ==="));
  if (!modemPowerOn()) {
    SerialMon.println(F("FEHLER: Modem antwortet nicht."));
    return;
  }
  modem.gprsDisconnect();
  modem.setNetworkMode(38);   // nur LTE
  modem.setPreferredMode(1);  // nur LTE-M (CAT-M)
  printAt("+CBANDCFG?");
  printAt("+CFUN=0");
  delay(2000);
  printAt("+CFUN=1");
  uint32_t t0 = millis();
  bool ok = false;
  while (millis() - t0 < DIAG_WAIT_MS) {
    SerialMon.printf("[%3lu s] CSQ %d | ", (unsigned long)((millis() - t0) / 1000), modem.getSignalQuality());
    printAt("+CPSI?");
    if (modem.isNetworkConnected()) {
      ok = true;
      break;
    }
    delay(15000);
  }
  if (ok) {
    SerialMon.printf("OK: LTE-M nach %lu s\n", (unsigned long)((millis() - t0) / 1000));
    SerialMon.printf("Betreiber: %s\n", modem.getOperator().c_str());
    printAt("+CEREG?");
    printAt("+CPSI?");
  } else {
    SerialMon.println(F("Kein LTE-M. Liste sichtbare Netze (dauert bis 3 min)..."));
    String res;
    modem.sendAT("+COPS=?");
    modem.waitResponse(180000L, res);
    res.trim();
    SerialMon.printf("AT+COPS=? -> %s\n", res.c_str());
    SerialMon.println(F("(Letzte Zahl je Netz: 0 = 2G, 7 = LTE-M, 9 = NB-IoT)"));
  }
  modem.setNetworkMode(2);  // wieder automatisch mit 2G-Rückfall
  SerialMon.println(F("LTE-M-Diagnose fertig."));
}

// ---------------------------------------------------------------------------
static void printHelp() {
  SerialMon.println(F("\nBedienung: BOOT-Taste kurz = Motortest | BOOT-Taste 3 s halten = LTE-M-Diagnose"));
  SerialMon.println(F("Oder tippen: 'm' Motortest | 'l' LTE-M-Diagnose | 'n' Netztest | 's' Status"));
  SerialMon.println(F("Alle 10 s erscheint eine Statuszeile.\n"));
}

void setup() {
  // Motor zuerst sicher aus
  pinMode(PIN_MOTOR, OUTPUT);
  digitalWrite(PIN_MOTOR, LOW);
  ledcSetup(PWM_CHANNEL, PWM_FREQ_HZ, PWM_RES_BITS);
  ledcAttachPin(PIN_MOTOR, PWM_CHANNEL);
  motorStop();

  pinMode(PIN_MODEM_PWR, OUTPUT);
  digitalWrite(PIN_MODEM_PWR, LOW);
  pinMode(PIN_BOOT, INPUT_PULLUP);
  analogSetAttenuation(ADC_11db);

  SerialMon.begin(115200);
  delay(1500);
  SerialMon.println(F("\n========================================"));
  SerialMon.printf("Kirrautomat Inbetriebnahme %s\n", FW_VERSION);
  SerialMon.println(F("Board: LilyGO T-SIM7000G"));
  SerialMon.println(F("========================================"));
  SerialMon.println(F("Hinweis: Am USB zeigt der 18650-Wert evtl. die Ladespannung."));
  printStatus();
  networkTest();
  printHelp();
}

void loop() {
  static uint32_t lastStatus = 0;
  static uint32_t lastButton = 0;

  if (digitalRead(PIN_BOOT) == LOW && millis() - lastButton > 1000) {
    uint32_t pressed = millis();
    while (digitalRead(PIN_BOOT) == LOW && millis() - pressed < LONG_PRESS_MS) delay(10);
    bool longPress = millis() - pressed >= LONG_PRESS_MS;
    while (digitalRead(PIN_BOOT) == LOW) delay(10);  // warten, bis losgelassen
    lastButton = millis();
    if (longPress) lteDiagnose();
    else motorTest();
  }

  while (SerialMon.available()) {
    char c = (char)SerialMon.read();
    if (c == 'm' || c == 'M') motorTest();
    else if (c == 'l' || c == 'L') lteDiagnose();
    else if (c == 'n' || c == 'N') networkTest();
    else if (c == 's' || c == 'S') printStatus();
    else if (c == 'h' || c == 'H' || c == '?') printHelp();
  }

  if (millis() - lastStatus > 10000UL) {
    lastStatus = millis();
    printStatus();
  }
  delay(20);
}
