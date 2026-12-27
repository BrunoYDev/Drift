#!/usr/bin/env bash
# Report and dry-merge candidates, never promote by fetching alone.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"
test "$(git remote get-url upstream)" = https://github.com/CutWire-Studios/Drift.git
# Only versioned tags; do not force overwrite moving nightly tags.
git fetch --no-recurse-submodules --no-tags upstream refs/heads/main:refs/remotes/upstream/main 'refs/tags/v*:refs/tags/v*'
stable=$(git tag --list 'v*' --sort=-version:refname | grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' | sed -n '1p')
candidate=$(git tag --list 'v*' --sort=-version:refname | sed -n '1p')
test -n "$stable"
printf 'Latest stable: %s\nLatest tagged candidate: %s\nUpstream main: %s\nHDR integration: %s\n' "$stable" "$candidate" "$(git rev-parse --short upstream/main)" "$(git rev-parse --short hdr/integration)"
if git merge-base --is-ancestor "$stable" hdr/integration; then
    echo 'NO_NEW_STABLE: keep the approved HDR release.'
else
    echo 'NEW_STABLE_PENDING_REVIEW: review a sync branch; no automatic promotion.'
    if git merge-tree --write-tree --name-only hdr/integration "$stable"; then
        echo 'MERGE_PREVIEW_CLEAN: still requires complete builds and validation.'
    else
        echo 'MERGE_PREVIEW_CONFLICT: retain previous release.'
    fi
fi
if [[ "$candidate" != "$stable" ]]; then
    echo 'PRERELEASE_ONLY: never promote automatically.'
fi
