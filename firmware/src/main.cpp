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
static String atQuery(const char *cmd, uint32_t timeoutMs = 3000) {
  String res;
  modem.sendAT(cmd);
  modem.waitResponse(timeoutMs, res);
  res.trim();
  res.replace("\r\n", " | ");
  res.replace("\n", " | ");
  return res;
}

static void printAt(const char *cmd, uint32_t timeoutMs = 3000) {
  String res = atQuery(cmd, timeoutMs);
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

// Funk aus, Einstellungen setzen, Funk an. Der APN muss VOR der Anmeldung
// stehen: Bei LTE wird die Datenverbindung schon bei der Anmeldung aufgebaut.
// cnmp: 38 = nur LTE, 13 = nur 2G, 2 = automatisch; cmnb: 1 = LTE-M, 2 = NB-IoT, 3 = beides
static void configureRadio(uint8_t cnmp, uint8_t cmnb) {
  printAt("+CFUN=0", 10000);
  delay(2000);
  String apnCmd = String("+CGDCONT=1,\"IP\",\"") + APN + "\"";
  printAt(apnCmd.c_str());
  modem.setNetworkMode(cnmp);
  modem.setPreferredMode(cmnb);
  printAt(LTEM_BANDS);
  printAt(NBIOT_BANDS);
  printAt("+COPS=0");
  printAt("+CFUN=1", 10000);
  delay(3000);
  printAt("+CNMP?");
  printAt("+CMNB?");
  printAt("+CGDCONT?");
}

// Wartet auf die Anmeldung und meldet alle 30 s den Zwischenstand.
static bool waitForRegistration(uint32_t maxMs) {
  uint32_t t0 = millis();
  uint32_t lastPrint = 0;
  bool first = true;
  while (millis() - t0 < maxMs) {
    if (modem.isNetworkConnected()) return true;
    if (first || millis() - lastPrint >= 30000UL) {
      first = false;
      lastPrint = millis();
      String cereg = atQuery("+CEREG?");
      String cpsi = atQuery("+CPSI?");
      SerialMon.printf("[%3lu s] Signal %d | %s | %s\n", (unsigned long)((millis() - t0) / 1000),
                       modem.getSignalQuality(), cereg.c_str(), cpsi.c_str());
    }
    delay(2000);
  }
  return modem.isNetworkConnected();
}

// Ein AT-Schritt mit Protokoll. Gibt true zurück, wenn OK kam (oder mustOk = false).
static bool atStep(const char *cmd, uint32_t timeoutMs, bool mustOk = true) {
  String res;
  modem.sendAT(cmd);
  int8_t r = modem.waitResponse(timeoutMs, res);
  res.trim();
  res.replace("\r\n", " | ");
  res.replace("\n", " | ");
  SerialMon.printf("AT%s -> %s\n", cmd, res.length() ? res.c_str() : (r == 1 ? "OK" : "(keine Antwort)"));
  return !mustOk || r == 1;
}

// Datenverbindung OHNE vorheriges Abmelden vom Netz. Die Bibliothek sendet
// sonst AT+CGATT=0 – bei LTE-M meldet das das Modem komplett vom Netz ab.
static bool dataConnect() {
  SerialMon.printf("Datenverbindung mit APN %s (ohne Abmelden vom Netz)...\n", APN);
  atStep("+CIPSHUT", 65000, false);  // nur den TCP-Stack zurücksetzen
  atStep("+CGATT?", 5000, false);
  atStep("+CGACT?", 5000, false);
  if (!atStep("+CIPMUX=1", 5000)) return false;
  if (!atStep("+CIPQSEND=1", 5000)) return false;
  if (!atStep("+CIPRXGET=1", 5000)) return false;
  String cstt = String("+CSTT=\"") + APN + "\",\"\",\"\"";
  if (!atStep(cstt.c_str(), 60000)) return false;
  if (!atStep("+CIICR", 85000)) return false;
  atStep("+CIFSR;E0", 10000, false);
  atStep("+CIPSTATUS", 5000, false);
  return modem.localIP() != IPAddress(0, 0, 0, 0);
}

static void dataDisconnect() { atStep("+CIPSHUT", 65000, false); }

static void dataTest() {
  if (!dataConnect()) {
    SerialMon.println(F("FEHLER: keine Datenverbindung (siehe letzten AT-Schritt oben)."));
    dataDisconnect();
    return;
  }
  SerialMon.printf("OK: Datenverbindung, IP %s\n", modem.localIP().toString().c_str());

  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  float tz = 0;
  if (modem.getNetworkTime(&y, &mo, &d, &h, &mi, &s, &tz)) {
    SerialMon.printf("Netzzeit: %02d.%02d.%04d %02d:%02d:%02d (Zeitzone %+.2f h)\n", d, mo, y, h, mi, s, tz);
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
  dataDisconnect();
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
  printAt("+CGMR");
  int sim = (int)modem.getSimStatus();
  SerialMon.printf("SIM-Status: %d (1 = bereit)\n", sim);
  if (sim != 1) {
    SerialMon.println(F("FEHLER: SIM nicht bereit. Steckt die SIM richtig herum?"));
    return;
  }
  SerialMon.printf("ICCID: %s\n", modem.getSimCCID().c_str());

  // 1. Versuch: nur LTE-M, APN vorab gesetzt, nur die deutschen LTE-M-Bänder
  SerialMon.printf("\n--- Versuch 1: nur LTE-M (max. %lu min) ---\n", (unsigned long)(LTE_WAIT_MS / 60000UL));
  configureRadio(38, 1);
  uint32_t t0 = millis();
  bool ok = waitForRegistration(LTE_WAIT_MS);
  const char *rat = "LTE-M";

  if (!ok) {
    // Welche Netze sieht das Modem überhaupt?
    SerialMon.println(F("\nKein LTE-M. Liste sichtbare Netze (dauert bis 3 min)..."));
    SerialMon.printf("AT+COPS=? -> %s\n", atQuery("+COPS=?", 180000UL).c_str());
    SerialMon.println(F("(Letzte Zahl je Netz: 0 = 2G, 7 = LTE-M, 9 = NB-IoT; erste Zahl 3 = gesperrt)"));

    // 2. Versuch: NB-IoT (bei Things Mobile in Deutschland nur O2)
    SerialMon.printf("\n--- Versuch 2: nur NB-IoT (max. %lu min) ---\n", (unsigned long)(NBIOT_WAIT_MS / 60000UL));
    configureRadio(38, 2);
    ok = waitForRegistration(NBIOT_WAIT_MS);
    rat = "NB-IoT";
  }

  if (!ok) {
    // 3. Versuch: 2G, damit die Entwicklung weitergehen kann
    SerialMon.printf("\n--- Versuch 3: 2G-Rückfall (max. %lu min) ---\n", (unsigned long)(AUTO_WAIT_MS / 60000UL));
    configureRadio(13, 1);
    ok = waitForRegistration(AUTO_WAIT_MS);
    rat = "2G";
  }

  SerialMon.println();
  if (ok) {
    SerialMon.printf("OK: angemeldet über %s nach %lu s\n", rat, (unsigned long)((millis() - t0) / 1000));
  } else {
    SerialMon.println(F("FEHLER: kein Netz."));
  }
  SerialMon.printf("Betreiber: %s | Signal %d\n", modem.getOperator().c_str(), modem.getSignalQuality());
  printAt("+COPS?");
  printAt("+CEREG?");
  printAt("+CREG?");
  printAt("+CPSI?");
  if (!ok) {
    SerialMon.println(F("Tipp: SIM aktiv und Guthaben? Antenne am LTE-Anschluss? Board ans Fenster?"));
    return;
  }
  dataTest();
  SerialMon.println(F("Netztest fertig."));
}

// ---------------------------------------------------------------------------
static void printHelp() {
  SerialMon.println(F("\nBedienung: BOOT-Taste kurz = Motortest | BOOT-Taste 3 s halten = Netztest neu"));
  SerialMon.println(F("Oder tippen: 'm' Motortest | 'n' Netztest | 's' Status"));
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
  printStatus();
  networkTest();
  printHelp();
}

// BOOT-Taste: nur ein sauberer Druck zählt (50 ms durchgehend gedrückt),
// die Taste muss vorher losgelassen gewesen sein, und nach jedem Test
// sind 2 s Pause. So lösen Störungen vom Motor keinen neuen Test aus.
static bool buttonPressedClean() {
  for (int i = 0; i < 10; i++) {
    if (digitalRead(PIN_BOOT) != LOW) return false;
    delay(5);
  }
  return true;
}

void loop() {
  static uint32_t lastStatus = 0;
  static uint32_t lockUntil = 0;
  static bool armed = false;

  if (digitalRead(PIN_BOOT) == HIGH) armed = true;
  if (armed && millis() > lockUntil && buttonPressedClean()) {
    armed = false;
    uint32_t pressed = millis();
    while (digitalRead(PIN_BOOT) == LOW && millis() - pressed < LONG_PRESS_MS) delay(10);
    bool longPress = millis() - pressed >= LONG_PRESS_MS;
    while (digitalRead(PIN_BOOT) == LOW) delay(10);  // warten, bis losgelassen
    if (longPress) networkTest();
    else motorTest();
    lockUntil = millis() + 2000;
  }

  while (SerialMon.available()) {
    char c = (char)SerialMon.read();
    if (c == 'm' || c == 'M') motorTest();
    else if (c == 'n' || c == 'N' || c == 'l' || c == 'L') networkTest();
    else if (c == 's' || c == 'S') printStatus();
    else if (c == 'h' || c == 'H' || c == '?') printHelp();
  }

  if (millis() - lastStatus > 10000UL) {
    lastStatus = millis();
    printStatus();
  }
  delay(20);
}
