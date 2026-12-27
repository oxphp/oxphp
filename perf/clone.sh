#!/usr/bin/env bash
# Usage: PERF_HISTORY_DEPLOY_KEY=... perf/clone.sh DIR
#
# Clones the history repository into DIR on a CI runner. The clone keeps its ssh
# command, so store.sh needs no key of its own.
set -euo pipefail

install -d -m 700 ~/.ssh
printf '%s\n' "$PERF_HISTORY_DEPLOY_KEY" > ~/.ssh/perf_history_key
chmod 600 ~/.ssh/perf_history_key
# GitHub's published host key (GET /meta), pinned instead of trusting whatever
# answers on first connect.
echo 'github.com ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl' > ~/.ssh/perf_history_known_hosts
git clone -q \
  -c core.sshCommand="ssh -i $HOME/.ssh/perf_history_key -o IdentitiesOnly=yes -o UserKnownHostsFile=$HOME/.ssh/perf_history_known_hosts" \
  git@github.com:oxphp/perf-history.git "$1"
