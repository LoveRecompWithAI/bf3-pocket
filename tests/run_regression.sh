#!/usr/bin/env bash
# Single-command non-regression test suite for bf3-recomp (Linux host).
# Usage: bash tests/run_regression.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build-linux/bf3"
GAME_DIR="${BF3_GAME_DIR:-$ROOT/xex/disc2}"
MP_DIR="${BF3_MP_ROOT:-$ROOT/xex/disc1mp}"

if [[ ! -x "$BIN" ]]; then
  echo "[regression] Building Linux binary..."
  ninja -C "$ROOT/build-linux" bf3
fi

PASS=0
FAIL=0
check() {
  local name="$1"; shift
  if "$@"; then
    echo "[PASS] $name"
    PASS=$((PASS + 1))
  else
    echo "[FAIL] $name"
    FAIL=$((FAIL + 1))
  fi
}

echo "=== 1. Privacy & secret scan ==="
if [[ -x "$ROOT/scripts/check_repo.sh" ]]; then
  check "Pre-push privacy & secret guard" "$ROOT/scripts/check_repo.sh"
fi

if [[ -f "$GAME_DIR/BF.Main.xex" ]]; then
  echo "=== 2. Campaign boot smoke test (zero MP hooks) ==="
  CAMP_LOG="$(mktemp)"
  timeout 45s "$BIN" "$GAME_DIR" >"$CAMP_LOG" 2>&1 || true
  check "Campaign boots cleanly without MP code" bash -c "
    grep -q 'ClientLoad DONE' '$CAMP_LOG' && ! grep -q '\[mp\]' '$CAMP_LOG' && ! grep -qE 'CRASH|FATAL|SIGSEGV' '$CAMP_LOG'
  "
  rm -f "$CAMP_LOG"

  if [[ -d "$MP_DIR/Data/Xenon/Levels/MP_Subway" ]]; then
    echo "=== 3. MP Human->Bot shot registration (BF3_MP_SHOT_TEST=3) ==="
    SHOT_LOG="$(mktemp)"
    timeout 100s env BF3_MP=1 BF3_MP_ROOT="$MP_DIR" BF3_MP_LEVEL=MP_Subway BF3_MP_MODE=tdm \
      BF3_MP_BOTS=15 BF3_MP_DIFFICULTY=1 BF3_MP_AUTODEPLOY=1 BF3_MP_SHOT_TEST=3 \
      "$BIN" "$GAME_DIR" >"$SHOT_LOG" 2>&1 || true
    check "Zero dropped human server hits & kills registered" bash -c "
      grep -q 'humanSrvDropped=0' '$SHOT_LOG' && grep -q 'ServerPlayerKilled' '$SHOT_LOG'
    "
    rm -f "$SHOT_LOG"

    echo "=== 4. MP Bot aim, targeting & LOS audit (Hard, 15 bots) ==="
    BOT_LOG="$(mktemp)"
    timeout 105s env BF3_MP=1 BF3_MP_ROOT="$MP_DIR" BF3_MP_LEVEL=MP_Subway BF3_MP_MODE=tdm \
      BF3_MP_BOTS=15 BF3_MP_DIFFICULTY=2 BF3_MP_AUTODEPLOY=1 BF3_BOT_DIAG=1 BF3_MP_LOS_AUDIT=1 \
      "$BIN" "$GAME_DIR" >"$BOT_LOG" 2>&1 || true
    check "LOS >= 95% clear, 0 Lua errors, 0 crashes, activePlayers=1" bash -c "
      grep -q '\[losaudit\]' '$BOT_LOG' && grep -q 'actP=1' '$BOT_LOG' && ! grep -qE '\[lua\] ERROR|CRASH|FATAL|SIGSEGV' '$BOT_LOG'
    "
    rm -f "$BOT_LOG"
  fi
fi

echo "=== Summary: PASS=$PASS FAIL=$FAIL ==="
[[ "$FAIL" -eq 0 ]]
