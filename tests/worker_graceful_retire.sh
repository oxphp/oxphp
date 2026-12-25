#!/usr/bin/env bash
#
# Integration test for a Worker-mode recycle with requests still in flight on
# the worker. A recycle the application asks for (Worker::scheduleExit()), one
# for WORKER_MAX_MEMORY_MIB, and one for memory_limit that cannot be put back in
# force stop the worker taking requests and give those it has in flight up to
# 250 ms to finish; an open stream is ended at once. An async pool thread that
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
# QUEUE_WAIT_TIMEOUT_MS for the next container; empty leaves the server default.
QWAIT=10000

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "graceful_retire_$$" "graceful_retire_cap_$$" "graceful_retire_budget_$$" >/dev/null 2>&1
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
		${QWAIT:+-e QUEUE_WAIT_TIMEOUT_MS=$QWAIT} -e LOG_LEVEL=info \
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
# than at the end of the grace.
fire stream 'do=stream&ms=5000'
sleep 0.3
fire exit1 'do=exit'
wait
if awk -v t="$(elapsed stream)" 'BEGIN { exit !(t < 0.45) }' && ! grep -q 'stream done' "$OUT/stream.body"; then
	ok "an open stream is ended at once ($(elapsed stream)s)"
else
	bad "an open stream is ended at once (took $(elapsed stream)s: $(body stream | cut -c1-120))"
fi

# A request parked when its worker is asked to exit finishes on that worker,
# and one that arrives meanwhile waits for the replacement.
fire parked 'do=park_until&key=exit&ms=3000'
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
fire parked2 'do=park_until&key=exit&ms=3000'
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
if [ "$(code victim)" = 503 ] && awk -v t="$(elapsed victim)" 'BEGIN { exit !(t < 0.25) }'; then
	ok "a runtime retire ends what is parked at once ($(elapsed victim)s)"
else
	bad "a runtime retire ends what is parked at once (got $(code victim) after $(elapsed victim)s)"
fi

# A request still parked when the grace is up is ended as before.
fire long 'do=park&ms=3000'
sleep 0.1
fire exit3 'do=exit'
wait
if [ "$(code long)" = 503 ] && awk -v t="$(elapsed long)" 'BEGIN { exit !(t >= 0.3 && t < 1) }'; then
	ok "a request parked past the grace is ended at its end ($(elapsed long)s)"
else
	bad "a request parked past the grace is ended at its end (got $(code long) after $(elapsed long)s)"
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
# out of it parks as any other, and the next request runs meanwhile. Sent once
# the error is in the log, so that it lands in the shutdown function's sleep
# however long the run up to the limit took.
ooms=$(docker logs "$NAME" 2>&1 | grep -c 'Allowed memory size')
fire plain 'do=oom_plain'
for _ in $(seq 1 100); do
	[ "$(docker logs "$NAME" 2>&1 | grep -c 'Allowed memory size')" -gt "$ooms" ] && break
	sleep 0.02
done
fire beside 'do=who'
wait
if [ "$(code beside)" = 200 ] && awk -v b="$(elapsed beside)" 'BEGIN { exit !(b < 0.3) }'; then
	ok "a request that ran out of memory still parks once the limit is back ($(elapsed beside)s)"
else
	bad "a request that ran out of memory still parks once the limit is back (got $(code beside) after $(elapsed beside)s)"
fi
fire reset 'do=who'
wait

# Worker state grown past memory_limit while another request is parked: the
# worker stops taking requests and is replaced once the parked one is done.
fire busy 'do=park_until&key=hold&ms=3000'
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

# And where what is in flight outlasts the grace, it is ended then, rather
# than the worker taking nothing for as long as it lasts.
fire busy2 'do=park&ms=3000'
sleep 0.1
fire hold2 'do=hold'
sleep 0.2
fire probe2 'do=probe'
wait
if [ "$(code probe2)" = 200 ] && awk -v t="$(elapsed probe2)" 'BEGIN { exit !(t < 2) }'; then
	ok "a worker over memory_limit ends what outlasts the grace and is replaced ($(elapsed probe2)s)"
else
	bad "a worker over memory_limit ends what outlasts the grace and is replaced (probe $(code probe2) after $(elapsed probe2)s)"
fi
fire reset2 'do=who'
wait

# A request that runs out of memory where the worker took it in the same turn
# as the next one: the next one is not taken. The parked request keeps the
# scheduler turning, and the spin queues both behind it.
fire keep 'do=park_until&key=hold&ms=3000'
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

# Where what kept the heap past memory_limit is let go of while the grace runs,
# the limit is tried again at its end, and the worker stays.
fire freer 'do=free_hold&ms=500'
sleep 0.1
fire hold4 'do=hold'
wait
fire after4 'do=who'
wait
if [ "$(code freer)" = 200 ] && [ -n "$(worker after4)" ] && [ "$(worker after4)" = "$(worker freer)" ]; then
	ok "a worker whose memory goes back under memory_limit during the grace is kept"
else
	bad "a worker whose memory goes back under memory_limit during the grace is kept (freer $(code freer): $(body freer | cut -c1-120); after: $(worker after4))"
fi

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

# A task that runs out of memory in its closure's own static variable leaves
# nothing past the limit once the closure is let go of: the thread stays.
sleep 0.3
fire statics 'do=async_static'
wait
sb=$(sed -n 's/^before: //p' "$OUT/statics.body")
if [ -n "$sb" ] && grep -q "^after: probe ok on $sb\$" "$OUT/statics.body"; then
	ok "an async thread whose task ran out of memory in its closure's static variable is kept"
else
	bad "an async thread whose task ran out of memory in its closure's static variable is kept ($(body statics))"
fi

echo "── one worker, WORKER_MAX_MEMORY_MIB=48"
start "graceful_retire_cap_$$" -e WORKER_MAX_MEMORY_MIB=48 || { bad "container started"; exit 1; }
fire capped 'do=park_until&key=stash&ms=3000'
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
fire unstash 'do=park_unstash&ms=1000'
sleep 0.1
fire stash2 'do=stash&mb=64'
sleep 0.18
fire next2 'do=who'
wait
if docker logs "$NAME" 2>&1 | grep -qF 'graceful-retire unstashed, exit max_memory' \
	&& [ -n "$(worker next2)" ] && [ "$(worker next2)" != "$(worker stash2)" ]; then
	ok "a worker back under WORKER_MAX_MEMORY_MIB while it retires still takes no request"
else
	bad "a worker back under WORKER_MAX_MEMORY_MIB while it retires still takes no request (unstash $(code unstash); next: $(worker next2), stashed on: $(worker stash2))"
fi

# A request the recycle ends still reads the exit as scheduled in its shutdown
# functions, which run once the loop has left.
fire capcut 'do=park_report&ms=3000'
sleep 0.1
fire stash3 'do=stash&mb=64'
wait
if [ "$(code capcut)" = 503 ] \
	&& docker logs "$NAME" 2>&1 | grep -qF 'graceful-retire shutdown: scheduled yes, exit max_memory'; then
	ok "isExitScheduled() stays true for a request the WORKER_MAX_MEMORY_MIB recycle ends"
else
	bad "isExitScheduled() stays true for a request the WORKER_MAX_MEMORY_MIB recycle ends (got $(code capcut); $(docker logs "$NAME" 2>&1 | grep -o 'graceful-retire shutdown: [^"]*' | tail -1))"
fi

echo "── one worker, QUEUE_WAIT_TIMEOUT_MS at its default, a 200 ms bootstrap"
QWAIT=""
start "graceful_retire_budget_$$" -e GRACEFUL_BOOT_MS=200 || { bad "container started"; exit 1; }
# With no other worker, what arrives behind a recycle waits out the grace and
# the replacement's bootstrap in the queue, on its wait budget.
fire blong 'do=park&ms=3000'
sleep 0.1
fire bexit 'do=exit'
sleep 0.05
for i in 1 2 3 4 5; do
	fire "q$i" 'do=who'
done
wait
served=0
codes=""
for i in 1 2 3 4 5; do
	codes="$codes $(code "q$i")"
	[ "$(code "q$i")" = 200 ] && served=$((served + 1))
done
if [ "$served" = 5 ] && [ "$(code blong)" = 503 ]; then
	ok "requests queued behind a recycle on a pool of one are served within the default wait budget"
else
	bad "requests queued behind a recycle on a pool of one are served within the default wait budget (queued:$codes; parked $(code blong))"
fi

echo
echo "worker_graceful_retire: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
