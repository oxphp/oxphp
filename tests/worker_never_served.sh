#!/usr/bin/env bash
#
# Integration test for a worker-mode entry script that ends before its serve
# loop, by returning or by a fatal error in its bootstrap. Each such worker is
# named at error with the script's path, and the pool holds its replacements
# back longer each time another one ends the same way, rather than rerunning the
# bootstrap at the monitor's pace for as long as it keeps failing.
#
# Each case gets a container of its own, watched for a fixed time: one worker,
# and eight for the pool's count of failed boots by round rather than by pass. NOT wired into run_all.sh or CI: no profile there can run an entry
# script that never serves. Run it after touching the worker-mode thread or the
# pool's replacement of dead workers.
#
# A last case holds replacements back while one worker serves, and has that
# worker recycle: its replacement is not held back with the deaths.
#
# Usage: tests/worker_never_served.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/never_served"
WATCH_SECONDS=12
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	for case in returns_1 fatal_1 returns_8 contended_2; do
		docker rm -f "never_served_${case}_$$" >/dev/null 2>&1
	done
}
trap cleanup EXIT

free_port() {
	python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'
}

now_ms() {
	python3 -c 'import time;print(int(time.time()*1000))'
}

run_case() {
	# run_case <entry> <workers>
	local workers="$2" name="never_served_$1_$2_$$" logs
	echo "── $1, PHP_WORKERS=$workers"
	docker run -d --name "$name" \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE="/var/www/html/never_served/$1.php" \
		-e PHP_WORKERS="$workers" \
		-e LOG_LEVEL=warn \
		-v "$FIX:/var/www/html/never_served:ro" \
		"$IMAGE" >/dev/null || { bad "$1: container started"; return; }
	sleep "$WATCH_SECONDS"
	logs=$(docker logs "$name" 2>&1)

	if printf '%s\n' "$logs" | grep '"level":"ERROR"' | grep -F "/var/www/html/never_served/$1.php" \
		| grep -qF "Worker script ended before it entered its serve loop"; then
		ok "$1: an error names the script and why it ended"
	else
		bad "$1: an error names the script and why it ended"
	fi

	# The mechanism, not only fewer lines: the pool says it holds replacements
	# back, and each hold is longer than the one before it.
	local holds
	holds=$(printf '%s\n' "$logs" | grep -F 'Worker replacements held back' \
		| sed -n 's/.*"hold_ms":\([0-9]*\).*/\1/p' | tr '\n' ' ')
	if [ -n "$holds" ] && printf '%s\n' $holds | sort -n -c 2>/dev/null \
		&& [ "$(printf '%s\n' $holds | sort -nu | wc -l)" -ge 3 ]; then
		ok "$1: replacements are held back, longer each time ($holds)"
	else
		bad "$1: replacements are held back, longer each time (got: ${holds:-none})"
	fi

	if [ "$workers" -eq 1 ]; then
		# Unpaced, the monitor replaces the worker every 500 ms: some 24 deaths
		# in the window. Paced, a few.
		local deaths
		deaths=$(printf '%s\n' "$logs" | grep -cF 'Dead workers detected')
		if [ "$deaths" -le 8 ]; then
			ok "$1: $deaths deaths in ${WATCH_SECONDS}s"
		else
			bad "$1: $deaths deaths in ${WATCH_SECONDS}s, more than 8"
		fi
		return
	fi

	# One step per round of boots, however many monitor passes reap it: the
	# first round holds nothing back, and each hold after it takes a whole
	# round of failed boots plus the first of the next.
	local ended held
	ended=$(printf '%s\n' "$logs" | grep -cF "Worker script ended before it entered its serve loop")
	held=$(printf '%s\n' $holds | grep -c .)
	if [ "$ended" -ge $((workers * held + 1)) ]; then
		ok "$1: $held holds after $ended failed boots of $workers workers"
	else
		bad "$1: $held holds after $ended failed boots of $workers workers, more than one a round"
	fi
}

# Two workers, of which only one can boot: the other keeps ending before its
# serve loop, and the pool holds its replacements back, longer each time. Once a
# hold of four seconds or more has begun, the worker that serves is asked to
# recycle. Unheld, its replacement serves within the time a boot takes; held
# back with the deaths, the pool would have no worker until the hold ran out.
run_recycle_case() {
	local name="never_served_contended_2_$$" port held="" started elapsed resp=""
	echo "── contended, PHP_WORKERS=2"
	port=$(free_port)
	docker run -d --name "$name" -p "127.0.0.1:${port}:80" \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE=/var/www/html/never_served/contended.php \
		-e PHP_WORKERS=2 \
		-e LOG_LEVEL=warn \
		-v "$FIX:/var/www/html/never_served:ro" \
		"$IMAGE" >/dev/null || { bad "contended: container started"; return; }
	for _ in $(seq 1 150); do
		held=$(docker logs "$name" 2>&1 | grep -F 'Worker replacements held back' \
			| sed -n 's/.*"hold_ms":\([0-9]*\).*/\1/p' | awk '$1 >= 4000' | head -1)
		[ -n "$held" ] && break
		sleep 0.2
	done
	if [ -z "$held" ]; then
		bad "contended: a hold of four seconds or more began"
		return
	fi
	resp=$(curl -s --max-time 5 "http://127.0.0.1:${port}/recycle" | tr -d '\n')
	if [ "$resp" != "served" ]; then
		bad "contended: the worker that serves took the recycle (got: ${resp:-nothing})"
		return
	fi
	started=$(now_ms)
	resp=""
	while [ $(($(now_ms) - started)) -lt 15000 ]; do
		resp=$(curl -s --max-time 1 "http://127.0.0.1:${port}/" | tr -d '\n')
		[ "$resp" = "served" ] && break
		sleep 0.1
	done
	elapsed=$(($(now_ms) - started))
	if [ "$resp" = "served" ] && [ "$elapsed" -lt 2000 ]; then
		ok "contended: a recycle inside a ${held} ms hold is replaced at once (served again in ${elapsed} ms)"
	else
		bad "contended: a recycle inside a ${held} ms hold is replaced at once (served again in ${elapsed} ms, got: ${resp:-nothing})"
	fi
}

run_case returns 1
run_case fatal 1
run_case returns 8
run_recycle_case

echo
echo "passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
