#!/usr/bin/env bash
# Publishes a package directory built by stubs-package.sh to the repository
# Packagist reads oxphp/stubs from: one commit on main, tagged <tag>. A tag
# that is already there is never moved; the same content is a no-op, other
# content is an error.
#
#   scripts/stubs-publish.sh <package-dir> v1.2.3 <remote-url>
set -euo pipefail

if [ $# -ne 3 ]; then
  echo "usage: $0 <package-dir> <tag> <remote-url>" >&2
  exit 2
fi
pkg=$(cd "$1" && pwd)
tag=$2
remote=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

git clone -q "$remote" "$work/repo"
cd "$work/repo"
as_bot=(-c user.name='github-actions[bot]' -c user.email='41898282+github-actions[bot]@users.noreply.github.com')

# Leaves the index holding exactly the package, deletions included.
stage_package() {
  git rm -q -r --ignore-unmatch .
  cp -R "$pkg/." .
  git add -A
}

if git rev-parse -q --verify "refs/tags/$tag" >/dev/null; then
  git -c advice.detachedHead=false checkout -q "$tag"
  stage_package
  if git diff --cached --quiet; then
    echo "stubs-publish: $tag already published"
    exit 0
  fi
  echo "stubs-publish: $tag is already in $remote with other content; not moving it" >&2
  exit 1
fi

stage_package
git "${as_bot[@]}" commit -q --allow-empty -m "Sync with oxphp $tag"
git "${as_bot[@]}" tag -a "$tag" -m "oxphp $tag"
git push -q origin HEAD:main "refs/tags/$tag"
echo "stubs-publish: $tag pushed to $remote"
