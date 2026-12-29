#!/usr/bin/env bash
# Einmalige Einrichtung für das Firebase-Projekt "kirrautomat".
# Ausführen in der Google Cloud Shell (https://shell.cloud.google.com).
# Legt an: Firestore (Frankfurt), Hosting-Seite, Deploy-Zugang für GitHub
# OHNE Schlüsseldatei (Workload Identity Federation, nur für dieses Repo).
set -uo pipefail

PROJECT=kirrautomat
REPO=Wildlytics/Kirrautomat
SA=github-deploy
REGION=europe-west3
SA_EMAIL="$SA@$PROJECT.iam.gserviceaccount.com"

ok()   { echo "  OK   $*"; }
fail() { echo "  FEHLER $*"; exit 1; }

echo "== Kirrautomat: Einrichtung Projekt $PROJECT =="
ACCOUNT=$(gcloud config get-value account 2>/dev/null)
echo "  Angemeldet als: $ACCOUNT"
gcloud config set project "$PROJECT" >/dev/null 2>&1
PNUM=$(gcloud projects describe "$PROJECT" --format='value(projectNumber)' 2>/dev/null)
if [ -z "$PNUM" ]; then
  echo "  FEHLER Das Konto $ACCOUNT hat keinen Zugriff auf das Projekt $PROJECT."
  echo "         Projekte, die dieses Konto sieht:"
  gcloud projects list --format='value(projectId)' 2>/dev/null | sed 's/^/           /'
  echo "         Bitte die Cloud Shell mit dem Google-Konto oeffnen, mit dem das Firebase-Projekt angelegt wurde."
  exit 1
fi
ok "Projekt $PROJECT (Nummer $PNUM)"

BILLING=$(gcloud billing projects describe "$PROJECT" --format='value(billingEnabled)' 2>/dev/null)
[ "$BILLING" = "True" ] || fail "Blaze-Tarif fehlt. In der Firebase-Konsole unten links 'Upgrade' -> Blaze, dann dieses Skript erneut starten."
ok "Blaze-Tarif aktiv"

echo "-- Dienste einschalten (dauert 1-2 Minuten)"
gcloud services enable \
  cloudfunctions.googleapis.com cloudbuild.googleapis.com artifactregistry.googleapis.com \
  run.googleapis.com eventarc.googleapis.com pubsub.googleapis.com storage.googleapis.com \
  firestore.googleapis.com firebaserules.googleapis.com firebasehosting.googleapis.com \
  firebase.googleapis.com identitytoolkit.googleapis.com iamcredentials.googleapis.com \
  sts.googleapis.com cloudresourcemanager.googleapis.com serviceusage.googleapis.com \
  || fail "Dienste konnten nicht eingeschaltet werden"
ok "Dienste aktiv"

echo "-- Firestore-Datenbank"
if gcloud firestore databases describe --database='(default)' >/dev/null 2>&1; then
  ok "Firestore existiert bereits"
else
  gcloud firestore databases create --location="$REGION" --type=firestore-native >/dev/null \
    || fail "Firestore konnte nicht angelegt werden"
  ok "Firestore angelegt in $REGION (Frankfurt)"
fi

echo "-- Hosting-Seite"
TOKEN=$(gcloud auth print-access-token)
SITES=$(curl -s -H "Authorization: Bearer $TOKEN" -H "x-goog-user-project: $PROJECT" \
  "https://firebasehosting.googleapis.com/v1beta1/projects/$PROJECT/sites")
if echo "$SITES" | grep -q "\"name\""; then
  ok "Hosting-Seite vorhanden"
else
  curl -s -X POST -H "Authorization: Bearer $TOKEN" -H "x-goog-user-project: $PROJECT" \
    -H "Content-Type: application/json" -d '{}' \
    "https://firebasehosting.googleapis.com/v1beta1/projects/$PROJECT/sites?siteId=$PROJECT" >/dev/null
  ok "Hosting-Seite $PROJECT.web.app angelegt"
fi

echo "-- Deploy-Konto fuer GitHub"
gcloud iam service-accounts describe "$SA_EMAIL" >/dev/null 2>&1 \
  || gcloud iam service-accounts create "$SA" --display-name="GitHub Deploy (Kirrautomat)" >/dev/null \
  || fail "Service-Account nicht angelegt"
for ROLE in roles/firebase.admin roles/cloudfunctions.admin roles/run.admin roles/iam.serviceAccountUser \
            roles/artifactregistry.admin roles/cloudbuild.builds.editor roles/serviceusage.serviceUsageConsumer \
            roles/eventarc.admin; do
  for TRY in 1 2 3 4 5 6; do
    gcloud projects add-iam-policy-binding "$PROJECT" --member="serviceAccount:$SA_EMAIL" \
      --role="$ROLE" --condition=None --quiet >/dev/null 2>&1 && break
    [ "$TRY" = 6 ] && fail "Rolle $ROLE"
    echo "  ... neues Konto noch nicht ueberall bekannt, warte 10 s"; sleep 10
  done
done
ok "Konto $SA_EMAIL mit Deploy-Rechten"

echo "-- Vertrauen nur fuer das Repo $REPO (keine Schluesseldatei)"
gcloud iam workload-identity-pools describe github --location=global >/dev/null 2>&1 \
  || gcloud iam workload-identity-pools create github --location=global --display-name="GitHub" >/dev/null \
  || fail "Identity-Pool"
gcloud iam workload-identity-pools providers describe github --location=global --workload-identity-pool=github >/dev/null 2>&1 \
  || gcloud iam workload-identity-pools providers create-oidc github --location=global \
       --workload-identity-pool=github --display-name="GitHub Actions" \
       --issuer-uri="https://token.actions.githubusercontent.com" \
       --attribute-mapping="google.subject=assertion.sub,attribute.repository=assertion.repository" \
       --attribute-condition="assertion.repository=='$REPO'" >/dev/null \
  || fail "Identity-Provider"
for TRY in 1 2 3 4 5 6 7 8 9; do
  gcloud iam service-accounts add-iam-policy-binding "$SA_EMAIL" --role=roles/iam.workloadIdentityUser \
    --member="principalSet://iam.googleapis.com/projects/$PNUM/locations/global/workloadIdentityPools/github/attribute.repository/$REPO" \
    --quiet >/dev/null 2>&1 && break
  [ "$TRY" = 9 ] && fail "Freigabe fuer GitHub"
  echo "  ... Google verteilt die neuen Einstellungen noch, warte 20 s"; sleep 20
done
ok "GitHub-Repo $REPO darf deployen"

echo
echo "== FERTIG. Bitte 'FERTIG' an Claude melden. =="
