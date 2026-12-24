#!/usr/bin/env bash
#
# Integration test for the wedged-pool signal across worker recycles, on a
# one-worker pool whose worker recycles under load. Requests wait in the queue
# and nothing completes while the worker cannot take them; what the signal
# must tell apart is a worker that will be back in seconds from one that will
# not.
#
#   boot      a four-second bootstrap: not reported.
#   teardown  four seconds of script code after the serve loop: not reported.
#   hang      a replacement whose bootstrap never finishes: reported, and only
#             once the minute's grace for a booting worker has passed — the
#             positive control that the supervisor runs and reads the pool.
#
# NOT wired into run_all.sh or CI (like tests/stuck_classification.sh) — run it
# after touching the supervisor's stall watch or the worker wait path.
#
# Usage: tests/stall_after_recycle.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/stall"
NAME="stall_recycle_$$"
WEDGED="PHP requests are waiting while the pool has idle workers"
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

free_port() { python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'; }

cleanup() { docker rm -f "$NAME" >/dev/null 2>&1; }
trap cleanup EXIT

# start <boot_s> <teardown_s> <hang_s> — a fresh container; sets PORT.
start() {
	cleanup
	PORT="$(free_port)"
	# The queue wait is raised so requests arriving while the worker cannot
	# take them wait for it rather than being answered 529.
	docker run -d --name "$NAME" \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE=/var/www/html/worker.php \
		-e DOCUMENT_ROOT=/var/www/html \
		-e PHP_WORKERS=1 \
		-e QUEUE_WAIT_TIMEOUT_MS=120000 \
		-e LOG_LEVEL=info \
		-e STALL_BOOT_S="$1" \
		-e STALL_TEARDOWN_S="$2" \
		-e STALL_HANG_S="$3" \
		-p "${PORT}:80" \
		-v "$FIX:/var/www/html:ro" \
		"$IMAGE" >/dev/null || { bad "container failed to start"; return 1; }
	for _ in $(seq 1 60); do
		curl -fsS --max-time 30 "http://localhost:${PORT}/" >/dev/null 2>&1 && return 0
		sleep 1
	done
	bad "container never answered"
	docker logs "$NAME" 2>&1 | tail -20
	return 1
}

# load <seconds> — four clients, each sending its next request once the last
# is answered.
load() {
	local end=$(( $(date +%s) + $1 ))
	for _ in 1 2 3 4; do
		(
			while [ "$(date +%s)" -lt "$end" ]; do
				curl -fsS --max-time 100 "http://localhost:${PORT}/" >/dev/null 2>&1 || sleep 0.2
			done
		) &
	done
}

count() { docker logs "$NAME" 2>&1 | grep -c "$1"; }

# no_wedge <label> — every recycle left requests queued behind a worker that
# could not take them for four seconds, two scans and more.
no_wedge() {
	local recycles wedged
	recycles=$(count "Worker mode thread recycled")
	wedged=$(count "$WEDGED")
	if [ "$recycles" -lt 2 ]; then
		bad "$1: only $recycles recycle(s) under load — the scenario proves nothing"
	elif [ "$wedged" -eq 0 ]; then
		ok "$1: no wedge reported across $recycles recycles"
	else
		bad "$1: a worker about to serve again was reported as a wedged pool ($wedged line(s), $recycles recycles)"
		docker logs "$NAME" 2>&1 | grep "$WEDGED" | head -3
	fi
}

echo "== wedged-pool signal across recycles ($IMAGE) =="

if start 4 0 0; then
	load 20
	wait
	no_wedge "boot"
fi

if start 0 4 0; then
	load 20
	wait
	no_wedge "teardown"
fi

if start 0 0 300; then
	load 100
	# The first worker recycles on its fifth request; time the report from
	# the moment its replacement starts hanging.
	since=""
	for _ in $(seq 1 30); do
		[ "$(count "Worker mode thread recycled")" -gt 0 ] && { since=$(date +%s); break; }
		sleep 1
	done
	if [ -z "$since" ]; then
		bad "hang: the first worker never recycled — the scenario proves nothing"
	else
		after=""
		while [ $(( $(date +%s) - since )) -lt 90 ]; do
			[ "$(count "$WEDGED")" -gt 0 ] && { after=$(( $(date +%s) - since )); break; }
			sleep 1
		done
		if [ -z "$after" ]; then
			bad "hang: a replacement stuck in its bootstrap was never reported"
		elif [ "$after" -lt 55 ]; then
			bad "hang: reported ${after}s into the bootstrap, inside the minute a booting worker is given"
		else
			ok "hang: a replacement stuck in its bootstrap reported ${after}s after the recycle"
		fi
	fi
	cleanup
	wait
fi

echo "== ${PASS} passed, ${FAIL} failed =="
[ "$FAIL" -eq 0 ]
