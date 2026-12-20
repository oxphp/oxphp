#!/usr/bin/env bash
#
# Integration test for PHP's log records exported over OTLP
# (OTEL_LOGS_EXPORTER=otlp).
#
#   CLASSIC  one PHP thread, APM off, the profiler on, an async pool. A
#            warning and an error_log() line arrive once each, with their
#            severity, their source and the request's trace and span; PHP's own
#            line for the warning does not arrive beside it. An error that
#            error_reporting() leaves out, a warning a constructor turns into an
#            exception, one a user handler takes and a repeat that
#            ignore_repeated_errors silences are not exported. A fatal, with its
#            stack trace from PHP 8.5 on; an uncaught exception, with its class.
#            A warning raised in an oxphp_async() task carries the trace of the
#            request that dispatched it; one raised in a profiled request, the
#            request's span. After a fatal PHP writes no line for, a shutdown
#            function's error_log() line is exported. 600 records of 8 KB from
#            one request, more than the collector takes in one request, all
#            arrive.
#   WORKER   one worker thread, APM on. A record logged while the worker
#            boots, before the server is ready, and one logged after its last
#            request carry no trace. A warning, in the request's span or the
#            APM span open around it; a fatal PHP writes no line for
#            (log_errors off) is exported, and the next request's error_log()
#            line still is; an exception the handler lets out, in the form PHP
#            gives an uncaught one; the server's own line about the failed
#            request is not exported, nor PHP's warning, while it starts, about
#            an extension it cannot load (log_errors on).
#   FLOOD    a queue of 64 records: a request that raises 100 000 notices is
#            answered, and /metrics counts the records the queue dropped.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_logs.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/otel_logs"

# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxlogs-net-$$"
COL="oxlogs-col-$$"
CLASSIC="oxlogs-classic-$$"
WORKER="oxlogs-worker-$$"
FLOOD="oxlogs-flood-$$"

PASS=0
FAIL=0
ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }
# is LABEL GOT WANT
is() {
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi
}

cleanup() {
	docker rm -f "$COL" "$CLASSIC" "$WORKER" "$FLOOD" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

PHP_ID="$(docker run --rm --entrypoint php "$IMAGE" -r 'echo PHP_VERSION_ID;')"

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$FIX/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

# server NAME [extra docker args...]
server() {
	local name="$1"
	shift
	docker run -d --name "$name" --network "$NET" \
		-e OTEL_ENABLED=true \
		-e OTEL_SERVICE_NAME="$name" \
		-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
		-e OTEL_LOGS_EXPORTER=otlp \
		-e PHP_WORKERS=1 \
		-e INTERNAL_ADDR=0.0.0.0:9090 \
		"$@" "$IMAGE" >/dev/null
}

# The profiler, with no token: a request that asks for a profile gets one.
server "$CLASSIC" \
	-v "$FIX/logs.php":/var/www/html/public/logs.php:ro \
	-e ASYNC_WORKERS=1 \
	-e PROFILER_ENABLED=true \
	-e LOG_LEVEL=error
# Warn, so that the server's own line about a failed request is in its log.
server "$WORKER" \
	-v "$FIX/worker.php":/var/www/html/worker.php:ro \
	-v "$FIX/startup.ini":/usr/local/etc/php/conf.d/zz-otel-logs.ini:ro \
	-e WORKER_MODE_ENABLED=true -e ENTRY_FILE=/var/www/html/worker.php \
	-e OTEL_APM_ENABLED=true \
	-e LOG_LEVEL=warn
server "$FLOOD" \
	-v "$FIX/logs.php":/var/www/html/public/logs.php:ro \
	-e OTEL_BLRP_MAX_QUEUE_SIZE=64 \
	-e LOG_LEVEL=error

for name in "$CLASSIC" "$WORKER" "$FLOOD"; do
	ready=0
	for _ in $(seq 1 30); do
		if docker exec "$name" wget -q --spider http://127.0.0.1:9090/health 2>/dev/null; then
			ready=1
			break
		fi
		sleep 1
	done
	[ "$ready" = 1 ] || { echo "$name did not become healthy"; docker logs "$name" | tail -20; exit 1; }
done

PARENT=00000000000000c1
# trace N — a trace ID of its own for request N; the collector is fresh per
# run, so fixed IDs cannot collide with an earlier run's.
trace() { printf '000000000000000000000000000004%02d' "$1"; }

# body URL N — send request N in trace N, with `id` N as two digits; prints
# the response body.
body() {
	docker run --rm --network "$NET" "$CURL_IMAGE" -s --max-time 60 \
		-H "traceparent: 00-$(trace "$2")-$PARENT-01" ${3:+-H "$3"} "$1&id=$(printf '%02d' "$2")"
}

C="http://$CLASSIC:80/logs.php"
W="http://$WORKER:80/w"
F="http://$FLOOD:80/logs.php"

body "$C?case=warning" 1 >/dev/null
body "$C?case=error_log" 2 >/dev/null
body "$C?case=masked" 3 >/dev/null
EH_THROW="$(body "$C?case=eh_throw" 4)"
body "$C?case=handled" 5 >/dev/null
ASYNC="$(body "$C?case=async" 6)"
body "$C?case=fatal" 7 >/dev/null
body "$C?case=uncaught" 13 >/dev/null
body "$C?case=profiled" 14 "X-OxPHP-Profile: 1" >/dev/null
body "$C?case=repeated" 15 >/dev/null
body "$C?case=fatal_shutdown" 18 >/dev/null
BURST="$(body "$C?case=burst" 19)"
body "$W?case=warning" 8 >/dev/null
body "$W?case=fatal" 9 >/dev/null
AFTER="$(body "$W?case=after" 10)"
body "$W?case=uncaught" 11 >/dev/null
body "$W?case=apm" 17 >/dev/null
RETIRE="$(body "$W?case=retire" 16)"
FLOODED="$(body "$F?case=flood" 12)"

CONFIG="$(docker exec "$CLASSIC" wget -qO- http://127.0.0.1:9090/config)"
DROPPED="$(docker exec "$FLOOD" wget -qO- http://127.0.0.1:9090/metrics |
	awk '$1 == "oxphp_otel_log_queue_dropped_records_total" { print $2 }')"
WORKER_LOG="$(docker logs "$WORKER" 2>&1)"

# Past the batch processor's one-second schedule delay.
sleep 4
COLLECTED="$(docker logs "$COL" 2>&1)"

SEP="$(printf '\037')"
# records LOGS — one line per log record the debug exporter printed: its own
# lines, leading blanks cut, each followed by \037.
records() {
	printf '%s\n' "$1" | awk '
		function flush() { if (inrec) print rec; inrec = 0; rec = "" }
		/^LogRecord #/ { flush(); inrec = 1; next }
		/^(ResourceLog|ScopeLogs|ResourceSpans|ScopeSpans|Span) #/ { flush(); next }
		/^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T/ { flush(); next }
		inrec { sub(/^ +/, ""); rec = rec $0 "\037" }
		END { flush() }
	'
}
RECORDS="$(records "$COLLECTED")"

# spans LOGS — one line per span the debug exporter printed: its trace ID,
# parent span ID, span ID and name.
spans() {
	printf '%s\n' "$1" | awk '
		function flush() { if (insp) print t " " p " " i " " n; insp = 0; t = p = i = n = "" }
		/^ *Span #/ { flush(); insp = 1; next }
		/^ *(ResourceLog|ScopeLogs|LogRecord|ResourceSpans|ScopeSpans) #/ { flush(); next }
		/^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T/ { flush(); next }
		insp && /^ *Trace ID *:/ { t = $NF }
		insp && /^ *Parent ID *:/ { p = ($NF == ":") ? "-" : $NF }
		insp && /^ *ID *:/ { i = $NF }
		insp && /^ *Name *:/ { sub(/^ *Name *: */, ""); n = $0 }
		END { flush() }
	'
}
SPANS="$(spans "$COLLECTED")"
# root_of N — the ID of the server span of request N.
root_of() { printf '%s\n' "$SPANS" | awk -v t="$(trace "$1")" -v p="$PARENT" '$1 == t && $2 == p { print $3; exit }'; }
# span_named N NAME — the ID of the span NAME in the trace of request N.
span_named() { printf '%s\n' "$SPANS" | awk -v t="$(trace "$1")" -v n="$2" '$1 == t && $4 == n { print $3; exit }'; }

# bodies — the first line of every record's body.
bodies() { printf '%s\n' "$RECORDS" | tr '\037' '\n' | sed -n 's/^Body: //p'; }
# count ERE — how many records have a body that matches ERE.
count() { bodies | grep -cE "$1"; }
# record BODY — the record whose body is the string BODY.
record() { printf '%s\n' "$RECORDS" | grep -F "${SEP}Body: Str($1)${SEP}" | head -1; }
# field RECORD NAME — the value of the record's NAME line.
field() { printf '%s\n' "$1" | tr '\037' '\n' | sed -n "s/^$2: //p" | head -1; }
# attr RECORD NAME — the value of the record's attribute NAME.
attr() { printf '%s\n' "$1" | tr '\037' '\n' | sed -n "s/^-> $2: //p" | head -1; }
# line_of TEXT FILE — the line of the fixture FILE that holds TEXT.
line_of() { grep -nF "$1" "$FIX/$2" | head -1 | cut -d: -f1; }

R="$(record w-01)"
echo "CLASSIC: a warning"
is "it is exported once, without PHP's line for it" "$(count 'w-01[ )]')" 1
is "with PHP's name for its level" "$(field "$R" SeverityText)" "Warning"
is "and the matching severity" "$(field "$R" SeverityNumber)" "Warn(13)"
is "with its error type" "$(attr "$R" php.error.type)" "Str(E_USER_WARNING)"
is "its file" "$(attr "$R" code.file.path)" "Str(/var/www/html/public/logs.php)"
is "and line" "$(attr "$R" code.line.number)" "Int($(line_of '"w-$id"' logs.php))"
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 1)"
is "and span" "$(field "$R" 'Span ID')" "$(root_of 1)"
is "  (which the collector got)" "$([ -n "$(root_of 1)" ] && echo yes)" "yes"
is "sampled, as the request is" "$(field "$R" Flags)" "1"

R="$(record el-02)"
echo "CLASSIC: error_log()"
is "it is exported once" "$(count 'el-02')" 1
is "with no level name" "$(field "$R" SeverityText)" ""
is "at the level PHP logs it with" "$(field "$R" SeverityNumber)" "Info2(10)"
is "without a source" "$(attr "$R" code.file.path)" ""
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 2)"

echo "CLASSIC: what PHP does not log"
is "an error error_reporting() leaves out" "$(count 'm-03')" 0
is "a warning a constructor turns into an exception" "$(count 'nope-04')" 0
is "  (which the script caught)" "$EH_THROW" "ok"
is "a warning a user handler takes" "$(count '^Str\(hw-05')" 0
is "but what the handler logs is exported" "$(count '^Str\(h-hw-05\)')" 1
is "a repeat ignore_repeated_errors silences" "$(count 'r-15[ )]')" 1

R="$(record fatal-07)"
echo "CLASSIC: a fatal"
is "it is exported once" "$(count 'fatal-07[ )]')" 1
is "named as PHP names it" "$(field "$R" SeverityText)" "Fatal error"
is "at the error severity" "$(field "$R" SeverityNumber)" "Error(17)"
is "with its error type" "$(attr "$R" php.error.type)" "Str(E_USER_ERROR)"
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 7)"
if [ "$PHP_ID" -ge 80500 ]; then
	case "$(printf '%s\n' "$R" | tr '\037' '\n')" in
	*'-> code.stacktrace: Str(#0 '*'fatal_in_a_function('*) ok "with the stack trace PHP $PHP_ID keeps" ;;
	*) bad "with the stack trace PHP $PHP_ID keeps ($(attr "$R" code.stacktrace))" ;;
	esac
else
	is "without a stack trace on PHP $PHP_ID" "$(attr "$R" code.stacktrace)" ""
fi

R="$(printf '%s\n' "$RECORDS" | grep -F "${SEP}Body: Str(Uncaught LogsBoom: cu-13" | head -1)"
echo "CLASSIC: an uncaught exception"
is "it is exported once" "$(count 'cu-13')" 1
is "as the text PHP logs for it" "$(field "$R" Body)" \
	"Str(Uncaught LogsBoom: cu-13 in /var/www/html/public/logs.php:$(line_of '"cu-$id"' logs.php)"
is "as the fatal error PHP reports it as" "$(field "$R" SeverityText)" "Fatal error"
is "with PHP's error type for it" "$(attr "$R" php.error.type)" "Str(E_ERROR)"
is "and its class" "$(attr "$R" exception.type)" "Str(LogsBoom)"
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 13)"

R="$(record a-06)"
echo "CLASSIC: an async task"
is "the task ran" "$ASYNC" "ok"
is "its warning is exported once" "$(count 'a-06[ )]')" 1
is "at its severity" "$(field "$R" SeverityNumber)" "Warn(13)"
is "in the trace of the request that dispatched it" "$(field "$R" 'Trace ID')" "$(trace 6)"

R="$(record p-14)"
echo "CLASSIC: a warning in a profiled request"
is "it is exported once" "$(count 'p-14[ )]')" 1
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 14)"
is "and span, not one of the profiler's" "$(field "$R" 'Span ID')" "$(root_of 14)"

echo "CLASSIC: a fatal with log_errors off, then a shutdown function"
is "the fatal is exported" "$(count 'fs-18[ )]')" 1
is "and the shutdown function's error_log() line, which starts as PHP's lines do" \
	"$(count '^Str\(PHP shutdown-18\)')" 1

echo "CLASSIC: 600 records of 8 KB from one request"
is "the request is answered" "$BURST" "ok"
is "every one arrives" "$(count '^Str\(big-19-[0-9]+ ')" 600

echo "CLASSIC: /config"
case "$CONFIG" in
*'"logs_exporter":"otlp"'*) ok "/config shows the logs exporter" ;;
*) bad "/config shows the logs exporter ($CONFIG)" ;;
esac

R="$(record boot-1)"
echo "WORKER: its first boot"
is "a record logged before the server is ready is exported" "$(count '^Str\(boot-1\)')" 1
is "at its level" "$(field "$R" SeverityText)" "Deprecated"
is "in no trace" "$(field "$R" 'Trace ID')" ""

R="$(record ww-08)"
echo "WORKER: a warning"
is "it is exported once" "$(count 'ww-08[ )]')" 1
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 8)"
is "and span" "$(field "$R" 'Span ID')" "$(root_of 8)"

R="$(record apm-17)"
echo "WORKER: a warning inside an APM span"
is "it is exported once" "$(count 'apm-17[ )]')" 1
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 17)"
is "and the APM span" "$(field "$R" 'Span ID')" "$(span_named 17 logs-child)"
is "  (which the collector got)" "$([ -n "$(span_named 17 logs-child)" ] && echo yes)" "yes"

R="$(record sticky-09)"
echo "WORKER: a fatal with log_errors off"
is "it is exported" "$(field "$R" SeverityText)" "Fatal error"
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 9)"
R="$(record "PHP after-10")"
is "the next request ran" "$AFTER" "ok"
is "its error_log() line, which starts as PHP's lines do, is exported" \
	"$(count '^Str\(PHP after-10\)')" 1
is "in its own trace" "$(field "$R" 'Trace ID')" "$(trace 10)"

R="$(printf '%s\n' "$RECORDS" | grep -F "${SEP}Body: Str(" | grep -F 'boom-11' | head -1)"
echo "WORKER: an exception the handler lets out"
is "it is exported once" "$(count 'boom-11')" 1
is "as the text PHP logs for an uncaught one" "$(field "$R" Body)" \
	"Str(Uncaught LogsBoom: boom-11 in /var/www/html/worker.php:$(line_of '"boom-$id"' worker.php)"
is "named as PHP names an uncaught one" "$(field "$R" SeverityText)" "Fatal error"
is "at the error severity" "$(field "$R" SeverityNumber)" "Error(17)"
is "with its class" "$(attr "$R" exception.type)" "Str(LogsBoom)"
is "and where it was thrown" "$(attr "$R" code.file.path)" "Str(/var/www/html/worker.php)"
is "in the request's trace" "$(field "$R" 'Trace ID')" "$(trace 11)"
case "$(attr "$R" exception.stacktrace)" in
'Str(#0 '*) ok "with its stack trace" ;;
*) bad "with its stack trace ($(attr "$R" exception.stacktrace))" ;;
esac

echo "WORKER: after its last request"
is "the request that ends it ran" "$RETIRE" "ok"
is "a record logged after oxphp_worker() returns is exported" "$(count '^Str\(retired-[0-9]+\)')" 1
is "in no trace" "$(field "$(record retired-1)" 'Trace ID')" ""

echo "WORKER: what PHP logs while it starts"
case "$WORKER_LOG" in
*'Unable to load dynamic library'*) ok "  (PHP logged that it could not load an extension)" ;;
*) bad "  (PHP logged that it could not load an extension)" ;;
esac
is "is not exported" "$(count 'PHP Startup')" 0

echo "WORKER: the server's own lines"
case "$WORKER_LOG" in
*'request failed ('*) ok "  (the server logged the failed request)" ;;
*) bad "  (the server logged the failed request)" ;;
esac
is "are not exported" "$(count 'request failed \(')" 0

echo "FLOOD"
is "the request is answered" "$FLOODED" "ok"
if [ -n "$DROPPED" ] && awk -v n="$DROPPED" 'BEGIN { exit !(n > 0) }'; then
	ok "/metrics counts the records the full queue dropped ($DROPPED)"
else
	bad "/metrics counts the records the full queue dropped ('$DROPPED')"
fi

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
