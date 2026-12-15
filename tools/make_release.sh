#!/bin/bash
# tools/make_release.sh [out folder]: the app folder <titleId>/ and its zip, from a build
# (title/build-title.sh makes dist/PPSA00000) and this repository's sce_sys/ and single_game.txt.
# DIST=<a build's folder> to take another one.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
dist=${DIST:-$here/dist/PPSA00000}
out=${1:-$here/release}
id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$here/sce_sys/param.json")
ver=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["contentVersion"])' "$here/sce_sys/param.json")
[ -f "$dist/eboot.bin" ] || { echo "no build in $dist (run title/build-title.sh)"; exit 1; }

app="$out/$id"
rm -rf "$app" "$out/$id.zip"
mkdir -p "$app"
cp -a "$dist/." "$app/"
rm -rf "$app/sce_sys"
cp -a "$here/sce_sys" "$app/sce_sys"
cp "$here/single_game.txt" "$app/single_game.txt"
# an update source of the repository's own (src/game_update.h), if it has one; without it, the
# built-in one, used only when Roblox turns the version here away; the console's update.txt over both
if [ -f "$here/update.txt" ]; then cp "$here/update.txt" "$app/update.txt"; fi
mkdir -p "$app/game"
cp "$here/docs/game-folder.txt" "$app/game/README.txt"

# the zip: <titleId>/ at the top, as the catalog and Prospero Store expect
python3 - "$out" "$id" <<'EOF'
import os, sys, zipfile
out, tid = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(os.path.join(out, tid + ".zip"), "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, dirs, files in os.walk(os.path.join(out, tid)):
        dirs.sort()
        rel = os.path.relpath(root, out)
        z.write(root, rel + "/")
        for f in sorted(files):
            z.write(os.path.join(root, f), os.path.join(rel, f))
EOF
echo "$id $ver: $out/$id.zip"
sha256sum "$out/$id.zip"
