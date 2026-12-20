#!/usr/bin/env bash
# Verify that a fatal error between two slices costs neither a request parked with
# its session open nor the sessions: the request gets its answer, its session is
# written, and the store's lock on it is let go.
#
# A request parked with its session open has that session taken off the thread
# while it waits, so that the requests run beside it find none there. A fatal
# error raised between two slices — in the destructor of what another request put
# back into a superglobal while it was letting go of them, run by the worker's own
# end of that request after its response has gone out — belongs to no request, and
# the worker recovers from it where it was raised. Ending the serve loop instead,
# it would take the parked request with it.
#
# The destructor that ends in the fatal error also opens a session of its own
# first, as PHP run outside any request can. What is standing on the thread is
# given back before the parked request's session is put there; otherwise the files
# handler's descriptor keeps its lock on that session for as long as the process
# lives, and every later request with that cookie waits for it holding a worker
# thread.
#
# Driven from outside because it takes two requests in flight on one worker and a
# third to look at what they left.
#
# Usage: verify_worker_session_closed_after_a_bailout.sh [--jsonl]
#   --jsonl  emit one result object per check on stdout instead of a human
#            report, for run_all.sh to fold into its report
set -euo pipefail

JSONL=""
for arg in "$@"; do
	case "$arg" in
		--jsonl) JSONL=1 ;;
		*) echo "Unknown argument: $arg" >&2; exit 1 ;;
	esac
done

cd "$(dirname "$0")/.."
# Same compose project as run_all.sh, so a check run by hand drives the
# profile of this checkout rather than one shared with other checkouts.
# shellcheck source=../lib/common.sh
source lib/common.sh
COMPOSE="docker compose -f compose.yml -f compose.fibers.yml"

emit() {
	python3 -c 'import json,sys; print(json.dumps({"test": sys.argv[1], "group": "fibers", "pass": sys.argv[2] == "1", "assertions": [], "error": sys.argv[3], "meta": {}, "profile": "fibers"}, ensure_ascii=False))' "$1" "$2" "$3"
}
ok() {
	if [ -n "$JSONL" ]; then emit "$1" 1 ""; else printf '  \033[32mPASS\033[0m %s\n' "$1"; fi
}
bad() {
	if [ -n "$JSONL" ]; then emit "$1" 0 "$2"; else printf '  \033[31mFAIL\033[0m %s: %s\n' "$1" "$2"; fi
	fail=1
}

# A fresh worker, so that the probe's count says whether it was replaced.
$COMPOSE up -d --wait --force-recreate >&2
port="$($COMPOSE port oxphp-fibers 80 | head -1 | cut -d: -f2)"
base="http://127.0.0.1:${port}"

fail=0

field() {
	python3 -c 'import json,sys
try:
    v = json.loads(sys.stdin.read())
    for k in sys.argv[1].split("."):
        v = v[k]
    print(json.dumps(v) if not isinstance(v, str) else v)
except Exception:
    print("")' "$1"
}

sid="oxphpbailout$(date +%s)${RANDOM}"
orphan="${sid}orphan"
put_out="$(mktemp)"
held_out="$(mktemp)"
trap 'rm -f "$put_out" "$held_out"' EXIT

# A worker lets nothing in beside its first request, so that one is spent on a
# request that leaves nothing behind.
warm="$(curl -s --max-time 10 "${base}/?action=count" | field request_count || true)"
if [ "$warm" = "1" ]; then
	ok "premise: the fresh worker has served its first request"
else
	bad "premise: the fresh worker has served its first request" "answered: ${warm:-nothing}"
fi

# The request whose end raises the fatal error, after its response. It parks
# first: a worker with a session parked open on it takes in no other request, so
# this one has to be in flight before the session is opened.
curl -s --max-time 20 "${base}/tests/fibers/fixture_session_bailout_put_back.php?orphan=${orphan}" \
	> "$put_out" 2>/dev/null &
put_pid=$!
sleep 0.3
# Then the request that holds the session, taken in while the other waits: it
# opens the session, notes it, and parks with it open.
curl -s --max-time 20 -b "PHPSESSID=${sid}" "${base}/tests/fibers/fixture_session_held_at_a_bailout.php" \
	> "$held_out" 2>/dev/null &
held_pid=$!
wait "$put_pid" || true
wait "$held_pid" || true
put="$(cat "$put_out")"
held="$(cat "$held_out")"

if [ "$(printf '%s' "$put" | field put_back)" = "true" ]; then
	ok "premise: the request that puts the object back is answered"
else
	bad "premise: the request that puts the object back is answered" "answered: $put"
fi

probe="$(curl -s --max-time 20 "${base}/tests/fibers/fixture_session_bailout_probe.php?id=${sid}&orphan=${orphan}" || true)"

# The request holding the session had opened it under the client's cookie when the
# destructor ran, so the fatal error came while it was parked holding the session.
if [ "$(printf '%s' "$probe" | field destructor.held_id)" = "$sid" ]; then
	ok "premise: the request holding the session had opened it under the client's cookie when the destructor ran"
else
	bad "premise: the request holding the session had opened it under the client's cookie when the destructor ran" \
		"probe: $probe"
fi
if [ "$(printf '%s' "$probe" | field destructor.orphan_status)" = "2" ]; then
	ok "premise: the destructor had a session of its own open when it ended in the fatal error"
else
	bad "premise: the destructor had a session of its own open when it ended in the fatal error" "probe: $probe"
fi

log="$($COMPOSE logs oxphp-fibers 2>&1)"
if echo "$log" | grep -q 'OxphpSessionBailoutDestructorFatal'; then
	ok "premise: the destructor ended in a fatal error"
else
	bad "premise: the destructor ended in a fatal error" "not in the log"
fi

if printf '%s' "$held" | grep -q 'the end of the park'; then
	ok "the request parked with its session open is answered"
else
	bad "the request parked with its session open is answered" "it answered: $held"
fi
# The fourth request of the same worker, which never reached the code after its
# oxphp_worker() call.
if [ "$(printf '%s' "$probe" | field request_count)" = "4" ] \
	&& [ "$(printf '%s' "$probe" | field armed)" = "true" ] \
	&& [ "$(printf '%s' "$probe" | field after_loop)" = "null" ]; then
	ok "the worker goes on serving"
else
	bad "the worker goes on serving" "probe: $probe"
fi

free="$(printf '%s' "$probe" | field session.free)"
if [ "$free" = "true" ]; then
	ok "the store's lock on the parked request's session is let go"
else
	bad "the store's lock on the parked request's session is let go" \
		"exists: $(printf '%s' "$probe" | field session.exists), free: ${free:-?}"
fi

if printf '%s' "$probe" | field session.contents | grep -q '^marker|'; then
	ok "the session the parked request held open is written"
else
	bad "the session the parked request held open is written" \
		"file holds: $(printf '%s' "$probe" | field session.contents)"
fi

if [ "$(printf '%s' "$probe" | field orphan.free)" = "true" ] \
	&& printf '%s' "$probe" | field orphan.contents | grep -q '^orphan|'; then
	ok "the session the destructor left open is written and its lock let go too"
else
	bad "the session the destructor left open is written and its lock let go too" \
		"exists: $(printf '%s' "$probe" | field orphan.exists), free: $(printf '%s' "$probe" | field orphan.free), file holds: $(printf '%s' "$probe" | field orphan.contents)"
fi

# The symptom, asked only once the lock is known to be free: with it still taken
# the request would wait for it holding the one worker.
if [ "$free" = "true" ]; then
	next="$(curl -s --max-time 10 "${base}/tests/fibers/fixture_session_bailout_probe.php?id=${sid}&start=1")"
	if [ "$(printf '%s' "$next" | field marker)" = "written by the request that held it" ]; then
		ok "the next request with that cookie opens the session and finds what was written"
	else
		bad "the next request with that cookie opens the session and finds what was written" "answered: $next"
	fi
else
	bad "the next request with that cookie opens the session and finds what was written" \
		"not asked: the lock is still taken, and the request would wait for it holding the worker"
fi

log="$($COMPOSE logs oxphp-fibers 2>&1)"
if echo "$log" | grep -qiE "segmentation fault|SIGSEGV|SIGABRT|panicked at"; then
	bad "no crash in the log" "$(echo "$log" | grep -iE "segmentation fault|SIGSEGV|SIGABRT|panicked at" | head -1)"
else
	ok "no crash in the log"
fi

$COMPOSE down -v > /dev/null 2>&1

[ -n "$JSONL" ] || [ "$fail" != "0" ] || echo "PASS: a fatal error between two slices spares a request parked with its session open"
exit "$fail"
