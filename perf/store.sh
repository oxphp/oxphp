#!/usr/bin/env bash
# Usage: perf/store.sh DIR MESSAGE
#
# Commits whatever changed in DIR, a clone of the history repository, and pushes
# it to main. Jobs of one run push at the same moment, each its own files, so a
# rejected push is rebased and repeated. A rebase that stops on a conflict is
# aborted: it leaves HEAD at the remote's own commit, and pushing that succeeds.
set -euo pipefail

dir=$1
message=$2
as_bot=(-c user.name='github-actions[bot]' -c user.email='41898282+github-actions[bot]@users.noreply.github.com')

cd "$dir"
git add -A
if git diff --cached --quiet; then
  echo "store: nothing new"
  exit 0
fi
git "${as_bot[@]}" commit -q -m "$message"
for attempt in 1 2 3 4 5; do
  if git push -q origin HEAD:main; then
    echo "store: pushed"
    exit 0
  fi
  sleep "$attempt"
  git "${as_bot[@]}" pull -q --rebase origin main || git rebase --abort || true
done
echo "store: could not push" >&2
exit 1
