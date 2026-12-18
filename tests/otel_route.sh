#!/usr/bin/env bash
#
# Integration test for the name of a root span: the route a script sets with
# oxphp_apm_route(), and the request method as the span knows it.
#
#   CLASSIC  per-request scripts, APM left off, one worker thread.
#              a route names the span and is its http.route; the last one set
#              wins, an empty one takes it back; one set before
#              oxphp_finish_request() or before a stream starts is used, one
#              set after oxphp_finish_request() by neither its own request nor
#              the next; a route that is not a string, or a call with other
#              than one argument, throws PHP's own TypeError or
#              ArgumentCountError and leaves the route set earlier; a method
#              the span does not know is _OTHER; the span's status is unset
#              below 500 and an error without a message at 500.
#   WORKER   worker mode, APM on, one worker thread,
#            OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS=" GET , FOO".
#              a route set after oxphp_finish_request() does not reach the
#              next request; two requests that overlap on the thread keep a
#              route each; the variable's methods are known, the default's
#              others are not, and /config shows the list.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_route.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/otel_route"
# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxroute-net-$$"
COL="oxroute-col-$$"
CLASSIC="oxroute-classic-$$"
WORKER="oxroute-worker-$$"
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }
# is LABEL GOT WANT
is() {
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi
}

cleanup() {
	docker rm -f "$COL" "$CLASSIC" "$WORKER" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$ROOT/tests/fixtures/otel_sampling/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

# server NAME [extra docker args...]
server() {
	local name="$1"
	shift
	docker run -d --name "$name" --network "$NET" \
		-e OTEL_ENABLED=true \
		-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
		-e OTEL_TRACES_SAMPLER=always_on \
		-e PHP_WORKERS=1 \
		-e INTERNAL_ADDR=0.0.0.0:9090 \
		-e LOG_LEVEL=error \
		"$@" "$IMAGE" >/dev/null
}

server "$CLASSIC" -v "$FIX/route.php":/var/www/html/public/route.php:ro \
	-v "$FIX/bad_route.php":/var/www/html/public/bad_route.php:ro
server "$WORKER" -v "$FIX/worker.php":/var/www/html/worker.php:ro \
	-e OTEL_APM_ENABLED=true \
	-e WORKER_MODE_ENABLED=true -e ENTRY_FILE=/var/www/html/worker.php \
	-e OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS=" GET , FOO"

for name in "$CLASSIC" "$WORKER"; do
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

PARENT=00000000000000b1
# trace N — a trace ID of its own for request N; the collector is fresh per
# run, so fixed IDs cannot collide with an earlier run's.
trace() { printf '000000000000000000000000000003%02d' "$1"; }

# get URL N [curl args...] — send the request in trace N, body discarded.
get() {
	local url="$1" n="$2"
	shift 2
	docker run --rm --network "$NET" "$CURL_IMAGE" -s -o /dev/null --max-time 20 \
		-H "traceparent: 00-$(trace "$n")-$PARENT-01" "$@" "$url"
}

# body URL N — the response body of the request sent in trace N.
body() {
	docker run --rm --network "$NET" "$CURL_IMAGE" -s --max-time 20 \
		-H "traceparent: 00-$(trace "$2")-$PARENT-01" "$1"
}

C="http://$CLASSIC:80/route.php"
B="http://$CLASSIC:80/bad_route.php"
W="http://$WORKER:80/w"

get "$C?route=%2Fusers%2F%7Bid%7D" 1
get "$C?route=%2Ffirst&then=%2Fsecond" 2
get "$C?route=%2Ffirst&then=" 3
get "$C" 4
get "$C?finish=after&route=%2Flate" 5
get "$C" 6
get "$C" 7 -X FOO
get "$C?finish=before&route=%2Fearly" 8
get "$C?finish=stream&route=%2Fstreamed" 9
get "$C?status=404" 10
get "$C?status=500" 17
INT="$(body "$B?call=int" 18)"
NULL="$(body "$B?call=null" 19)"
TRUE="$(body "$B?call=true" 20)"
STRINGABLE="$(body "$B?call=stringable" 21)"
NONE="$(body "$B?call=none" 22)"
TWO="$(body "$B?call=two" 23)"

get "$W?finish=after&route=%2Flate" 11
get "$W" 12
# A parks for two seconds with its route set; B runs on the same thread meanwhile.
get "$W?route=%2Fslow&sleep=2" 13 &
SLOW=$!
sleep 0.8
get "$W?route=%2Ffast" 14
wait "$SLOW"
get "$W?route=%2Fm" 15 -X FOO
get "$W?route=%2Fm" 16 -X POST
CONFIG="$(docker exec "$WORKER" wget -qO- http://127.0.0.1:9090/config)"

# Let the batch span processors flush to the collector.
sleep 8
LOGS="$(docker logs "$COL" 2>&1)"

# root N — the debug exporter's block for the server span of trace N.
root() {
	printf '%s\n' "$LOGS" | awk -v t="$(trace "$1")" '
		function flush() { if (trace && kind) { printf "%s", block; done = 1 } }
		/^Span #|^ScopeSpans #|ResourceSpans #/ {
			flush(); if (done) exit
			block = ""; trace = 0; kind = 0
		}
		{ block = block $0 "\n" }
		$0 ~ "Trace ID +: " t "$" { trace = 1 }
		$0 ~ "Kind +: Server$" { kind = 1 }
		END { if (!done) flush() }'
}
# name N — the name of trace N's server span.
name() { root "$1" | sed -n 's/^ *Name *: //p' | head -1; }
# attr N KEY — the value of attribute KEY on trace N's server span.
attr() { root "$1" | sed -n "s/^ *-> $2: //p" | head -1; }
# status N — trace N's server span status code and message, "code/message".
status() {
	local block
	block="$(root "$1")"
	printf '%s/%s' "$(printf '%s\n' "$block" | sed -n 's/^ *Status code *: //p' | head -1)" \
		"$(printf '%s\n' "$block" | sed -n 's/^ *Status message *: *//p' | head -1)"
}
# at N WHICH — trace N's server span "Start time" or "End time", in seconds
# into its day.
at() {
	root "$1" | sed -n "s/^ *$2 *: //p" | head -1 |
		awk '{ split($2, t, ":"); printf "%.6f", t[1] * 3600 + t[2] * 60 + t[3] }'
}

echo "CLASSIC: route"
is "a route names the span" "$(name 1)" "GET /users/{id}"
is "the route is http.route" "$(attr 1 http.route)" "Str(/users/{id})"
is "url.path stays the path" "$(attr 1 url.path)" "Str(/route.php)"
is "the last route set wins" "$(name 2)" "GET /second"
is "an empty route takes it back" "$(name 3)" "GET /route.php"
is "without a route: no http.route" "$(attr 3 http.route)" ""
is "without a route the path names the span" "$(name 4)" "GET /route.php"
is "a route set after oxphp_finish_request() is not used" "$(name 5)" "GET /route.php"
is "nor does the next request get it" "$(name 6)" "GET /route.php"
is "a route set before oxphp_finish_request() is used" "$(name 8)" "GET /early"
is "a route set before a stream starts is used" "$(name 9)" "GET /streamed"

echo "CLASSIC: a route that is not a string"
NOT_STRING="TypeError: oxphp_apm_route(): Argument #1 (\$route) must be of type string"
is "an int is a TypeError" "$INT" "$NOT_STRING, int given"
is "so is null" "$NULL" "$NOT_STRING, null given"
is "and true" "$TRUE" "$NOT_STRING, true given"
is "and an object with __toString()" "$STRINGABLE" "$NOT_STRING, Path given"
is "no argument is an ArgumentCountError" "$NONE" \
	"ArgumentCountError: oxphp_apm_route() expects exactly 1 argument, 0 given"
is "and so are two" "$TWO" \
	"ArgumentCountError: oxphp_apm_route() expects exactly 1 argument, 2 given"
is "the route set earlier stays" "$(name 18)" "GET /kept"
is "after an ArgumentCountError too" "$(name 22)" "GET /kept"

echo "CLASSIC: status"
is "a 2xx leaves the span status unset" "$(status 4)" "Unset/"
is "a 4xx leaves it unset too" "$(status 10)" "Unset/"
is "a 5xx is an error without a message" "$(status 17)" "Error/"

echo "CLASSIC: method"
is "an unknown method is HTTP in the name" "$(name 7)" "HTTP /route.php"
is "an unknown method is _OTHER" "$(attr 7 http.request.method)" "Str(_OTHER)"
is "its spelling is http.request.method_original" "$(attr 7 http.request.method_original)" "Str(FOO)"
is "a known method has no http.request.method_original" "$(attr 4 http.request.method_original)" ""

echo "WORKER: route"
# On one worker thread, B can start after A and end before it only while A is
# parked: without that, the two routes never shared the thread.
A0="$(at 13 'Start time')" A1="$(at 13 'End time')"
B0="$(at 14 'Start time')" B1="$(at 14 'End time')"
if awk -v a0="$A0" -v a1="$A1" -v b0="$B0" -v b1="$B1" \
	'BEGIN { exit !(a0 != "" && b0 != "" && a0 < b0 && b1 < a1) }'; then
	ok "the second request ran while the first was parked"
else
	bad "the second request ran while the first was parked (A $A0-$A1, B $B0-$B1)"
fi
is "a route set after oxphp_finish_request() is not used" "$(name 11)" "GET /w"
is "nor does the next request get it" "$(name 12)" "GET /w"
is "a parked request keeps its route" "$(name 13)" "GET /slow"
is "the request that ran meanwhile keeps its own" "$(name 14)" "GET /fast"

echo "WORKER: known methods from the variable"
is "a method the variable lists is known" "$(name 15)" "FOO /m"
is "a known method is itself" "$(attr 15 http.request.method)" "Str(FOO)"
is "a default method the variable leaves out is not" "$(name 16)" "HTTP /m"
is "and keeps its spelling" "$(attr 16 http.request.method_original)" "Str(POST)"
case "$CONFIG" in
*'"http_known_methods":["GET","FOO"]'*) ok "/config shows the known methods" ;;
*) bad "/config shows the known methods ($CONFIG)" ;;
esac

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
