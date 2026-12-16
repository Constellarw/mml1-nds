#!/bin/bash
# Build the release package: <out>/mml1_nds_release/ with the .nds, the SD card overlay layout, the pak tool and the
# pt-BR readme, plus a zip of it. No game data is included.
set -euo pipefail
BUILD=${BUILD:-build/release}
OUT=${1:-/workspace/mml1-nds-builds/release}
PKG="$OUT/mml1_nds_release"
[ -f "$BUILD/mml1_nds.nds" ] || { echo "missing $BUILD/mml1_nds.nds (make BUILD=$BUILD)"; exit 1; }
rm -rf "$PKG"
mkdir -p "$PKG/mml1/ovl" "$PKG/ferramentas"
cp "$BUILD/mml1_nds.nds" "$PKG/"
cp "$BUILD"/sd_card/mml1/ovl/*.dsl "$BUILD"/sd_card/mml1/ovl/*.fix "$PKG/mml1/ovl/"
cp tools/pack_disc_nds.py "$PKG/ferramentas/"
cp dist-docs/LEIAME.md "$PKG/LEIAME.md"
if find "$PKG" \( -iname '*.pak' -o -iname '*.bin' -o -iname '*.cue' -o -iname '*.chd' -o -iname '*.mcd' \) | grep -q .; then
  echo "game data found in package"; exit 1
fi
(cd "$OUT" && rm -f mml1_nds_release.zip && python3 -m zipfile -c mml1_nds_release.zip mml1_nds_release)
ls -l "$OUT/mml1_nds_release.zip"
