#!/usr/bin/env bash
#
# Integration test for a Worker-mode recycle with requests still in flight on
# the worker. A recycle the application asks for (Worker::scheduleExit()), one
# for WORKER_MAX_MEMORY_MIB, and one for memory_limit that cannot be put back in
# force stop the worker taking requests and give those it has in flight up to a
# second to finish; an open stream is ended at once. An async pool thread that
# cannot put memory_limit back stops taking tasks and is replaced. And a request
# that ran out of memory does not park, before its end puts the limit back, to
# let another request run on a heap still past it.
#
# One worker and one async thread, so every request lands on the same thread.
# NOT wired into run_all.sh or CI: each case times requests against each other
# from outside the container. Run it after touching the serve loop's exit
# checks, the scheduler's intake, or memory_limit recovery.
#
# Usage: tests/worker_graceful_retire.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/graceful_retire"
OUT="$(mktemp -d)"
PASS=0
FAIL=0
NAME=""
BASE=""

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "graceful_retire_$$" "graceful_retire_cap_$$" >/dev/null 2>&1
	rm -rf "$OUT"
}
trap cleanup EXIT

start() {
	# start <container> [docker run args...]
	NAME="$1"
	shift
	docker rm -f "$NAME" >/dev/null 2>&1
	docker run -d --name "$NAME" -p 127.0.0.1::80 \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE=/var/www/html/graceful_retire/worker.php \
		-e PHP_WORKERS=1 -e ASYNC_WORKERS=1 -e RUNTIME_HOOKS=1 \
		-e QUEUE_WAIT_TIMEOUT_MS=10000 -e LOG_LEVEL=info \
		-v "$FIX:/var/www/html/graceful_retire:ro" \
		"$@" "$IMAGE" >/dev/null || return 1
	BASE="http://$(docker port "$NAME" 80/tcp | head -1)"
	for _ in $(seq 1 50); do
		curl -sf -o /dev/null "$BASE/?do=who" && return 0
		sleep 0.2
	done
	return 1
}

# fire <label> <query>: one request in the background; its body, status and
# time go to files named after the label.
fire() {
	curl -s -o "$OUT/$1.body" -w '%{http_code} %{time_total}' --max-time 8 \
		"$BASE/?$2" >"$OUT/$1.meta" 2>/dev/null &
}
code()    { cut -d' ' -f1 "$OUT/$1.meta"; }
elapsed() { cut -d' ' -f2 "$OUT/$1.meta"; }
worker()  { sed -n 's/^worker: //p' "$OUT/$1.body"; }
body()    { tr '\n' '|' <"$OUT/$1.body"; }

echo "── one worker, no memory cap"
start "graceful_retire_$$" || { bad "container started"; exit 1; }

# An open stream does not end on its own, so the recycle ends it at once rather
# than at the end of the second.
fire stream 'do=stream&ms=5000'
sleep 0.3
fire exit1 'do=exit'
wait
if awk -v t="$(elapsed stream)" 'BEGIN { exit !(t < 0.9) }' && ! grep -q 'stream done' "$OUT/stream.body"; then
	ok "an open stream is ended at once ($(elapsed stream)s)"
else
	bad "an open stream is ended at once (took $(elapsed stream)s: $(body stream | cut -c1-120))"
fi

# A request parked when its worker is asked to exit finishes on that worker,
# and one that arrives meanwhile waits for the replacement.
fire parked 'do=park&ms=600'
sleep 0.1
fire exit2 'do=exit'
sleep 0.1
fire after 'do=who'
wait
if [ "$(code parked)" = 200 ] && grep -q '^park done, exit scheduled, scheduled yes$' "$OUT/parked.body"; then
	ok "a parked request finishes after scheduleExit() ($(elapsed parked)s)"
else
	bad "a parked request finishes after scheduleExit() (got $(code parked): $(body parked))"
fi
if [ -n "$(worker after)" ] && [ "$(worker after)" != "$(worker parked)" ]; then
	ok "a request arriving meanwhile is served by the replacement"
else
	bad "a request arriving meanwhile is served by the replacement (after: $(worker after), parked: $(worker parked))"
fi

# An exit scheduled by a request taken in the same turn as the next one keeps
# that next one off the worker too.
fire parked2 'do=park&ms=800'
sleep 0.1
fire spin 'do=spin&ms=200'
sleep 0.05
fire exit4 'do=exit'
sleep 0.05
fire queued 'do=who'
wait
if [ -n "$(worker queued)" ] && [ "$(worker queued)" != "$(worker parked2)" ]; then
	ok "a request queued behind the one that scheduled the exit goes to the replacement"
else
	bad "a request queued behind the one that scheduled the exit goes to the replacement (queued: $(worker queued), parked: $(worker parked2))"
fi

# A retire the runtime schedules because the thread's state is broken is taken
# at once: what is parked is ended, not run on that state.
fire victim 'do=park&ms=800'
sleep 0.1
fire broken 'do=broken'
wait
if [ "$(code victim)" = 503 ] && awk -v t="$(elapsed victim)" 'BEGIN { exit !(t < 0.6) }'; then
	ok "a runtime retire ends what is parked at once ($(elapsed victim)s)"
else
	bad "a runtime retire ends what is parked at once (got $(code victim) after $(elapsed victim)s)"
fi

# A request still parked a second later is ended as before.
fire long 'do=park&ms=3000'
sleep 0.1
fire exit3 'do=exit'
wait
if [ "$(code long)" = 503 ] && awk -v t="$(elapsed long)" 'BEGIN { exit !(t >= 0.9 && t < 2.5) }'; then
	ok "a request parked past the second is ended at it ($(elapsed long)s)"
else
	bad "a request parked past the second is ended at it (got $(code long) after $(elapsed long)s)"
fi

# The request that ran out of memory holds more than memory_limit until it ends,
# through a shutdown function that sleeps. The probe runs after it, not on that
# heap.
fire oom 'do=closure_hold'
sleep 0.3
fire neighbour 'do=probe'
wait
if [ "$(code neighbour)" = 200 ] && grep -q 'probe ok' "$OUT/neighbour.body"; then
	ok "a request is not run while one that ran out of memory still holds the heap past the limit"
else
	bad "a request is not run while one that ran out of memory still holds the heap past the limit (got $(code neighbour): $(body neighbour | cut -c1-160))"
fi

# Where the memory went with the frames the error unwound, the request that ran
# out of it parks as any other, and the next request runs meanwhile.
fire plain 'do=oom_plain'
sleep 0.3
fire beside 'do=who'
wait
if [ "$(code beside)" = 200 ] && awk -v b="$(elapsed beside)" 'BEGIN { exit !(b < 0.4) }'; then
	ok "a request that ran out of memory still parks once the limit is back ($(elapsed beside)s)"
else
	bad "a request that ran out of memory still parks once the limit is back (got $(code beside) after $(elapsed beside)s)"
fi
fire reset 'do=who'
wait

# Worker state grown past memory_limit while another request is parked: the
# worker stops taking requests and is replaced once the parked one is done.
fire busy 'do=park&ms=800'
sleep 0.1
fire hold 'do=hold'
sleep 0.2
fire probe 'do=probe'
wait
if [ "$(code probe)" = 200 ] && [ "$(worker probe)" != "$(worker busy)" ]; then
	ok "a worker over memory_limit with a request in flight is replaced before the next request"
else
	bad "a worker over memory_limit with a request in flight is replaced before the next request (probe $(code probe): $(body probe | cut -c1-160))"
fi
if [ "$(code busy)" = 200 ]; then
	ok "and the request in flight finishes"
else
	bad "and the request in flight finishes (got $(code busy): $(body busy))"
fi

# And where what is in flight outlasts the second, it is ended then, rather
# than the worker taking nothing for as long as it lasts.
fire busy2 'do=park&ms=3000'
sleep 0.1
fire hold2 'do=hold'
sleep 0.2
fire probe2 'do=probe'
wait
if [ "$(code probe2)" = 200 ] && awk -v t="$(elapsed probe2)" 'BEGIN { exit !(t < 2) }'; then
	ok "a worker over memory_limit ends what outlasts the second and is replaced ($(elapsed probe2)s)"
else
	bad "a worker over memory_limit ends what outlasts the second and is replaced (probe $(code probe2) after $(elapsed probe2)s)"
fi
fire reset2 'do=who'
wait

# A request that runs out of memory where the worker took it in the same turn
# as the next one: the next one is not taken. The parked request keeps the
# scheduler turning, and the spin queues both behind it.
fire keep 'do=park&ms=800'
sleep 0.1
fire spin2 'do=spin&ms=300'
sleep 0.05
fire hold3 'do=hold'
sleep 0.05
fire probe3 'do=probe'
wait
if [ "$(code probe3)" = 200 ] && [ "$(worker probe3)" != "$(worker keep)" ]; then
	ok "a request queued behind one that ran out of memory goes to the replacement"
else
	bad "a request queued behind one that ran out of memory goes to the replacement (probe $(code probe3): $(body probe3))"
fi
fire reset3 'do=who'
wait

# The same on the async thread.
fire async 'do=async'
wait
before=$(sed -n 's/^before: //p' "$OUT/async.body")
if grep -q '^probe: probe ok on ' "$OUT/async.body" && ! grep -q "^probe: probe ok on $before\$" "$OUT/async.body"; then
	ok "an async thread over memory_limit is replaced before its next task"
else
	bad "an async thread over memory_limit is replaced before its next task ($(body async))"
fi
if grep -q "^long: long done on $before\$" "$OUT/async.body"; then
	ok "and the task in flight on it finishes"
else
	bad "and the task in flight on it finishes ($(body async))"
fi

# The thread takes tasks again a second later: a task in flight may be waiting
# on one only this thread can take.
fire nested 'do=async_nested'
wait
if grep -q '^outer: outer done after inner done$' "$OUT/nested.body" && awk -v t="$(elapsed nested)" 'BEGIN { exit !(t < 3) }'; then
	ok "a task waiting on one queued behind the stop gets it a second later ($(elapsed nested)s)"
else
	bad "a task waiting on one queued behind the stop gets it a second later (got $(code nested) after $(elapsed nested)s: $(body nested))"
fi

echo "── one worker, WORKER_MAX_MEMORY_MIB=48"
start "graceful_retire_cap_$$" -e WORKER_MAX_MEMORY_MIB=48 || { bad "container started"; exit 1; }
fire capped 'do=park&ms=600'
sleep 0.1
fire stash 'do=stash&mb=64&ms=300'
sleep 0.1
fire next 'do=who'
wait
if [ "$(code capped)" = 200 ] && grep -q '^park done, exit max_memory, scheduled yes$' "$OUT/capped.body"; then
	ok "a parked request finishes when the worker passes WORKER_MAX_MEMORY_MIB"
else
	bad "a parked request finishes when the worker passes WORKER_MAX_MEMORY_MIB (got $(code capped): $(body capped))"
fi
if [ -n "$(worker next)" ] && [ "$(worker next)" != "$(worker capped)" ]; then
	ok "and a request arriving meanwhile is served by the replacement"
else
	bad "and a request arriving meanwhile is served by the replacement (next: $(worker next), capped: $(worker capped))"
fi
if docker logs "$NAME" 2>&1 | grep -F 'Worker mode thread recycled' | grep -qF '"reason":"max_memory"'; then
	ok "and the worker leaves with reason max_memory"
else
	bad "and the worker leaves with reason max_memory"
fi

# Memory the worker gives back below the cap while it retires does not have it
# take requests again.
fire unstash 'do=park_unstash&ms=300'
sleep 0.1
fire stash2 'do=stash&mb=64'
sleep 0.4
fire next2 'do=who'
wait
if [ "$(code unstash)" = 200 ] && grep -q '^unstashed, exit max_memory$' "$OUT/unstash.body" \
	&& [ -n "$(worker next2)" ] && [ "$(worker next2)" != "$(worker unstash)" ]; then
	ok "a worker back under WORKER_MAX_MEMORY_MIB while it retires still takes no request"
else
	bad "a worker back under WORKER_MAX_MEMORY_MIB while it retires still takes no request (unstash $(code unstash): $(body unstash); next: $(worker next2))"
fi

echo
echo "worker_graceful_retire: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
