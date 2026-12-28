#!/usr/bin/env bash
set -euo pipefail
source=$1;plan=$2;dist=$3;candidate=$4;base=$5;sequence=$6;target=$7;automation=$8
cd "$source"
test "$(git rev-parse HEAD)" = "$base"
if [[ "$candidate" != "$base" ]];then
    git fetch "$plan/candidate.bundle" refs/heads/hdrlab-ci-candidate:refs/heads/hdrlab-ci-candidate
    test "$(git rev-parse hdrlab-ci-candidate)" = "$candidate"
else git branch hdrlab-ci-candidate "$base";fi
# Do not sign or execute anything from the candidate's source checkout.
test "$(git ls-remote origin refs/heads/hdr/rc2-integration | cut -f1)" = "$base"
latest=$(gh api repos/BrunoYDev/Drift/releases --jq '[.[]|select(.draft==false and .prerelease==false and (.tag_name|test("^hdrlab-dist-[0-9]{6}$")))|.tag_name]|max')
test "$((10#${latest##*-} + 1))" = "$sequence"
tag=$(printf 'hdrlab-dist-%06d' "$sequence")
if gh release view "$tag" -R BrunoYDev/Drift >/dev/null 2>&1;then echo 'Release tag exists; refusing replacement';exit 1;fi
export GNUPGHOME=$(mktemp -d "$RUNNER_TEMP/sign-XXXXXX");chmod 700 "$GNUPGHOME"
trap 'rm -rf "$GNUPGHOME"' EXIT
printf '%s' "$HDRLAB_RELEASE_SIGNING_KEY" | gpg --batch --import
unset HDRLAB_RELEASE_SIGNING_KEY
fpr=$(gpg --batch --show-keys --with-colons "$automation/packaging/hdrlab/update/release.asc" | awk -F: '$1=="fpr"{print $10;exit}')
test "$(gpg --batch --list-secret-keys --with-colons | awk -F: '$1=="fpr"{print $10;exit}')" = "$fpr"
python3 - "$dist" "$candidate" "$target" "$sequence" "$tag" "$fpr" <<'PY'
import hashlib,json,pathlib,re,sys
d=pathlib.Path(sys.argv[1]);candidate,target,sequence,tag,fpr=sys.argv[2:]
m=json.loads((d/'receipt.json').read_text());b=d/'Drift.HdrLab-x86_64.flatpak'
assert m['source_commit']==candidate and m['upstream_tag']==target
assert m['app_id']=='org.cutwire.Drift.HdrLab' and m['ref']=='app/org.cutwire.Drift.HdrLab/x86_64/stable'
assert m['bundle']==b.name and m['bundle_size']==b.stat().st_size
with b.open('rb') as f:assert m['bundle_sha256']==hashlib.file_digest(f,'sha256').hexdigest()
for k in ('bundle_sha256','binary_sha256','ostree_commit'):assert re.fullmatch('[a-f0-9]{64}',m[k])
assert 'Cloud CTest full inventory passed' in m['validation']
m.update(sequence=int(sequence),release_tag=tag,signing_fingerprint=fpr)
(d/'manifest.json').write_text(json.dumps(m,indent=2,sort_keys=True)+'\n')
PY
gpg --batch --local-user "$fpr" --armor --detach-sign --output "$dist/manifest.json.asc" "$dist/manifest.json"
git push origin refs/heads/hdrlab-ci-candidate:refs/heads/hdr/rc2-integration
gh release create "$tag" "$dist/Drift.HdrLab-x86_64.flatpak" "$dist/manifest.json" "$dist/manifest.json.asc" --repo BrunoYDev/Drift --target "$candidate" --title "HDR Lab ${target#v}" --notes "Automatic stable upstream integration; signed bundle verified by cloud regression, local HDR GPU gate required on install. Source $candidate." --draft
gh release edit "$tag" --repo BrunoYDev/Drift --draft=false --latest
