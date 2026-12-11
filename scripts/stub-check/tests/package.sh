#!/usr/bin/env bash
# Tests scripts/stubs-package.sh and scripts/stubs-publish.sh against a
# throwaway bare repository standing in for oxphp/stub.
set -euo pipefail

root=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$root"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fail() { echo "package: $*" >&2; exit 1; }

tag="v$(grep -m1 '@version' oxphp.stub.php | awk '{print $3}')"

out="$tmp/pkg"
scripts/stubs-package.sh "$tag" "$out" >/dev/null || fail "packaging $tag failed"
for f in oxphp.stub.php composer.json extension.neon README.md LICENSE .gitignore; do
  [ -f "$out/$f" ] || fail "package lacks $f"
done
[ "$(grep -c '@link docs/' "$out/oxphp.stub.php" || true)" -eq 0 ] || fail "a repo-relative @link survived"
grep -q "@link https://github.com/oxphp/oxphp/blob/$tag/docs/" "$out/oxphp.stub.php" \
  || fail "@link not rewritten to the tag"

if msg=$(scripts/stubs-package.sh v0.0.1 "$tmp/wrong" 2>&1); then
  fail "a tag that is not the stub's @version was packaged"
fi
case "$msg" in *@version*) ;; *) fail "version mismatch message does not name @version: $msg" ;; esac
if scripts/stubs-package.sh "${tag#v}" "$tmp/bare" >/dev/null 2>&1; then
  fail "a tag without the v prefix was packaged"
fi

remote="$tmp/remote.git"
git init -q --bare -b main "$remote"
seed="$tmp/seed"
git init -q -b main "$seed"
echo seed > "$seed/README.md"
git -C "$seed" -c user.name=t -c user.email=t@example.invalid commit -q -m seed --allow-empty
git -C "$seed" add README.md
git -C "$seed" -c user.name=t -c user.email=t@example.invalid commit -q -m readme
git -C "$seed" push -q "$remote" main

scripts/stubs-publish.sh "$out" "$tag" "file://$remote" >/dev/null || fail "first publish failed"
first=$(git --git-dir="$remote" rev-parse "refs/tags/$tag") || fail "tag not pushed"
[ "$(git --git-dir="$remote" rev-parse refs/heads/main)" = "$(git --git-dir="$remote" rev-parse "$first^{commit}")" ] \
  || fail "main does not point at the tagged commit"

again=$(scripts/stubs-publish.sh "$out" "$tag" "file://$remote") || fail "republishing identical content failed"
case "$again" in *"already published"*) ;; *) fail "identical republish did not say already published: $again" ;; esac

echo changed >> "$out/README.md"
if scripts/stubs-publish.sh "$out" "$tag" "file://$remote" >/dev/null 2>&1; then
  fail "different content was published under an existing tag"
fi
[ "$(git --git-dir="$remote" rev-parse "refs/tags/$tag")" = "$first" ] || fail "the existing tag moved"

echo "PASS package"
