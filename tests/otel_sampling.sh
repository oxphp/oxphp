#!/usr/bin/env bash
#
# Integration test for the sampling decision of a request's trace.
#
# With OTel on, the sampler decides when a request's trace context is created,
# and every place the context shows up carries that decision as its sampled
# flag: the traceparent response header, $_SERVER['OXPHP_TRACEPARENT'],
# TraceContext::traceparent() and oxphp_apm_header(), at the top level and
# inside a span. A request the sampler drops exports no span at all, its child
# spans included, and one it keeps exports its root and its children.
#
# Each sampler needs a server of its own:
#   OFF    always_off, sent a sampled parent: every flag says 00, nothing exported.
#   PB     parentbased_always_off: a new trace is dropped with its child span;
#          a sampled parent keeps root and child (the positive control).
#   ON     always_on, sent an unsampled parent: every flag says 01, spans
#          exported. Two tracestate lines come back as one list.
#   WORKER always_off in worker mode: the same flags on the worker's request path.
# OFF and ON run with the profiler on, and get one more request each that calls
# OxPHP\Profile\start(), which resets the request's profiling context
# mid-request; its spans are not counted, as the reset drops the child span.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_sampling.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/otel_sampling"
# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxsmp-net-$$"
COL="oxsmp-col-$$"
OFF="oxsmp-off-$$"
PB="oxsmp-pb-$$"
ON="oxsmp-on-$$"
WRK="oxsmp-wrk-$$"
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "$COL" "$OFF" "$PB" "$ON" "$WRK" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$FIX/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

# server NAME SAMPLER [extra docker args...]
server() {
	local name="$1" sampler="$2"
	shift 2
	docker run -d --name "$name" --network "$NET" \
		-e OTEL_ENABLED=true -e OTEL_APM_ENABLED=true \
		-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
		-e OTEL_TRACES_SAMPLER="$sampler" \
		-e INTERNAL_ADDR=0.0.0.0:9090 \
		-e LOG_LEVEL=error \
		"$@" "$IMAGE" >/dev/null
}

server "$OFF" always_off -v "$FIX/probe.php":/var/www/html/public/probe.php:ro \
	-e PROFILER_ENABLED=true
server "$PB" parentbased_always_off -v "$FIX/probe.php":/var/www/html/public/probe.php:ro
server "$ON" always_on -v "$FIX/probe.php":/var/www/html/public/probe.php:ro \
	-e PROFILER_ENABLED=true
server "$WRK" always_off \
	-v "$FIX/probe.php":/var/www/html/probe.php:ro \
	-v "$FIX/worker.php":/var/www/html/worker.php:ro \
	-e WORKER_MODE_ENABLED=true -e ENTRY_FILE=/var/www/html/worker.php -e PHP_WORKERS=1

for name in "$OFF" "$PB" "$ON" "$WRK"; do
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

# The collector is fresh per run, so fixed trace IDs cannot collide with an
# earlier run's.
T_OFF=00000000000000000000000000000101
T_PB=00000000000000000000000000000102
T_ON=00000000000000000000000000000103
T_TS=00000000000000000000000000000104
T_WRK=00000000000000000000000000000105
T_OFF_PS=00000000000000000000000000000106
T_ON_PS=00000000000000000000000000000107
PARENT=00000000000000a1

# get URL [curl args...] — the response's headers and body, CR stripped.
get() {
	local url="$1"
	shift
	docker run --rm --network "$NET" "$CURL_IMAGE" -s -i --max-time 20 "$@" "$url" | tr -d '\r'
}
# header NAME — a response header's value, from get's output on stdin.
header() { grep -i "^$1: " | head -1 | cut -d' ' -f2-; }
# line KEY — the value probe.php printed for KEY, from get's output on stdin.
line() { sed -n "s/^$1=//p" | head -1; }

# flags RESPONSE LABEL WANT — every place the request's context shows up ends
# with the trace flags WANT.
flags() {
	local resp="$1" label="$2" want="$3" value
	value="$(printf '%s\n' "$resp" | header traceparent)"
	case "$value" in
	*"-$want") ok "$label: traceparent response header ends -$want" ;;
	*) bad "$label: traceparent response header ends -$want (got '$value')" ;;
	esac
	for key in server object header_top header_in_span; do
		value="$(printf '%s\n' "$resp" | line "$key")"
		case "$value" in
		00-*"-$want") ok "$label: $key ends -$want" ;;
		*) bad "$label: $key ends -$want (got '$value')" ;;
		esac
	done
}

RESP_OFF="$(get "http://$OFF:80/probe.php" -H "traceparent: 00-$T_OFF-$PARENT-01")"
RESP_PB_NEW="$(get "http://$PB:80/probe.php")"
RESP_PB="$(get "http://$PB:80/probe.php" -H "traceparent: 00-$T_PB-$PARENT-01")"
RESP_ON="$(get "http://$ON:80/probe.php" -H "traceparent: 00-$T_ON-$PARENT-00")"
RESP_TS="$(get "http://$ON:80/probe.php" -H "traceparent: 00-$T_TS-$PARENT-01" \
	-H "tracestate: a=1" -H "tracestate: b=2")"
RESP_WRK="$(get "http://$WRK:80/" -H "traceparent: 00-$T_WRK-$PARENT-01")"
RESP_OFF_PS="$(get "http://$OFF:80/probe.php?profile_start=1" -H "traceparent: 00-$T_OFF_PS-$PARENT-01")"
RESP_ON_PS="$(get "http://$ON:80/probe.php?profile_start=1" -H "traceparent: 00-$T_ON_PS-$PARENT-00")"

# The trace ID the server started for the request that came without a parent.
T_PB_NEW="$(printf '%s\n' "$RESP_PB_NEW" | header traceparent | cut -d- -f2)"

# Let the batch span processors flush to the collector.
sleep 8
LOGS="$(docker logs "$COL" 2>&1)"

# spans TRACE_ID — how many exported spans carry TRACE_ID.
spans() { printf '%s\n' "$LOGS" | grep -cE "^ *Trace ID +: $1\$"; }

echo "OFF: always_off, sent a sampled parent"
flags "$RESP_OFF" OFF 00
[ "$(spans "$T_OFF")" = 0 ] && ok "OFF: no span exported" \
	|| bad "OFF: no span exported (got $(spans "$T_OFF"))"

echo "PB: parentbased_always_off"
flags "$RESP_PB_NEW" "PB new trace" 00
if [ -n "$T_PB_NEW" ]; then
	[ "$(spans "$T_PB_NEW")" = 0 ] && ok "PB new trace: no span exported, child included" \
		|| bad "PB new trace: no span exported, child included (got $(spans "$T_PB_NEW"))"
else
	bad "PB new trace: response carries a traceparent"
fi
flags "$RESP_PB" "PB sampled parent" 01
[ "$(spans "$T_PB")" = 2 ] && ok "PB sampled parent: root and child exported" \
	|| bad "PB sampled parent: root and child exported (got $(spans "$T_PB"))"

echo "ON: always_on, sent an unsampled parent"
flags "$RESP_ON" ON 01
[ "$(spans "$T_ON")" = 2 ] && ok "ON: root and child exported" \
	|| bad "ON: root and child exported (got $(spans "$T_ON"))"
TS="$(printf '%s\n' "$RESP_TS" | header tracestate)"
[ "$TS" = "a=1,b=2" ] && ok "ON: two tracestate lines come back as one list" \
	|| bad "ON: two tracestate lines come back as one list (got '$TS')"

# after_profile_start RESPONSE LABEL WANT — oxphp_apm_header() after
# OxPHP\Profile\start() still ends with WANT.
after_profile_start() {
	local value
	value="$(printf '%s\n' "$1" | line header_after_profile_start)"
	case "$value" in
	00-*"-$3") ok "$2: header after OxPHP\\Profile\\start() ends -$3" ;;
	*) bad "$2: header after OxPHP\\Profile\\start() ends -$3 (got '$value')" ;;
	esac
}

echo "PROFILE START: the decision survives a mid-request profiling reset"
after_profile_start "$RESP_OFF_PS" OFF 00
after_profile_start "$RESP_ON_PS" ON 01

echo "WORKER: always_off, sent a sampled parent"
flags "$RESP_WRK" WORKER 00
[ "$(spans "$T_WRK")" = 0 ] && ok "WORKER: no span exported" \
	|| bad "WORKER: no span exported (got $(spans "$T_WRK"))"

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
