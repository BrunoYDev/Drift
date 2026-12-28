#!/usr/bin/env bash
set -euo pipefail
src=$1; out=$2; automation=$3; tag=$4
mkdir -p "$out";cd "$src"
version="${tag#v}-hdr.r1"
commit=$(git rev-parse HEAD);tree=$(git rev-parse 'HEAD^{tree}')
# Use trusted identity assets from the automation branch, not user profile.
for f in launcher org.cutwire.Drift.HdrLab.desktop org.cutwire.Drift.HdrLab.metainfo.xml;do cp "$automation/packaging/hdrlab/$f" "packaging/hdrlab/$f";done
# Test assets, pinned to upstream CI's open-source addon fixture revision.
git init -q "$RUNNER_TEMP/drift-addons"
git -C "$RUNNER_TEMP/drift-addons" remote add origin https://github.com/CutWire-Studios/Drift-Addons.git
git -C "$RUNNER_TEMP/drift-addons" fetch --depth=1 --filter=blob:none origin ae18b2062ff4c082ee0d0c005a1d5f5e98e5871f
git -C "$RUNNER_TEMP/drift-addons" sparse-checkout set staging/fonts-essentials/fonts staging/stickers-harmonyos/emoji-font staging/stickers-harmonyos/stickers staging/effects-core/effects staging/effects-trending/effects
git -C "$RUNNER_TEMP/drift-addons" checkout --detach FETCH_HEAD
cp -r "$RUNNER_TEMP/drift-addons/staging/fonts-essentials/fonts" fonts
cp -r "$RUNNER_TEMP/drift-addons/staging/stickers-harmonyos/emoji-font" emoji-fonts
test -f fonts/anton/Anton-400.ttf
mkdir -p "$RUNNER_TEMP/models"
gh release download packages -R CutWire-Studios/Drift-Addons -D "$RUNNER_TEMP/models" -p deepfilternet.v3-1.0.0.driftpkg -p silero.vad-1.0.0.driftpkg -p onnxruntime.cpu.linux-x64-1.0.0.driftpkg
python3 scripts/unpack-driftpkg.py "$RUNNER_TEMP/models/deepfilternet.v3-1.0.0.driftpkg" "$src"
python3 scripts/unpack-driftpkg.py "$RUNNER_TEMP/models/silero.vad-1.0.0.driftpkg" "$RUNNER_TEMP/drift-addons/staging/silero-vad"
python3 scripts/unpack-driftpkg.py "$RUNNER_TEMP/models/onnxruntime.cpu.linux-x64-1.0.0.driftpkg" "$RUNNER_TEMP/ort-fixture"
test -s "$RUNNER_TEMP/ort-fixture/runtime/lib/libonnxruntime.so"
python3 "$automation/packaging/hdrlab/ci/make-manifest.py" "$src" "$version" "$commit" "$tree"
flatpak-builder --show-manifest flatpak/org.cutwire.Drift.HdrLab.yml >/dev/null
app="$RUNNER_TEMP/hdrlab-build";repo="$RUNNER_TEMP/hdrlab-repo";state="$RUNNER_TEMP/flatpak-state"
mkdir -p "$state/ccache"
CCACHE_DIR="$state/ccache" ccache --max-size=1500M
flatpak-builder --user --arch=x86_64 --default-branch=stable --force-clean --keep-build-dirs --ccache --jobs=2 --state-dir="$state" --install-deps-from=flathub --repo="$repo" "$app" flatpak/org.cutwire.Drift.HdrLab.yml
# Check the published ref immediately, before spending time on runtime regression.
ref=app/org.cutwire.Drift.HdrLab/x86_64/stable
if ! test -s "$repo/refs/heads/$ref"; then
    echo "Missing mandatory Flatpak ref: $ref" >&2
    find "$repo/refs/heads" -type f -printf "%P\n" >&2
    exit 1
fi
bs=$(find "$state/build" -mindepth 1 -maxdepth 1 -type d -name 'drift-*' | head -1)
test -n "$bs";test -x "$bs/build/tests/tst_hdrcompositor"
# Run the complete candidate CTest inventory inside the same SDK on Xvfb/llvmpipe.
# Share networking for the Remote group, matching the local successful retest.
Xvfb :91 -screen 0 1280x1024x24 -nolisten tcp -ac > "$out/xvfb.log" 2>&1 &
xpid=$!;trap 'kill "$xpid" 2>/dev/null || true' EXIT
export DISPLAY=:91
for i in $(seq 1 50);do [[ -S /tmp/.X11-unix/X91 ]] && break;sleep .1;done
sdk=(flatpak build --metadata=metadata --socket=x11 --share=network --device=dri --bind-mount="/run/build/drift=$bs" --bind-mount="/run/build/drift-addons=$RUNNER_TEMP/drift-addons" --bind-mount="/run/hdrlab-ort=$RUNNER_TEMP/ort-fixture" --env=DRIFT_ONNXRUNTIME_DIR=/run/hdrlab-ort/runtime --build-dir=/run/build/drift --env=QT_QPA_PLATFORM=xcb --env=LIBGL_ALWAYS_SOFTWARE=1 "$app")
"${sdk[@]}" ctest --test-dir build -N > "$out/test-inventory.log"
for test in HdrColorMath HdrMetadata HdrDecode HdrCompositor HdrExport;do grep -E "Test +#[0-9]+: $test$" "$out/test-inventory.log";done
"${sdk[@]}" ctest --test-dir build --output-on-failure -j1 --timeout 420 | tee "$out/regression.log"
grep -q '100% tests passed' "$out/regression.log"
# Export only the successful, fork-specific package.
flatpak build-bundle "$repo" "$out/Drift.HdrLab-x86_64.flatpak" org.cutwire.Drift.HdrLab stable --arch=x86_64
python3 - "$out" "$repo" "$app" "$version" "$tag" "$commit" <<'PY'
import hashlib,json,pathlib,sys
out,repo,app=map(pathlib.Path,sys.argv[1:4]);version,tag,commit=sys.argv[4:]
b=out/'Drift.HdrLab-x86_64.flatpak'
def digest(p):
 with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
ref='app/org.cutwire.Drift.HdrLab/x86_64/stable'
receipt={'schema':1,'version':version,'upstream_tag':tag,'app_id':'org.cutwire.Drift.HdrLab','ref':ref,'source_commit':commit,'ostree_commit':(repo/'refs/heads'/ref).read_text().strip(),'bundle':b.name,'bundle_size':b.stat().st_size,'bundle_sha256':digest(b),'binary_sha256':digest(app/'files/bin/drift'),'validation':'Cloud CTest full inventory passed; local GPU proof mandatory before promotion'}
(out/'receipt.json').write_text(json.dumps(receipt,indent=2,sort_keys=True)+'\n')
PY
