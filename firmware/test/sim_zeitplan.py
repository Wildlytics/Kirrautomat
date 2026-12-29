#!/usr/bin/env python3
"""Simuliert Tiefschlaf, Uhrgang, Kontaktdauer und Netzausfall mit der echten Termin-Logik aus main.cpp.
Aufruf: python3 firmware/test/sim_zeitplan.py   (braucht g++)"""
import pathlib, subprocess, tempfile
src = (pathlib.Path(__file__).parent.parent / "src/main.cpp").read_text()
cfg = (pathlib.Path(__file__).parent.parent / "include/config.h").read_text()
def cut(a, b):
    i = src.index(a)
    return src[i:src.index(b, i)]
defs = "\n".join(l for l in cfg.splitlines() if l.startswith(("#define PRESYNC", "#define CLOCK_TOL", "#define CATCHUP", "#define NEWPLAN",
                                                             "#define PLAN_FIRST", "#define NET_ABORT", "#define RETRY_MIN", "#define REPORT_MAX")))
code = r'''
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <ctime>
#include <cstdlib>
#include <algorithm>
#include <map>
using std::min;
''' + defs + r'''
struct Plan { uint8_t mask; uint8_t mode; int16_t val; uint8_t dur; };
static Plan g_plans[6]; static int g_planCount = 0; static float g_lat = 49.11f, g_lon = 9.74f;
static int64_t rtc_syncReal, rtc_nextCheckin, rtc_lastPlan; static bool rtc_presync, rtc_driftKnown; static double rtc_drift;
static uint8_t rtc_fails; static uint16_t g_checkinMin; static bool g_planLogPending, g_netBusy; static int g_ledMode;
// --- simulierte Welt: echte Zeit T, Board-Uhr geht um 'gang' falsch ---
static double T, B, gang; static bool netz; static double netzDauer, ausfall; static uint32_t rnd = 1;
static double zufall() { rnd = rnd * 1103515245u + 12345u; return ((rnd >> 16) & 0x7fff) / 32768.0; }
static double t0;
// Annahme: Uhrgang schwankt zusätzlich im Tagesverlauf um 0,5 % (Temperatur)
static double gangJetzt() { return gang + 0.005 * sin((T - t0) / 86400 * 2 * M_PI); }
static void vergeht(double s) { T += s; B += s * (1 + gangJetzt()); }
static void schlaf(double s) { while (s > 0) { double k = min(s, 600.0); T += k / (1 + gangJetzt()); B += k; s -= k; } }
static uint32_t nowEpoch() { return (uint32_t)(rtc_syncReal + (int64_t)(((int64_t)B - rtc_syncReal) * (1.0 + rtc_drift))); }
static void sync() {
  int64_t be = (int64_t)B - rtc_syncReal, re = (int64_t)T - rtc_syncReal;
  if (be > 600) { double d = (double)(re - be) / be; rtc_drift = rtc_driftKnown ? 0.5 * rtc_drift + 0.5 * d : d; rtc_driftKnown = true; }
  B = floor(T); rtc_syncReal = (int64_t)T;
}
static std::map<int64_t, double> gestreut; static int doppelt, offen; 
#define g_doneCount offen
 static double maxMelde, offenSeit;
''' + cut("// Tage seit 1970 für ein Datum", "// Echte Zeit = Board-Uhr") + cut("static float sunsetUtcMin", "static void runPlan(int64_t t, uint8_t dur);") + r'''
static void runPlan(int64_t t, uint8_t dur) {
  while ((int64_t)nowEpoch() < t && t - (int64_t)nowEpoch() <= PLAN_FIRST_S + 10) vergeht(0.2);
  rtc_lastPlan = t; if (gestreut.count(t)) doppelt++; gestreut[t] = T - t; if (!offen++) offenSeit = T; vergeht(dur); g_planLogPending = true;
}
''' + cut("static bool servePlans()", "// Modem nach dem Tiefschlaf") + cut("static void scheduleContact(bool ok) {", "static void runCheckin(bool forceLog)") + r'''
static bool quickNetwork() {
  vergeht(12);
  bool da = (netz || T < t0 + 86400) && zufall() >= ausfall;
  double bis = T + (da ? zufall() * netzDauer : 290);
  while (T < bis) { if (planPressing(NET_ABORT_S)) return false; vergeht(5); }
  return da;
}
static void runCheckin(bool) { vergeht(6); sync(); if (offen) maxMelde = std::max(maxMelde, T - offenSeit); offen = 0; vergeht(8); scheduleContact(true); }
''' + cut("static void contactCycle(bool contactDue) {", "static void goToSleep() {") + r'''
struct Erg { int soll = 0, verpasst = 0, doppelt = 0; double spaet = 0, frueh = 0, melde = 0; };
static void lauf(Erg &e, int ci, double g, double dauer, double aus, bool n, double start, int tage) {
  g_checkinMin = ci; gang = g; netz = n; netzDauer = dauer; ausfall = aus; T = B = t0 = start; rtc_syncReal = (int64_t)start; rtc_lastPlan = (int64_t)start;
  rtc_nextCheckin = (int64_t)start + ci * 60; rtc_drift = 0; rtc_driftKnown = false; rtc_fails = 0; rtc_presync = false; g_planLogPending = false;
  gestreut.clear(); doppelt = offen = 0; maxMelde = 0;
  while (T < start + tage * 86400.0) {
    int64_t z; bool p; double s = planSleep(&z, &p);
    schlaf(s); vergeht(0.5);
    contactCycle(rtc_presync || !rtc_nextCheckin || (int64_t)nowEpoch() >= rtc_nextCheckin - 10);
    vergeht(5);
  }
  uint8_t d;
  for (int64_t t = (int64_t)start; (t = nextPlan(t, &d)) && t < start + tage * 86400.0 - 1800;) {
    e.soll++;
    auto it = gestreut.find(t);
    if (it == gestreut.end()) e.verpasst++;
    else { e.spaet = std::max(e.spaet, it->second); e.frueh = std::min(e.frueh, it->second); }
  }
  e.doppelt += doppelt; e.melde = std::max(e.melde, maxMelde);
}
int main(int, char **argv) {
  int nur = atoi(argv[1]);
  setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1); tzset();
  g_plans[0] = {127, 0, 6 * 60 + 30, 5}; g_plans[1] = {127, 1, -30, 10}; g_plans[2] = {127, 0, 21 * 60, 10}; g_planCount = 3;
  int fehler = 0;
  struct Fall { const char *name; bool netz; double dauer, aus; } faelle[] = {
    {"gutes Netz", true, 20, 0}, {"langsames Netz", true, 200, 0}, {"30 % Ausfaelle", true, 60, 0.3}, {"Netz weg ab T2", false, 0, 0}};
  if (nur == 0) printf("%-15s %8s %6s %6s %9s %8s %9s %9s %11s\n", "Fall", "Kontakt", "Gang", "Soll", "verpasst", "doppelt", "frueh s", "spaet s", "Meldung s");
  Fall &f = faelle[nur];
  for (int ci : {15, 60, 240, 360}) for (double g : {-0.02, 0.0, 0.02}) {
    Erg e;
    for (int k = 0; k < 8; k++) lauf(e, ci, g, f.dauer, f.aus, f.netz, 1798570800.0 + k * ci * 60 / 8.0, 7);
    printf("%-15s %4d min %+5.0f%% %6d %9d %8d %9.0f %9.0f %11.0f\n", f.name, ci, g * 100, e.soll, e.verpasst, e.doppelt, e.frueh, e.spaet, e.melde);
    if (e.verpasst || e.doppelt) fehler++;
  }
  return fehler ? 1 : 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    p = pathlib.Path(d)
    (p / "sim.cpp").write_text(code)
    subprocess.run(["g++", "-O2", "-w", "-o", p / "sim", p / "sim.cpp"], check=True)
    runs = [subprocess.Popen([p / "sim", str(i)], stdout=subprocess.PIPE, text=True) for i in range(4)]
    for r in runs:
        print(r.communicate()[0], end="")
    bad = any(r.returncode for r in runs)
    print("FEHLER: Termine verpasst oder doppelt" if bad else "OK: kein Termin verpasst oder doppelt")
    raise SystemExit(bad)
