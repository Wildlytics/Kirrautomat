// Kirrautomat – Inbetriebnahme-Firmware
// Prüft Netz, Spannungen und Motor. Ausgaben: USB-Konsole (115200 Baud),
// Flash-Speicher (Befehl 'd') und Handy-Protokoll über ntfy.sh.

#include <Arduino.h>
#include "config.h"
#include <TinyGsmClient.h>
#include <ArduinoHttpClient.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <ESP_SSLClient.h>
#include "roots.h"  // wird beim Bauen aus pki.goog erzeugt (Google Trust Services)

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
static volatile bool g_networkRequest = false;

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
  // Modem kann vom letzten Lauf noch im Funk-aus-Modus stehen (CFUN=0) -> SIM wirkt "nicht bereit"
  for (int i = 0; i < 3 && sim != 1; i++) {
    SerialMon.println(F("SIM nicht bereit - schalte Funk ein (AT+CFUN=1) und pruefe erneut..."));
    printAt("+CFUN=1", 10000);
    delay(5000);
    sim = (int)modem.getSimStatus();
  }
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
  extern String g_rat;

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
    g_rat = rat;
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

// ---------------------------------------------------------------------------
// Cloud: verschlüsselter Check-in bei Firebase
// ---------------------------------------------------------------------------
String g_rat = "?";
static Preferences prefs;
static String g_devId, g_devKey;
static uint8_t g_level = 5;                 // Streuweite 1..10 (vom Server)
static uint16_t g_checkinMin = CHECKIN_DEFAULT_MIN;
static uint32_t g_lastCheckin = 0;
static volatile bool g_checkinNow = false;
static bool g_firstCheckin = true;
static uint32_t g_epochBase = 0, g_epochMillis = 0;
static String g_lastPair;
struct DoneCmd { String c; bool ok; uint16_t s; uint8_t l; };
static DoneCmd g_done[6];
static int g_doneCount = 0;

static uint8_t levelToPct(uint8_t lvl) {
  if (lvl < 1) lvl = 1;
  if (lvl > 10) lvl = 10;
  return LEVEL_MIN_PCT + (uint16_t)(lvl - 1) * (LEVEL_MAX_PCT - LEVEL_MIN_PCT) / 9;
}

static void ensureDeviceKey() {
  char id[13];
  snprintf(id, sizeof(id), "%012llx", (unsigned long long)ESP.getEfuseMac());
  g_devId = id;
  prefs.begin("kirr", false);
  g_devKey = prefs.getString("key", "");
  if (g_devKey.length() != 64) {
    uint8_t raw[32];
    esp_fill_random(raw, sizeof(raw));
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", raw[i]);
    g_devKey = hex;
    prefs.putString("key", g_devKey);
    SerialMon.println(F("Neuer Geräteschlüssel erzeugt und im Board gespeichert."));
  }
  g_level = prefs.getUChar("lvl", 5);
  g_checkinMin = prefs.getUShort("ci", CHECKIN_DEFAULT_MIN);
}

// Tage seit 1970 für ein Datum (ohne Zeitzonen-Bibliothek)
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}
static uint32_t nowEpoch() { return g_epochBase ? g_epochBase + (millis() - g_epochMillis) / 1000 : 0; }
static void setEpoch(uint32_t t) { g_epochBase = t; g_epochMillis = millis(); }

static bool syncTimeFromNetwork() {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  float tz = 0;
  if (!modem.getNetworkTime(&y, &mo, &d, &h, &mi, &s, &tz) || y < 2025) return false;
  int64_t t = daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s - (int64_t)(tz * 3600);
  setEpoch((uint32_t)t);
  SerialMon.printf("Uhrzeit vom Netz: %02d.%02d.%04d %02d:%02d (UTC%+.1f)\n", d, mo, y, h, mi, tz);
  return true;
}

static void spread(uint16_t seconds, uint8_t lvl) {
  if (seconds < 1) seconds = 1;
  if (seconds > SPREAD_MAX_S) seconds = SPREAD_MAX_S;
  uint8_t pct = levelToPct(lvl);
  SerialMon.printf("STREUEN: %u s, Stufe %u (Motor %u %%)\n", seconds, lvl, pct);
  g_ledMode = 3;
  motorSetPercent(100);
  delay(KICK_MS);
  motorSetPercent(pct);
  delay((uint32_t)seconds * 1000UL - KICK_MS);
  motorStop();
  g_ledMode = g_netBusy ? 1 : 2;
  SerialMon.println(F("Streuen fertig."));
}

// Ein Check-in: Status melden, Erledigtes melden, Befehle und Einstellungen holen.
// Gibt die Zahl der ausgeführten Befehle zurück, -1 bei Fehler.
static int cloudCheckin() {
  SerialMon.println(F("\n=== Check-in beim Server ==="));
  if (!modem.isNetworkConnected()) {
    SerialMon.println(F("Nicht im Netz angemeldet, warte bis 2 min..."));
    if (!waitForRegistration(120000UL)) {
      SerialMon.println(F("FEHLER: kein Netz."));
      return -1;
    }
  }
  if (!nowEpoch() && !syncTimeFromNetwork()) {
    SerialMon.println(F("FEHLER: Uhrzeit unbekannt (Netz liefert keine Zeit) - ohne Uhrzeit keine sichere Verbindung."));
    return -1;
  }
  if (!dataConnect()) {
    SerialMon.println(F("FEHLER: keine Datenverbindung."));
    dataDisconnect();
    return -1;
  }

  JsonDocument req;
  req["id"] = g_devId;
  req["key"] = g_devKey;
  req["fw"] = FW_VERSION;
  float bat = readMilliVolts(PIN_BAT_ADC) * BAT_DIVIDER / 1000.0f;
  req["bat"] = roundf(bat * 100) / 100;
#if MOTOR_SENSOR_INSTALLED
  req["mbat"] = roundf(motorBatteryVolts() * 10) / 10;
#endif
  int sig = modem.getSignalQuality();
  if (sig >= 0 && sig <= 31) req["sig"] = sig;
  req["rat"] = g_rat;
  req["op"] = modem.getOperator();
  if (g_firstCheckin) req["rst"] = resetReason();
  req["up"] = millis() / 1000;
  JsonArray done = req["done"].to<JsonArray>();
  for (int i = 0; i < g_doneCount; i++) {
    JsonObject o = done.add<JsonObject>();
    o["c"] = g_done[i].c;
    o["ok"] = g_done[i].ok;
    o["s"] = g_done[i].s;
    o["l"] = g_done[i].l;
  }
  String body;
  serializeJson(req, body);

  // Für jeden Check-in eine frische TLS-Sitzung (kein Zustand aus dem letzten Mal)
  ESP_SSLClient *sslp = new ESP_SSLClient();
  ESP_SSLClient &ssl = *sslp;
  ssl.setClient(&gsmClient);
  ssl.setCACert(ROOTS_PEM);
  ssl.setBufferSizes(16384, 1024);
  ssl.setDebugLevel(1);
  ssl.setX509Time(nowEpoch());
  SerialMon.printf("Freier Speicher vor TLS: %u Bytes\n", (unsigned)ESP.getFreeHeap());
  uint32_t t0 = millis();
  int status = -1;
  String resp;
  {
    HttpClient http(ssl, CLOUD_HOST, 443);
    http.setHttpResponseTimeout(30000);
    http.beginRequest();
    int err = http.post(CLOUD_PATH);
    if (err == 0) {
      http.sendHeader("Content-Type", "application/json");
      http.sendHeader("Content-Length", (int)body.length());
      http.beginBody();
      http.print(body);
      http.endRequest();
      status = http.responseStatusCode();
      if (status > 0) {
        http.skipResponseHeaders();
        resp = http.responseBody();
      }
    } else {
      SerialMon.printf("FEHLER: Verbindung zum Server (verschlüsselt) fehlgeschlagen, Code %d\n", err);
    }
    if (status <= 0) {
      char e[120] = {0};
      int code = ssl.getLastSSLError(e, sizeof(e));
      SerialMon.printf("TLS-Fehler %d: %s\n", code, e);
    }
    http.stop();
  }
  delete sslp;
  dataDisconnect();
  SerialMon.printf("Server-Antwort: Status %d nach %lu ms\n", status, (unsigned long)(millis() - t0));
  g_firstCheckin = false;

  if (status == 403) {
    SerialMon.println(F("FEHLER: Schlüssel passt nicht. Auf der Testseite 'Automat entfernen' und neu koppeln."));
    return -1;
  }
  if (status != 200) {
    if (resp.length()) SerialMon.printf("Antwort: %s\n", resp.substring(0, 240).c_str());
    return -1;
  }
  g_doneCount = 0;  // Server hat das Erledigte übernommen

  JsonDocument res;
  if (deserializeJson(res, resp)) {
    SerialMon.println(F("FEHLER: Antwort nicht lesbar."));
    return -1;
  }
  if (res["t"].is<uint32_t>()) setEpoch(res["t"].as<uint32_t>());
  uint8_t lvl = res["lvl"] | g_level;
  uint16_t ci = res["ci"] | g_checkinMin;
  if (lvl != g_level) { g_level = lvl; prefs.putUChar("lvl", lvl); }
  if (ci != g_checkinMin && ci >= 1 && ci <= 1440) { g_checkinMin = ci; prefs.putUShort("ci", ci); }
  SerialMon.printf("Einstellungen: Streuweite Stufe %u (Motor %u %%), Check-in alle %u min\n", g_level, levelToPct(g_level), g_checkinMin);

  const char *pair = res["pair"] | "";
  if (strlen(pair) == 6) {
    SerialMon.printf(">>> KOPPLUNGSCODE: %s  (Testseite -> Automat hinzufügen)\n", pair);
    g_lastPair = pair;
  } else {
    g_lastPair = "";
  }

  int executed = 0;
  for (JsonObject c : res["cmds"].as<JsonArray>()) {
    String id = c["c"] | "";
    uint16_t sec = c["s"] | 0;
    uint8_t l = c["l"] | g_level;
    if (!id.length() || sec == 0) continue;
    spread(sec, l);
    if (g_doneCount < 6) g_done[g_doneCount++] = {id, true, sec, l};
    executed++;
  }
  if (!executed) SerialMon.println(F("Keine Befehle."));
  return executed;
}

static void runCheckin(bool forceLog) {
  static uint32_t lastFailLog = 0;
  g_netBusy = true;
  g_ledMode = 1;
  int r = cloudCheckin();
  // Nach dem Streuen gleich nochmal melden, damit die Testseite "erledigt" sofort zeigt
  for (int i = 0, more = r; i < 3 && more > 0; i++) more = cloudCheckin();
  g_lastCheckin = millis();
  g_ledMode = 2;
  g_netBusy = false;
  bool failLog = (r < 0) && (lastFailLog == 0 || millis() - lastFailLog > 600000UL);
  if (failLog) lastFailLog = millis();
  if (forceLog || r > 0 || failLog || g_lastPair.length()) {
    g_netBusy = true;
    sendRemoteLog(r < 0 ? "Kirrautomat: Check-in FEHLER" : "Kirrautomat: Check-in");
    g_netBusy = false;
  } else {
    Log.lock();  // nichts Besonderes: Handy-Puffer leeren, steht ja im Speicher
    Log.remoteBuf = "";
    Log.truncated = false;
    Log.unlock();
  }
}

static void printHelp() {
  SerialMon.println(F("\nBedienung: BOOT-Taste kurz = Check-in jetzt | BOOT 3 s halten = Netztest neu"));
  SerialMon.println(F("Am PC tippen: 'c' Check-in | 'm' Motortest | 'n' Netztest | 's' Status | 'd' Protokoll | 'x' Protokoll loeschen"));
  SerialMon.println(F("LED: schnell blinken = Netz arbeitet | langsam blinken = bereit | flackern = Motor laeuft"));
  SerialMon.printf("Geraete-ID %s | Handy-Protokoll: https://ntfy.sh/%s\n\n", g_devId.c_str(), g_topic.c_str());
}

// ---------------------------------------------------------------------------
// Taste und Motortest laufen in einem eigenen Task
// ---------------------------------------------------------------------------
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
  for (;;) {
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
        SerialMon.println(F("BOOT-Taste kurz gedrueckt -> Check-in jetzt"));
        g_checkinNow = true;
      }
      lockUntil = millis() + 2000;
    }
    if (g_motorRequest) {
      g_motorRequest = false;
      g_ledMode = 3;
      motorTest();
      g_ledMode = g_netBusy ? 1 : 2;
      lockUntil = millis() + 2000;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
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
  SerialMon.printf("Kirrautomat %s\n", FW_VERSION);
  SerialMon.println(F("Board: LilyGO T-SIM7000G"));
  SerialMon.printf("Neustart-Grund: %s\n", resetReason());
  SerialMon.printf("Protokoll-Speicher: %s\n", Log.fsOk ? "OK" : "FEHLER");
  SerialMon.printf(">>> Handy-Protokoll: https://ntfy.sh/%s\n", g_topic.c_str());
  ensureDeviceKey();
  SerialMon.printf("Geraete-ID: %s | Server: %s\n", g_devId.c_str(), CLOUD_HOST);
  SerialMon.println(F("========================================"));
  printStatus();


  xTaskCreate(buttonMotorTask, "taste", 4096, nullptr, 2, nullptr);

  g_netBusy = true;
  g_ledMode = 1;
  networkTest();
  sendRemoteLog("Kirrautomat: Start");  // immer, auch falls der Check-in danach scheitert
  g_netBusy = false;
  runCheckin(true);  // erster Check-in, Protokoll (mit Kopplungscode) geht ans Handy
  printHelp();
}

void loop() {
  static uint32_t lastStatus = 0;

  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == 'c' || c == 'C') g_checkinNow = true;
    else if (c == 'm' || c == 'M') g_motorRequest = true;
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
    g_netBusy = true;
    g_ledMode = 1;
    networkTest();
    g_netBusy = false;
    runCheckin(true);
  }

  if (g_checkinNow || millis() - g_lastCheckin > (uint32_t)g_checkinMin * 60000UL) {
    g_checkinNow = false;
    runCheckin(false);
  }

  if (millis() - lastStatus > 10000UL && g_ledMode != 3) {
    lastStatus = millis();
    Log.quietTask = xTaskGetCurrentTaskHandle();  // Statuszeile alle 10 s nur am USB
    printStatus();
    Log.quietTask = nullptr;
  }
  delay(20);
}
