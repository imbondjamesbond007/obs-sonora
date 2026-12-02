#!/usr/bin/env bash
# Assemble dist/obs-sonora-<ver>-windows-x64/ in the OBS install layout, plus a zip of it.
set -euo pipefail
cd "$(dirname "$0")/.."
VER=$(grep -oE 'SONORA_VERSION "[0-9.]+"' src/version.h | grep -oE '[0-9.]+')
NAME="obs-sonora-$VER-windows-x64"
OUT="dist/$NAME"
DATA="$OUT/data/obs-plugins/obs-sonora"
rm -rf "$OUT" "dist/$NAME.zip"
mkdir -p "$OUT/obs-plugins/64bit" "$DATA/web" "$DATA/locale" "$DATA/LICENSES"
cp build/obs-sonora.dll "$OUT/obs-plugins/64bit/"
cp data/web/dock.html data/web/overlay.html "$DATA/web/"
cp data/locale/*.ini "$DATA/locale/"
cp LICENSE "$DATA/LICENSES/obs-sonora-GPL-3.0.txt"
cp THIRD_PARTY_NOTICES.md "$DATA/LICENSES/"
cp data/cJSON-LICENSE.txt "$DATA/LICENSES/cJSON-MIT.txt"
(cd dist && python3 -c "import shutil, sys; shutil.make_archive(sys.argv[1], 'zip', '.', sys.argv[1])" "$NAME")
echo "packaged dist/$NAME.zip"
find "$OUT" -type f | sort
