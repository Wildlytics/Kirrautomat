// Ende-zu-Ende-Test gegen die lokalen Emulatoren (läuft in GitHub Actions vor jedem Deploy)
// Start: firebase emulators:exec --project demo-kirrautomat --only auth,firestore,functions "node test/e2e.mjs"
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { initializeTestEnvironment, assertFails, assertSucceeds } from "@firebase/rules-unit-testing";
import { collection, addDoc, doc, getDoc, updateDoc, serverTimestamp, getDocs, query, where } from "firebase/firestore";
import { initializeApp } from "firebase-admin/app";
import { getFirestore } from "firebase-admin/firestore";

const PROJECT = "demo-kirrautomat";
const FN = `http://127.0.0.1:5001/${PROJECT}/europe-west3`;
const AUTH = "http://127.0.0.1:9099";
const ID = "aaaaaaaaaaaa";
const K1 = "1".repeat(64), K2 = "2".repeat(64), K3 = "3".repeat(64);

initializeApp({ projectId: PROJECT });
const adb = getFirestore();
let step = 0;
const ok = (msg) => console.log(`  OK ${++step}: ${msg}`);

async function checkin(key, extra = {}) {
  const r = await fetch(`${FN}/checkin`, {
    method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ id: ID, key, fw: "test", bat: 4.05, sig: 18, rat: "LTE-M", op: "Telekom", up: 12, ...extra }),
  });
  return { status: r.status, body: r.status === 200 ? await r.json() : null };
}
async function signUp(email) {
  const r = await fetch(`${AUTH}/identitytoolkit.googleapis.com/v1/accounts:signUp?key=demo`, {
    method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ email, password: "geheim123", returnSecureToken: true }),
  });
  const j = await r.json();
  return { uid: j.localId, token: j.idToken };
}
async function callable(name, data, token) {
  const r = await fetch(`${FN}/${name}`, {
    method: "POST", headers: { "Content-Type": "application/json", Authorization: `Bearer ${token}` },
    body: JSON.stringify({ data }),
  });
  return { status: r.status, body: await r.json() };
}

// 1. Erstkontakt
let r = await checkin(K1);
assert.equal(r.status, 200);
assert.match(r.body.pair, /^\d{6}$/);
assert.deepEqual(r.body.cmds, []);
assert.equal(r.body.lvl, 5); assert.equal(r.body.ci, 2);
assert.ok(Math.abs(r.body.t - Date.now() / 1000) < 60);
ok("Erstkontakt liefert Kopplungscode " + r.body.pair);

// 2. neu geflasht (anderer Schlüssel), noch nicht gekoppelt -> wird übernommen
r = await checkin(K2);
assert.equal(r.status, 200);
const code = r.body.pair;
assert.match(code, /^\d{6}$/);
ok("ungekoppelt: neuer Schlüssel übernommen, Code " + code);

// 3. Koppeln
const me = await signUp("frieder@test.de");
const other = await signUp("fremd@test.de");
let c = await callable("claimDevice", { code: "000000" === code ? "111111" : "000000" }, me.token);
assert.notEqual(c.status, 200);
c = await callable("claimDevice", { code }, me.token);
assert.equal(c.status, 200, JSON.stringify(c.body));
assert.equal(c.body.result.id, ID);
c = await callable("claimDevice", { code }, other.token);
assert.notEqual(c.status, 200);
ok("Koppeln per Code; falscher Code und zweites Koppeln abgelehnt");

// 4. nach dem Koppeln kein Code mehr, falscher Schlüssel abgelehnt
r = await checkin(K2);
assert.equal(r.body.pair, null);
r = await checkin(K3);
assert.equal(r.status, 403);
ok("gekoppelt: kein Code mehr, fremder Schlüssel -> 403");

// 5. Regeln
const env = await initializeTestEnvironment({ projectId: PROJECT, firestore: { rules: readFileSync("firestore.rules", "utf8"), host: "127.0.0.1", port: 8080 } });
const mine = env.authenticatedContext(me.uid).firestore();
const theirs = env.authenticatedContext(other.uid).firestore();
const anon = env.unauthenticatedContext().firestore();
await assertSucceeds(getDoc(doc(mine, "devices", ID)));
await assertFails(getDoc(doc(theirs, "devices", ID)));
await assertFails(getDoc(doc(anon, "devices", ID)));
await assertFails(getDoc(doc(mine, "devicesPrivate", ID)));
await assertSucceeds(getDocs(query(collection(mine, "devices"), where("owner", "==", me.uid))));
await assertSucceeds(updateDoc(doc(mine, "devices", ID), { config: { level: 8, checkinMin: 2, awake: false, lat: 49.1, lon: 9.7,
  schedules: [{ on: true, days: [0, 2, 4], mode: "sunset", offset: -30, durationS: 12 }, { on: true, days: [5, 6], mode: "time", min: 1170, durationS: 8 }, { on: false, days: [1], mode: "time", min: 60, durationS: 5 }] },
  kirrung: "Sägmühle", name: "Streuer Test" }));
await assertFails(updateDoc(doc(mine, "devices", ID), { config: { level: 8, checkinMin: 2, schedules: [1, 2, 3, 4, 5, 6, 7] } }));
await assertFails(updateDoc(doc(mine, "devices", ID), { config: { level: 8, checkinMin: 2, lat: 120 } }));
await assertFails(updateDoc(doc(mine, "devices", ID), { config: { level: 11, checkinMin: 2 } }));
await assertFails(updateDoc(doc(mine, "devices", ID), { owner: other.uid }));
await assertFails(updateDoc(doc(mine, "devices", ID), { status: { bat: 9 } }));
const cmd = { type: "spread", durationS: 10, level: 8, status: "pending", createdAt: serverTimestamp(), createdBy: me.uid };
await assertFails(addDoc(collection(theirs, "devices", ID, "commands"), { ...cmd, createdBy: other.uid }));
await assertFails(addDoc(collection(mine, "devices", ID, "commands"), { ...cmd, durationS: 999 }));
await assertFails(addDoc(collection(mine, "devices", ID, "commands"), { ...cmd, status: "done" }));
const cref = await assertSucceeds(addDoc(collection(mine, "devices", ID, "commands"), cmd));
ok("Regeln: nur Besitzer liest/ändert, Werte geprüft, Befehl angelegt");

// 6. Befehl wird abgeholt, Einstellungen kommen mit
r = await checkin(K2);
assert.equal(r.status, 200);
assert.equal(r.body.lvl, 8); assert.equal(r.body.ci, 2);
assert.equal(r.body.aw, 0);
assert.deepEqual(r.body.pl, [[21, 1, -30, 12], [96, 0, 1170, 8]]);
assert.equal(r.body.lat, 49.1);
assert.equal(r.body.cmds.length, 1);
assert.deepEqual(r.body.cmds[0], { c: cref.id, s: 10, l: 8 });
assert.equal((await adb.doc(`devices/${ID}/commands/${cref.id}`).get()).data().status, "sent");
r = await checkin(K2);
assert.equal(r.body.cmds.length, 0);
ok("Befehl abgeholt (einmalig), Stufe, Intervall, Zeitpläne und Standort übertragen");

// 7. Erledigt melden
r = await checkin(K2, { done: [{ c: cref.id, ok: true, s: 10, l: 8 }, { c: "plan", p: true, ok: true, s: 12, l: 8, t: 1767038400 }] });
assert.equal(r.status, 200);
const dev = (await adb.doc(`devices/${ID}`).get()).data();
assert.equal((await adb.doc(`devices/${ID}/commands/${cref.id}`).get()).data().status, "done");
assert.equal(dev.lastSpreadDurationS, 10);
assert.equal(dev.status.bat, 4.05);
assert.ok(dev.lastSeen && dev.lastSpreadAt);
const evs = await adb.collection(`devices/${ID}/events`).get();
assert.equal(evs.size, 2);
const planEv = evs.docs.map((d) => d.data()).find((e) => e.source === "zeitplan");
assert.equal(planEv.at.toMillis(), 1767038400 * 1000);
assert.equal((await adb.doc(`devices/${ID}/commands/plan`).get()).exists, false);
await assertSucceeds(getDocs(collection(mine, "devices", ID, "events")));
await assertFails(getDocs(collection(theirs, "devices", ID, "events")));
ok("Erledigt gemeldet: Befehl + Zeitplan-Streuung als Ereignisse, mit Zeitpunkt des Automaten");

// 7b. Einzelne Felder ändern: andere Einstellungen bleiben (Fehler vom 29.12.2026: Tiefschlaf ging verloren)
await assertSucceeds(updateDoc(doc(mine, "devices", ID), { "config.awake": false }));
await assertSucceeds(updateDoc(doc(mine, "devices", ID), { "config.checkinMin": 240 }));
r = await checkin(K2, { aw: 0, ci: 240, np: 2 });
assert.equal(r.body.aw, 0); assert.equal(r.body.ci, 240); assert.equal(r.body.pl.length, 2);
await assertFails(updateDoc(doc(mine, "devices", ID), { "config.checkinMin": 0 }));
const st7 = (await adb.doc(`devices/${ID}`).get()).data().status;
assert.equal(st7.awake, false); assert.equal(st7.checkinMin, 240); assert.equal(st7.planCount, 2);
ok("Einstellungen einzeln gespeichert; aktiver Stand des Automaten gemeldet");

// 7c. Dieselbe Rückmeldung zweimal -> ein Ereignis, geplante und tatsächliche Zeit
const rep7 = { c: "plan", p: true, ok: true, s: 5, l: 3, t: 1767100003, pt: 1767100000 };
await checkin(K2, { done: [rep7] });
await checkin(K2, { done: [rep7] });
const evs7 = await adb.collection(`devices/${ID}/events`).get();
assert.equal(evs7.size, 3);
const ev7 = (await adb.doc(`devices/${ID}/events/plan-1767100000`).get()).data();
assert.equal(ev7.at.toMillis(), 1767100003000); assert.equal(ev7.plannedAt.toMillis(), 1767100000000);
ok("Doppelte Rückmeldung erzeugt nur ein Ereignis");

// 8. Freigeben -> neuer Schlüssel erlaubt, neuer Code
c = await callable("releaseDevice", { id: ID }, other.token);
assert.notEqual(c.status, 200);
c = await callable("releaseDevice", { id: ID }, me.token);
assert.equal(c.status, 200);
r = await checkin(K3);
assert.equal(r.status, 200);
assert.match(r.body.pair, /^\d{6}$/);
ok("Freigeben: nur Besitzer; danach neuer Schlüssel mit neuem Code");

// 9. ungültige Anfragen
assert.equal((await fetch(`${FN}/checkin`)).status, 405);
assert.equal((await fetch(`${FN}/checkin`, { method: "POST", headers: { "Content-Type": "application/json" }, body: '{"id":"x","key":"y"}' })).status, 400);
ok("ungültige Anfragen abgelehnt");

await env.cleanup();
console.log("ALLE TESTS BESTANDEN");
process.exit(0);
