// Kirrautomat – Inbetriebnahme-Firmware
// Prüft Netz, Spannungen und Motor. Ausgaben: USB-Konsole (115200 Baud),
// Flash-Speicher (Befehl 'd') und Handy-Protokoll über ntfy.sh.

#include <Arduino.h>
#include "config.h"
#include <TinyGsmClient.h>
#include <ArduinoHttpClient.h>
#include <LittleFS.h>
#include <esp_system.h>

// ---------------------------------------------------------------------------
// Protokoll: jede Ausgabe geht an USB, in den Flash-Speicher (bleibt auch
// ohne Strom erhalten) und in einen Puffer, der per LTE ans Handy geht
// (ntfy.sh). Zwei Programmteile schreiben gleichzeitig (Taste/Motor und
// Netz), deshalb ist der Zugriff gesperrt (Mutex).
// ---------------------------------------------------------------------------
class TeeLog : public Print {
 public:
  bool fsOk = false;
  bool truncated = false;
  String remoteBuf;
  TaskHandle_t quietTask = nullptr;       // dieser Task schreibt nur an USB
  TaskHandle_t remoteMuteTask = nullptr;  // dieser Task schreibt nicht ans Handy

  void begin() { mtx = xSemaphoreCreateRecursiveMutex(); }
  void lock() { if (mtx) xSemaphoreTakeRecursive(mtx, portMAX_DELAY); }
  void unlock() { if (mtx) xSemaphoreGiveRecursive(mtx); }

  size_t write(uint8_t c) override {
    lock();
    put(c);
    unlock();
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    lock();
    for (size_t i = 0; i < n; i++) put(buf[i]);
    unlock();
    return n;
  }

 private:
  SemaphoreHandle_t mtx = nullptr;
  String line;
  bool lineStart = true;

  void put(uint8_t c) {
    Serial.write(c);
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    if (me == quietTask || c == '\r') return;
    bool toRemote = (me != remoteMuteTask);
    if (lineStart) {
      char pre[16];
      snprintf(pre, sizeof(pre), "[%lus] ", (unsigned long)(millis() / 1000));
      line += pre;
      if (toRemote) addRemote(pre);
      lineStart = false;
    }
    line += (char)c;
    if (toRemote) addRemote((char)c);
    if (c == '\n') {
      if (fsOk) appendLine();
      line = "";
      lineStart = true;
    }
  }
  void addRemote(const char *t) { while (*t) addRemote(*t++); }
  void addRemote(char c) {
    if (remoteBuf.length() < REMOTE_BUF_MAX) remoteBuf += c;
    else truncated = true;
  }
  void appendLine() {
    File f = LittleFS.open("/log.txt", FILE_APPEND);
    if (!f) return;
    f.print(line);
    size_t sz = f.size();
    f.close();
    if (sz > LOG_MAX_BYTES) {  // alte Hälfte aufheben, neue Datei beginnen
      LittleFS.remove("/log_alt.txt");
      LittleFS.rename("/log.txt", "/log_alt.txt");
    }
  }
};
TeeLog Log;
#define SerialMon Log

static String g_topic;                    // ntfy-Thema, aus der Chip-Nummer gebildet
static volatile uint8_t g_ledMode = 1;    // 1 schnell = Netz arbeitet, 2 langsam = bereit, 3 flackern = Motor
static volatile bool g_netBusy = false;
static volatile bool g_motorRequest = false;
static volatile bool g_holdRequest = false;
static volatile bool g_networkRequest = false;
static volatile bool g_motorLogPending = false;

static void ledTask(void *) {
  pinMode(PIN_LED, OUTPUT);
  bool on = false;
  for (;;) {
    uint8_t m = g_ledMode;
    on = !on;
    digitalWrite(PIN_LED, on);
    vTaskDelay(pdMS_TO_TICKS(m == 3 ? 50 : (m == 1 ? 200 : 1000)));
  }
}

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
  char buf[256];
  float rawBat = readMilliVolts(PIN_BAT_ADC);
  int n = snprintf(buf, sizeof(buf), "Status | 18650: %.2f V (roh %.0f mV an GPIO%d) | Solar: %.2f V",
                   rawBat * BAT_DIVIDER / 1000.0f, rawBat, PIN_BAT_ADC, solarVolts());
#if MOTOR_SENSOR_INSTALLED
  n += snprintf(buf + n, sizeof(buf) - n, " | Motor-Akku (GPIO%d): %.2f V", PIN_MOTOR_ADC, motorBatteryVolts());
#else
  n += snprintf(buf + n, sizeof(buf) - n, " | Motor-Akku: Sensor nicht angeschlossen");
#endif
  if (rawBat < 300) snprintf(buf + n, sizeof(buf) - n, " | HINWEIS: 18650 liegt nicht am Board an (Schalter/Kontakt?)");
  SerialMon.printf("%s\n", buf);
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
  SerialMon.printf("\n=== Motortest (ca. 16 s) an GPIO%d, PWM %d Hz ===\n", PIN_MOTOR, PWM_FREQ_HZ);
  const uint8_t levels[] = {40, 70};
  motorSetPercent(100);
  delay(KICK_MS);  // Anlauf mit voller Spannung
  for (uint8_t lv : levels) {
    motorSetPercent(lv);
    SerialMon.printf("Weite %u %% (%u s)\n", lv, (unsigned)(STEP_MS / 1000));
    delay(STEP_MS);
  }
  motorSetPercent(100);
  SerialMon.printf("Weite 100 %% fuer %u s - JETZT MESSEN: GPIO%d-GND ca. 3,3 V | TRIG-GND am XY-MOS ca. 3,3 V | OUT+/OUT- ca. 6 V\n",
                   (unsigned)(FULL_MS / 1000), PIN_MOTOR);
  delay(FULL_MS);
  motorStop();
  delay(300);
  SerialMon.printf("Motor aus.\n");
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
  Serial.printf("ICCID: %s (nur hier am USB)\n", modem.getSimCCID().c_str());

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
// Handy-Protokoll per ntfy.sh (unverschlüsselt, nur für die Inbetriebnahme;
// es enthält keine Schlüssel und keine SIM-Nummer)
// ---------------------------------------------------------------------------
static int postNtfy(const String &title, const String &body) {
  HttpClient http(gsmClient, NTFY_HOST, 80);
  String path = String("/") + g_topic;
  http.beginRequest();
  int err = http.post(path.c_str());
  if (err != 0) {
    http.stop();
    return err;
  }
  http.sendHeader("Title", title.c_str());
  http.sendHeader("Content-Type", "text/plain; charset=utf-8");
  http.sendHeader("Content-Length", (int)body.length());
  http.beginBody();
  size_t sent = 0;
  const uint8_t *p = (const uint8_t *)body.c_str();
  while (sent < body.length()) {
    size_t n = body.length() - sent;
    if (n > SEND_PIECE) n = SEND_PIECE;
    size_t w = http.write(p + sent, n);
    if (w == 0) break;
    sent += w;
  }
  http.endRequest();
  if (sent < body.length()) {
    SerialMon.printf("Senden abgebrochen nach %u von %u Bytes\n", (unsigned)sent, (unsigned)body.length());
    http.stop();
    return -10;
  }
  http.setHttpResponseTimeout(20000);
  int status = http.responseStatusCode();
  http.stop();
  return status;
}

static bool sendRemoteLog(const char *title) {
  Log.lock();
  String all = Log.remoteBuf;
  bool cut = Log.truncated;
  Log.remoteBuf = "";
  Log.truncated = false;
  Log.unlock();
  if (all.length() == 0) return true;
  if (cut) all += "\n... gekürzt. Alles steht im Speicher des Boards (am PC 'd' tippen).\n";

  Log.remoteMuteTask = xTaskGetCurrentTaskHandle();  // eigene AT-Zeilen nicht mitschicken
  bool ok = false;
  size_t pos = 0;
  if (modem.isNetworkConnected() && dataConnect()) {
    // ntfy nimmt Texte bis ca. 4 KB direkt an – größere Protokolle in Teilen
    int parts = (all.length() + REMOTE_CHUNK - 1) / REMOTE_CHUNK;
    int part = 1;
    ok = true;
    while (pos < all.length()) {
      size_t end = pos + REMOTE_CHUNK;
      if (end >= all.length()) end = all.length();
      else {
        int nl = all.lastIndexOf('\n', end);
        if (nl > (int)pos) end = nl + 1;
      }
      String t = title;
      if (parts > 1) t += " (" + String(part) + "/" + String(parts) + ")";
      int st = postNtfy(t, all.substring(pos, end));
      SerialMon.printf("Handy-Protokoll Teil %d/%d: Status %d%s\n", part, parts, st, st == 200 ? " = OK" : " = FEHLER");
      if (st != 200) {
        ok = false;
        break;
      }
      pos = end;
      part++;
    }
  } else {
    SerialMon.println(F("Handy-Protokoll: kein Netz. Liegt im Speicher des Boards."));
  }
  dataDisconnect();
  Log.remoteMuteTask = nullptr;
  if (!ok) {  // Ungesendetes aufheben, geht beim nächsten Mal mit
    Log.lock();
    String rest = all.substring(pos) + Log.remoteBuf;
    if (rest.length() > REMOTE_BUF_MAX) {
      rest = rest.substring(rest.length() - REMOTE_BUF_MAX);
      Log.truncated = true;
    }
    Log.remoteBuf = rest;
    Log.unlock();
  }
  return ok;
}

static void dumpStoredLog() {
  Log.quietTask = xTaskGetCurrentTaskHandle();
  const char *files[] = {"/log_alt.txt", "/log.txt"};
  for (const char *name : files) {
    File f = LittleFS.open(name, FILE_READ);
    if (!f) continue;
    Serial.printf("\n----- %s (%u Bytes) -----\n", name, (unsigned)f.size());
    while (f.available()) Serial.write(f.read());
    f.close();
  }
  Serial.println(F("----- Ende des gespeicherten Protokolls -----"));
  Log.quietTask = nullptr;
}

static const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "Einschalten oder RST-Taste";
    case ESP_RST_EXT:       return "externer Reset";
    case ESP_RST_SW:        return "Neustart durch Programm";
    case ESP_RST_PANIC:     return "ABSTURZ";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "WATCHDOG (Programm hing)";
    case ESP_RST_BROWNOUT:  return "UNTERSPANNUNG (Brownout) - 18650 schwach oder Stoerung vom Motor";
    case ESP_RST_DEEPSLEEP: return "Aufwachen aus Tiefschlaf";
    default:                return "unbekannt";
  }
}

static void printHelp() {
  SerialMon.println(F("\nBedienung: BOOT-Taste kurz = Motortest (geht jederzeit) | BOOT 3 s halten = Netztest neu"));
  SerialMon.println(F("Am PC tippen: 'm' Motortest | 'n' Netztest | 's' Status | 'd' gespeichertes Protokoll | 'x' Protokoll loeschen"));
  SerialMon.println(F("LED: schnell blinken = Netz arbeitet | langsam blinken = bereit | flackern = Motor laeuft"));
  SerialMon.printf("Handy-Protokoll: https://ntfy.sh/%s\n\n", g_topic.c_str());
}

// ---------------------------------------------------------------------------
// Taste und Motor laufen in einem eigenen Task: Der Motortest geht damit
// auch, während das Modem noch das Netz sucht.
// ---------------------------------------------------------------------------
// Messphase: Ausgang fest auf HIGH (ohne PWM), damit in Ruhe gemessen werden kann
static void holdOutputForMeasuring() {
  SerialMon.printf("\n=== AUSGANG GPIO%d AN fuer %lu s (fest, ohne PWM) - JETZT MESSEN ===\n", PIN_MOTOR,
                   (unsigned long)(HOLD_MS / 1000));
  SerialMon.printf("Soll: GPIO%d-GND ca. 3,3 V | TRIG-GND am XY-MOS ca. 3,3 V | OUT+/OUT- = Batteriespannung\n", PIN_MOTOR);
  ledcDetachPin(PIN_MOTOR);
  pinMode(PIN_MOTOR, OUTPUT);
  digitalWrite(PIN_MOTOR, HIGH);
  uint32_t t0 = millis();
  while (millis() - t0 < HOLD_MS) {
    vTaskDelay(pdMS_TO_TICKS(10000));
    uint32_t left = (millis() - t0 < HOLD_MS) ? (HOLD_MS - (millis() - t0)) / 1000 : 0;
    if (left > 0) SerialMon.printf("Ausgang AN - noch %lu s\n", (unsigned long)left);
  }
  digitalWrite(PIN_MOTOR, LOW);
  ledcAttachPin(PIN_MOTOR, PWM_CHANNEL);
  motorStop();
  SerialMon.printf("Ausgang AUS. Naechste Messphase in %lu s.\n", (unsigned long)(AUTO_EVERY_MS / 1000));
}

// Drehzahltest für die Streuweite: jede Stufe aus dem Stillstand, wie später im Betrieb
static void speedSweep() {
  SerialMon.printf("\n=== Drehzahltest GPIO%d, PWM %d Hz: je Stufe %u ms Anlauf mit 100 %%, dann %u s Stufe, %u s Pause ===\n",
                   PIN_MOTOR, PWM_FREQ_HZ, (unsigned)KICK_MS, (unsigned)(SWEEP_STEP_MS / 1000),
                   (unsigned)(SWEEP_PAUSE_MS / 1000));
  for (uint8_t pct = SWEEP_FROM; pct <= 100; pct += SWEEP_INC) {
    SerialMon.printf("Stufe %3u %%\n", pct);
    motorSetPercent(100);
    delay(KICK_MS);
    motorSetPercent(pct);
    delay(SWEEP_STEP_MS);
    motorStop();
    delay(SWEEP_PAUSE_MS);
  }
  SerialMon.printf("Drehzahltest fertig. Naechster in %lu s.\n", (unsigned long)(AUTO_EVERY_MS / 1000));
}

static bool buttonPressedClean() {
  for (int i = 0; i < 10; i++) {
    if (digitalRead(PIN_BOOT) != LOW) return false;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  return true;
}

static void buttonMotorTask(void *) {
  bool armed = false;
  uint32_t lockUntil = 0;
  int autoLeft = AUTO_MOTOR_RUNS;
  uint32_t nextAuto = AUTO_FIRST_MS;
  for (;;) {
    // Messmodus: Motortest startet von selbst, ganz ohne Taste
    if (autoLeft > 0 && millis() > nextAuto && !g_motorRequest && !g_holdRequest) {
      autoLeft--;
      SerialMon.printf("Automatischer Drehzahltest (danach noch %d)\n", autoLeft);
      g_holdRequest = true;
      nextAuto = millis() + SWEEP_TOTAL_MS + AUTO_EVERY_MS;
    }
    if (digitalRead(PIN_BOOT) == HIGH) armed = true;
    if (armed && millis() > lockUntil && buttonPressedClean()) {
      armed = false;
      uint32_t pressed = millis();
      while (digitalRead(PIN_BOOT) == LOW && millis() - pressed < LONG_PRESS_MS) vTaskDelay(pdMS_TO_TICKS(10));
      bool longPress = millis() - pressed >= LONG_PRESS_MS;
      while (digitalRead(PIN_BOOT) == LOW) vTaskDelay(pdMS_TO_TICKS(10));
      if (longPress) {
        SerialMon.println(F("BOOT-Taste 3 s gehalten -> Netztest angefordert"));
        g_networkRequest = true;
      } else {
        SerialMon.println(F("BOOT-Taste kurz gedrueckt -> Motortest"));
        g_motorRequest = true;
      }
      lockUntil = millis() + 2000;
    }
    if (g_holdRequest) {
      g_holdRequest = false;
      g_ledMode = 3;
      speedSweep();
      g_ledMode = g_netBusy ? 1 : 2;
      g_motorLogPending = true;
    }
    if (g_motorRequest) {
      g_motorRequest = false;
      g_ledMode = 3;
      motorTest();
      g_ledMode = g_netBusy ? 1 : 2;
      printStatus();
      g_motorLogPending = true;
      lockUntil = millis() + 2000;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

static void runNetworkTest(const char *title) {
  g_netBusy = true;
  g_ledMode = 1;
  networkTest();
  printStatus();
  sendRemoteLog(title);
  g_netBusy = false;
  g_ledMode = 2;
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

  Serial.begin(115200);
  Log.begin();
  xTaskCreate(ledTask, "led", 2048, nullptr, 1, nullptr);
  delay(1500);
  Log.fsOk = LittleFS.begin(true);  // beim ersten Start wird der Speicher formatiert
  char topic[40];
  snprintf(topic, sizeof(topic), "kirrautomat-%012llx", (unsigned long long)ESP.getEfuseMac());
  g_topic = topic;

  SerialMon.println(F("\n========================================"));
  SerialMon.printf("Kirrautomat Inbetriebnahme %s\n", FW_VERSION);
  SerialMon.println(F("Board: LilyGO T-SIM7000G"));
  SerialMon.printf("Neustart-Grund: %s\n", resetReason());
  SerialMon.printf("Protokoll-Speicher: %s\n", Log.fsOk ? "OK" : "FEHLER");
  SerialMon.printf(">>> Handy-Protokoll: https://ntfy.sh/%s\n", g_topic.c_str());
  SerialMon.println(F("========================================"));
  printStatus();

  // ab hier reagiert die BOOT-Taste – auch während des Netztests
  xTaskCreate(buttonMotorTask, "taste", 4096, nullptr, 2, nullptr);
  SerialMon.println(F("BOOT-Taste ist bereit (Motortest)."));
  if (AUTO_MOTOR_RUNS > 0)
    SerialMon.printf("TESTMODUS: %lu s nach dem Start Drehzahltest %u..100 %%, dann %lu s Pause (%d x)\n",
                     (unsigned long)(AUTO_FIRST_MS / 1000), (unsigned)SWEEP_FROM,
                     (unsigned long)(AUTO_EVERY_MS / 1000), AUTO_MOTOR_RUNS);

  runNetworkTest("Kirrautomat: Start und Netztest");
  printHelp();
}

void loop() {
  static uint32_t lastStatus = 0;

  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == 'm' || c == 'M') g_motorRequest = true;
    else if (c == 'n' || c == 'N' || c == 'l' || c == 'L') g_networkRequest = true;
    else if (c == 's' || c == 'S') printStatus();
    else if (c == 'd' || c == 'D') dumpStoredLog();
    else if (c == 'x' || c == 'X') {
      LittleFS.remove("/log.txt");
      LittleFS.remove("/log_alt.txt");
      SerialMon.println(F("Gespeichertes Protokoll geloescht."));
    } else if (c == 'h' || c == 'H' || c == '?') printHelp();
  }

  if (g_networkRequest) {
    g_networkRequest = false;
    runNetworkTest("Kirrautomat: Netztest");
  }

  // Motortest fertig -> Ergebnis ans Handy (nicht während der Motor läuft)
  if (g_motorLogPending && g_ledMode != 3) {
    g_motorLogPending = false;
    g_netBusy = true;
    g_ledMode = 1;
    sendRemoteLog("Kirrautomat: Motortest");
    g_netBusy = false;
    g_ledMode = 2;
  }

  if (millis() - lastStatus > 10000UL && g_ledMode != 3) {
    lastStatus = millis();
    Log.quietTask = xTaskGetCurrentTaskHandle();  // Statuszeile alle 10 s nur am USB
    printStatus();
    Log.quietTask = nullptr;
  }
  delay(20);
}
