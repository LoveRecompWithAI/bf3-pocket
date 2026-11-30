#!/usr/bin/env bash
# Bash, scripts/setup_refs.sh. Fetches the third-party sources the build expects under refs/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$ROOT/refs" && cd "$ROOT/refs"

clone() { # url dir [ref]
  if [ -d "$2/.git" ]; then echo "ok   $2"; else git clone --recursive "$1" "$2"; fi
  [ -n "${3:-}" ] && git -C "$2" checkout "$3" || true
}

clone https://github.com/hedge-dev/XenonRecomp.git XenonRecomp
clone https://github.com/hedge-dev/XenosRecomp.git XenosRecomp
clone https://github.com/vrcnx/mw2-recompiled-ios.git mw2-recompiled-ios
clone https://github.com/XboxDev/extract-xiso.git extract-xiso
mkdir -p moltenvk && clone https://github.com/KhronosGroup/MoltenVK.git moltenvk/MoltenVK

# XenonRecomp needs the MW2 iOS patch (indirect-call / mmio conventions the runtime relies on).
PATCH="$ROOT/refs/mw2-recompiled-ios/patches/xenonrecomp-mw2.patch"
if [ -f "$PATCH" ] && ! git -C XenonRecomp apply --check -R "$PATCH" >/dev/null 2>&1; then
  git -C XenonRecomp apply "$PATCH" && echo "patched XenonRecomp"
fi

cat <<'EOF'

Next:
  1. MoltenVK for iOS: cd refs/moltenvk/MoltenVK && ./fetchDependencies --ios && make ios
     (needs macOS) or drop a prebuilt MoltenVK.xcframework at
     refs/moltenvk/MoltenVK/MoltenVK/static/MoltenVK.xcframework
  2. Populate build-linux/_deps once (SDL3 + ffmpeg_xma) so build_ipa.sh can reuse them:
     cmake -S . -B build-linux -G Ninja -DBF3_USE_SDL=ON   (fetches SDL3)
  3. ./tools/regenerate_recomp.sh   then   ./ios/build_ipa.sh
EOF
