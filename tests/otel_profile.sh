#!/usr/bin/env bash
#
# Integration test for the spans of a profiled request with APM on: which span
# is the parent of which, and which one an event lands on. The profiler buffers
# the calls it sees, so a span opened or an event added while some are still in
# the buffer has to wait for them.
#
#   TRACE     #[Trace] on a function that returns, one that throws and a
#             generator: the decorator's span is a child of the function's own,
#             and what the function calls is a child of the decorator's.
#   EVENTS    #[SlowThreshold], #[MemoryThreshold] and #[Mark]: the event is on
#             the function's own span and on no other, also when it throws.
#   SDK       oxphp_apm_start() / _end() / _trace() and the functions that act on
#             the current span.
#   HOOKS     the span of a database call.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_profile.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/otel_profile"

# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxprof-net-$$"
COL="oxprof-col-$$"
SRV="oxprof-srv-$$"

PASS=0
FAIL=0
ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "$COL" "$SRV" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$FIX/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

docker run -d --name "$SRV" --network "$NET" \
	-v "$FIX/profile.php":/var/www/html/public/profile.php:ro \
	-e OTEL_ENABLED=true -e OTEL_APM_ENABLED=true \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
	-e PROFILER_ENABLED=true \
	-e PHP_WORKERS=1 \
	-e INTERNAL_ADDR=0.0.0.0:9090 \
	-e LOG_LEVEL=error \
	"$IMAGE" >/dev/null

ready=0
for _ in $(seq 1 30); do
	if docker exec "$SRV" wget -q --spider http://127.0.0.1:9090/health 2>/dev/null; then
		ready=1
		break
	fi
	sleep 1
done
[ "$ready" = 1 ] || { echo "server did not become healthy"; docker logs "$SRV" | tail -20; exit 1; }

BODY="$(docker run --rm --network "$NET" "$CURL_IMAGE" -s --max-time 60 \
	-H 'X-OxPHP-Profile: 1' "http://$SRV:80/profile.php")"

# Past the batch processor's delay.
sleep 7
COLLECTED="$(docker logs "$COL" 2>&1)"

# One line per span: the names from the script's outermost call down to the
# span, joined by ">", then " | " and the span's events and `sdk.` attributes.
# `<ID>` stands for the span's own ID.
TREE="$(printf '%s\n' "$COLLECTED" | awk '
	/^ *Span #/ { id = ""; insp = 1; evs = 0; next }
	!insp { next }
	/^ *Parent ID *:/ { p = ($NF == ":") ? "" : $NF; next }
	/^ *ID *:/ { id = $NF; ids[++n] = id; parent[id] = p; next }
	/^ *Name *:/ { sub(/^ *Name *: */, ""); name[id] = $0; next }
	/^ *Events:/ { evs = 1; next }
	/^ *(ResourceSpans|ScopeSpans) #/ { insp = 0; next }
	evs && /-> Name:/ { sub(/.*-> Name: /, ""); extra[id] = extra[id] " " $0; next }
	/-> sdk\./ { sub(/.*-> /, ""); gsub(id, "<ID>"); extra[id] = extra[id] " " $0 }
	END {
		for (i = 1; i <= n; i++) {
			path = name[ids[i]]
			for (q = parent[ids[i]]; q in name && parent[q] in name; q = parent[q]) path = name[q] ">" path
			print path " |" extra[ids[i]]
		}
	}' | sort -u)"

# has LABEL PATTERN — a line of the tree ends in, or is, PATTERN (extended).
has()    { if printf '%s\n' "$TREE" | grep -qE "$2"; then ok "$1"; else bad "$1"; fi; }
hasnot() { if printf '%s\n' "$TREE" | grep -qE "$2"; then bad "$1"; else ok "$1"; fi; }
# count LABEL PATTERN N
count()  {
	local got
	got="$(printf '%s\n' "$TREE" | grep -cE "$2")"
	if [ "$got" = "$3" ]; then ok "$1"; else bad "$1 (got $got, want $3)"; fi
}

if [ "$BODY" = "profiled" ]; then ok "the request was profiled"; else bad "the request was profiled (got '$BODY')"; fi

echo "TRACE"
has "the decorator's span is a child of the function's" '(^|>)trace_caller>traced>trace-span \|$'
has "what the function calls is in the decorator's span" '(^|>)trace_caller>traced>trace-span>inside \|$'
has "the call before it is not" '(^|>)trace_caller>before \|$'
has "nor the one after it" '(^|>)trace_caller>behind \|$'
has "a function that throws" '(^|>)traced_throws>trace-throw-span \| exception$'
has "and what it calls" '(^|>)traced_throws>trace-throw-span>inside \|$'
has "a generator" '(^|>)traced_generator>trace-gen-span \|$'
has "what it calls" '(^|>)traced_generator>trace-gen-span>inside \|$'
has "what runs while it is paused is not in it" '(^|>)generator_caller>before \|$'

echo "EVENTS"
has "slow: the function's own span" '(^|>)slow_returns \| slow$'
has "slow, when it throws" '(^|>)slow_caller>slow_throws \| slow$'
count "slow: no other span" '\|.* slow( |$)' 2
has "memory: the function's own span" '(^|>)memory_returns \| memory_spike$'
has "memory, when it throws" '(^|>)memory_caller>memory_throws \| memory_spike$'
count "memory: no other span" '\|.* memory_spike( |$)' 2
has "mark: the function's own span" '(^|>)mark_caller>marked \| marked-event$'
count "mark: no other span" '\|.* marked-event( |$)' 1

echo "SDK"
has "oxphp_apm_start(): a child of the function, with its attribute and event" \
	'(^|>)sdk>sdk-span \| sdk\.where: Str\(on-the-span\) event-on-the-span$'
has "a call before oxphp_apm_end() is in the span" '(^|>)sdk>sdk-span>inside \|$'
has "a call before oxphp_apm_start() is not" '(^|>)sdk>before \|$'
has "nor one after oxphp_apm_end()" '(^|>)sdk>behind \|$'
has "with no span of its own open, they act on the function's" \
	'(^|>)sdk \| sdk\.span_id: Str\(<ID>\) sdk\.header: Str\(00-[0-9a-f]{32}-<ID>-01\) event-on-the-function$'
has "oxphp_apm_trace(): a child of the function" '(^|>)callback>callback-span \|$'
has "the callback is in the span" '(^|>)callback>callback-span>in_callback>inside \|$'
has "the call after it is not" '(^|>)callback>behind \|$'

echo "HOOKS"
has "a database call is in the function that made it" '(^|>)database>[^>]*(SELECT|query)[^>]* \|$'
has "a call before it is not in its span" '(^|>)database>before \|$'
has "nor one after it" '(^|>)database>behind \|$'
hasnot "no call is in it" '(^|>)database>[^>]*(SELECT|query)[^>]*>'

if [ "$FAIL" -ne 0 ]; then
	echo "Spans received:"
	printf '%s\n' "$TREE" | sed 's/^/    /'
fi
echo "Passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
