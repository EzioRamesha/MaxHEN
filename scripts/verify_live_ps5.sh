#!/usr/bin/env bash
# End-to-end live PS5 deployment & verification script for MaxHEN.
#
# Usage:
#   ./scripts/verify_live_ps5.sh [PS5_IP] [--update] [--enable-auto-update]
#
# Default mode is 100% read-only (safe to run anytime).
# Pass --update to pull & apply the latest GitHub release.
# Pass --enable-auto-update to turn on boot auto-update + auto-apply.

set -euo pipefail

PS5_IP="${MAXHEN_PS5_IP:-}"
DO_UPDATE=0
DO_ENABLE_AUTO=0

for arg in "$@"; do
  case "$arg" in
    --update) DO_UPDATE=1 ;;
    --enable-auto-update) DO_ENABLE_AUTO=1 ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *) PS5_IP="$arg" ;;
  esac
done

if [ -z "$PS5_IP" ]; then
  echo "Usage: $0 <PS5_IP> [--update] [--enable-auto-update] (or set MAXHEN_PS5_IP)" >&2
  exit 2
fi

BASE="http://${PS5_IP}:9080"
PASS=0
FAIL=0

ok()   { printf "  [PASS] %s\n" "$1"; PASS=$((PASS + 1)); }
fail() { printf "  [FAIL] %s\n" "$1"; FAIL=$((FAIL + 1)); }

echo "==> Probing MaxHEN Studio at ${BASE}"
if ! STATUS_JSON=$(curl -fsS --max-time 5 "${BASE}/api/status"); then
  echo "ERROR: Could not reach ${BASE}/api/status (is PS5 powered on and MaxHEN loaded?)"
  exit 1
fi
ok "Reachable: /api/status responded"
echo "    Current status: $(echo "$STATUS_JSON" | head -c 180)"

if [ "$DO_UPDATE" -eq 1 ]; then
  echo ""
  echo "==> Checking & applying latest GitHub release"
  if AUTO_RESP=$(curl -sS --max-time 90 -X POST -H 'Content-Type: application/json' \
      -d '{"apply":true,"force":false}' "${BASE}/api/system/auto_update" 2>/dev/null) && \
      echo "$AUTO_RESP" | grep -q '"ok":true'; then
    ok "1-step /api/system/auto_update succeeded: ${AUTO_RESP}"
  else
    echo "    (Falling back to legacy 3-step check -> download -> apply)"
    CHK=$(curl -fsS --max-time 20 "${BASE}/api/system/check_update")
    DL_URL=$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("download_url",""))' "$CHK")
    LATEST=$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d.get("latest",""))' "$CHK")
    if [ -n "$DL_URL" ]; then
      echo "    Downloading ${LATEST} from ${DL_URL}..."
      DL_RESP=$(curl -fsS --max-time 90 -X POST -H 'Content-Type: application/json' \
        -d "{\"url\":\"${DL_URL}\"}" "${BASE}/api/system/download_update")
      echo "    Download response: ${DL_RESP}"
      APPLY_RESP=$(curl -fsS --max-time 20 -X POST "${BASE}/api/system/apply_update")
      echo "    Apply response: ${APPLY_RESP}"
      ok "Legacy update staged & relaunched (${LATEST})"
    else
      fail "No download_url returned from /api/system/check_update"
    fi
  fi

  echo "    Waiting 15s for MaxHEN to relaunch..."
  sleep 15
  for i in 1 2 3 4 5; do
    if STATUS_JSON=$(curl -fsS --max-time 5 "${BASE}/api/status" 2>/dev/null); then
      ok "MaxHEN back online after relaunch"
      break
    fi
    sleep 3
  done
fi

if [ "$DO_ENABLE_AUTO" -eq 1 ]; then
  echo ""
  echo "==> Enabling Auto-Update on Boot + Auto-Apply"
  CFG_RESP=$(curl -fsS --max-time 10 -X POST -H 'Content-Type: application/json' \
    -d '{"enabled":true,"auto_apply":true}' "${BASE}/api/system/auto_update_config")
  if echo "$CFG_RESP" | grep -q '"enabled":true'; then
    ok "Auto-Update on Boot + Auto-Apply enabled"
  else
    fail "Failed to enable auto-update: ${CFG_RESP}"
  fi
fi

echo ""
echo "==> Running Verification Suite against ${BASE}"

# 1. Web Studio Obsidian Atelier HTML
HTML=$(curl -fsS --max-time 10 "${BASE}/")
if echo "$HTML" | grep -q '#0A0D12' && echo "$HTML" | grep -q 'updAutoRunBtn'; then
  ok "Obsidian Atelier Web Studio & Auto-Updater UI served at /"
else
  fail "Web Studio HTML missing expected Obsidian Atelier / Auto-Updater markers"
fi

# 2. Emblem /icon.png
ICON_CODE=$(curl -sS -o /dev/null -w '%{http_code}' --max-time 5 "${BASE}/icon.png")
if [ "$ICON_CODE" = "200" ]; then
  ok "New Obsidian Atelier emblem served at /icon.png (HTTP 200)"
else
  fail "/icon.png returned HTTP ${ICON_CODE}"
fi

# 3. Hero theme endpoint
if THEME_JSON=$(curl -fsS --max-time 5 "${BASE}/api/hero-theme"); then
  ok "/api/hero-theme reachable: ${THEME_JSON}"
else
  fail "/api/hero-theme failed"
fi

# 4. Auto-update config endpoint
if UPD_CFG=$(curl -fsS --max-time 5 "${BASE}/api/system/auto_update_config"); then
  ok "/api/system/auto_update_config reachable: ${UPD_CFG}"
else
  fail "/api/system/auto_update_config failed"
fi

# 5. Quick check for recent fatal errors in MaxHEN.log
if LOG_TEXT=$(curl -fsS --max-time 5 "${BASE}/api/logs/read?name=MaxHEN.log&tail=80" 2>/dev/null); then
  if echo "$LOG_TEXT" | grep -qiE "SIGSEGV|SIGBUS|panic|corrupt"; then
    fail "Found critical error keyword in recent MaxHEN.log tail"
  else
    ok "No critical errors in recent MaxHEN.log tail"
  fi
else
  echo "  [INFO] /api/logs/read skipped (endpoint unavailable or log empty)"
fi

echo ""
echo "==========================================="
echo " Summary: ${PASS} passed, ${FAIL} failed"
echo "==========================================="
echo "On-TV visual checklist:"
echo "  1. Open MaxHEN Toolbox -> verify 1300x236 Obsidian Atelier Command Deck + hero_bg.png + live 1 Hz temps/RAM"
echo "  2. Scroll Toolbox rows -> verify 28 unified Obsidian-Glass Duotone icons"
echo "  3. Hold L1 + R1 + Options -> verify 60fps in-game Quick Deck (Live / Servers / Tools / Theme tabs)"
echo "  4. Quick Deck -> Tools -> HomeUI MaxHEN Hub (RNPS) -> verify HomeUI glass modal"

[ "$FAIL" -eq 0 ]
