#!/usr/bin/env bash
#
# Integration test for graceful drain on SIGTERM (worker mode, PHP_WORKERS=1
# so every request multiplexes onto one PHP worker).
#
# Scenario A (soft drain): long-lived streams in every suspend shape — SLEEP
# multiplexed twice, AWAIT, empty-flush, try/catch — are cancelled promptly
# and uncatchably, INCLUDING the first stream (fast-path fiber), while an
# ordinary in-flight request is left alone to finish with its full response,
# a request that finished its response via oxphp_finish_request() keeps its
# background work, and the sweep kills must not trip the worker's
# consecutive-error breaker. The clients of the cancelled streams are told
# their transfer was cut short (curl exit 18 over HTTP/1.1, 92 for the one over
# HTTP/2); the stream that finished its response ends as a complete one. The
# container must exit well before DRAIN_TIMEOUT_SECONDS.
#
# Scenario B (hard cancel): a CPU-bound request that never suspends or
# flushes survives the soft phase and is killed by the broadcast vm_interrupt
# kick once the drain deadline passes; a cooperatively suspended request is
# killed by the deadline sweep.
#
# Scenario C (flush-path kills): streams that flush in a tight loop and never
# suspend are unreachable to the sweep — only the stream-flush path's
# self-cancel ends them. Three in a row must not trip the worker's
# consecutive-error breaker, or the worker error-exits mid-drain and takes the
# ordinary in-flight request down with it.
#
# Scenario F (cleanup of an abandoned stream): a stream whose client left is
# ended at its next write, and its shutdown function then runs past the drain
# window. Having been unwound once does not exempt it: the deadline ends it.
#
# Scenario G (no retire for a leak during a drain): a stream that holds more
# than a worker may grow by before a request ended inside an internal function is
# taken to have left something behind is ended by the soft sweep, in the worker's
# own sleep. The worker must not read that as a leak and retire itself, which
# the pool's monitor would answer by booting a replacement until the shutdown
# itself begins. That the replacement comes up is not asserted: the container is
# gone within a second of the stream's end, before the monitor's next tick.
#
# Scenario H (a drained stream's cleanup parks): the soft sweep ends a stream,
# and its shutdown function then sleeps twice and awaits a promise. Ending the
# stream is all the drain does to it before its deadline: the cleanup runs to
# its end, the next shutdown function runs, and the drain's error is raised
# once.
#
# Scenario I (no idle eviction during a drain): two workers, one serving an
# ordinary request the drain waits for, the other holding a Shared\Pool slot
# whose $destroy ends in a fatal error. The slot goes stale while the drain is
# under way and its worker is woken for it, but must not run the eviction: the
# fatal error would retire the worker, and the monitor would boot a replacement
# in the middle of the shutdown, as in Scenario G.
#
# Scenario J (idle Shared\Pool slots at stop): two workers each leave a slot
# of a named pool idle, then the server stops. The registry is drained on the
# main thread while the workers are still up, and their slots live in their
# heaps: the drain must leave them alone, and the server must exit with status
# 0. J2 is the same with each worker making a pool of its own and calling
# $pool->evict() after oxphp_worker() returns, where $destroy runs for its
# own slots. In J3 the named pool is reached only inside the request handler,
# so the registry holds its last reference and the stop drops it on the main
# thread, with its callables in the heap of the worker that created it.
#
# Scenario K (a flush waiting for room): a stream's client, over HTTP/2, stops
# reading, so the stream waits inside a flush for room in its queue that never
# comes. The soft phase must end it there, in a worker (K, where an ordinary
# request on the same thread is served and waited for meanwhile) and in a
# classic process (K2). Its connection outlives it in both — what is queued for
# a client that reads nothing is never taken — so both reach the deadline, and
# what tells an ended wait from a stuck one is whether a request was still
# running at it.
#
# Scenario L (what runs after the drain ends a stream): the stream ends with
# the fatal error the drain raises, so its shutdown function runs and reads
# that error, while its finally block and the destructor of what its frame
# holds do not — with display_errors off, as in production. The destructor of
# an object a global holds runs in a worker (L), whose recovery clears the
# engine's flag once the request's frames are given back, and not in a
# classic process (L2). A stream the drain finds at a flush and that writes
# again before PHP next checks for an interrupt ends with the same error, in a
# worker (L3) and in a classic process (L4). So does one whose last statements
# are such writes, with no check before the script ends, and both of its
# shutdown functions run, in a worker (L6) and in a classic process (L7). One
# whose writes come from inside an internal function that never returns (L5)
# is ended at its next write, within the soft phase, rather than writing on
# until the process gives up on its thread.
#
# Scenario M (an await after the async pool has stopped): once oxphp_worker()
# returns, the worker awaits tasks still queued behind two that keep both async
# worker threads busy past the stop, so the pool never starts them. It awaits
# once the pool has stopped, with and without a timeout and through every await
# function: each must throw at once, without the timeout's timer — the runtime
# that drives it has shut down — and without waiting for an answer that never
# comes. An await of a task that answered before the stop still returns it.
#
# Scenario N (a request away from the worker's directory at the deadline): a
# request moves with chdir() and parks with no streaming, so only the deadline
# sweep ends it. The broadcast kick raises the interrupt on a worker that runs
# nothing, and the sweep resumes the request, which first puts the thread back
# in the request's directory. That move must leave the interrupt to the
# request: taken there instead, the drain's fatal error lands outside the
# request and retires the worker, and the request is ended in another
# directory.
#
# Scenario O (a stream finishing from an output buffer): a stream that ends
# its response with oxphp_finish_request() mid-drain while its last event is
# still in an output buffer under ob_implicit_flush(), so closing that buffer
# flushes the stream before the call has finished, ends as a complete one,
# with that event, and keeps its background work.
#
# Scenario P (a stream suspended inside oxphp_finish_request()): its output
# handler sleeps cooperatively while the call closes its buffer, across the
# SIGTERM. The soft sweep finds the request suspended inside the call and
# spares it, as it spares one past the call, so the stream ends as a complete
# one, with what the handler held.
#
# Scenario Q (no new connections during a drain): the listening socket closes
# as the drain begins, so a client that connects while a request is still being
# drained is refused at once rather than left unanswered for the rest of the
# drain, and the request finishes.
#
# Scenario R (a drain that begins with every connection permit in use): two
# requests hold MAX_CONNECTIONS and a third connection is waiting for a permit
# when the signal arrives, a fourth in the kernel's backlog. The drain must
# begin at once, not once a permit comes free, and the two requests still get
# its window; the third and the fourth connection end at once, the fourth reset.
#
# Scenario S (a blocking call at the drain deadline): a request is still inside
# a call nothing interrupts when the deadline passes. The process exits about
# three seconds after the deadline anyway, leaving the thread behind, saying so
# and exiting with status 1, in a worker (S) and in a classic process (S2). So
# it does when the call is in an async task a request awaited (S3), whose pool
# thread is left behind: without a crash from the waits still on that task,
# and with the PHP worker still stopped, so the code after oxphp_worker() and
# the worker script's shutdown function run.
#
# Scenario T (a connection that sent nothing): a client connects and sends
# nothing before the signal. The drain ends the connection, and that is not
# logged as a connection error.
#
# Scenario U (a worker that recycles during a drain): one of two workers is
# still running a request after which it recycles itself when the signal
# arrives. The pool must not boot a replacement for a server on its way out
# (U). With one worker and a request queued behind it (U2), the replacement is
# booted, since nothing else is left to serve the request.
#
# Scenario V (a timed out request that never stops writing): what a request
# writes once its time limit has ended it goes out, so a shutdown function that
# writes for ever from inside an internal function is held back by nothing but
# the deadline. There its next write ends it, and the client gets its answer.
#
# Scenario W (a task that outlasts the async pool's drain in its own output
# handler): PHP ends it as the pool thread's request ends, with the task's
# buffers in place, so that the handler is taken off the stack it stands on, and
# with its settings, which the handler's finally block reads.
#
# Scenario X (a request that waits again in every step of its end, as its worker
# goes): the worker resumes it a few times and then unwinds it where it waits,
# with the request's settings in place, as for the task in W.
#
# NOT wired into run_all.sh or CI (like tests/cli_run.sh) — run manually after
# touching the drain machinery (fiber sweep, cancel plumbing, drain latches).
#
# Usage: tests/graceful_drain.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/drain"
# Container names carry the PID so two runs on one Docker host (two checkouts,
# two sessions) do not remove each other's containers.
DRAIN_A="drain_a_$$"
DRAIN_B="drain_b_$$"
DRAIN_C="drain_c_$$"
DRAIN_D="drain_d_$$"
DRAIN_E="drain_e_$$"
DRAIN_F="drain_f_$$"
DRAIN_G="drain_g_$$"
DRAIN_H="drain_h_$$"
DRAIN_I="drain_i_$$"
DRAIN_J="drain_j_$$"
DRAIN_J2="drain_j2_$$"
DRAIN_J3="drain_j3_$$"
DRAIN_K="drain_k_$$"
DRAIN_K2="drain_k2_$$"
DRAIN_L="drain_l_$$"
DRAIN_L2="drain_l2_$$"
DRAIN_L3="drain_l3_$$"
DRAIN_L4="drain_l4_$$"
DRAIN_L6="drain_l6_$$"
DRAIN_L7="drain_l7_$$"
DRAIN_S3="drain_s3_$$"
DRAIN_L5="drain_l5_$$"
DRAIN_M="drain_m_$$"
DRAIN_N="drain_n_$$"
DRAIN_O="drain_o_$$"
DRAIN_P="drain_p_$$"
DRAIN_Q="drain_q_$$"
DRAIN_R="drain_r_$$"
DRAIN_S="drain_s_$$"
DRAIN_S2="drain_s2_$$"
DRAIN_T="drain_t_$$"
DRAIN_U="drain_u_$$"
DRAIN_U2="drain_u2_$$"
DRAIN_V="drain_v_$$"
DRAIN_W="drain_w_$$"
DRAIN_X="drain_x_$$"
# Ephemeral free port unless the caller pins one via PORT=.
PORT="${PORT:-$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')}"
PASS=0
FAIL=0
TMP="$(mktemp -d)"

ok()   { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad()  { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "$DRAIN_A" "$DRAIN_B" "$DRAIN_C" "$DRAIN_D" "$DRAIN_E" "$DRAIN_F" "$DRAIN_G" "$DRAIN_H" "$DRAIN_I" "$DRAIN_J" "$DRAIN_J2" "$DRAIN_J3" "$DRAIN_K" "$DRAIN_K2" "$DRAIN_L" "$DRAIN_L2" "$DRAIN_L3" "$DRAIN_L4" "$DRAIN_L5" "$DRAIN_L6" "$DRAIN_L7" "$DRAIN_S3" "$DRAIN_M" "$DRAIN_N" "$DRAIN_O" "$DRAIN_P" \
		"$DRAIN_Q" "$DRAIN_R" "$DRAIN_S" "$DRAIN_S2" "$DRAIN_T" "$DRAIN_U" "$DRAIN_U2" "$DRAIN_V" "$DRAIN_W" "$DRAIN_X" >/dev/null 2>&1
	rm -rf "$TMP"
}
trap cleanup EXIT

start_container() {
	# start_container <name> <drain_timeout_seconds> [log_level] [php_workers] [worker_file]
	#
	# EXTRA_ENV, when set, is passed on to `docker run` as it is (`-e NAME=value`).
	#
	# `QUEUE_WAIT_TIMEOUT_MS` is raised well past any drain window on purpose:
	# these scenarios park requests behind a handler that monopolises the
	# single worker for seconds, and at the default budget admission would
	# answer them 529 before the drain ever reached them. Admission is covered
	# by tests/overload_529.sh; here it has to stay out of the way.
	#
	# The value is a ceiling and the server may shorten the wait under it, so
	# "out of the way" is not unconditional: the shortening needs the pool to
	# be picking up requests whose clients have already left, and these
	# scenarios' clients wait for their answers. A drain scenario that starts
	# hanging up mid-request would need to check the budget rather than assume
	# it.
	docker run -d --name "$1" \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE="/var/www/html/${5:-worker_drain.php}" \
		-e DOCUMENT_ROOT=/var/www/html \
		-e PHP_WORKERS="${4:-1}" \
		-e ASYNC_WORKERS=2 \
		-e DRAIN_TIMEOUT_SECONDS="$2" \
		-e QUEUE_WAIT_TIMEOUT_MS=120000 \
		-e LOG_LEVEL="${3:-info}" \
		${EXTRA_ENV:-} \
		-p ${PORT}:80 \
		-v "$FIX:/var/www/html:ro" \
		"$IMAGE" >/dev/null || return 1
	for _ in $(seq 1 30); do
		curl -fsS "http://localhost:${PORT}/" >/dev/null 2>&1 && return 0
		sleep 1
	done
	return 1
}

wait_exit_seconds() {
	# wait_exit_seconds <name> <max> — echoes seconds until the container exits.
	local start
	start=$(date +%s)
	for _ in $(seq 1 "$2"); do
		docker ps --format '{{.Names}}' | grep -q "^$1\$" || break
		sleep 1
	done
	echo $(( $(date +%s) - start ))
}

echo "== graceful drain ($IMAGE) =="

# ── Scenario A: soft drain ───────────────────────────────────
if start_container "$DRAIN_A" 30; then
	ok "A: container up"
else
	bad "A: container failed to start"; docker logs "$DRAIN_A" 2>&1 | tail -5; exit 1
fi

# Warm-up request: completes and parks its fiber on the free list, so the
# first stream below reuses it (regression: stale request_cancel_ptr).
curl -fsS "http://localhost:${PORT}/" >/dev/null 2>&1

# First stream arrives on an idle worker → fast path (regression: fiber
# created there never captured its cancel cell and survived the drain).
curl -N -s --max-time 40 "http://localhost:${PORT}/sse"   > "$TMP/a1" 2>&1 &
A_PIDS="$!"
sleep 1
# The rest arrive while fibers are active → event-loop path.
curl -N -s --max-time 40 "http://localhost:${PORT}/sse"   > "$TMP/a2" 2>&1 &
A_PIDS="$A_PIDS $!"
curl -N -s --max-time 40 "http://localhost:${PORT}/await" > "$TMP/a3" 2>&1 &
A_PIDS="$A_PIDS $!"
curl -N -s --max-time 40 "http://localhost:${PORT}/empty" > "$TMP/a4" 2>&1 &
A_PIDS="$A_PIDS $!"
curl -N -s --max-time 40 "http://localhost:${PORT}/catch" > "$TMP/a5" 2>&1 &
A_PIDS="$A_PIDS $!"
# One over HTTP/2, where cutting a stream short resets it.
curl --http2-prior-knowledge -N -s --max-time 40 "http://localhost:${PORT}/sse" > "$TMP/a6" 2>&1 &
A_H2_PID=$!
sleep 2

# A stream that will FINISH its response (oxphp_finish_request) mid-drain and
# then do background work: the closing flush must not self-cancel it, and once
# finished the suspended fiber counts as ordinary — the soft sweep must spare
# it. Its native pre-finish sleep spans the SIGTERM below.
curl -N -s --max-time 30 "http://localhost:${PORT}/bg?ms=2500" > "$TMP/bg" 2>&1 &
BG_PID=$!
sleep 0.5

# Ordinary requests in flight at SIGTERM: must complete, not be cancelled —
# one blocked in a native sleep, one suspended cooperatively (no streaming;
# the soft sweep must spare it even though it is a suspended fiber).
curl -fsS --max-time 20 "http://localhost:${PORT}/short?ms=4000" > "$TMP/short" 2>&1 &
SHORT_PID=$!
curl -fsS --max-time 20 "http://localhost:${PORT}/pause?s=2"     > "$TMP/pause" 2>&1 &
PAUSE_PID=$!
sleep 1

docker kill -s TERM "$DRAIN_A" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_A" 25)

# Streams must be gone quickly — nowhere near the 30s drain timeout.
[ "$ELAPSED" -le 12 ] \
	&& ok "A: exited ${ELAPSED}s after SIGTERM (<=12s)" \
	|| bad "A: exit took ${ELAPSED}s"

wait "$SHORT_PID"
grep -q "short-done" "$TMP/short" \
	&& ok "A: in-flight short request finished with its response" \
	|| bad "A: short request lost (got: $(head -c 60 "$TMP/short"))"

wait "$PAUSE_PID"
grep -q "pause-done" "$TMP/pause" \
	&& ok "A: cooperatively suspended request survived the soft sweep" \
	|| bad "A: suspended non-streaming request was killed at t=0 (got: $(head -c 60 "$TMP/pause"))"

LOGS_A="$(docker logs "$DRAIN_A" 2>&1)"
CANCELLED=$(printf '%s' "$LOGS_A" | grep -c "Request cancelled (shutdown)")
[ "$CANCELLED" -ge 6 ] \
	&& ok "A: all 6 streams cancelled uncatchably ($CANCELLED)" \
	|| bad "A: only $CANCELLED/6 'Request cancelled (shutdown)' lines"

# The drain ends the streams before their scripts do, and their clients are
# told: HTTP/1.1 closes without the terminating chunk (curl exit 18), HTTP/2
# resets the stream (curl exit 92). The stream that finished its response
# itself ends as a complete one.
CUT=""
for pid in $A_PIDS; do
	wait "$pid"
	CUT="$CUT $?"
done
[ "$CUT" = " 18 18 18 18 18" ] \
	&& ok "A: every HTTP/1.1 stream was cut short" \
	|| bad "A: curl exit codes of the HTTP/1.1 streams:$CUT (want 18 each)"
wait "$A_H2_PID"
RC=$?
[ "$RC" = 92 ] \
	&& ok "A: the HTTP/2 stream was reset" \
	|| bad "A: curl exit code of the HTTP/2 stream: $RC (want 92)"
wait "$BG_PID"
RC=$?
[ "$RC" = 0 ] \
	&& ok "A: the stream that finished its response ended as a complete one" \
	|| bad "A: curl exit code of the finished stream: $RC (want 0)"

printf '%s' "$LOGS_A" | grep -q "bg-done" \
	&& ok "A: post-finish_request background work survived the drain" \
	|| bad "A: finished request's background work was cancelled ('bg-done' missing)"

printf '%s' "$LOGS_A" | grep -q "All connections drained" \
	&& ok "A: drained cleanly (no timeout)" \
	|| bad "A: 'All connections drained' missing"

printf '%s' "$LOGS_A" | grep -q "Drain timeout reached" \
	&& bad "A: drain hit its deadline — soft drain failed" \
	|| ok "A: deadline never reached"

# 5 sweep kills in a row must NOT trip the worker's consecutive-error breaker
# (exit_reason=3) — that would error-exit the worker mid-drain and destroy the
# still-live ordinary requests. Kills are administrative, not handler errors.
printf '%s' "$LOGS_A" | grep -Eq '"exit_reason":3|exit_reason=3|Dead workers detected' \
	&& bad "A: drain kills tripped the consecutive-error breaker (worker error-exit mid-drain)" \
	|| ok "A: no worker error-exit during the drain window"

docker rm -f "$DRAIN_A" >/dev/null 2>&1

# ── Scenario B: hard cancel at the deadline ──────────────────
if start_container "$DRAIN_B" 3; then
	ok "B: container up"
else
	bad "B: container failed to start"; exit 1
fi

# CPU-bound fiber (blocks the scheduler; only the vm_interrupt kick reaches
# it) plus a long cooperative sleep with no streaming (survives the soft
# phase; only the deadline sweep may end it).
curl -N -s --max-time 30 "http://localhost:${PORT}/spin"      > "$TMP/spin"  2>&1 &
sleep 0.5
curl -N -s --max-time 30 "http://localhost:${PORT}/pause?s=60" > "$TMP/hang" 2>&1 &
sleep 1

docker kill -s TERM "$DRAIN_B" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_B" 20)

# Deadline is 3s + 2s unwind beat; well under the CPU loop's natural end (never).
[ "$ELAPSED" -le 10 ] \
	&& ok "B: exited ${ELAPSED}s after SIGTERM (deadline kick worked)" \
	|| bad "B: exit took ${ELAPSED}s — CPU-bound request not cancelled"

LOGS_B="$(docker logs "$DRAIN_B" 2>&1)"
printf '%s' "$LOGS_B" | grep -q "Drain timeout reached, cancelling in-flight requests" \
	&& ok "B: hard-cancel phase entered" \
	|| bad "B: hard-cancel log line missing"

CANCELLED_B=$(printf '%s' "$LOGS_B" | grep -c "Request cancelled (shutdown)")
[ "$CANCELLED_B" -ge 2 ] \
	&& ok "B: CPU-bound + suspended stragglers cancelled at the deadline ($CANCELLED_B)" \
	|| bad "B: only $CANCELLED_B/2 deadline cancellations recorded"

printf '%s' "$LOGS_B" | grep -Eq '"exit_reason":3|exit_reason=3|Dead workers detected' \
	&& bad "B: deadline kills tripped the consecutive-error breaker" \
	|| ok "B: no worker error-exit during the drain window"

docker rm -f "$DRAIN_B" >/dev/null 2>&1

# ── Scenario C: flush-path kills don't trip the breaker ──────
if start_container "$DRAIN_C" 30; then
	ok "C: container up"
else
	bad "C: container failed to start"; exit 1
fi

# An ordinary suspended request keeps a fiber alive, so the worker stays on the
# event-loop path — the only path that syncs the scheduler's consecutive-error
# counter and can act on it. It must still be alive at the end.
curl -fsS --max-time 30 "http://localhost:${PORT}/pause?s=6" > "$TMP/c_pause" 2>&1 &
C_PAUSE_PID=$!
sleep 0.5

# Three tight-flush streams. The worker runs them one at a time (none ever
# suspends); the two behind the first wait in the request queue and are
# dispatched as each predecessor is killed — three flush-path kills in a row.
for i in 1 2 3; do
	curl -N -s --max-time 30 "http://localhost:${PORT}/tight" > "$TMP/c_tight$i" 2>&1 &
done
sleep 1

docker kill -s TERM "$DRAIN_C" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_C" 25)

[ "$ELAPSED" -le 12 ] \
	&& ok "C: exited ${ELAPSED}s after SIGTERM (<=12s)" \
	|| bad "C: exit took ${ELAPSED}s"

wait "$C_PAUSE_PID"
grep -q "pause-done" "$TMP/c_pause" \
	&& ok "C: ordinary request survived three flush-path kills" \
	|| bad "C: ordinary request lost — worker died mid-drain (got: $(head -c 60 "$TMP/c_pause"))"

LOGS_C="$(docker logs "$DRAIN_C" 2>&1)"
CANCELLED_C=$(printf '%s' "$LOGS_C" | grep -c "Request cancelled (shutdown)")
[ "$CANCELLED_C" -ge 3 ] \
	&& ok "C: all 3 tight-flush streams cancelled ($CANCELLED_C)" \
	|| bad "C: only $CANCELLED_C/3 tight-flush streams cancelled"

printf '%s' "$LOGS_C" | grep -Eq '"exit_reason":3|exit_reason=3|Dead workers detected' \
	&& bad "C: flush-path kills tripped the consecutive-error breaker" \
	|| ok "C: no worker error-exit during the drain window"

printf '%s' "$LOGS_C" | grep -q "Drain timeout reached" \
	&& bad "C: drain hit its deadline — flush-path cancel failed" \
	|| ok "C: deadline never reached"

docker rm -f "$DRAIN_C" >/dev/null 2>&1

# ── Scenario D: post-finish_request work is deadline-bounded ─
# A request that finishes its response and then works longer than the drain
# window. Its connection is already gone by SIGTERM, so a drain that watches
# only connections sees nothing to wait for: it never enters, never reaches its
# deadline branch, and the work is cut short when the workers are torn down.
# Measured on a build without the in-flight gate: the process was gone one
# second after SIGTERM with the work unfinished. The work must instead get the
# window and be interrupted at the deadline.
if start_container "$DRAIN_D" 5; then
	ok "D: container up"
else
	bad "D: container failed to start"; docker logs "$DRAIN_D" 2>&1 | tail -5; exit 1
fi

# Ordinary response finished early, then 30s of background work — six times the
# 5s drain window. `Connection: close` so the socket is gone once the response
# lands: by SIGTERM the live connection count is already zero and only the
# worker's in-flight counter still reports the work.
curl -sS -H 'Connection: close' --max-time 10 \
	"http://localhost:${PORT}/bgplain?post=30" > "$TMP/d_bg" 2>&1 &
sleep 2 # response delivered, connection gone, background work still running

docker kill -s TERM "$DRAIN_D" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_D" 45)

# Deadline 5s + 2s unwind beat. Anything near 30s means the drain never applied
# its deadline and the executor's join waited for the work to end on its own.
[ "$ELAPSED" -le 12 ] \
	&& ok "D: exited ${ELAPSED}s after SIGTERM (post-finish work bounded)" \
	|| bad "D: exit took ${ELAPSED}s — background work ran past the deadline unbounded"

LOGS_D="$(docker logs "$DRAIN_D" 2>&1)"
printf '%s' "$LOGS_D" | grep -q "Draining in-flight connections" \
	&& ok "D: drain entered with no live connections, work still in flight" \
	|| bad "D: drain skipped entirely — zero connections read as nothing to drain"

printf '%s' "$LOGS_D" | grep -q "Drain timeout reached, cancelling in-flight requests" \
	&& ok "D: deadline reached while background work was in flight" \
	|| bad "D: deadline branch never ran"

printf '%s' "$LOGS_D" | grep -q "bgplain-done" \
	&& bad "D: background work ran to completion despite the deadline" \
	|| ok "D: background work interrupted at the deadline"

docker rm -f "$DRAIN_D" >/dev/null 2>&1

# ── Scenario E: post-finish_request work is granted the window ─
# The other half of D's contract. Work that fits inside the drain window must
# be allowed to finish: a drain that skips itself because no connection is
# live truncates the work at SIGTERM instead of giving it the window the
# early-response docs promise. Bounded (D) and granted (E) are different
# claims — work killed on the spot satisfies the first and violates the second.
if start_container "$DRAIN_E" 10; then
	ok "E: container up"
else
	bad "E: container failed to start"; docker logs "$DRAIN_E" 2>&1 | tail -5; exit 1
fi

curl -sS -H 'Connection: close' --max-time 10 \
	"http://localhost:${PORT}/bgplain?post=6" > "$TMP/e_bg" 2>&1 &
sleep 2 # response delivered, connection gone, 6s of work left in a 10s window

docker kill -s TERM "$DRAIN_E" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_E" 25)

LOGS_E="$(docker logs "$DRAIN_E" 2>&1)"
printf '%s' "$LOGS_E" | grep -q "bgplain-done" \
	&& ok "E: background work finished inside the drain window" \
	|| bad "E: background work truncated at SIGTERM — it never got the window"

[ "$ELAPSED" -le 12 ] \
	&& ok "E: exited ${ELAPSED}s after SIGTERM" \
	|| bad "E: exit took ${ELAPSED}s"

printf '%s' "$LOGS_E" | grep -q "Drain timeout reached" \
	&& bad "E: deadline reached — work that fits the window was cut off" \
	|| ok "E: deadline never reached, drain ended on completion"

docker rm -f "$DRAIN_E" >/dev/null 2>&1

# ── Scenario F: the deadline ends an abandoned stream's cleanup ─
# The write after the client left unwinds the request and marks it as unwound,
# so later interrupts leave its shutdown function alone. The drain deadline's
# kick is the exception: without it the 60s cleanup lasts until the forced exit,
# and the cell's CLIENT_ABORT never becomes the cancellation the hard phase is
# there to deliver.
if start_container "$DRAIN_F" 3; then
	ok "F: container up"
else
	bad "F: container failed to start"; docker logs "$DRAIN_F" 2>&1 | tail -5; exit 1
fi

curl -N -s --max-time 1 "http://localhost:${PORT}/abandon" > /dev/null 2>&1

# The premise: the request was unwound at a write and its cleanup is running.
for _ in $(seq 1 10); do
	docker logs "$DRAIN_F" 2>&1 | grep -q "abandon-cleanup-start" && break
	sleep 1
done
docker logs "$DRAIN_F" 2>&1 | grep -q "abandon-cleanup-start" \
	&& ok "F: client left, the write unwound the stream, its cleanup is running" \
	|| bad "F: the abandoned stream's shutdown function never started"

docker kill -s TERM "$DRAIN_F" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_F" 20)

LOGS_F="$(docker logs "$DRAIN_F" 2>&1)"
# The cancellation itself is logged at debug level, so read what the drain
# saw: the request leaving (the drain completes) rather than the process
# giving up on it two seconds later.
printf '%s' "$LOGS_F" | grep -q "Drain timeout reached" \
	&& ok "F: deadline reached with the cleanup still running" \
	|| bad "F: deadline never reached — the premise did not hold"

printf '%s' "$LOGS_F" | grep -q "All connections drained" \
	&& ! printf '%s' "$LOGS_F" | grep -q "Forcing shutdown" \
	&& ok "F: the deadline ended the cleanup (exited ${ELAPSED}s after SIGTERM)" \
	|| bad "F: the cleanup outlived the deadline — it lasted until the forced shutdown"

printf '%s' "$LOGS_F" | grep -q "abandon-cleanup-done" \
	&& bad "F: the 60s cleanup ran to its end" \
	|| ok "F: the cleanup did not run to its end"

docker rm -f "$DRAIN_F" >/dev/null 2>&1

# ── Scenario G: a drain is not a reason to retire ────────────
# The stream keeps 6 MiB and is then ended by the soft sweep inside the worker's
# own sleep, so the walk after it passes through an internal frame and the heap
# is more than the threshold past where it was. Neither is a leak: the sweep ends
# the request on purpose, and the process is about to go.
if start_container "$DRAIN_G" 30; then
	ok "G: container up"
else
	bad "G: container failed to start"; docker logs "$DRAIN_G" 2>&1 | tail -5; exit 1
fi

# A request that has come and gone, so that what follows is judged: the first
# stretch a worker is busy for never is.
curl -fsS "http://localhost:${PORT}/" >/dev/null 2>&1

curl -N -s --max-time 40 "http://localhost:${PORT}/retain" > "$TMP/g1" 2>&1 &
for _ in $(seq 1 10); do
	grep -q "tick 0" "$TMP/g1" 2>/dev/null && break
	sleep 0.5
done
grep -q "tick 0" "$TMP/g1" \
	&& ok "G: the stream is running and holds its memory" \
	|| bad "G: the stream never started"
sleep 1

docker kill -s TERM "$DRAIN_G" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_G" 25)

LOGS_G="$(docker logs "$DRAIN_G" 2>&1)"
# The premise: the drain, and not something else, ended the stream.
printf '%s' "$LOGS_G" | grep -q "Request cancelled (shutdown)" \
	&& ok "G: the drain ended the stream" \
	|| bad "G: the stream was not ended by the drain"

printf '%s' "$LOGS_G" | grep -q "retiring: the heap grew" \
	&& bad "G: the worker retired itself for what the drain did to the stream" \
	|| ok "G: the worker did not retire itself during the drain"

[ "$ELAPSED" -le 12 ] \
	&& ok "G: exited ${ELAPSED}s after SIGTERM (<=12s)" \
	|| bad "G: exit took ${ELAPSED}s"

docker rm -f "$DRAIN_G" >/dev/null 2>&1

# ── Scenario H: a drained stream's cleanup parks ────────────
if start_container "$DRAIN_H" 30; then
	ok "H: container up"
else
	bad "H: container failed to start"; docker logs "$DRAIN_H" 2>&1 | tail -5; exit 1
fi

curl -N -s --max-time 40 "http://localhost:${PORT}/awaitcleanup" > "$TMP/h1" 2>&1 &
for _ in $(seq 1 10); do
	grep -q "tick 0" "$TMP/h1" 2>/dev/null && break
	sleep 0.5
done
grep -q "tick 0" "$TMP/h1" \
	&& ok "H: the stream is running" \
	|| bad "H: the stream never started"
sleep 1

docker kill -s TERM "$DRAIN_H" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_H" 25)

LOGS_H="$(docker logs "$DRAIN_H" 2>&1)"
printf '%s' "$LOGS_H" | grep -q "awaitcleanup-start" \
	&& ok "H: the drain ended the stream and its shutdown function ran" \
	|| bad "H: its shutdown function never ran"

printf '%s' "$LOGS_H" | grep -q "awaitcleanup-done settled" \
	&& ok "H: the shutdown function slept twice and took what it awaited" \
	|| bad "H: the drain ended the shutdown function too"

printf '%s' "$LOGS_H" | grep -q "awaitcleanup-second" \
	&& ok "H: the next shutdown function ran" \
	|| bad "H: the next shutdown function did not run"

CANCELLED_H=$(printf '%s' "$LOGS_H" | grep -c "Request cancelled (shutdown)")
[ "$CANCELLED_H" = 1 ] \
	&& ok "H: the drain's error was raised once" \
	|| bad "H: the drain's error was raised $CANCELLED_H times"

printf '%s' "$LOGS_H" | grep -q "Drain timeout reached" \
	&& bad "H: the drain reached its deadline" \
	|| ok "H: the drain ended before its deadline"

STATUS_H=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_H" 2>/dev/null)
[ "$STATUS_H" = "0" ] \
	&& ok "H: exited with status 0, ${ELAPSED}s after SIGTERM" \
	|| bad "H: exit status $STATUS_H"

docker rm -f "$DRAIN_H" >/dev/null 2>&1

# ── Scenario I: no idle eviction during a drain ──────────────
# The native sleep holds one worker, so the slot is parked on the other, which
# then waits. The slot goes stale a second later, with the drain under way and
# waiting for the sleep.
if start_container "$DRAIN_I" 30 info 2; then
	ok "I: container up"
else
	bad "I: container failed to start"; docker logs "$DRAIN_I" 2>&1 | tail -5; exit 1
fi

curl -fsS --max-time 20 "http://localhost:${PORT}/short?ms=5000" > "$TMP/i_short" 2>&1 &
sleep 0.5
curl -fsS --max-time 5 "http://localhost:${PORT}/poolfatal" > "$TMP/i_pool" 2>&1
grep -q "pool-parked" "$TMP/i_pool" \
	&& ok "I: the other worker parked the slot" \
	|| bad "I: the slot was not parked"

docker kill -s TERM "$DRAIN_I" >/dev/null
ELAPSED=$(wait_exit_seconds "$DRAIN_I" 25)

LOGS_I="$(docker logs "$DRAIN_I" 2>&1)"
# The premise: the drain lasted past the slot's idle timeout.
grep -q "short-done" "$TMP/i_short" \
	&& ok "I: the drain waited for the ordinary request, past the slot's idle timeout" \
	|| bad "I: the ordinary request did not finish"

printf '%s' "$LOGS_I" | grep -q "drain-idle-fatal: destroy ran" \
	&& bad "I: the idle worker ran the eviction during the drain" \
	|| ok "I: the idle worker did not run the eviction during the drain"

printf '%s' "$LOGS_I" | grep -q "made while the worker had no request in flight" \
	&& bad "I: the worker retired itself during the drain" \
	|| ok "I: the worker did not retire itself during the drain"

[ "$ELAPSED" -le 12 ] \
	&& ok "I: exited ${ELAPSED}s after SIGTERM (<=12s)" \
	|| bad "I: exit took ${ELAPSED}s"

docker rm -f "$DRAIN_I" >/dev/null 2>&1

# ── Scenario J: idle Shared\Pool slots at stop ───────────────
# Each request holds its slot for 300 ms, so two at once take both workers.
pool_stop_scenario() {
	# pool_stop_scenario <label> <name> <worker_file>
	local label="$1" name="$2" logs status
	if start_container "$name" 30 info 2 "$3"; then
		ok "$label: container up"
	else
		bad "$label: container failed to start"; docker logs "$name" 2>&1 | tail -5; return
	fi
	curl -fsS --max-time 5 "http://localhost:${PORT}/" > "$TMP/${label}_1" 2>&1 &
	curl -fsS --max-time 5 "http://localhost:${PORT}/" > "$TMP/${label}_2" 2>&1
	wait
	grep -q "pool-parked" "$TMP/${label}_1" && grep -q "pool-parked" "$TMP/${label}_2" \
		&& ok "$label: both requests parked a slot" \
		|| bad "$label: the slots were not parked"

	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 25)
	logs="$(docker logs "$name" 2>&1)"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$name" 2>/dev/null)
	printf '%s' "$logs" | grep -Eq 'zend_mm_heap corrupted|\[CRASH\]' \
		&& bad "$label: the stop crashed: $(printf '%s' "$logs" | grep -E 'zend_mm_heap corrupted|\[CRASH\]' | head -1)" \
		|| ok "$label: no crash in the log"
	printf '%s' "$logs" | grep 'Plugin shutdown' | grep -q 'ox_shared' \
		&& ok "$label: ox_shared shut down" \
		|| bad "$label: ox_shared never finished its shutdown"
	[ "$status" = "0" ] \
		&& ok "$label: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "$label: exit status $status"
	POOL_STOP_LOGS="$logs"
	docker rm -f "$name" >/dev/null 2>&1
}

pool_stop_scenario J "$DRAIN_J" worker_pool_stop.php

pool_stop_scenario J2 "$DRAIN_J2" worker_pool_stop_evict.php
# The workers' own slots, given to $destroy by the evict() after the loop:
# both of the slots the two requests parked.
DESTROYED=$(printf '%s' "$POOL_STOP_LOGS" | grep -c "drain-stop: destroy ran")
[ "$DESTROYED" = "2" ] \
	&& ok "J2: \$destroy ran for both parked slots after the loops ended" \
	|| bad "J2: \$destroy ran $DESTROYED times, not 2"

pool_stop_scenario J3 "$DRAIN_J3" worker_pool_stop_registry_only.php

# ── Scenario K: the soft drain ends a flush waiting for room ─
# The client runs inside the container, so that nothing between it and the
# server reads for it, and speaks HTTP/2: once its stream's window is used up,
# nothing the drain does takes another chunk off the stream's queue. Over
# HTTP/1.1 the wake that tells a connection the server is stopping can, and a
# flush that waits on the thread then returns into the drain's own check — the
# scenario would pass with the wait itself left unended.
start_classic() {
	# start_classic <name> <drain_timeout_seconds> — as start_container, with
	# no worker file
	docker run -d --name "$1" \
		-e DOCUMENT_ROOT=/var/www/html \
		-e PHP_WORKERS=1 \
		-e DRAIN_TIMEOUT_SECONDS="$2" \
		-e QUEUE_WAIT_TIMEOUT_MS=120000 \
		-e LOG_LEVEL=info \
		-p ${PORT}:80 \
		-v "$FIX:/var/www/html:ro" \
		"$IMAGE" >/dev/null || return 1
	for _ in $(seq 1 30); do
		curl -fsS "http://localhost:${PORT}/flood.php?ping=1" >/dev/null 2>&1 && return 0
		sleep 1
	done
	return 1
}

flood_scenario() {
	# flood_scenario <label> <name> <path> [beside] — the container is up;
	# `beside` sends an ordinary request alongside the stream before SIGTERM
	local label="$1" name="$2" logs before=-1 after=0 cancelled deadline
	# curl stops reading once the pipe to `sleep` is full.
	docker exec -d "$name" sh -c "curl --http2-prior-knowledge -sS 'http://127.0.0.1$3' | sleep 120"

	# The premise, read before the signal: the stream has flushed, and has
	# stopped — a second with no flush of it returning.
	for _ in $(seq 1 20); do
		after=$(docker logs "$name" 2>&1 | grep -c "flood-flushed")
		[ "$after" -gt 0 ] && [ "$after" = "$before" ] && break
		before=$after
		sleep 1
	done
	[ "$after" -gt 0 ] && [ "$after" = "$before" ] \
		&& ok "$label: the stream is waiting in a flush" \
		|| bad "$label: the stream never stopped flushing ($after logged)"

	if [ -n "${4:-}" ]; then
		curl -fsS --max-time 20 "http://localhost:${PORT}/pause?s=2" > "$TMP/${label}_pause" 2>&1 &
		sleep 0.5
	fi

	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 25)
	logs="$(docker logs "$name" 2>&1)"

	if [ -n "${4:-}" ]; then
		grep -q "pause-done" "$TMP/${label}_pause" \
			&& ok "$label: the ordinary request on the stream's thread finished during the drain" \
			|| bad "$label: the ordinary request on the stream's thread was not served (got: $(head -c 60 "$TMP/${label}_pause"))"
	fi

	cancelled=$(printf '%s\n' "$logs" | grep -n "Request cancelled (shutdown)" | head -1 | cut -d: -f1)
	deadline=$(printf '%s\n' "$logs" | grep -n "Drain timeout reached" | head -1 | cut -d: -f1)
	[ -n "$cancelled" ] && { [ -z "$deadline" ] || [ "$cancelled" -lt "$deadline" ]; } \
		&& ok "$label: the soft phase ended the stream" \
		|| bad "$label: the stream was not ended before the deadline"

	# Only the connection is left at the deadline, with what was queued for
	# its client.
	[ -z "$deadline" ] || printf '%s\n' "$logs" | grep "Drain timeout reached" \
		| grep -Eq 'in_flight_requests=0|"in_flight_requests":0' \
		&& ok "$label: no request was still running at the deadline" \
		|| bad "$label: a request was still running at the deadline"

	printf '%s' "$logs" | grep -Eq '"exit_reason":3|exit_reason=3|Dead workers detected' \
		&& bad "$label: the drain kill tripped the consecutive-error breaker" \
		|| ok "$label: no worker error-exit during the drain window (exited ${ELAPSED}s after SIGTERM)"
	docker rm -f "$name" >/dev/null 2>&1
}

if start_container "$DRAIN_K" 6; then
	ok "K: container up"
	flood_scenario K "$DRAIN_K" /flood beside
else
	bad "K: container failed to start"; docker logs "$DRAIN_K" 2>&1 | tail -5
fi

if start_classic "$DRAIN_K2" 6; then
	ok "K2: container up"
	flood_scenario K2 "$DRAIN_K2" /flood.php
else
	bad "K2: container failed to start"; docker logs "$DRAIN_K2" 2>&1 | tail -5
fi

# ── Scenario L: what runs after the drain ends a stream ─────
ending_scenario() {
	# ending_scenario <label> <name> <path> <runs|skipped> — the container is
	# up; the last argument is what becomes of the global's destructor
	local label="$1" name="$2" logs state started=no
	local client rc
	curl -N -s --max-time 20 "http://localhost:${PORT}$3" > "$TMP/${label}_ending" 2>&1 &
	client=$!
	for _ in $(seq 1 10); do
		docker logs "$name" 2>&1 | grep -q "ending-started" && { started=yes; break; }
		sleep 1
	done
	[ "$started" = yes ] \
		&& ok "$label: the stream was running at SIGTERM" \
		|| bad "$label: the stream never started"
	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 15)
	logs="$(docker logs "$name" 2>&1)"
	state=$(docker inspect -f '{{.State.Status}} {{.State.ExitCode}}' "$name" 2>/dev/null)

	# A crash or a forced stop would leave the negative checks below green.
	# A stream ended at the drain deadline instead of by the soft phase gets
	# the same error and also exits 0, so its log lines are what catch it.
	[ "$state" = "exited 0" ] \
		&& ok "$label: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "$label: state after SIGTERM: $state"
	printf '%s' "$logs" | grep -q -E "Drain timeout reached|Forcing shutdown" \
		&& bad "$label: the drain deadline ended the stream, not the soft phase" \
		|| ok "$label: the soft phase ended the stream, before the drain deadline"
	wait "$client"
	rc=$?
	[ "$rc" = 18 ] \
		&& ok "$label: its client was told the stream was cut short" \
		|| bad "$label: curl exit code of the stream: $rc (want 18)"
	printf '%s' "$logs" | grep -q "ending-shutdown Request cancelled (shutdown)" \
		&& ok "$label: the shutdown function ran and read the drain's error" \
		|| bad "$label: no shutdown function with 'Request cancelled (shutdown)' (exited ${ELAPSED}s after SIGTERM)"
	printf '%s' "$logs" | grep -q "ending-finally" \
		&& bad "$label: the finally block ran" \
		|| ok "$label: the finally block did not run"
	printf '%s' "$logs" | grep -q "ending-dtor frame" \
		&& bad "$label: the destructor of what the frame held ran" \
		|| ok "$label: the destructor of what the frame held did not run"
	if printf '%s' "$logs" | grep -q "ending-dtor global"; then
		[ "$4" = runs ] && ok "$label: the global's destructor ran" \
			|| bad "$label: the global's destructor ran"
	else
		[ "$4" = skipped ] && ok "$label: the global's destructor did not run" \
			|| bad "$label: the global's destructor did not run"
	fi
	docker rm -f "$name" >/dev/null 2>&1
}

if start_container "$DRAIN_L" 10; then
	ok "L: container up"
	ending_scenario L "$DRAIN_L" /ending runs
else
	bad "L: container failed to start"; docker logs "$DRAIN_L" 2>&1 | tail -5
fi

if start_classic "$DRAIN_L2" 10; then
	ok "L2: container up"
	ending_scenario L2 "$DRAIN_L2" /ending.php skipped
else
	bad "L2: container failed to start"; docker logs "$DRAIN_L2" 2>&1 | tail -5
fi

# ── Scenario L3: a stream that writes after the drain found it ──
# The write leaves the ending to the interrupt the drain raised, so the stream
# ends with the drain's error rather than without one.
split_scenario() {
	# split_scenario <label> <name> <path> — the container is up
	local label="$1" name="$2" logs started=no client rc
	curl -N -s --max-time 20 "http://localhost:${PORT}$3" > "$TMP/${label}_split" 2>&1 &
	client=$!
	for _ in $(seq 1 10); do
		docker logs "$name" 2>&1 | grep -q "split-started" && { started=yes; break; }
		sleep 1
	done
	[ "$started" = yes ] \
		&& ok "$label: the stream was running at SIGTERM" \
		|| bad "$label: the stream never started"
	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 15)
	logs="$(docker logs "$name" 2>&1)"
	printf '%s' "$logs" | grep -q -E "Drain timeout reached|Forcing shutdown" \
		&& bad "$label: the drain deadline ended the stream, not the soft phase" \
		|| ok "$label: the soft phase ended the stream (exited ${ELAPSED}s after SIGTERM)"
	printf '%s' "$logs" | grep -q "split-shutdown Request cancelled (shutdown)" \
		&& ok "$label: the stream ended with the drain's error" \
		|| bad "$label: the stream did not end with the drain's error: $(printf '%s' "$logs" | grep 'split-shutdown' | head -1)"
	wait "$client"
	rc=$?
	[ "$rc" = 18 ] \
		&& ok "$label: its client was told the stream was cut short" \
		|| bad "$label: curl exit code of the stream: $rc (want 18)"
	docker rm -f "$name" >/dev/null 2>&1
}

if start_container "$DRAIN_L3" 10; then
	ok "L3: container up"
	split_scenario L3 "$DRAIN_L3" /split
else
	bad "L3: container failed to start"; docker logs "$DRAIN_L3" 2>&1 | tail -5
fi

if start_classic "$DRAIN_L4" 10; then
	ok "L4: container up"
	split_scenario L4 "$DRAIN_L4" /split.php
else
	bad "L4: container failed to start"; docker logs "$DRAIN_L4" 2>&1 | tail -5
fi

# ── Scenario L6: a stream that ends on writes after the drain found it ──
# No interrupt check runs between those writes and the end of the script, so
# the drain's error has to be raised there, ahead of the shutdown functions:
# raised as the first one starts, it ends that one and skips the rest.
split_end_scenario() {
	# split_end_scenario <label> <name> <path> — the container is up
	local label="$1" name="$2" logs started=no client status which
	curl -N -s --max-time 20 "http://localhost:${PORT}$3" > "$TMP/${label}_splitend" 2>&1 &
	client=$!
	for _ in $(seq 1 10); do
		docker logs "$name" 2>&1 | grep -q "splitend-started" && { started=yes; break; }
		sleep 0.5
	done
	[ "$started" = yes ] \
		&& ok "$label: the stream was running at SIGTERM" \
		|| bad "$label: the stream never started"
	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 15)
	logs="$(docker logs "$name" 2>&1)"
	printf '%s' "$logs" | grep -q -E "Drain timeout reached|Forcing shutdown" \
		&& bad "$label: the drain deadline ended the stream, not the soft phase" \
		|| ok "$label: the soft phase ended the stream (exited ${ELAPSED}s after SIGTERM)"
	for which in first second; do
		printf '%s' "$logs" | grep -q "splitend-shutdown $which Request cancelled (shutdown)" \
			&& ok "$label: its $which shutdown function ran and read the drain's error" \
			|| bad "$label: its $which shutdown function: $(printf '%s' "$logs" | grep "splitend-shutdown $which" | head -1)"
	done
	wait "$client"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$name" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "$label: exited with status 0" \
		|| bad "$label: exit status $status"
	docker rm -f "$name" >/dev/null 2>&1
}

if start_container "$DRAIN_L6" 10; then
	ok "L6: container up"
	split_end_scenario L6 "$DRAIN_L6" /splitend
else
	bad "L6: container failed to start"; docker logs "$DRAIN_L6" 2>&1 | tail -5
fi

if start_classic "$DRAIN_L7" 10; then
	ok "L7: container up"
	split_end_scenario L7 "$DRAIN_L7" /split_end.php
else
	bad "L7: container failed to start"; docker logs "$DRAIN_L7" 2>&1 | tail -5
fi

# ── Scenario L5: a stream that writes from inside an internal function ──
# Its writes never reach an interrupt check, so the write after the flush that
# found the drain ends the stream itself, in the soft phase.
if start_classic "$DRAIN_L5" 10; then
	ok "L5: container up"
	curl -N -s --max-time 30 "http://localhost:${PORT}/pipe.php" > "$TMP/l5_pipe" 2>&1 &
	L5_PID=$!
	started=no
	for _ in $(seq 1 10); do
		docker logs "$DRAIN_L5" 2>&1 | grep -q "pipe-started" && { started=yes; break; }
		sleep 1
	done
	[ "$started" = yes ] \
		&& ok "L5: the stream was running at SIGTERM" \
		|| bad "L5: the stream never started"
	sleep 1
	docker kill -s TERM "$DRAIN_L5" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_L5" 25)
	logs="$(docker logs "$DRAIN_L5" 2>&1)"
	printf '%s' "$logs" | grep -q -E "Drain timeout reached|Forcing shutdown" \
		&& bad "L5: the drain deadline ended the stream, not the soft phase" \
		|| ok "L5: the soft phase ended the stream (exited ${ELAPSED}s after SIGTERM)"
	printf '%s' "$logs" | grep -q "pipe-shutdown" \
		&& ok "L5: its shutdown function ran" \
		|| bad "L5: its shutdown function did not run"
	wait "$L5_PID"
	rc=$?
	[ "$rc" = 18 ] \
		&& ok "L5: its client was told the stream was cut short" \
		|| bad "L5: curl exit code of the stream: $rc (want 18)"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_L5" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "L5: exited with status 0" \
		|| bad "L5: exit status $status"
else
	bad "L5: container failed to start"; docker logs "$DRAIN_L5" 2>&1 | tail -5
fi

# ── Scenario M: an await after the async pool has stopped ───
if start_container "$DRAIN_M" 30 info 1 worker_pool_stop_await.php; then
	ok "M: container up"
	docker kill -s TERM "$DRAIN_M" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_M" 40)
	logs="$(docker logs "$DRAIN_M" 2>&1)"
	status=$(docker inspect -f '{{if .State.Running}}still running{{else}}{{.State.ExitCode}}{{end}}' "$DRAIN_M" 2>/dev/null)
	printf '%s' "$logs" | grep -Eq 'panicked|\[CRASH\]' \
		&& bad "M: the stop crashed: $(printf '%s' "$logs" | grep -E 'panicked|\[CRASH\]' | head -1)" \
		|| ok "M: no crash in the log"
	THREW=$(printf '%s' "$logs" | grep -c 'drain-await: .* threw OxPHP.*AsyncException: Async task failed: .OxPHP.*AsyncException. the async worker pool has stopped; the task will never run')
	[ "$THREW" = "5" ] \
		&& ok "M: every await of a task the pool never started threw the stopped-pool AsyncException" \
		|| bad "M: $THREW of 5 awaits threw AsyncException: $(printf '%s' "$logs" | grep 'drain-await:' | tr '\n' '|')"
	printf '%s' "$logs" | grep -q 'drain-await: await of a task that answered before the stop returned 7' \
		&& ok "M: a task that answered before the stop still gave its answer" \
		|| bad "M: the answer that came before the stop was lost: $(printf '%s' "$logs" | grep 'drain-await: await of a task that answered' | head -1)"
	[ "$status" = "0" ] \
		&& ok "M: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "M: exit status $status, ${ELAPSED}s after SIGTERM"
else
	bad "M: container failed to start"; docker logs "$DRAIN_M" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_M" >/dev/null 2>&1

# ── Scenario N: a request away from the worker's directory at the deadline ──
if start_container "$DRAIN_N" 2; then
	ok "N: container up"
	curl -s --max-time 20 "http://localhost:${PORT}/chdir_pause?s=60" > "$TMP/n_pause" 2>&1 &
	started=no
	for _ in $(seq 1 10); do
		docker logs "$DRAIN_N" 2>&1 | grep -q "chdir-pause-started" && { started=yes; break; }
		sleep 1
	done
	[ "$started" = yes ] \
		&& ok "N: the request moved and parked before SIGTERM" \
		|| bad "N: the request never started"
	docker kill -s TERM "$DRAIN_N" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_N" 15)
	logs="$(docker logs "$DRAIN_N" 2>&1)"
	printf '%s' "$logs" | grep -q "Drain timeout reached, cancelling in-flight requests" \
		&& ok "N: the drain deadline was reached, ${ELAPSED}s after SIGTERM" \
		|| bad "N: the hard-cancel phase was never entered"
	printf '%s' "$logs" | grep -q "a bailout interrupted moving a request's working directory" \
		&& bad "N: the drain's interrupt was taken while moving the request back into its directory" \
		|| ok "N: moving the request back left the drain's interrupt to the request"
	printf '%s' "$logs" | grep -q "chdir-pause-shutdown /tmp Request cancelled (shutdown)" \
		&& ok "N: the drain ended the request in its own directory" \
		|| bad "N: not ended by the drain in /tmp: $(printf '%s' "$logs" | grep 'chdir-pause-shutdown' | head -1)"
else
	bad "N: container failed to start"; docker logs "$DRAIN_N" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_N" >/dev/null 2>&1

# ── Scenario O: a stream finishing from an output buffer ─────
if start_container "$DRAIN_O" 30; then
	ok "O: container up"
	# Its native pre-finish sleep spans the SIGTERM, as /bg's does in A.
	curl -N -s --max-time 30 "http://localhost:${PORT}/bg?ms=2500&implicit=1" > "$TMP/o_bg" 2>&1 &
	O_PID=$!
	sleep 1
	docker kill -s TERM "$DRAIN_O" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_O" 25)
	wait "$O_PID"
	RC=$?
	logs="$(docker logs "$DRAIN_O" 2>&1)"
	[ "$RC" = 0 ] \
		&& ok "O: the stream ended as a complete one" \
		|| bad "O: curl exit code of the finishing stream: $RC (want 0)"
	grep -q "data: bg-end" "$TMP/o_bg" \
		&& ok "O: the event left in the output buffer reached the client" \
		|| bad "O: the buffered event is missing (got: $(head -c 80 "$TMP/o_bg"))"
	printf '%s' "$logs" | grep -q "bg-done" \
		&& ok "O: its background work survived the drain" \
		|| bad "O: its background work was cancelled ('bg-done' missing)"
	[ "$ELAPSED" -le 12 ] \
		&& ok "O: exited ${ELAPSED}s after SIGTERM" \
		|| bad "O: exit took ${ELAPSED}s"
else
	bad "O: container failed to start"; docker logs "$DRAIN_O" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_O" >/dev/null 2>&1

# ── Scenario P: a stream suspended inside oxphp_finish_request() ─
if start_container "$DRAIN_P" 30; then
	ok "P: container up"
	curl -N -s --max-time 30 "http://localhost:${PORT}/bgh?s=3" > "$TMP/p_bg" 2>&1 &
	P_PID=$!
	sleep 1
	docker kill -s TERM "$DRAIN_P" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_P" 25)
	wait "$P_PID"
	RC=$?
	logs="$(docker logs "$DRAIN_P" 2>&1)"
	[ "$RC" = 0 ] \
		&& ok "P: the stream ended as a complete one" \
		|| bad "P: curl exit code of the suspended stream: $RC (want 0)"
	grep -q "data: bgh-end" "$TMP/p_bg" \
		&& ok "P: what the suspended handler held reached the client" \
		|| bad "P: the held event is missing (got: $(head -c 80 "$TMP/p_bg"))"
	printf '%s' "$logs" | grep -q "bgh-done" \
		&& ok "P: the script went on past oxphp_finish_request()" \
		|| bad "P: the script was ended inside oxphp_finish_request() ('bgh-done' missing)"
	[ "$ELAPSED" -le 12 ] \
		&& ok "P: exited ${ELAPSED}s after SIGTERM" \
		|| bad "P: exit took ${ELAPSED}s"
else
	bad "P: container failed to start"; docker logs "$DRAIN_P" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_P" >/dev/null 2>&1

echo
# ── Scenario Q: new connections during a drain are refused ──
if start_container "$DRAIN_Q" 10; then
	ok "Q: container up"
	curl -fsS --max-time 20 "http://localhost:${PORT}/short?ms=4000" > "$TMP/q_short" 2>&1 &
	Q_PID=$!
	sleep 1
	docker kill -s TERM "$DRAIN_Q" >/dev/null
	sleep 1
	# From inside the container: on the host, Docker's port forwarding takes
	# the connection itself, whatever the server does.
	docker exec "$DRAIN_Q" curl -s -o /dev/null --max-time 3 "http://127.0.0.1/"
	RC=$?
	# Through the forwarding, which answers the handshake: what the client
	# sees there is only that it is not left waiting.
	curl -s -o /dev/null --max-time 3 "http://localhost:${PORT}/"
	HOST_RC=$?
	ELAPSED=$(wait_exit_seconds "$DRAIN_Q" 20)
	logs="$(docker logs "$DRAIN_Q" 2>&1)"
	printf '%s' "$logs" | grep -q "Draining in-flight connections" \
		&& ok "Q: the drain was under way" \
		|| bad "Q: the drain never began"
	[ "$RC" = 7 ] \
		&& ok "Q: a connection made during the drain was refused" \
		|| bad "Q: curl exit code of a connection made during the drain: $RC (want 7)"
	[ "$HOST_RC" != 0 ] && [ "$HOST_RC" != 28 ] \
		&& ok "Q: through the port forwarding it failed at once (curl $HOST_RC)" \
		|| bad "Q: through the port forwarding: curl exit $HOST_RC (want a failure, not 28)"
	wait "$Q_PID"
	grep -q "short-done" "$TMP/q_short" \
		&& ok "Q: the request in flight at the signal finished" \
		|| bad "Q: the request in flight was lost (got: $(head -c 60 "$TMP/q_short"))"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_Q" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "Q: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "Q: exit status $status"
else
	bad "Q: container failed to start"; docker logs "$DRAIN_Q" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_Q" >/dev/null 2>&1

# ── Scenario R: a drain that begins with every permit in use ──
if EXTRA_ENV="-e MAX_CONNECTIONS=2" start_container "$DRAIN_R" 30; then
	ok "R: container up"
	curl -fsS --max-time 30 "http://localhost:${PORT}/pause?s=6" > "$TMP/r_1" 2>&1 &
	P1_PID=$!
	curl -fsS --max-time 30 "http://localhost:${PORT}/pause?s=6" > "$TMP/r_2" 2>&1 &
	P2_PID=$!
	sleep 1
	# The accept loop takes the third connection and waits for a permit.
	curl -s --max-time 30 "http://localhost:${PORT}/" > /dev/null 2>&1 &
	P3_PID=$!
	parked=no
	for _ in $(seq 1 10); do
		docker logs "$DRAIN_R" 2>&1 | grep -q "accept loop parked" && { parked=yes; break; }
		sleep 0.5
	done
	[ "$parked" = yes ] \
		&& ok "R: the accept loop was waiting for a permit at SIGTERM" \
		|| bad "R: the accept loop never waited for a permit"
	# Inside the container, past Docker's port forwarding: nothing accepts it,
	# so it waits in the backlog of the listening socket.
	docker exec "$DRAIN_R" sh -c 'curl -s -o /dev/null --max-time 20 http://127.0.0.1/; echo "exit=$?"' > "$TMP/r_4" 2>&1 &
	P4_PID=$!
	sleep 1
	docker kill -s TERM "$DRAIN_R" >/dev/null
	sleep 2
	docker logs "$DRAIN_R" 2>&1 | grep -q "Draining in-flight connections" \
		&& ok "R: the drain began while every permit was in use" \
		|| bad "R: no drain 2s after SIGTERM: the accept loop was still waiting for a permit"
	! kill -0 "$P3_PID" 2>/dev/null \
		&& ok "R: the connection waiting for a permit ended at once" \
		|| bad "R: the connection waiting for a permit still open 2s after SIGTERM"
	grep -q "exit=56" "$TMP/r_4" \
		&& ok "R: the connection in the backlog was reset" \
		|| bad "R: the connection in the backlog: $(cat "$TMP/r_4") (want exit=56 within 2s)"
	ELAPSED=$(wait_exit_seconds "$DRAIN_R" 30)
	wait "$P1_PID"
	wait "$P2_PID"
	wait "$P3_PID"
	wait "$P4_PID"
	grep -q "pause-done" "$TMP/r_1" && grep -q "pause-done" "$TMP/r_2" \
		&& ok "R: both requests holding the permits finished" \
		|| bad "R: a request holding a permit was lost (got: $(head -c 40 "$TMP/r_1") / $(head -c 40 "$TMP/r_2"))"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_R" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "R: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "R: exit status $status"
else
	bad "R: container failed to start"; docker logs "$DRAIN_R" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_R" >/dev/null 2>&1

# ── Scenario S: a blocking call at the drain deadline ────────
blocking_scenario() {
	# blocking_scenario <label> <name> <path> — the container is up, with a
	# 2s drain window
	local label="$1" name="$2" logs status
	curl -s --max-time 30 "http://localhost:${PORT}$3" > /dev/null 2>&1 &
	sleep 1
	docker kill -s TERM "$name" >/dev/null
	ELAPSED=$(wait_exit_seconds "$name" 30)
	logs="$(docker logs "$name" 2>&1)"
	status=$(docker inspect -f '{{if .State.Running}}still running{{else}}{{.State.ExitCode}}{{end}}' "$name" 2>/dev/null)
	printf '%s' "$logs" | grep -q "Forcing shutdown" \
		&& ok "$label: the request was still in its call when the drain gave up on it" \
		|| bad "$label: no forced shutdown: the premise did not hold"
	# Deadline 2s, then 2s to unwind and 1s for the threads to stop; the call
	# itself runs for 14s more.
	[ "$ELAPSED" -le 7 ] \
		&& ok "$label: exited ${ELAPSED}s after SIGTERM, with the call still running" \
		|| bad "$label: exit took ${ELAPSED}s: the blocking call held the process"
	printf '%s' "$logs" | grep -q "Thread still running at the exit deadline" \
		&& ok "$label: the thread left behind was logged" \
		|| bad "$label: no log line for the thread left behind"
	printf '%s' "$logs" | grep -Eq 'zend_mm_heap corrupted|\[CRASH\]|panicked' \
		&& bad "$label: the exit crashed: $(printf '%s' "$logs" | grep -E 'zend_mm_heap corrupted|\[CRASH\]|panicked' | head -1)" \
		|| ok "$label: no crash in the log"
	[ "$status" = "1" ] \
		&& ok "$label: exited with status 1" \
		|| bad "$label: exit status $status (want 1)"
	docker rm -f "$name" >/dev/null 2>&1
}

if start_container "$DRAIN_S" 2; then
	ok "S: container up"
	blocking_scenario S "$DRAIN_S" "/short?ms=15000"
else
	bad "S: container failed to start"; docker logs "$DRAIN_S" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_S" >/dev/null 2>&1

if start_classic "$DRAIN_S2" 2; then
	ok "S2: container up"
	blocking_scenario S2 "$DRAIN_S2" "/block.php?ms=15000"
else
	bad "S2: container failed to start"; docker logs "$DRAIN_S2" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_S2" >/dev/null 2>&1

# ── Scenario S3: a task in a blocking call at the drain deadline ──
# An ordinary request awaits a task that sits in usleep() past the deadline.
# The deadline ends the request, and its end leaves the cancelled task to be
# waited for; the pool thread running it is still in the call when the pool
# is joined, and is left behind. The waits on that task poll the runtime's
# timer until the pool has stopped, so the runtime has to stay up under them:
# shut down, the timer panics inside a PHP callback and aborts the process.
# The PHP worker, idle again once its request has ended, is stopped all the
# same: the code after oxphp_worker() and its shutdown function run, before the
# worker's teardown waits for that task too and its thread is left behind.
if start_container "$DRAIN_S3" 2; then
	ok "S3: container up"
	curl -s --max-time 30 "http://localhost:${PORT}/awaitblock?ms=15000" > /dev/null 2>&1 &
	started=no
	for _ in $(seq 1 10); do
		docker logs "$DRAIN_S3" 2>&1 | grep -q "awaitblock-started" && { started=yes; break; }
		sleep 0.5
	done
	[ "$started" = yes ] \
		&& ok "S3: the request was awaiting the task at SIGTERM" \
		|| bad "S3: the request never started"
	docker kill -s TERM "$DRAIN_S3" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_S3" 30)
	logs="$(docker logs "$DRAIN_S3" 2>&1)"
	status=$(docker inspect -f '{{if .State.Running}}still running{{else}}{{.State.ExitCode}}{{end}}' "$DRAIN_S3" 2>/dev/null)
	printf '%s' "$logs" | grep "Thread still running at the exit deadline" | grep -q "async-worker" \
		&& ok "S3: the pool thread in the call was left behind" \
		|| bad "S3: no async pool thread was left behind: the premise did not hold"
	printf '%s' "$logs" | grep -Eq 'panicked|being shutdown|zend_mm_heap corrupted|\[CRASH\]' \
		&& bad "S3: the exit crashed: $(printf '%s' "$logs" | grep -E 'panicked|being shutdown|zend_mm_heap corrupted|\[CRASH\]' | head -1)" \
		|| ok "S3: no crash in the log"
	printf '%s' "$logs" | grep -q "worker-loop-ended" \
		&& ok "S3: the PHP worker was stopped: its script ran on past oxphp_worker()" \
		|| bad "S3: the PHP worker was not stopped: its script never got past oxphp_worker()"
	printf '%s' "$logs" | grep -q "worker-shutdown-function" \
		&& ok "S3: the worker script's shutdown function ran" \
		|| bad "S3: the worker script's shutdown function never ran"
	[ "$status" = "1" ] \
		&& ok "S3: exited with status 1" \
		|| bad "S3: exit status $status (want 1)"
	[ "$ELAPSED" -le 8 ] \
		&& ok "S3: exited ${ELAPSED}s after SIGTERM, with the task still in its call" \
		|| bad "S3: exit took ${ELAPSED}s"
else
	bad "S3: container failed to start"; docker logs "$DRAIN_S3" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_S3" >/dev/null 2>&1

# ── Scenario T: a connection that sent nothing ───────────────
# The drain closes it at once, often before the server counts what is left to wait
# for, so the count in the log does not say whether it was there. The line its end
# leaves at the debug level does.
if start_container "$DRAIN_T" 10 debug; then
	ok "T: container up"
	# From inside the container, for the reason Scenario Q gives.
	docker exec -d "$DRAIN_T" sh -c 'sleep 30 | nc 127.0.0.1 80'
	sleep 1
	docker kill -s TERM "$DRAIN_T" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_T" 20)
	logs="$(docker logs "$DRAIN_T" 2>&1)"
	printf '%s' "$logs" | grep -q "Connection closed before its first bytes were read: server draining" \
		&& ok "T: the silent connection was open when the drain began" \
		|| bad "T: no silent connection at the drain: the premise did not hold"
	printf '%s' "$logs" | grep -q "Connection error" \
		&& bad "T: the drain's end of the connection was logged as an error: $(printf '%s' "$logs" | grep "Connection error" | head -1)" \
		|| ok "T: the drain's end of the connection was not logged as an error"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_T" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "T: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "T: exit status $status"
else
	bad "T: container failed to start"; docker logs "$DRAIN_T" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_T" >/dev/null 2>&1

# ── Scenario U: a worker that recycles during a drain ────────
if start_container "$DRAIN_U" 30 info 2; then
	ok "U: container up"
	curl -fsS --max-time 20 "http://localhost:${PORT}/exitlater?ms=3000" > "$TMP/u_exit" 2>&1 &
	S1_PID=$!
	sleep 0.5
	# On the other worker, so that the drain lasts past the recycle.
	curl -fsS --max-time 20 "http://localhost:${PORT}/pause?s=5" > "$TMP/u_pause" 2>&1 &
	S2_PID=$!
	sleep 0.5
	docker kill -s TERM "$DRAIN_U" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_U" 25)
	wait "$S1_PID"
	wait "$S2_PID"
	logs="$(docker logs "$DRAIN_U" 2>&1)"
	grep -q "exitlater-done" "$TMP/u_exit" && grep -q "pause-done" "$TMP/u_pause" \
		&& ok "U: both requests finished" \
		|| bad "U: a request was lost (got: $(head -c 40 "$TMP/u_exit") / $(head -c 40 "$TMP/u_pause"))"
	printf '%s' "$logs" | grep -q "Recycled workers detected" \
		&& ok "U: the worker recycled during the drain" \
		|| bad "U: the worker did not recycle: the premise did not hold"
	BOOTS=$(printf '%s' "$logs" | grep -c "Worker mode thread started")
	[ "$BOOTS" = 2 ] \
		&& ok "U: no replacement was booted during the drain" \
		|| bad "U: $BOOTS workers booted (want the first 2 only)"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_U" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "U: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "U: exit status $status"
else
	bad "U: container failed to start"; docker logs "$DRAIN_U" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_U" >/dev/null 2>&1

if start_container "$DRAIN_U2" 30 info 1; then
	ok "U2: container up"
	curl -fsS --max-time 20 "http://localhost:${PORT}/exitlater?ms=3000" > "$TMP/u2_exit" 2>&1 &
	S1_PID=$!
	sleep 0.5
	# Queued behind the request whose worker recycles after it.
	curl -fsS --max-time 20 "http://localhost:${PORT}/" > "$TMP/u2_queued" 2>&1 &
	S2_PID=$!
	sleep 0.5
	docker kill -s TERM "$DRAIN_U2" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_U2" 25)
	wait "$S1_PID"
	wait "$S2_PID"
	logs="$(docker logs "$DRAIN_U2" 2>&1)"
	grep -q "exitlater-done" "$TMP/u2_exit" \
		&& ok "U2: the request whose worker recycled finished" \
		|| bad "U2: the request whose worker recycled was lost (got: $(head -c 40 "$TMP/u2_exit"))"
	[ "$(cat "$TMP/u2_queued")" = ok ] \
		&& ok "U2: the queued request was served" \
		|| bad "U2: the queued request was not served (got: $(head -c 40 "$TMP/u2_queued"))"
	BOOTS=$(printf '%s' "$logs" | grep -c "Worker mode thread started")
	[ "$BOOTS" = 2 ] \
		&& ok "U2: one replacement was booted, the pool having none left" \
		|| bad "U2: $BOOTS workers booted (want 2)"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_U2" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "U2: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "U2: exit status $status"
else
	bad "U2: container failed to start"; docker logs "$DRAIN_U2" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_U2" >/dev/null 2>&1

# ── Scenario V: a timed out request that never stops writing ─
if start_container "$DRAIN_V" 2; then
	ok "V: container up"
	curl -s --max-time 30 "http://localhost:${PORT}/writeforever" > "$TMP/v" 2>&1 &
	V_PID=$!
	for _ in $(seq 1 100); do
		docker logs "$DRAIN_V" 2>&1 | grep -q "writeforever-started" && break
		sleep 0.1
	done
	docker logs "$DRAIN_V" 2>&1 | grep -q "writeforever-started" \
		&& ok "V: the shutdown function was writing at the signal" \
		|| bad "V: the shutdown function did not start: the premise did not hold"
	docker kill -s TERM "$DRAIN_V" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_V" 20)
	wait "$V_PID"
	[ "$(grep -c '^x$' "$TMP/v")" -ge 50 ] \
		&& ok "V: the deadline ended it and the client got its answer (exit ${ELAPSED}s after SIGTERM)" \
		|| bad "V: no answer (got $(wc -c < "$TMP/v") bytes, exit ${ELAPSED}s after SIGTERM)"
else
	bad "V: container failed to start"; docker logs "$DRAIN_V" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_V" >/dev/null 2>&1

# ── Scenario W: a task waiting in its own output handler ─────
# PHP's own allocator does not notice a block freed twice.
if EXTRA_ENV="-e USE_ZEND_ALLOC=0" start_container "$DRAIN_W" 2; then
	ok "W: container up"
	curl -fsS --max-time 20 "http://localhost:${PORT}/asyncoutput" > "$TMP/w" 2>&1
	docker kill -s TERM "$DRAIN_W" >/dev/null
	ELAPSED=$(wait_exit_seconds "$DRAIN_W" 20)
	logs="$(docker logs "$DRAIN_W" 2>&1)"
	printf '%s' "$logs" | grep -q "asyncoutput-waiting" \
		&& printf '%s' "$logs" | grep -q "abandoning in-flight fibers" \
		&& ok "W: the task outlasted the pool's drain" \
		|| bad "W: the task did not outlast the pool's drain: the premise did not hold"
	printf '%s' "$logs" | grep -q "asyncoutput-level=1" \
		&& ok "W: its output handler ended with its buffer in place" \
		|| bad "W: no buffer in place ($(printf '%s' "$logs" | grep -o 'asyncoutput-level=.*' | head -c 40))"
	printf '%s' "$logs" | grep -q "asyncoutput-settings=/tmp,27,SJIS,Asia/Tokyo" \
		&& ok "W: and under the settings the task made" \
		|| bad "W: other settings than the task's ($(printf '%s' "$logs" | grep -o 'asyncoutput-settings=[^"]*' | head -1))"
	status=$(docker inspect -f '{{.State.ExitCode}}' "$DRAIN_W" 2>/dev/null)
	[ "$status" = "0" ] \
		&& ok "W: exited with status 0, ${ELAPSED}s after SIGTERM" \
		|| bad "W: exit status $status"
else
	bad "W: container failed to start"; docker logs "$DRAIN_W" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_W" >/dev/null 2>&1

# ── Scenario X: a request unwound where it waits, as its worker goes ──
if EXTRA_ENV="-e USE_ZEND_ALLOC=0" start_container "$DRAIN_X" 2; then
	ok "X: container up"
	curl -sS --max-time 20 "http://localhost:${PORT}/unwindsettings" > "$TMP/x" 2>&1
	after="$(curl -fsS --max-time 20 "http://localhost:${PORT}/" 2>&1)"
	logs="$(docker logs "$DRAIN_X" 2>&1)"
	printf '%s' "$logs" | grep -q "unwindsettings-settings=" \
		&& ok "X: the request was still waiting when its worker unwound it" \
		|| bad "X: the request ended before the unwind: the premise did not hold"
	printf '%s' "$logs" | grep -q "unwindsettings-settings=/tmp,27,SJIS,Asia/Tokyo" \
		&& ok "X: its finally block ran under the settings the request made" \
		|| bad "X: other settings than the request's ($(printf '%s' "$logs" | grep -o 'unwindsettings-settings=[^"]*' | head -1))"
	[ "$after" = "ok" ] \
		&& ok "X: the replacement worker serves the next request" \
		|| bad "X: no answer after the worker went ($(printf '%s' "$after" | head -c 80))"
else
	bad "X: container failed to start"; docker logs "$DRAIN_X" 2>&1 | tail -5
fi
docker rm -f "$DRAIN_X" >/dev/null 2>&1

echo
echo "== result: $PASS passed, $FAIL failed =="
[ "$FAIL" -eq 0 ]
