#!/usr/bin/env bash
# Bash, ios/build_ipa.sh, Linux x86_64 -> iOS 17+ ARM64 (Swiftly Clang + Darwin SDK + xtool)
# Usage:
#   bash ios/build_ipa.sh clean          # Publishable clean IPA (ZERO game files, ZERO fun-bots) -> ios/BF3App.ipa
#   bash ios/build_ipa.sh local-funbots  # Local personal IPA with fun-bots bundled (0 game files) -> dist-personal/BF3App-with-funbots.ipa
#   BF3_GAME_DIR=/path/to/disc2 [BF3_MP_DIR=/path/to/disc1mp] [BF3_FUNBOTS_DIR=/path/to/fun-bots] \
#     bash ios/build_ipa.sh personal     # Personal-use IPA (DO NOT DISTRIBUTE) -> dist-personal/BF3App-PERSONAL-DO-NOT-DISTRIBUTE.ipa
set -euo pipefail

TARGET="${1:-clean}"
if [[ "$TARGET" != "clean" && "$TARGET" != "local-funbots" && "$TARGET" != "personal" ]]; then
  echo "Usage: $0 [clean|local-funbots|personal]" >&2
  exit 2
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IOS_SDK="${IOS_SDK:-$HOME/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS27.1.sdk}"
SWBIN="${SWBIN:-$HOME/.local/share/swiftly/bin}"

if [[ "$TARGET" == "personal" ]]; then
  if [[ -z "${BF3_GAME_DIR:-}" ]]; then
    echo "ERROR: personal target requires BF3_GAME_DIR=/path/to/your/bf3/disc2 (never hardcoded)." >&2
    exit 2
  fi
  if [[ ! -f "$BF3_GAME_DIR/BF.Main.xex" || ! -f "$BF3_GAME_DIR/Data/layout.toc" ]]; then
    echo "ERROR: BF3_GAME_DIR ($BF3_GAME_DIR) must contain BF.Main.xex and Data/layout.toc." >&2
    exit 2
  fi
fi

cmake -S "$ROOT" -B "$ROOT/build-ios" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_SYSTEM_PROCESSOR=arm64 \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_SYSROOT="$IOS_SDK" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 \
  -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
  -DCMAKE_C_COMPILER="$SWBIN/clang" \
  -DCMAKE_CXX_COMPILER="$SWBIN/clang++" \
  -DCMAKE_OBJC_COMPILER="$SWBIN/clang" \
  -DCMAKE_OBJCXX_COMPILER="$SWBIN/clang++" \
  -DCMAKE_C_COMPILER_TARGET=arm64-apple-ios17.0 \
  -DCMAKE_CXX_COMPILER_TARGET=arm64-apple-ios17.0 \
  -DCMAKE_OBJC_COMPILER_TARGET=arm64-apple-ios17.0 \
  -DCMAKE_OBJCXX_COMPILER_TARGET=arm64-apple-ios17.0 \
  -DCMAKE_C_FLAGS_RELEASE="-O3 -DNDEBUG -mcpu=apple-a18 -fomit-frame-pointer" \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG -mcpu=apple-a18 -fno-math-errno -fno-trapping-math -fomit-frame-pointer" \
  -DCMAKE_AR="$SWBIN/llvm-ar" \
  -DCMAKE_RANLIB="$SWBIN/llvm-ranlib" \
  -DIOS=ON \
  -DBF3_USE_SDL=ON \
  -DBF3_DIAGNOSTICS=ON \
  -DFETCHCONTENT_SOURCE_DIR_SDL3="$ROOT/build-linux/_deps/sdl3-src" \
  -DFETCHCONTENT_SOURCE_DIR_FFMPEG_XMA="$ROOT/build-linux/_deps/ffmpeg_xma-src"

ninja -C "$ROOT/build-ios"

touch "$ROOT/ios/Sources/BF3Launcher/launcher.m"
cd "$ROOT/ios"
xtool dev build -c release --ipa

if [[ "$TARGET" == "clean" ]]; then
  cp -f "$ROOT/ios/xtool/BF3App.ipa" "$ROOT/ios/BF3App.ipa"
  # Strict cleanliness check: fail the build if ANY game data or unlicensed bot script leaked into the publishable IPA.
  if unzip -l "$ROOT/ios/BF3App.ipa" | grep -iE '\.xex$|\.sb$|\.toc$|\.7z$|\.lua$|\.map$|PersonalGameData|PersonalMPData|PersonalFunBots|fun-bots'; then
    echo "ERROR: CLEAN IPA CONTAMINATED WITH GAME OR BOT FILES — ABORTING!" >&2
    rm -f "$ROOT/ios/BF3App.ipa"
    exit 1
  fi
  echo "[build_ipa] CLEAN IPA verified (0 game files, 0 fun-bots): $ROOT/ios/BF3App.ipa"
  ls -lh "$ROOT/ios/BF3App.ipa"
  exit 0
fi

if [[ "$TARGET" == "local-funbots" ]]; then
  FUNBOTS_SRC="${BF3_FUNBOTS_DIR:-$ROOT/third_party/fun-bots}"
  if [[ ! -f "$FUNBOTS_SRC/ext/Server/__init__.lua" ]]; then
    echo "ERROR: fun-bots not found at $FUNBOTS_SRC" >&2
    exit 2
  fi
  OUT_DIR="$ROOT/dist-personal"
  mkdir -p "$OUT_DIR"
  OUT_IPA="$OUT_DIR/BF3App-with-funbots.ipa"
  STAGE="$(mktemp -d "${TMPDIR:-/tmp}/bf3_funbots_stage.XXXXXX")"
  trap 'rm -rf "$STAGE"' EXIT
  unzip -q "$ROOT/ios/xtool/BF3App.ipa" -d "$STAGE"
  APP_DIR="$STAGE/Payload/BF3App.app"
  mkdir -p "$APP_DIR/PersonalFunBots"
  for sub in ext mapfiles navzones; do
    [[ -d "$FUNBOTS_SRC/$sub" ]] && cp -R "$FUNBOTS_SRC/$sub" "$APP_DIR/PersonalFunBots/$sub"
  done
  rm -f "$OUT_IPA"
  (cd "$STAGE" && zip -q -r "$OUT_IPA" Payload)
  if unzip -l "$OUT_IPA" | grep -iE '\.xex$|\.sb$|\.toc$|\.7z$|PersonalGameData|PersonalMPData'; then
    echo "ERROR: IPA CONTAMINATED WITH GAME FILES — ABORTING!" >&2
    rm -f "$OUT_IPA"
    exit 1
  fi
  echo "[build_ipa] LOCAL FUN-BOTS IPA verified (0 game files, fun-bots bundled, DO NOT DISTRIBUTE): $OUT_IPA"
  ls -lh "$OUT_IPA"
  exit 0
fi

# ---- PERSONAL BUILD (DO NOT DISTRIBUTE) -------------------------------------------------
OUT_DIR="$ROOT/dist-personal"
mkdir -p "$OUT_DIR"
OUT_IPA="$OUT_DIR/BF3App-PERSONAL-DO-NOT-DISTRIBUTE.ipa"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/bf3_personal_stage.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

echo "[build_ipa] Staging personal IPA (DO NOT DISTRIBUTE)..."
unzip -q "$ROOT/ios/xtool/BF3App.ipa" -d "$STAGE"
APP_DIR="$STAGE/Payload/BF3App.app"

# Mark Info.plist with BF3PersonalBuild=true and distinct display name
python3 - "$APP_DIR/Info.plist" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, 'rb') as f:
    pl = plistlib.load(f)
pl['BF3PersonalBuild'] = True
pl['CFBundleDisplayName'] = 'BF3 (Perso)'
with open(p, 'wb') as f:
    plistlib.dump(pl, f, fmt=plistlib.FMT_XML)
PY

# Link/copy game data into Payload/BF3App.app/PersonalGameData (excluding $SystemUpdate)
mkdir -p "$APP_DIR/PersonalGameData"
for item in "$BF3_GAME_DIR"/*; do
  base="$(basename "$item")"
  [[ "$base" == '$SystemUpdate' ]] && continue
  ln -s "$item" "$APP_DIR/PersonalGameData/$base"
done

# Optional MP data (disc1mp)
if [[ -n "${BF3_MP_DIR:-}" && -d "$BF3_MP_DIR/Data/Xenon" ]]; then
  mkdir -p "$APP_DIR/PersonalMPData/Data"
  ln -s "$BF3_MP_DIR/Data/Xenon" "$APP_DIR/PersonalMPData/Data/Xenon"
fi

# Optional fun-bots scripts/mapfiles/navzones
if [[ -n "${BF3_FUNBOTS_DIR:-}" && -f "$BF3_FUNBOTS_DIR/ext/Server/__init__.lua" ]]; then
  mkdir -p "$APP_DIR/PersonalFunBots"
  for sub in ext mapfiles navzones; do
    [[ -d "$BF3_FUNBOTS_DIR/$sub" ]] && ln -s "$BF3_FUNBOTS_DIR/$sub" "$APP_DIR/PersonalFunBots/$sub"
  done
fi

# Package with Zip64 store mode (-0) for fast bundling of already-compressed .sb archives
rm -f "$OUT_IPA"
(cd "$STAGE" && zip -0 -r -q "$OUT_IPA" Payload)

echo "[build_ipa] PERSONAL IPA ready (DO NOT DISTRIBUTE): $OUT_IPA"
ls -lh "$OUT_IPA"
