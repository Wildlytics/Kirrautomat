// Kirrautomat – Cloud Functions (Region Frankfurt)
//
// checkin       : der Automat meldet sich (HTTPS POST, eigener Geräteschlüssel)
// claimDevice   : Testseite koppelt einen Automaten per 6-stelligem Code
// releaseDevice : Testseite gibt einen Automaten wieder frei (z. B. nach Neu-Flashen)

const crypto = require("node:crypto");
const { setGlobalOptions } = require("firebase-functions/v2");
const { onRequest, onCall, HttpsError } = require("firebase-functions/v2/https");
const logger = require("firebase-functions/logger");
const { initializeApp } = require("firebase-admin/app");
const { getFirestore, FieldValue, Timestamp } = require("firebase-admin/firestore");

initializeApp();
const db = getFirestore();
setGlobalOptions({ region: "europe-west3", maxInstances: 5, memory: "256MiB" });

const DEFAULT_CONFIG = { level: 5, checkinMin: 2, awake: true, lat: 49.11, lon: 9.74, schedules: [] };

// Zeitpläne kompakt für den Automaten: [Wochentage-Bitmaske Mo=1..So=64, Art 0=Uhrzeit 1=Sonnenuntergang,
// Minuten (Uhrzeit ab 0:00 bzw. Versatz zum Sonnenuntergang, negativ = vorher), Dauer s]
function compactPlans(list) {
  if (!Array.isArray(list)) return [];
  const out = [];
  for (const p of list.slice(0, 6)) {
    if (!p || p.on === false) continue;
    const days = Array.isArray(p.days) ? p.days.filter((d) => Number.isInteger(d) && d >= 0 && d <= 6) : [];
    const mask = days.reduce((m, d) => m | (1 << d), 0);
    const mode = p.mode === "sunset" ? 1 : 0;
    const val = mode ? Math.max(-240, Math.min(240, Math.round(p.offset || 0))) : Math.max(0, Math.min(1439, Math.round(p.min || 0)));
    const dur = Math.max(1, Math.min(60, Math.round(p.durationS || 10)));
    if (mask) out.push([mask, mode, val, dur]);
  }
  return out;
}
const CMD_MAX_AGE_MS = 24 * 3600 * 1000; // ältere wartende Befehle verfallen

const sha256 = (s) => crypto.createHash("sha256").update(s).digest("hex");
const num = (v, min, max) => (typeof v === "number" && isFinite(v) && v >= min && v <= max ? v : null);
const str = (v, len) => (typeof v === "string" ? v.slice(0, len) : null);

async function newPairCode() {
  for (let i = 0; i < 10; i++) {
    const code = String(crypto.randomInt(0, 1000000)).padStart(6, "0");
    const hit = await db.collection("devicesPrivate").where("pairCode", "==", code).limit(1).get();
    if (hit.empty) return code;
  }
  throw new Error("kein freier Kopplungscode");
}

// ---------------------------------------------------------------------------
// Check-in des Automaten
// ---------------------------------------------------------------------------
exports.checkin = onRequest({ cors: false }, async (req, res) => {
  if (req.method !== "POST") return res.status(405).json({ err: "POST" });
  const b = req.body || {};
  const id = typeof b.id === "string" && /^[0-9a-f]{12}$/.test(b.id) ? b.id : null;
  const key = typeof b.key === "string" && /^[0-9a-f]{64}$/.test(b.key) ? b.key : null;
  if (!id || !key) return res.status(400).json({ err: "id/key" });

  const devRef = db.collection("devices").doc(id);
  const privRef = db.collection("devicesPrivate").doc(id);
  const keyHash = sha256(key);

  // 1) Gerät prüfen bzw. beim ersten Kontakt anlegen
  let pairCode = null;
  let owner = null;
  try {
    const [priv, dev] = await Promise.all([privRef.get(), devRef.get()]);
    owner = dev.exists ? dev.data().owner || null : null;
    if (!priv.exists || !priv.data().keyHash) {
      pairCode = await newPairCode();
      await privRef.set({ keyHash, pairCode, createdAt: FieldValue.serverTimestamp() });
      if (!dev.exists) {
        await devRef.set({ owner: null, name: "", kirrung: "", config: DEFAULT_CONFIG, createdAt: FieldValue.serverTimestamp() });
      }
      logger.info("neues Gerät registriert", { id });
    } else if (priv.data().keyHash !== keyHash) {
      if (owner) {
        logger.warn("Schlüssel passt nicht (gekoppelt)", { id });
        return res.status(403).json({ err: "key" });
      }
      // noch nicht gekoppelt (z. B. neu geflasht): neuen Schlüssel übernehmen
      pairCode = await newPairCode();
      await privRef.set({ keyHash, pairCode, createdAt: FieldValue.serverTimestamp() });
      logger.info("ungekoppeltes Gerät mit neuem Schlüssel", { id });
    } else if (!owner) {
      pairCode = priv.data().pairCode || null;
    }
  } catch (e) {
    logger.error("checkin: Registrierung", e);
    return res.status(500).json({ err: "server", step: "registrierung", detail: String(e.message || e).slice(0, 160) });
  }

  // 2) Status übernehmen
  const status = {
    fw: str(b.fw, 32),
    bat: num(b.bat, 0, 6),
    motorBat: num(b.mbat, 0, 30),
    signal: num(b.sig, 0, 99),
    rat: str(b.rat, 12),
    operator: str(b.op, 32),
    resetReason: str(b.rst, 60),
    uptimeS: num(b.up, 0, 1e9),
    // im Gerät wirklich aktive Einstellungen (ab Firmware 0.3.3)
    awake: b.aw === 1 ? true : b.aw === 0 ? false : null,
    checkinMin: num(b.ci, 1, 1440),
    planCount: num(b.np, 0, 6),
  };

  // 3) Erledigte Befehle verbuchen
  const done = Array.isArray(b.done) ? b.done.slice(0, 10) : [];
  const batch = db.batch();
  let lastSpread = null;
  for (const d of done) {
    if (!d || typeof d.c !== "string" || !/^[A-Za-z0-9]{1,40}$/.test(d.c)) continue;
    const ok = d.ok === true;
    const s = num(d.s, 0, 600);
    const l = num(d.l, 1, 10);
    const t = num(d.t, 1.7e9, 4e9); // Zeitpunkt laut Automat (Sekunden)
    const at = t ? Timestamp.fromMillis(t * 1000) : FieldValue.serverTimestamp();
    const plan = d.p === true;
    if (!plan) {
      batch.set(devRef.collection("commands").doc(d.c), { status: ok ? "done" : "failed", doneAt: FieldValue.serverTimestamp() }, { merge: true });
    }
    // Feste Kennung: Kommt dieselbe Rückmeldung nach einem Verbindungsabbruch erneut, entsteht kein zweites Ereignis
    const pt = plan ? num(d.pt, 1.7e9, 4e9) : null;
    const evId = pt ? "plan-" + pt : plan ? (t ? "plan-" + t : null) : "cmd-" + d.c;
    const evRef = evId ? devRef.collection("events").doc(evId) : devRef.collection("events").doc();
    batch.set(evRef, { type: "spread", source: plan ? "zeitplan" : "befehl", cmd: plan ? null : d.c, ok, durationS: s, level: l, at,
      plannedAt: pt ? Timestamp.fromMillis(pt * 1000) : null });
    const ms = t ? t * 1000 : Date.now();
    if (ok && (!lastSpread || ms >= lastSpread.ms)) lastSpread = { durationS: s, level: l, at, ms };
  }
  const devUpdate = { status, lastSeen: FieldValue.serverTimestamp() };
  if (lastSpread) {
    devUpdate.lastSpreadAt = lastSpread.at;
    devUpdate.lastSpreadDurationS = lastSpread.durationS;
    devUpdate.lastSpreadLevel = lastSpread.level;
  }
  batch.set(devRef, devUpdate, { merge: true });

  // 4) Wartende Befehle abholen (nur für gekoppelte Geräte)
  const cmds = [];
  if (owner) {
    const pend = await devRef.collection("commands").where("status", "==", "pending").limit(10).get();
    const now = Date.now();
    for (const doc of pend.docs) {
      const c = doc.data();
      const created = c.createdAt instanceof Timestamp ? c.createdAt.toMillis() : now;
      if (now - created > CMD_MAX_AGE_MS) {
        batch.update(doc.ref, { status: "expired" });
        continue;
      }
      if (c.type === "spread" && cmds.length < 3) {
        cmds.push({ c: doc.id, s: c.durationS, l: c.level });
        batch.update(doc.ref, { status: "sent", sentAt: FieldValue.serverTimestamp() });
      }
    }
  }

  let cfg = DEFAULT_CONFIG;
  try {
    await batch.commit();
    const fresh = await devRef.get();
    cfg = { ...DEFAULT_CONFIG, ...(fresh.data().config || {}) };
  } catch (e) {
    logger.error("checkin: speichern", e);
    return res.status(500).json({ err: "server", step: "speichern", detail: String(e.message || e).slice(0, 160) });
  }

  res.json({
    t: Math.floor(Date.now() / 1000), pair: owner ? null : pairCode, lvl: cfg.level, ci: cfg.checkinMin,
    aw: cfg.awake === false ? 0 : 1, lat: cfg.lat, lon: cfg.lon, pl: compactPlans(cfg.schedules), cmds,
  });
});

// ---------------------------------------------------------------------------
// Koppeln per Code (Testseite, angemeldet)
// ---------------------------------------------------------------------------
exports.claimDevice = onCall(async (req) => {
  if (!req.auth) throw new HttpsError("unauthenticated", "Bitte anmelden.");
  const code = String((req.data && req.data.code) || "").replace(/\D/g, "");
  if (code.length !== 6) throw new HttpsError("invalid-argument", "Der Code hat 6 Ziffern.");
  const hit = await db.collection("devicesPrivate").where("pairCode", "==", code).limit(1).get();
  if (hit.empty) throw new HttpsError("not-found", "Code unbekannt. Steht er im Protokoll des Automaten?");
  const id = hit.docs[0].id;
  const devRef = db.collection("devices").doc(id);
  await db.runTransaction(async (tx) => {
    const dev = await tx.get(devRef);
    if (dev.exists && dev.data().owner) throw new HttpsError("already-exists", "Dieser Automat ist schon gekoppelt.");
    tx.set(devRef, {
      owner: req.auth.uid,
      name: (dev.exists && dev.data().name) || "Streuer " + id.slice(-4).toUpperCase(),
      kirrung: (dev.exists && dev.data().kirrung) || "",
      config: (dev.exists && dev.data().config) || DEFAULT_CONFIG,
      claimedAt: FieldValue.serverTimestamp(),
    }, { merge: true });
    tx.update(hit.docs[0].ref, { pairCode: null });
  });
  logger.info("Gerät gekoppelt", { id, uid: req.auth.uid });
  return { id };
});

// ---------------------------------------------------------------------------
// Freigeben (Testseite): danach meldet sich der Automat mit neuem Code
// ---------------------------------------------------------------------------
exports.releaseDevice = onCall(async (req) => {
  if (!req.auth) throw new HttpsError("unauthenticated", "Bitte anmelden.");
  const id = String((req.data && req.data.id) || "");
  if (!/^[0-9a-f]{12}$/.test(id)) throw new HttpsError("invalid-argument", "id");
  const devRef = db.collection("devices").doc(id);
  const dev = await devRef.get();
  if (!dev.exists || dev.data().owner !== req.auth.uid) throw new HttpsError("permission-denied", "Nicht dein Automat.");
  await devRef.update({ owner: null });
  await db.collection("devicesPrivate").doc(id).set({ keyHash: null, pairCode: null }, { merge: true });
  return { ok: true };
});
