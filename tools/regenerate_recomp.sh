#!/usr/bin/env bash
# Bash, tools/regenerate_recomp.sh. Regenerates the recompiled PowerPC C++ from YOUR OWN Xbox 360 binaries.
# Input : xex/disc2/{Default.xex,BF.Main.xex,Engine.BuildInfo.xex}  (extracted from a legal copy of Disc 2)
# Output: recomp/ppc/ (BF.Main), recomp/ppc_buildinfo/, recomp/ppc_launcher/  (git-ignored, never commit them)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
XR="$ROOT/refs/XenonRecomp"
BIN="$XR/build/XenonRecomp/XenonRecomp"

for x in Default BF.Main Engine.BuildInfo; do
  [ -f "$ROOT/xex/disc2/$x.xex" ] || { echo "missing $ROOT/xex/disc2/$x.xex (extract your Disc 2 first)"; exit 1; }
done
[ -d "$XR" ] || { echo "run scripts/setup_refs.sh first"; exit 1; }

if [ ! -x "$BIN" ]; then
  echo "== building patched XenonRecomp"
  cmake -S "$XR" -B "$XR/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
  ninja -C "$XR/build"
fi

# Switch tables are analysed locally from YOUR binaries and never shipped in this repository.
ANALYSE="$XR/build/XenonAnalyse/XenonAnalyse"
cd "$ROOT/recomp"
if [ ! -f bf3_main.toml ]; then
  echo "== XenonAnalyse BF.Main.xex -> bf3_main.toml"
  "$ANALYSE" "$ROOT/xex/disc2/BF.Main.xex" bf3_main.toml
fi
if [ ! -f buildinfo_switches.toml ] || [ ! -s buildinfo_switches.toml ]; then
  "$ANALYSE" "$ROOT/xex/disc2/Engine.BuildInfo.xex" buildinfo_switches.toml
fi
# config.toml            output dir      shared-header template
declare -A MODULES=(
  [bf3.toml]="ppc"
  [buildinfo.toml]="ppc_buildinfo"
  [default_launcher.toml]="ppc_launcher"
)

for cfg in "${!MODULES[@]}"; do
  out="${MODULES[$cfg]}"
  echo "== recompiling $cfg -> $out/"
  "$BIN" "$cfg" "$ROOT/recomp/$out/ppc_context.h"
  # XenonRecomp just overwrote ppc_recomp_shared.h with the stock form; restore the project's head and keep the
  # freshly generated declarations.
  cp "$out/ppc_recomp_shared.h" "/tmp/bf3_generated_shared_$out.h"
  python3 "$ROOT/tools/splice_shared_header.py" splice \
      "$ROOT/recomp/templates/$out.shared_head.h" "/tmp/bf3_generated_shared_$out.h" "$out/ppc_recomp_shared.h"
done

echo "== kernel import stubs"
python3 "$ROOT/tools/gen_stubs.py"
echo "done. Now: ./ios/build_ipa.sh"
