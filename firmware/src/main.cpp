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
#include <sys/time.h>
#include <time.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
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

static bool planPressing(int64_t withinS);  // Fütterung fällig oder in höchstens withinS Sekunden

// Wartet auf die Anmeldung und meldet alle 30 s den Zwischenstand.
static bool waitForRegistration(uint32_t maxMs) {
  uint32_t t0 = millis();
  uint32_t lastPrint = 0;
  bool first = true;
  while (millis() - t0 < maxMs) {
    if (modem.isNetworkConnected()) return true;
    if (planPressing(NET_ABORT_S)) {
      SerialMon.println(F("Netzsuche unterbrochen: Fuetterung hat Vorrang."));
      return false;
    }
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
static uint32_t nowEpoch();
static uint8_t g_level = 5;                 // Streuweite 1..10 (vom Server)
static uint16_t g_checkinMin = CHECKIN_DEFAULT_MIN;
static uint32_t g_lastCheckin = 0;
static volatile bool g_checkinNow = false;
static bool g_planLogPending = false;
static bool g_firstCheckin = true;
static String g_lastPair;
// Erledigtes, das beim nächsten Check-in gemeldet wird – im RTC-Speicher, überlebt den Tiefschlaf
struct DoneRec { char c[24]; bool ok; bool plan; uint16_t s; uint8_t l; uint32_t t; uint32_t pt; };  // t = tatsächlicher Start, pt = geplant
RTC_DATA_ATTR static DoneRec g_done[8];
RTC_DATA_ATTR static int g_doneCount = 0;
// Uhr: Abgleich mit dem Server, gemessene Gangabweichung der Board-Uhr
RTC_DATA_ATTR static int64_t rtc_syncReal = 0;    // echte Zeit beim letzten Abgleich (s)
RTC_DATA_ATTR static double rtc_drift = 0;        // relative Abweichung der Board-Uhr
RTC_DATA_ATTR static bool rtc_driftKnown = false;
RTC_DATA_ATTR static int64_t rtc_nextCheckin = 0; // echte Zeit des nächsten Kontakts
RTC_DATA_ATTR static int64_t rtc_lastPlan = 0;    // zuletzt ausgeführter Zeitplan-Termin
RTC_DATA_ATTR static uint32_t rtc_wakes = 0;
RTC_DATA_ATTR static uint8_t rtc_fails = 0;         // Kontakte in Folge ohne Erfolg
static bool g_cfgChanged = false;                   // letzter Kontakt brachte neue Einstellungen
RTC_DATA_ATTR static bool rtc_presync = false;     // dieses Aufwachen ist der Uhr-Abgleich vor einem Zeitplan
// Einstellungen (zusätzlich im Flash, damit sie auch nach Stromausfall gelten)
struct Plan { uint8_t mask; uint8_t mode; int16_t val; uint8_t dur; };
static Plan g_plans[6];
static int g_planCount = 0;
static bool g_awake = true;
static float g_lat = 49.11f, g_lon = 9.74f;

// Rückmeldungen liegen zusätzlich im Flash, damit sie einen Stromausfall überstehen.
static void saveDone() {
  if (g_doneCount) prefs.putBytes("dn", g_done, sizeof(DoneRec) * g_doneCount);
  else if (prefs.isKey("dn")) prefs.remove("dn");
}
// Wird VOR dem Motorstart mit ok = false angelegt. Fällt der Strom beim Streuen aus,
// meldet der Automat diese Streuung danach als Fehler, statt sie zu verschweigen.
static void beginDone(const char *c, bool plan, uint16_t s, uint8_t l, uint32_t pt) {
  if (g_doneCount >= 8) memmove(&g_done[0], &g_done[1], sizeof(DoneRec) * 7), g_doneCount = 7;
  DoneRec &d = g_done[g_doneCount++];
  memset(&d, 0, sizeof(d));
  strlcpy(d.c, c, sizeof(d.c));
  d.plan = plan; d.s = s; d.l = l; d.t = nowEpoch(); d.pt = pt;
  saveDone();
}
static void finishDone() {
  if (!g_doneCount) return;
  g_done[g_doneCount - 1].ok = true;
  saveDone();
}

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
  g_awake = prefs.getBool("aw", true);
  g_lat = prefs.getFloat("lat", 49.11f);
  g_lon = prefs.getFloat("lon", 9.74f);
  g_planCount = prefs.getBytes("pl", g_plans, sizeof(g_plans)) / sizeof(Plan);
  // Nach einem Stromausfall ist der RTC-Speicher leer: Stand aus dem Flash holen
  if (!rtc_lastPlan) rtc_lastPlan = prefs.getLong64("lp", 0);
  if (!g_doneCount && prefs.isKey("dn") && prefs.getBytesLength("dn") <= sizeof(g_done))
    g_doneCount = prefs.getBytes("dn", g_done, sizeof(g_done)) / sizeof(DoneRec);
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
// Echte Zeit = Board-Uhr seit dem letzten Abgleich, korrigiert um die gemessene Gangabweichung.
// Die Board-Uhr läuft im Tiefschlaf weiter, geht aber etwas falsch; bei jedem Kontakt wird nachgemessen.
static int64_t boardTime() { struct timeval tv; gettimeofday(&tv, nullptr); return tv.tv_sec; }
static uint32_t nowEpoch() {
  if (!rtc_syncReal) return 0;
  return (uint32_t)(rtc_syncReal + (int64_t)((boardTime() - rtc_syncReal) * (1.0 + rtc_drift)));
}
static void setEpoch(uint32_t t) {
  if (rtc_syncReal) {
    int64_t boardElapsed = boardTime() - rtc_syncReal;
    int64_t realElapsed = (int64_t)t - rtc_syncReal;
    if (boardElapsed > 600) {  // erst über längere Zeit sinnvoll messbar
      double d = (double)(realElapsed - boardElapsed) / (double)boardElapsed;
      if (d > 0.1) d = 0.1;
      if (d < -0.1) d = -0.1;
      rtc_drift = rtc_driftKnown ? 0.5 * rtc_drift + 0.5 * d : d;
      rtc_driftKnown = true;
      int64_t err = (int64_t)nowEpoch() - (int64_t)t;
      SerialMon.printf("Uhr-Abgleich: Abweichung %+lld s, Gang der Board-Uhr %+.2f %%\n", (long long)err, rtc_drift * 100);
    }
  }
  struct timeval tv = {(time_t)t, 0};
  settimeofday(&tv, nullptr);
  rtc_syncReal = t;
}

// ---------------------------------------------------------------------------
// Zeitpläne: Uhrzeit oder Sonnenuntergang ± Versatz, an gewählten Wochentagen
// ---------------------------------------------------------------------------
// Sonnenuntergang in Minuten UTC (Almanac-Verfahren, ca. 1–2 min genau) – identisch zur Testseite
static float sunsetUtcMin(int y, int m0, int d, float lat, float lon) {
  const double rad = M_PI / 180.0;
  int N = (int)(daysFromCivil(y, m0 + 1, d) - daysFromCivil(y, 1, 1)) + 1;
  double lngHour = lon / 15.0, t = N + (18 - lngHour) / 24.0;
  double M = 0.9856 * t - 3.289;
  double L = fmod(M + 1.916 * sin(M * rad) + 0.020 * sin(2 * M * rad) + 282.634 + 720, 360);
  double RA = fmod(atan(0.91764 * tan(L * rad)) / rad + 720, 360);
  RA = (RA + floor(L / 90) * 90 - floor(RA / 90) * 90) / 15.0;
  double sinDec = 0.39782 * sin(L * rad), cosDec = cos(asin(sinDec));
  double cosH = (cos(90.833 * rad) - sinDec * sin(lat * rad)) / (cosDec * cos(lat * rad));
  if (cosH < -1 || cosH > 1) return -1;
  double H = acos(cosH) / rad / 15.0;
  double UT = fmod(H + RA - 0.06571 * t - 6.622 - lngHour + 48, 24);
  return (float)(UT * 60);
}

// Termin eines Plans an einem lokalen Kalendertag (0 = an diesem Tag nicht aktiv)
static int64_t planTimeOnDay(const Plan &p, const struct tm &day) {
  int isoDay = (day.tm_wday + 6) % 7;  // 0 = Montag
  if (!(p.mask & (1 << isoDay))) return 0;
  if (p.mode == 1) {
    float ss = sunsetUtcMin(day.tm_year + 1900, day.tm_mon, day.tm_mday, g_lat, g_lon);
    if (ss < 0) return 0;
    return daysFromCivil(day.tm_year + 1900, day.tm_mon + 1, day.tm_mday) * 86400 + (int64_t)(ss * 60) + p.val * 60;
  }
  struct tm m = day;
  m.tm_hour = p.val / 60; m.tm_min = p.val % 60; m.tm_sec = 0; m.tm_isdst = -1;
  return (int64_t)mktime(&m);
}

// Nächster Termin nach 'after' (Sekunden); dur/idx werden gesetzt. 0 = keiner in den nächsten 8 Tagen.
static int64_t nextPlan(int64_t after, uint8_t *dur) {
  int64_t best = 0;
  for (int k = -1; k <= 8; k++) {
    time_t dayT = (time_t)(after + (int64_t)k * 86400);
    struct tm day;
    localtime_r(&dayT, &day);
    for (int i = 0; i < g_planCount; i++) {
      int64_t t = planTimeOnDay(g_plans[i], day);
      if (t > after && (!best || t < best)) { best = t; if (dur) *dur = g_plans[i].dur; }
    }
  }
  return best;
}

// Nächster noch offener Termin: verpasste zählen bis CATCHUP_S Sekunden zurück mit. 0 = keiner.
static int64_t openPlan(uint8_t *dur) {
  int64_t now = nowEpoch();
  if (!now) return 0;
  if (!rtc_lastPlan) rtc_lastPlan = now;  // allererster Start: nichts nachholen
  int64_t from = now - CATCHUP_S > rtc_lastPlan ? now - CATCHUP_S : rtc_lastPlan;
  return nextPlan(from, dur);
}
static bool planPressing(int64_t withinS) {
  uint8_t dur;
  int64_t t = openPlan(&dur);
  return t && t - (int64_t)nowEpoch() <= withinS;
}

static void runPlan(int64_t t, uint8_t dur);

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
  g_cfgChanged = false;
  int64_t startedAt = nowEpoch();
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
  req["aw"] = g_awake ? 1 : 0;  // im Gerät wirklich aktive Einstellungen
  req["ci"] = g_checkinMin;
  req["np"] = g_planCount;
  JsonArray done = req["done"].to<JsonArray>();
  for (int i = 0; i < g_doneCount; i++) {
    JsonObject o = done.add<JsonObject>();
    o["c"] = g_done[i].c;
    o["ok"] = g_done[i].ok;
    o["s"] = g_done[i].s;
    o["l"] = g_done[i].l;
    if (g_done[i].plan) o["p"] = true;
    if (g_done[i].t) o["t"] = g_done[i].t;
    if (g_done[i].pt) o["pt"] = g_done[i].pt;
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
  saveDone();

  JsonDocument res;
  if (deserializeJson(res, resp)) {
    SerialMon.println(F("FEHLER: Antwort nicht lesbar."));
    return -1;
  }
  if (res["t"].is<uint32_t>()) setEpoch(res["t"].as<uint32_t>());
  uint8_t lvl = res["lvl"] | g_level;
  uint16_t ci = res["ci"] | g_checkinMin;
  if (lvl != g_level) { g_level = lvl; prefs.putUChar("lvl", lvl); }
  if (ci != g_checkinMin && ci >= 1 && ci <= 1440) { g_checkinMin = ci; prefs.putUShort("ci", ci); g_cfgChanged = true; }
  bool aw = (res["aw"] | 1) != 0;
  if (aw != g_awake) { g_awake = aw; prefs.putBool("aw", aw); g_cfgChanged = true; }
  float lat = res["lat"] | g_lat, lon = res["lon"] | g_lon;
  if (lat != g_lat || lon != g_lon) { g_lat = lat; g_lon = lon; prefs.putFloat("lat", lat); prefs.putFloat("lon", lon); }
  Plan np[6];
  int nc = 0;
  for (JsonArray a : res["pl"].as<JsonArray>()) {
    if (nc >= 6 || a.size() < 4) break;
    np[nc++] = {(uint8_t)(a[0] | 0), (uint8_t)(a[1] | 0), (int16_t)(a[2] | 0), (uint8_t)(a[3] | 10)};
  }
  if (nc != g_planCount || memcmp(np, g_plans, sizeof(Plan) * nc) != 0) {
    memcpy(g_plans, np, sizeof(Plan) * nc);
    g_planCount = nc;
    prefs.putBytes("pl", g_plans, sizeof(Plan) * nc);
    g_cfgChanged = true;
    // Neue Pläne nicht rückwirkend ausführen (höchstens 5 min, falls der Plan gerade erst ankam)
    int64_t floorT = (startedAt ? startedAt : (int64_t)nowEpoch()) - NEWPLAN_GRACE_S;
    if (rtc_lastPlan < floorT) rtc_lastPlan = floorT;
  }
  SerialMon.printf("Einstellungen: Stufe %u (Motor %u %%), Kontakt alle %u min, %s, %d Zeitplan/-plaene\n", g_level,
                   levelToPct(g_level), g_checkinMin, g_awake ? "Testbetrieb (wach)" : "Tiefschlaf", g_planCount);
  uint8_t nd = 0;
  int64_t nxt = nextPlan(nowEpoch(), &nd);
  if (nxt) {
    time_t tt = (time_t)nxt;
    struct tm lt;
    localtime_r(&tt, &lt);
    SerialMon.printf("Naechste geplante Streuung: %02d.%02d. %02d:%02d (%u s)\n", lt.tm_mday, lt.tm_mon + 1, lt.tm_hour, lt.tm_min, nd);
  }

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
    beginDone(id.c_str(), false, sec, l, 0);
    spread(sec, l);
    finishDone();
    executed++;
  }
  if (!executed) SerialMon.println(F("Keine Befehle."));
  return executed;
}

// Nächsten Kontakt festlegen. Nach Fehlern 10, 20, 40 ... min warten, höchstens das eingestellte Intervall.
static void scheduleContact(bool ok) {
  uint32_t waitMin = g_checkinMin;
  if (ok) rtc_fails = 0;
  else {
    uint32_t retry = RETRY_MIN << (rtc_fails < 6 ? rtc_fails : 6);
    if (g_doneCount && retry > REPORT_MAX_MIN) retry = REPORT_MAX_MIN;  // offene Rückmeldung: mindestens stündlich
    if (retry < waitMin) waitMin = retry;
    if (rtc_fails < 250) rtc_fails++;
  }
  if (nowEpoch()) rtc_nextCheckin = (int64_t)nowEpoch() + (int64_t)waitMin * 60;
}

static void runCheckin(bool forceLog) {
  static uint32_t lastFailLog = 0;
  g_netBusy = true;
  g_ledMode = 1;
  int r = cloudCheckin();
  // Nach dem Streuen gleich nochmal melden, damit die Testseite "erledigt" sofort zeigt
  // (auch nach geänderten Einstellungen, damit die Testseite den im Gerät aktiven Stand zeigt)
  for (int i = 0, more = r; i < 3 && (more > 0 || g_cfgChanged) && !planPressing(NET_ABORT_S); i++) more = cloudCheckin();
  g_lastCheckin = millis();
  scheduleContact(r >= 0 && g_doneCount == 0);  // unbestätigte Rückmeldungen bald erneut senden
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

// ---------------------------------------------------------------------------
// Zeitplan ausführen, Modem an/aus, Tiefschlaf
// ---------------------------------------------------------------------------
static void runPlan(int64_t t, uint8_t dur) {
  // bis zur Sekunde warten (Wecker klingelt bewusst etwas früher)
  while ((int64_t)nowEpoch() < t && (t - (int64_t)nowEpoch()) <= PLAN_FIRST_S + 10) delay(200);
  time_t tt = (time_t)t;
  struct tm lt;
  localtime_r(&tt, &lt);
  SerialMon.printf("ZEITPLAN %02d:%02d:%02d (%+lld s) -> ", lt.tm_hour, lt.tm_min, lt.tm_sec, (long long)((int64_t)nowEpoch() - t));
  rtc_lastPlan = t;  // vor dem Motorstart merken: nach einem Stromausfall nicht doppelt streuen
  prefs.putLong64("lp", t);
  beginDone("plan", true, dur, g_level, (uint32_t)t);
  spread(dur, g_level);
  finishDone();
  g_planLogPending = true;
}

// Alle fälligen und unmittelbar bevorstehenden Fütterungen ausführen
static bool servePlans() {
  bool ran = false;
  while (planPressing(PLAN_FIRST_S)) {
    uint8_t dur = 0;
    int64_t t = openPlan(&dur);
    runPlan(t, dur);
    ran = true;
  }
  return ran;
}

// Modem nach dem Tiefschlaf einschalten und anmelden (Einstellungen bleiben im Modem gespeichert)
static bool g_modemUsed = false;
static bool quickNetwork() {
  g_modemUsed = true;
  SerialMon.println(F("Modem einschalten..."));
  if (!modemPowerOn()) {
    SerialMon.println(F("FEHLER: Modem antwortet nicht."));
    return false;
  }
  modem.init();
  int sim = (int)modem.getSimStatus();
  for (int i = 0; i < 3 && sim != 1; i++) {
    printAt("+CFUN=1", 10000);
    delay(5000);
    sim = (int)modem.getSimStatus();
  }
  if (sim != 1) {
    SerialMon.println(F("FEHLER: SIM nicht bereit."));
    return false;
  }
  uint32_t t0 = millis();
  if (waitForRegistration(90000UL)) {
    g_rat = "LTE-M";
    SerialMon.printf("Im Netz nach %lu s\n", (unsigned long)((millis() - t0) / 1000));
    return true;
  }
  if (planPressing(NET_ABORT_S)) return false;
  SerialMon.println(F("Anmeldung dauert - setze Funk neu..."));
  configureRadio(38, 1);
  bool ok = waitForRegistration(180000UL);
  if (ok) g_rat = "LTE-M";
  return ok;
}

static void modemOff() {
  SerialMon.println(F("Modem aus."));
  modem.sendAT("+CPOWD=1");
  modem.waitResponse(10000L, "NORMAL POWER DOWN");
}

// Fütterungen und Kontakt nach dem Aufwachen. Reihenfolge: erst streuen, dann melden.
static void contactCycle(bool contactDue) {
  for (int i = 0; i < 4; i++) {
    bool ran = servePlans();
    if (!contactDue && !ran) return;
    contactDue = false;
    g_netBusy = true;
    g_ledMode = 1;
    bool net = quickNetwork();
    g_netBusy = false;
    if (net) {
      runCheckin(g_planLogPending);
      g_planLogPending = false;
    } else {
      scheduleContact(false);
    }
    if (!planPressing(PLAN_FIRST_S)) return;  // sonst: Fütterung wurde während des Kontakts fällig
  }
}

// Berechnet die Schlafdauer in Sekunden der Board-Uhr
static double planSleep(int64_t *targetOut, bool *forPlanOut) {
  int64_t now = nowEpoch();
  uint8_t dur = 0;
  int64_t plan = openPlan(&dur);  // auch gerade erst verpasste Termine
  int64_t target = rtc_nextCheckin;
  if (!now || !target || target <= now) target = now + (int64_t)g_checkinMin * 60;
  bool forPlan = plan && plan < target;
  rtc_presync = false;
  if (plan) {
    // Vor einem Zeitplan die Uhr frisch abgleichen, wenn der letzte Abgleich länger her ist:
    // Zwischen-Wecken mit Kontakt zum Server, Vorlauf = Zeit für den Kontakt + Uhr-Toleranz.
    // Gilt auch, wenn der normale Kontakt erst knapp vor dem Termin läge.
    int64_t unsynced = plan - rtc_syncReal;
    int64_t lead = PRESYNC_LEAD_S + (int64_t)(unsynced * CLOCK_TOL);
    if (lead > 15 * 60) lead = 15 * 60;
    if (unsynced > PRESYNC_AFTER_S && plan - lead < target && plan - lead > now + 60) {
      target = plan - lead;
      rtc_presync = true;
      forPlan = false;
    }
  }
  if (forPlan) target = plan;
  int64_t wait = target - now;
  if (!now) wait = min<int64_t>((int64_t)g_checkinMin * 60, RETRY_MIN * 60);  // Uhrzeit unbekannt: bald neu versuchen
  // Weckzeit in Board-Sekunden. Für Zeitpläne etwas früher (5 s + Uhr-Toleranz), gestreut wird auf die Sekunde.
  double early = forPlan ? 5 + wait * CLOCK_TOL : 0;
  double boardSec = (double)wait / (1.0 + rtc_drift) - early;
  if (boardSec < 2) boardSec = 2;
  *targetOut = target;
  *forPlanOut = forPlan;
  return boardSec;
}

static void goToSleep() {
  int64_t target = 0;
  bool forPlan = false;
  double boardSec = planSleep(&target, &forPlan);
  time_t tt = (time_t)target;
  struct tm lt;
  localtime_r(&tt, &lt);
  SerialMon.printf("TIEFSCHLAF fuer %.0f s bis %02d:%02d:%02d (%s). BOOT-Taste weckt.\n", boardSec, lt.tm_hour, lt.tm_min, lt.tm_sec,
                   forPlan ? "Zeitplan" : rtc_presync ? "Uhr-Abgleich vor Zeitplan" : "Kontakt");
  Serial.flush();
  delay(50);

  // Motor sicher aus und im Schlaf festhalten, Modem-Taste nicht betätigt halten
  ledcDetachPin(PIN_MOTOR);
  pinMode(PIN_MOTOR, OUTPUT);
  digitalWrite(PIN_MOTOR, LOW);
  gpio_hold_en((gpio_num_t)PIN_MOTOR);
  digitalWrite(PIN_MODEM_PWR, LOW);
  gpio_hold_en((gpio_num_t)PIN_MODEM_PWR);
  digitalWrite(PIN_LED, LOW);
  gpio_deep_sleep_hold_en();

  esp_sleep_enable_timer_wakeup((uint64_t)(boardSec * 1000000.0));
  rtc_gpio_pullup_en((gpio_num_t)PIN_BOOT);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BOOT, 0);
  esp_deep_sleep_start();
}

void setup() {
  // Gehaltene Pins aus dem Tiefschlaf freigeben, Motor zuerst sicher aus
  gpio_hold_dis((gpio_num_t)PIN_MOTOR);
  gpio_hold_dis((gpio_num_t)PIN_MODEM_PWR);
  gpio_deep_sleep_hold_dis();
  pinMode(PIN_MOTOR, OUTPUT);
  digitalWrite(PIN_MOTOR, LOW);
  ledcSetup(PWM_CHANNEL, PWM_FREQ_HZ, PWM_RES_BITS);
  ledcAttachPin(PIN_MOTOR, PWM_CHANNEL);
  motorStop();

  pinMode(PIN_MODEM_PWR, OUTPUT);
  digitalWrite(PIN_MODEM_PWR, LOW);
  rtc_gpio_deinit((gpio_num_t)PIN_BOOT);
  pinMode(PIN_BOOT, INPUT_PULLUP);
  analogSetAttenuation(ADC_11db);
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);  // deutsche Zeit mit Sommerzeit
  tzset();

  esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
  bool fromSleep = (wake == ESP_SLEEP_WAKEUP_TIMER || wake == ESP_SLEEP_WAKEUP_EXT0);

  Serial.begin(115200);
  Log.begin();
  xTaskCreate(ledTask, "led", 2048, nullptr, 1, nullptr);
  if (!fromSleep) delay(1500);
  Log.fsOk = LittleFS.begin(true);
  char topic[40];
  snprintf(topic, sizeof(topic), "kirrautomat-%012llx", (unsigned long long)ESP.getEfuseMac());
  g_topic = topic;
  ensureDeviceKey();

  if (fromSleep) {
    // ---- Aufwachen aus dem Tiefschlaf ----
    rtc_wakes++;
    uint32_t now = nowEpoch();
    time_t tt = (time_t)now;
    struct tm lt;
    localtime_r(&tt, &lt);
    SerialMon.printf("\n--- Aufgewacht (%s) %02d:%02d:%02d, %s ---\n", wake == ESP_SLEEP_WAKEUP_EXT0 ? "BOOT-Taste" : "Wecker",
                     lt.tm_hour, lt.tm_min, lt.tm_sec, FW_VERSION);
    xTaskCreate(buttonMotorTask, "taste", 4096, nullptr, 2, nullptr);
    if (rtc_presync) SerialMon.println(F("Uhr-Abgleich vor dem naechsten Zeitplan."));
    bool contactDue = wake == ESP_SLEEP_WAKEUP_EXT0 || rtc_presync || !now || !rtc_nextCheckin ||
                      (int64_t)now >= rtc_nextCheckin - 10;
    contactCycle(contactDue);
    if (!g_awake && g_modemUsed) modemOff();
    if (!g_awake) goToSleep();
    SerialMon.println(F("Testbetrieb: bleibe wach."));
    printHelp();
    return;
  }

  // ---- Kaltstart (Einschalten, RST, Akku eingelegt) ----
  SerialMon.println(F("\n========================================"));
  SerialMon.printf("Kirrautomat %s\n", FW_VERSION);
  SerialMon.println(F("Board: LilyGO T-SIM7000G"));
  SerialMon.printf("Neustart-Grund: %s\n", resetReason());
  SerialMon.printf("Protokoll-Speicher: %s\n", Log.fsOk ? "OK" : "FEHLER");
  SerialMon.printf(">>> Handy-Protokoll: https://ntfy.sh/%s\n", g_topic.c_str());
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
  if (!g_awake) {  // auch ohne Netz schlafen, sonst ist der Akku schnell leer
    contactCycle(false);
    modemOff();
    goToSleep();
  }
  printHelp();
}

void loop() {
  static uint32_t lastStatus = 0;
  static uint32_t lastPlanCheck = 0;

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

  // Zeitpläne auch im Testbetrieb
  if (millis() - lastPlanCheck > 1000 && nowEpoch()) {
    lastPlanCheck = millis();
    uint8_t dur = 0;
    int64_t due = openPlan(&dur);
    if (due && due <= (int64_t)nowEpoch()) {
      runPlan(due, dur);
      g_checkinNow = true;  // gleich melden
    }
  }

  // rtc_nextCheckin liegt nach Fehlern oder offener Rückmeldung früher als das normale Intervall
  if (g_checkinNow || millis() - g_lastCheckin > (uint32_t)g_checkinMin * 60000UL ||
      (nowEpoch() && rtc_nextCheckin && (int64_t)nowEpoch() >= rtc_nextCheckin)) {
    bool logIt = g_planLogPending;
    g_checkinNow = false;
    g_planLogPending = false;
    runCheckin(logIt);
    if (!g_awake) {  // auf Tiefschlaf umgestellt
      contactCycle(false);
      modemOff();
      goToSleep();
    }
  }

  if (millis() - lastStatus > 10000UL && g_ledMode != 3) {
    lastStatus = millis();
    Log.quietTask = xTaskGetCurrentTaskHandle();  // Statuszeile alle 10 s nur am USB
    printStatus();
    Log.quietTask = nullptr;
  }
  delay(20);
}
