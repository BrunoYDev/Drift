#!/usr/bin/env bash
# Assemble a distinct Flatpak from the already-validated SDK build, without modifying the upstream app.
set -euo pipefail
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
root=$(dirname "$repo")
kit="$repo/packaging/hdrlab"
app="$root/builds/baseline-v0.9.4"
src="$root/builds/flatpak-state/build/drift-1"
id=org.cutwire.Drift.HdrLab
revision=${1:?Usage: package-local.sh rN source-tree-hash}
tree=${2:?Expected source tree hash}
[[ "$revision" =~ ^r[0-9]+$ && "$tree" =~ ^[0-9a-f]{40}$ ]]
test "$(git -C "$repo" write-tree)" = "$tree"
grep -Fxq 'DRIFT_UPDATE_FEED_URL:STRING=' "$src/build/CMakeCache.txt"
grep -Fxq 'DRIFT_DISTRIBUTION:STRING=flatpak' "$src/build/CMakeCache.txt"
test -x "$src/build/drift"
version="0.9.4-hdr.$revision"
# Staging the runtime dependencies only; never duplicate the unstripped 1.5 GB executable.
stage=$(mktemp -d "$root/builds/hdrlab-stage-XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
mkdir -p "$stage/files"
rsync -a --exclude=/bin/drift --exclude=/share/applications/org.cutwire.Drift.desktop --exclude=/share/metainfo/org.cutwire.Drift.metainfo.xml --exclude=/share/mime/packages/org.cutwire.Drift.xml "$app/files/" "$stage/files/"
export FLATPAK_USER_DIR="$root/toolchain/flatpak"
flatpak build --metadata=metadata.hdrlab --bind-mount="/run/build/drift=$src" --bind-mount="/run/hdrlab-stage=$stage" --build-dir=/run/build/drift --env=PATH=/usr/lib/sdk/llvm20/bin:/app/bin:/usr/bin "$app" cmake --install build --prefix /run/hdrlab-stage/files --component drift --strip
# CMake installs upstream desktop data; replace it only in the staging tree, not the original build.
rm -f "$stage/files/share/applications/org.cutwire.Drift.desktop" "$stage/files/share/metainfo/org.cutwire.Drift.metainfo.xml" "$stage/files/share/mime/packages/org.cutwire.Drift.xml"
install -m755 "$kit/launcher" "$stage/files/bin/drift-hdrlab"
install -m644 "$kit/$id.desktop" "$stage/files/share/applications/$id.desktop"
sed -e "s/@VERSION@/$version/g" -e "s/@DATE@/$(date -u +%F)/g" "$kit/$id.metainfo.xml" > "$stage/files/share/metainfo/$id.metainfo.xml"
for size in 64 128 256 512; do
    dir="$stage/files/share/icons/hicolor/${size}x${size}/apps"
    mv "$dir/org.cutwire.Drift.png" "$dir/$id.png"
done
install -m644 "$kit/metadata" "$stage/metadata"
mkdir -p "$stage/files/share/hdrlab"
printf 'version=%s\nsource_tree=%s\nbinary_sha256=%s\nbase=0.9.4\n' "$version" "$tree" "$(sha256sum "$stage/files/bin/drift" | cut -d' ' -f1)" > "$stage/files/share/hdrlab/release-info"
install -m644 "$repo/LICENSE" "$stage/files/share/hdrlab/LICENSE"
test -x "$stage/files/bin/drift"
test ! -e "$stage/files/share/applications/org.cutwire.Drift.desktop"
test ! -e "$stage/files/share/mime/packages/org.cutwire.Drift.xml"
# Compose AppStream from the fork's own metadata/icons; no network or official screenshots.
flatpak build --metadata=metadata.hdrlab --bind-mount="/run/hdrlab-stage=$stage" "$app" \
    appstreamcli compose --no-net --prefix=/ --origin="$id" --result-root=/run/hdrlab-stage/files \
    --data-dir=/run/hdrlab-stage/files/share/app-info/xmls \
    --icons-dir=/run/hdrlab-stage/files/share/app-info/icons/flatpak --components="$id" /run/hdrlab-stage/files
test -s "$stage/files/share/app-info/xmls/$id.xml.gz"
mkdir -p "$stage/var"
flatpak build-finish --command=drift-hdrlab --no-inherit-permissions     --share=network --share=ipc --socket=wayland --socket=fallback-x11 --socket=pulseaudio --device=dri "$stage"
dest="$root/builds/hdrlab-local-repo"
LC_ALL=C flatpak build-export --update-appstream --arch=x86_64 --subject="Drift HDR Lab $version" --body="Validated source tree $tree; local channel" "$dest" "$stage" stable
ref="$dest/refs/heads/app/$id/x86_64/stable"
hash=$(cat "$ref")
[[ "$hash" =~ ^[0-9a-f]{64}$ ]]
mkdir -p "$root/audit/e6"
cp "$stage/files/share/hdrlab/release-info" "$root/audit/e6/$revision-release-info"
printf '%s\n' "$hash" > "$root/audit/e6/$revision-ostree.commit"
echo "PACKAGE_EXPORT_PASS $version $hash"
