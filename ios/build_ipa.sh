#!/usr/bin/env bash
# Bash, ios/build_ipa.sh, Linux x86_64 -> iOS 17+ ARM64 (Swiftly Clang + Darwin SDK + xtool)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IOS_SDK="${IOS_SDK:-$HOME/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS27.1.sdk}"
SWBIN="${SWBIN:-$HOME/.local/share/swiftly/bin}"

SEED="$ROOT/ios/Sources/BF3Launcher/seed_shader_cache.h"
if [ ! -f "$SEED" ]; then
  printf '%s\n' '#pragma once' '#include <stddef.h>' '#include <stdint.h>' \
    'static const uint8_t g_bf3SeedShaderCache[] = {0};' \
    'static const size_t g_bf3SeedShaderCacheSize = 0u;' > "$SEED"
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
cp -f "$ROOT/ios/xtool/BF3App.ipa" "$ROOT/ios/BF3App.ipa"
ls -lh "$ROOT/ios/xtool/BF3App.ipa" "$ROOT/ios/BF3App.ipa" 2>/dev/null || true
