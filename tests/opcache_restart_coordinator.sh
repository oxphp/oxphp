#!/usr/bin/env bash
#
# OPcache restarts and the server's coordination of them, against a built image.
# Standalone, outside run_all.sh: scenario B needs a seccomp profile and a tmpfs
# that no compose profile carries, and every scenario resets OPcache for the
# whole server.
#
# Scenario A (idle workers leave in turn): Worker mode, four workers whose
# bootstrap takes 1.5 s, under a light steady load. One opcache_reset() makes
# every worker due for replacement; they must leave one at a time, each once
# the replacement of the last is ready, so that no request is refused with 529
# while the replacements boot. A second reset with no load at all must replace
# them as well: a worker refused its turn is asleep, and only a wake tells it
# the turn is free.
#
# Scenario B (a lock file the server cannot find): with memfd_create denied and
# /tmp on a tmpfs, OPcache takes its lock in an unnamed O_TMPFILE file. The
# server must say at warn that it does not coordinate restarts. With the usual
# memfd lock (scenario A's server), or with OPcache off, it must not.
#
# Scenario C (a restart run by a startup that then fails): session.auto_start
# decodes a session whose preloaded object's __wakeup() ends in a fatal error,
# in the startup that runs a pending restart. Where session's request startup
# comes after OPcache's (PHP 8.5 and 8.6 images), the restart has run by then:
# the server must count it as run, so that a request that started without the
# cache while it waited holds the next one. Where it comes before (8.4 images,
# OPcache last), the startup fails first: the restart must stay pending and the
# next startup run it.
#
# Scenario D (a turn no replacement frees): a dynamic pool grown above its
# minimum, then one opcache_reset() with no load. A worker that leaves above the
# minimum is not replaced, so the turn it took runs out after 5 s with no worker
# ready to free it, and nothing else wakes the workers waiting for it: all three
# must still leave, one turn apart.
#
# Scenario E (a replacement due itself): two workers whose bootstrap outlasts
# the 5 s turn by more than the supervisor's one-second tick, one
# opcache_reset() with no load. The second worker leaves when the first one's
# turn runs out, before that one's replacement is ready, and its own
# replacement runs the restart; the first replacement is then due as well when
# it gets ready. It must serve on until the second replacement is ready or the
# second turn runs out, not free that turn and leave at once, which left the
# pool empty until the second replacement had booted.
#
# Scenario F (a preloaded pool factory): four workers share a Shared\Pool by
# name whose factory opcache.preload loaded, and each makes a slot as it boots;
# one opcache_reset() with no load. A replacement that boots while the restart
# waits runs the factory of another worker. The restart keeps preloaded code,
# so that must not make it hold the restart: if it did, each replacement would
# hold it in place of the worker it replaced, and the restart would never run.
#
# Scenario G (preloaded task closures): a steady load of requests that each
# dispatch oxphp_async() tasks whose closure opcache.preload loaded, and one
# opcache_reset() under it. Such a task must not hold the restart from its
# dispatch: the dispatches overlap, and the restart would wait for the load to
# end.
#
# Scenario H (a preloaded factory called on a class not preloaded): four
# workers, one of which binds a Shared\Pool whose factory is a preloaded
# parent's static method called on a cached child class, stays busy for 10 s and
# leaves; one opcache_reset() meanwhile. A replacement that runs that factory as
# it boots, with the child as static, which the restart drops, must hold the
# restart and leave before it runs. While the busy worker holds the restart as
# well, such a replacement must neither leave, as the next would only do the
# same, nor keep the turn from the workers that booted with the cache. The
# worker that binds the pool next does so with a child class of its own memory,
# which the restart leaves alone: the replacements after it must not hold the
# restart, which would then never run.
#
# Scenario I (a preloaded trait method in a class not preloaded): a task made
# from a method that a class takes from a preloaded trait under a name of its
# own, which comes from the class's script and which a restart drops when that
# script is cached. Such a task must hold the restart until it ends: here one
# dispatched by a request without the cache while a request that started with
# it holds the restart, and running on after that request has ended.
#
# Scenario J (a class opcache.preload compiled but could not link): the preload
# script compiles a class without the file that declares its parent, so requests
# link it. A request that loads the class after a restart, once other scripts
# have taken the memory the restart freed, must find nothing there of how a
# request before the restart linked it: PHP would crash the server reading it.
# In Worker mode, a pool factory of such a class must be refused on a worker
# other than the one that created the pool: the class is taken for one a restart
# keeps, which is true only as long as none is in OPcache's shared memory.
#
# Usage: tests/opcache_restart_coordinator.sh <image> [scenarios, default ABCDEFGHIJ]

set -u

IMAGE=${1:?usage: $0 <image> [ABCDEFGHIJ]}
SCENARIOS=${2:-ABCDEFGHIJ}
FIXTURES="$(cd "$(dirname "$0")/fixtures/opcache_restart_coordinator" && pwd)"
PREFIX="opcache-restart-coord-$$"
FAILED=0

pass() { echo "  PASS: $*"; }
fail() { echo "  FAIL: $*"; FAILED=1; }

cleanup() { docker rm -f "$PREFIX-a" "$PREFIX-b" "$PREFIX-c" "$PREFIX-d" "$PREFIX-e" "$PREFIX-f" "$PREFIX-g" "$PREFIX-h" "$PREFIX-i" "$PREFIX-j" >/dev/null 2>&1; }
trap cleanup EXIT

# run <name> [docker run args...] — start a server, print its host port once
# it answers.
run() {
    local name=$1; shift
    docker rm -f "$name" >/dev/null 2>&1
    docker run -d --name "$name" -p 127.0.0.1::80 -e LOG_LEVEL=info \
        -v "$FIXTURES:/fixtures:ro" "$@" "$IMAGE" >/dev/null || return 1
    local port i
    for i in $(seq 1 100); do
        port=$(docker port "$name" 80/tcp 2>/dev/null | head -1 | sed 's/.*://')
        [ -n "$port" ] && [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$port/" 2>/dev/null)" != 000 ] && break
        sleep 0.2
    done
    echo "$port"
}

# marks <name> <regex> — the log's messages matching <regex>, one per line,
# each prefixed with its time in milliseconds.
marks() {
    docker logs "$1" 2>&1 | grep -E "$2" | python3 -c '
import sys, json, datetime
for line in sys.stdin:
    try:
        j = json.loads(line)
    except ValueError:
        continue
    f = j.get("fields", {})
    t = datetime.datetime.strptime(j["timestamp"][:23], "%Y-%m-%dT%H:%M:%S.%f")
    ms = int(t.timestamp() * 1000)
    print(ms, f.get("php_message") or f.get("message", ""))
'
}

# gaps_ok <n> — stdin holds exactly <n> marks, each at least a second after
# the one before; prints the gaps.
gaps_ok() {
    python3 -c '
import sys
ts = [int(l.split()[0]) for l in sys.stdin if l.strip()]
gaps = [b - a for a, b in zip(ts, ts[1:])]
print(" ".join(map(str, gaps)))
sys.exit(0 if len(ts) == int(sys.argv[1]) and all(g >= 1000 for g in gaps) else 1)
' "$1"
}

if [[ $SCENARIOS == *A* ]]; then
echo "== Scenario A: idle workers leave in turn"
A_PORT=$(run "$PREFIX-a" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/worker.php -e PHP_WORKERS=4)
for _ in $(seq 1 60); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$A_PORT/x")" = 200 ] && break
    sleep 0.25
done
sleep 2
CODES=$(mktemp)
load() {
    local end=$(( $(date +%s) + 16 ))
    while [ "$(date +%s)" -lt "$end" ]; do
        curl -s -o /dev/null -w '%{http_code}\n' "http://127.0.0.1:$A_PORT/x" >> "$CODES"
        sleep 0.08
    done
}
load & load &
sleep 3
curl -s -o /dev/null "http://127.0.0.1:$A_PORT/x?do=reset"
wait
TOTAL=$(wc -l < "$CODES" | tr -d ' ')
NOT_OK=$(grep -cv '^200$' "$CODES")
if [ "$NOT_OK" -eq 0 ] && [ "$TOTAL" -gt 100 ]; then
    pass "$TOTAL requests under the restart, all 200"
else
    fail "$NOT_OK of $TOTAL requests under the restart were not 200: $(sort "$CODES" | uniq -c | tr '\n' ' ')"
fi
rm -f "$CODES"

# Holding retires of the first reset, then the replacements that ran without
# the cache, all logged by now: the gaps between the holding ones must be about
# a bootstrap long.
HOLDING=$(marks "$PREFIX-a" 'Worker retiring: an OPcache restart is waiting for it')
if G=$(echo "$HOLDING" | gaps_ok 4); then
    pass "four workers left one at a time (gaps ms: $G)"
else
    fail "workers did not leave one at a time (gaps ms: $G): $HOLDING"
fi
DONE_AT=$(marks "$PREFIX-a" 'OPcache restart done' | head -1 | cut -d' ' -f1)
LAST_HOLDING=$(echo "$HOLDING" | tail -1 | cut -d' ' -f1)
if [ -n "$DONE_AT" ] && [ -n "$LAST_HOLDING" ] && [ "$DONE_AT" -ge "$LAST_HOLDING" ]; then
    pass "the restart ran after the last of them left"
else
    fail "the restart ran at $DONE_AT, before the last worker holding it left at $LAST_HOLDING"
fi

# Let the replacements that booted while the restart waited be replaced in
# turn too, then reset with no load at all.
sleep 8
BEFORE=$(marks "$PREFIX-a" 'Worker retiring: an OPcache restart is waiting for it' | wc -l | tr -d ' ')
curl -s -o /dev/null "http://127.0.0.1:$A_PORT/x?do=reset"
sleep 12
AFTER=$(marks "$PREFIX-a" 'Worker retiring: an OPcache restart is waiting for it' | wc -l | tr -d ' ')
if [ $((AFTER - BEFORE)) -eq 4 ]; then
    pass "with no load, a second reset replaced all four workers"
else
    fail "with no load, a second reset replaced $((AFTER - BEFORE)) of four workers in 12 s"
fi

fi

if [[ $SCENARIOS == *B* ]]; then
echo "== Scenario B: a lock file the server cannot find"
if [[ $SCENARIOS == *A* ]]; then
    if docker logs "$PREFIX-a" 2>&1 | grep -q 'OPcache restarts not coordinated'; then
        fail "the server with OPcache's memfd lock said restarts are not coordinated"
    else
        pass "no warning with OPcache's memfd lock"
    fi
fi
B_PORT=$(run "$PREFIX-b" -e DOCUMENT_ROOT=/fixtures/www --tmpfs /tmp \
    --security-opt "seccomp=$FIXTURES/no-memfd.json")
LOCK=$(docker exec "$PREFIX-b" sh -c 'for f in /proc/$(pgrep -o oxphp)/fd/*; do readlink "$f"; done' 2>/dev/null | grep -E 'memfd:opcache|ZendSem|^/tmp/#')
case "$LOCK" in
    /tmp/\#*) pass "OPcache fell back to an unnamed file ($LOCK)" ;;
    *) fail "OPcache's lock is not an unnamed file: '$LOCK'; the scenario does not apply" ;;
esac
if docker logs "$PREFIX-b" 2>&1 | grep '"level":"WARN"' | grep -q 'OPcache restarts not coordinated: OPcache runs with shared memory'; then
    pass "the server warned that it does not coordinate restarts"
else
    fail "no warning that restarts are not coordinated (port $B_PORT)"
fi
docker rm -f "$PREFIX-b" >/dev/null 2>&1
OFF_PORT=$(run "$PREFIX-b" -e DOCUMENT_ROOT=/fixtures/www \
    -v "$FIXTURES/opcache_off.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
OFF_CODE=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$OFF_PORT/r.php")
OFF_INI=$(docker exec "$PREFIX-b" php -r 'echo ini_get("opcache.enable");')
if [ "$OFF_CODE" != 200 ] || [ "$OFF_INI" != 0 ]; then
    fail "the server with OPcache off did not come up as such (HTTP $OFF_CODE, opcache.enable '$OFF_INI')"
elif docker logs "$PREFIX-b" 2>&1 | grep -q 'OPcache restarts not coordinated: OPcache runs with shared memory'; then
    fail "with OPcache off, the server warned that it does not coordinate restarts"
else
    pass "no warning with OPcache off"
fi

fi

if [[ $SCENARIOS == *C* ]]; then
echo "== Scenario C: a restart run by a startup that then fails"
C_PORT=$(run "$PREFIX-c" -e DOCUMENT_ROOT=/fixtures/www -e PHP_WORKERS=6 \
    -v "$FIXTURES/auto_start.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
C="http://127.0.0.1:$C_PORT/r.php"
VERNUM=$(docker exec "$PREFIX-c" php-config --vernum)
docker exec "$PREFIX-c" sh -c 'printf "p|O:20:\"OpcacheRestartPoison\":0:{}" > /tmp/sess_poison0123456789abcdef'
curl -s -o /dev/null "$C"
curl -s -o /dev/null "$C?op=sleep&s=3&tag=holder" &
sleep 0.5
curl -s -o /dev/null "$C?op=reset"
# Both start without the cache, while the holder keeps the restart waiting.
curl -s -o /dev/null "$C?op=sleep&s=9&tag=uncached" &
curl -s -o /dev/null "$C?op=sleep_reset&s=5" &
sleep 3.3
CODE=$(curl -s -o /dev/null -w '%{http_code}' -b PHPSESSID=poison0123456789abcdef "$C")
[ "$CODE" = 500 ] && pass "the poisoned startup failed (500)" || fail "the poisoned startup answered $CODE"
sleep 3
curl -s -o /dev/null "$C"
wait
sleep 0.5
curl -s -o /dev/null "$C"
ORDER=$(marks "$PREFIX-c" 'OPcache restart (done|scheduled)|MARK-|poisoned session' \
    | sed -E 's/^[0-9]+ //; s/OPcache restart scheduled.*/scheduled/; s/OPcache restart done.*/done/; s/^PHP: //' \
    | tr '\n' ',' | sed 's/,$//')
if [ "$VERNUM" -ge 80500 ]; then
    # The poisoned startup ran the first restart; the reset after it schedules
    # a second, which the request that started without the cache holds.
    WANT="scheduled,MARK-END holder,poisoned session,done,MARK-RESET true,scheduled,MARK-END uncached,done"
else
    # OPcache's startup comes last: the poisoned one failed before it, and the
    # next startup ran the restart. opcache_reset() refuses while one is pending.
    WANT="scheduled,MARK-END holder,poisoned session,MARK-RESET false,done,MARK-END uncached"
fi
if [ "$ORDER" = "$WANT" ]; then
    pass "PHP $VERNUM: $ORDER"
else
    fail "PHP $VERNUM: got  $ORDER"
    echo "        want $WANT"
fi
fi

if [[ $SCENARIOS == *D* ]]; then
echo "== Scenario D: a turn no replacement frees"
D_PORT=$(run "$PREFIX-d" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/worker.php -e PHP_WORKERS=1:3 -e PHP_WORKERS_IDLE_SECONDS=300 -e QUEUE_WAIT_TIMEOUT_MS=30000)
for _ in $(seq 1 60); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$D_PORT/x")" = 200 ] && break
    sleep 0.25
done
for _ in $(seq 1 8); do
    curl -s -o /dev/null --max-time 30 "http://127.0.0.1:$D_PORT/x?do=busy" &
done
wait
sleep 2
GROWN=$(docker logs "$PREFIX-d" 2>&1 | grep -c 'Scale-up: spawned worker')
if [ "$GROWN" -eq 2 ]; then
    curl -s -o /dev/null "http://127.0.0.1:$D_PORT/x?do=reset"
    sleep 16
    HOLDING=$(marks "$PREFIX-d" 'Worker retiring: an OPcache restart is waiting for it')
    if G=$(echo "$HOLDING" | gaps_ok 3); then
        pass "three workers left with no load and no replacement between them (gaps ms: $G)"
    else
        fail "workers above the minimum did not all leave (gaps ms: $G): $HOLDING"
    fi
else
    fail "the pool grew by $GROWN workers, not 2; the scenario does not apply"
fi
fi

if [[ $SCENARIOS == *E* ]]; then
echo "== Scenario E: a replacement due itself"
E_PORT=$(run "$PREFIX-e" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/worker.php -e PHP_WORKERS=2 -e BOOT_MS=7000 -e QUEUE_WAIT_TIMEOUT_MS=30000)
for _ in $(seq 1 120); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$E_PORT/x")" = 200 ] && break
    sleep 0.25
done
sleep 3
curl -s -o /dev/null "http://127.0.0.1:$E_PORT/x?do=reset"
sleep 20
RETIRES=$(marks "$PREFIX-e" 'Worker retiring: ')
N=$(echo "$RETIRES" | grep -c 'Worker retiring')
LAST=$(echo "$RETIRES" | tail -1)
GAP=$(echo "$RETIRES" | tail -2 | python3 -c 'import sys; t=[int(l.split()[0]) for l in sys.stdin if l.strip()]; print(t[1]-t[0] if len(t)==2 else -1)')
if [ "$N" -eq 3 ] && echo "$LAST" | grep -q 'opened while an OPcache restart was pending' && [ "$GAP" -ge 4000 ]; then
    pass "the first replacement, due itself, served on for $GAP ms after the second worker left"
else
    fail "the first replacement left $GAP ms after the second worker ($N retires): $RETIRES"
fi
fi

# between <name> <from regex> <to regex> <regex> — how many log messages
# matching <regex> come after the first matching <from> and before the first
# matching <to>, or the end of the log when there is none.
between() {
    marks "$1" "$2|$3|$4" | python3 -c '
import re, sys
start, stop, what = (re.compile(p) for p in sys.argv[1:])
n, on = 0, False
for line in sys.stdin:
    msg = line.split(" ", 1)[1]
    if not on and start.search(msg):
        on = True
    elif on and stop.search(msg):
        break
    elif on and what.search(msg):
        n += 1
print(n)
' "$2" "$3" "$4"
}

if [[ $SCENARIOS == *F* ]]; then
echo "== Scenario F: a preloaded pool factory"
F_PORT=$(run "$PREFIX-f" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/worker.php -e PHP_WORKERS=4 -e BOOT_MS=1000 -e POOL=1 \
    -v "$FIXTURES/callbacks_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
for _ in $(seq 1 60); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$F_PORT/x")" = 200 ] && break
    sleep 0.25
done
sleep 2
curl -s -o /dev/null "http://127.0.0.1:$F_PORT/x?do=reset"
sleep 20
# At most one of the replacements that boot while the restart waits made the
# pool's callbacks its own; the others ran another worker's factory.
FACTORY=$(between "$PREFIX-f" 'OPcache restart scheduled' 'OPcache restart done' 'MARK-FACTORY')
RETIRES=$(marks "$PREFIX-f" 'Worker retiring: ' | wc -l | tr -d ' ')
if ! docker logs "$PREFIX-f" 2>&1 | grep -q 'OPcache restart scheduled'; then
    fail "no restart was scheduled; the scenario does not apply"
elif [ "$FACTORY" -lt 2 ]; then
    fail "the factory ran $FACTORY times while the restart waited; the scenario does not apply"
elif docker logs "$PREFIX-f" 2>&1 | grep -q 'OPcache restart done' && [ "$RETIRES" -le 7 ]; then
    pass "the restart ran after $RETIRES replacements; the factory ran $FACTORY times while it waited"
else
    fail "the restart has not run in 20 s, after $RETIRES replacements; the factory ran $FACTORY times while it waited"
fi
fi

if [[ $SCENARIOS == *G* ]]; then
echo "== Scenario G: preloaded task closures"
G_PORT=$(run "$PREFIX-g" -e DOCUMENT_ROOT=/fixtures/www -e PHP_WORKERS=4 -e ASYNC_WORKERS=2 \
    -v "$FIXTURES/callbacks_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
CODES=$(mktemp)
G_END=$(( $(date +%s) + 25 ))
gload() {
    while [ "$(date +%s)" -lt "$G_END" ]; do
        curl -s -o /dev/null --max-time 15 -w '%{http_code}\n' "http://127.0.0.1:$G_PORT/tasks.php" >> "$CODES"
    done
}
gload & gload & gload &
sleep 3
curl -s -o /dev/null "http://127.0.0.1:$G_PORT/r.php?op=reset"
wait
# Requests of the load that ended once the restart had run: it ran with the
# load still on.
AFTER=$(between "$PREFIX-g" 'OPcache restart done' 'MARK-NEVER' 'MARK-LOAD')
WAITED=$(between "$PREFIX-g" 'OPcache restart scheduled' 'OPcache restart done' 'MARK-LOAD')
TOTAL=$(wc -l < "$CODES" | tr -d ' ')
NOT_OK=$(grep -cv '^200$' "$CODES")
rm -f "$CODES"
if [ "$TOTAL" -lt 20 ] || [ "$NOT_OK" -ne 0 ]; then
    fail "$NOT_OK of $TOTAL requests of the load were not 200; the scenario does not apply"
elif ! docker logs "$PREFIX-g" 2>&1 | grep -q 'OPcache restart scheduled'; then
    fail "no restart was scheduled; the scenario does not apply"
elif docker logs "$PREFIX-g" 2>&1 | grep -q 'OPcache restart done' && [ "$AFTER" -ge 3 ]; then
    pass "the restart ran under the load: $WAITED requests ended while it waited, $AFTER after it ran"
else
    fail "the restart did not run under the load: $WAITED requests ended while it waited, $AFTER after it ran"
fi
fi

if [[ $SCENARIOS == *H* ]]; then
echo "== Scenario H: a preloaded factory called on a class not preloaded"
H_PORT=$(run "$PREFIX-h" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/worker.php -e PHP_WORKERS=4 -e BOOT_MS=1000 -e POOL=child \
    -v "$FIXTURES/callbacks_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
for _ in $(seq 1 60); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$H_PORT/x")" = 200 ] && break
    sleep 0.25
done
curl -s -o /dev/null --max-time 30 "http://127.0.0.1:$H_PORT/x?do=bind&s=10" &
sleep 1
curl -s -o /dev/null "http://127.0.0.1:$H_PORT/x?do=reset"
for _ in $(seq 1 45); do
    sleep 1
    docker logs "$PREFIX-h" 2>&1 | grep -q 'OPcache restart done' && break
done
wait
# While the worker that bound the pool is busy, the factory runs only for a
# replacement, on that worker's pool. Workers that hold the restart leave with
# this reason, the four that booted with the cache among them.
FACTORY=$(between "$PREFIX-h" 'OPcache restart scheduled' 'MARK-UNBUSY' 'MARK-FACTORY')
HELD=$(marks "$PREFIX-h" 'Worker retiring: an OPcache restart is waiting for it' | wc -l | tr -d ' ')
# Those that left while it was busy: the other three that booted with the cache,
# each as soon as the replacement of the last was ready, and none of the
# replacements.
LEFT=$(marks "$PREFIX-h" 'Worker retiring: an OPcache restart is waiting for it|MARK-UNBUSY' | sed '/MARK-UNBUSY/,$d')
if ! docker logs "$PREFIX-h" 2>&1 | grep -q 'MARK-UNBUSY'; then
    fail "the worker that bound the pool never became free; the scenario does not apply"
elif G=$(echo "$LEFT" | gaps_ok 3) && ! echo "$G" | tr ' ' '\n' | grep -qE '^([4-9]|[0-9]{2,})[0-9]{3}$'; then
    pass "the three idle workers that booted with the cache left one after another, and no replacement did (gaps ms: $G)"
else
    fail "while a worker held the restart, others left other than the three that booted with the cache, one after another (gaps ms: $G): $LEFT"
fi
if ! docker logs "$PREFIX-h" 2>&1 | grep -q 'OPcache restart scheduled'; then
    fail "no restart was scheduled; the scenario does not apply"
elif [ "$FACTORY" -lt 1 ]; then
    fail "no replacement ran the factory while the worker that bound the pool was busy; the scenario does not apply"
elif ! docker logs "$PREFIX-h" 2>&1 | grep -q 'OPcache restart done'; then
    fail "the restart has not run in 45 s; $HELD workers left holding it"
elif [ "$HELD" -gt 4 ]; then
    pass "$HELD workers left holding the restart: the replacements that ran the factory held it, and those after the pool was bound again did not"
else
    fail "only the $HELD workers that booted with the cache held the restart; the replacements that ran the factory ($FACTORY times) did not"
fi
fi

if [[ $SCENARIOS == *I* ]]; then
echo "== Scenario I: a preloaded trait method in a class not preloaded"
I_PORT=$(run "$PREFIX-i" -e DOCUMENT_ROOT=/fixtures/www -e PHP_WORKERS=4 -e ASYNC_WORKERS=2 \
    -v "$FIXTURES/callbacks_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
# A request that started with the cache holds the restart for 4 s. A request
# that starts without it meanwhile dispatches a task that parks for 8 s, and
# requests keep starting, any of which can run the restart once nothing holds
# it.
curl -s -o /dev/null "http://127.0.0.1:$I_PORT/r.php?op=sleep&s=4&tag=holder" &
sleep 0.5
curl -s -o /dev/null "http://127.0.0.1:$I_PORT/r.php?op=reset"
sleep 0.5
curl -s -o /dev/null --max-time 30 "http://127.0.0.1:$I_PORT/trait_task.php?park=8" &
for _ in $(seq 1 30); do
    curl -s -o /dev/null "http://127.0.0.1:$I_PORT/r.php"
    sleep 0.5
done
wait
HOLDER_END=$(marks "$PREFIX-i" 'MARK-END holder' | head -1 | cut -d' ' -f1)
TASK_END=$(marks "$PREFIX-i" 'MARK-TASK-END' | head -1 | cut -d' ' -f1)
DONE=$(marks "$PREFIX-i" 'OPcache restart done' | head -1 | cut -d' ' -f1)
if [ -z "$HOLDER_END" ] || [ -z "$TASK_END" ] || [ $((TASK_END - HOLDER_END)) -lt 3000 ]; then
    fail "the task did not outlast the request holding the restart by 3 s; the scenario does not apply"
elif [ -z "$DONE" ]; then
    fail "the restart has not run once the task ended"
elif [ $((DONE - HOLDER_END)) -ge 3000 ]; then
    pass "the task held the restart: it ran $((DONE - HOLDER_END)) ms after the request holding it ended, $((TASK_END - HOLDER_END)) ms after which the task did"
else
    fail "the restart ran $((DONE - HOLDER_END)) ms after the request holding it ended, while the task still ran"
fi
fi

if [[ $SCENARIOS == *J* ]]; then
echo "== Scenario J: a class opcache.preload compiled but could not link"
J_PORT=$(run "$PREFIX-j" -e DOCUMENT_ROOT=/fixtures/www -e PHP_WORKERS=2 \
    -v "$FIXTURES/unlinked_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
J="http://127.0.0.1:$J_PORT"
WANT="OpcacheRestartUnlinkedChild parent"
BEFORE="$(curl -s "$J/unlinked.php")|$(curl -s "$J/unlinked.php")"
curl -s -o /dev/null "$J/r.php?op=reset"
FILLED=$(curl -s --max-time 60 "$J/unlinked.php?op=fill")
AFTER="$(curl -s "$J/unlinked.php")|$(curl -s "$J/unlinked.php")"
STATE=$(docker inspect -f '{{.State.Status}} {{.State.ExitCode}}' "$PREFIX-j")
if ! docker logs "$PREFIX-j" 2>&1 | grep -q "Can't preload unlinked class OpcacheRestartUnlinkedChild"; then
    fail "opcache.preload did not leave the class unlinked; the scenario does not apply"
elif [ "$BEFORE" != "$WANT|$WANT" ]; then
    fail "the class did not work before the restart: $BEFORE"
elif ! docker logs "$PREFIX-j" 2>&1 | grep -q 'OPcache restart done' || [ "$FILLED" != filled ]; then
    fail "the restart did not run, or the memory was not filled after it ('$FILLED'); the scenario does not apply"
elif [ "$AFTER" = "$WANT|$WANT" ] && [ "$STATE" = "running 0" ]; then
    pass "the class works after the restart"
else
    fail "after the restart the class gave '$AFTER' and the server is '$STATE'"
fi
docker rm -f "$PREFIX-j" >/dev/null 2>&1
JW_PORT=$(run "$PREFIX-j" -e DOCUMENT_ROOT=/fixtures/www -e WORKER_MODE_ENABLED=true \
    -e ENTRY_FILE=/fixtures/worker/unlinked_worker.php -e PHP_WORKERS=2 \
    -v "$FIXTURES/unlinked_preload.ini:/usr/local/etc/php/conf.d/zz-opcache-restart-coordinator.ini:ro")
sleep 1
POOL=$( { curl -s "http://127.0.0.1:$JW_PORT/x?do=pool" & curl -s "http://127.0.0.1:$JW_PORT/x?do=pool" & wait; } | sort)
if [ "$(echo "$POOL" | grep -c '^made OpcacheRestartUnlinkedChild$')" -eq 1 ] \
    && [ "$(echo "$POOL" | grep -c '^Class OpcacheRestartUnlinkedChild was linked in the memory of the request')" -eq 1 ]; then
    pass "each worker has the class in its own memory: a worker refused the factory of the other one's"
else
    fail "a worker ran the factory of the other one's class: $POOL"
fi
fi

[ "$FAILED" -eq 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit "$FAILED"
