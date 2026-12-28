#!/usr/bin/env bash
set -euo pipefail
source=$1; out=$2; automation=$3; mkdir -p "$out"
cd "$source"
git config user.name "HDR Lab CI"
git config user.email "41898282+github-actions[bot]@users.noreply.github.com"
base=$(git rev-parse HEAD)
git remote add official https://github.com/CutWire-Studios/Drift.git
tag=$(git ls-remote --tags --refs official | awk '{sub("refs/tags/","",$2);if($2~/^v[0-9]+\.[0-9]+\.[0-9]+$/) print $2}' | sort -V | tail -1)
test -n "$tag"
latest=$(gh api repos/BrunoYDev/Drift/releases --jq '[.[]|select(.draft==false and .prerelease==false and (.tag_name|test("^hdrlab-dist-[0-9]{6}$")))|.tag_name]|max')
test -n "$latest"
gh release download "$latest" --repo BrunoYDev/Drift -D "$out" -p manifest.json -p manifest.json.asc
gpg --batch --yes --dearmor -o "$out/key.gpg" "$automation/packaging/hdrlab/update/release.asc"
gpgv --keyring "$out/key.gpg" "$out/manifest.json.asc" "$out/manifest.json"
previous=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["upstream_tag"])' "$out/manifest.json")
sequence=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["sequence"]+1)' "$out/manifest.json")
newer=$(python3 - "$tag" "$previous" <<'PY'
import re,sys
def version(s):
 m=re.fullmatch(r'v(\d+)\.(\d+)\.(\d+)(.*)',s)
 if not m:raise ValueError(s)
 return tuple(map(int,m.groups()[:3]))+(not bool(m.group(4)),)
print('true' if version(sys.argv[1])>version(sys.argv[2]) else 'false')
PY
)
publish=false; build=false; target="$previous"; candidate="$base"
if [[ "$newer" == true ]];then
    target="$tag"; git fetch --no-tags official "refs/tags/$tag:refs/tags/$tag"
    if ! git merge-base --is-ancestor "$tag^{commit}" HEAD;then
        # Conflict means no build, signing or publication.
        if ! git merge --no-ff --no-edit "$tag^{commit}";then
            git diff --name-only --diff-filter=U
            git merge --abort || true
            echo 'Upstream conflict; leave last signed release installed' >&2
            exit 1
        fi
    fi
    candidate=$(git rev-parse HEAD); publish=true; build=true
elif [[ "${VERIFY_CURRENT:-false}" == true ]];then build=true;fi
if [[ "$candidate" != "$base" ]];then
    git branch hdrlab-ci-candidate "$candidate"
    git bundle create "$out/candidate.bundle" refs/heads/hdrlab-ci-candidate "^$base"
fi
{
 printf 'base=%s\ncandidate=%s\nupstream_tag=%s\npublish=%s\nbuild=%s\nsequence=%s\n' "$base" "$candidate" "$target" "$publish" "$build" "$sequence"
} >> "$GITHUB_OUTPUT"
