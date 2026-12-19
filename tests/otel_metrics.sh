#!/usr/bin/env bash
#
# Integration test for the http.server.request.duration metric.
#
#   OFF   OTEL_ENABLED=true without OTEL_METRICS_EXPORTER: spans go out, the
#         metric does not, not even when the server stops.
#   GRPC  OTEL_METRICS_EXPORTER=otlp over gRPC, spans sampled out, an export
#         interval of an hour: nothing before the server stops, then
#         one point per attribute set with every request counted, whether
#         sampled or not; the attributes; cumulative explicit-bucket
#         histograms with the bucket bounds of the HTTP conventions;
#         /config and /metrics.
#   HTTP  over http/protobuf, a one-second interval, delta temporality and
#         exponential histograms: the points arrive while the server runs.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_metrics.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ROUTE="$ROOT/tests/fixtures/otel_route/route.php"

# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxmetrics-net-$$"
COL="oxmetrics-col-$$"
OFF="oxmetrics-off-$$"
GRPC="oxmetrics-grpc-$$"
HTTP="oxmetrics-http-$$"

PASS=0
FAIL=0
ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }
# is LABEL GOT WANT
is() {
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi
}

cleanup() {
	docker rm -f "$COL" "$OFF" "$GRPC" "$HTTP" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$ROOT/tests/fixtures/otel_metrics/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

# server NAME SERVICE [extra docker args...]
server() {
	local name="$1" service="$2"
	shift 2
	docker run -d --name "$name" --network "$NET" \
		-v "$ROUTE":/var/www/html/public/route.php:ro \
		-e OTEL_ENABLED=true \
		-e OTEL_SERVICE_NAME="$service" \
		-e PHP_WORKERS=1 \
		-e INTERNAL_ADDR=0.0.0.0:9090 \
		-e LOG_LEVEL=error \
		"$@" "$IMAGE" >/dev/null
}

server "$OFF" off \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
	-e OTEL_TRACES_SAMPLER=always_on
server "$GRPC" grpc \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
	-e OTEL_TRACES_SAMPLER=always_off \
	-e OTEL_METRICS_EXPORTER=otlp \
	-e OTEL_METRIC_EXPORT_INTERVAL=3600000
server "$HTTP" http \
	-e OTEL_EXPORTER_OTLP_PROTOCOL=http/protobuf \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4318 \
	-e OTEL_TRACES_SAMPLER=always_on \
	-e OTEL_METRICS_EXPORTER=otlp \
	-e OTEL_METRIC_EXPORT_INTERVAL=1000 \
	-e OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE=delta \
	-e OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION=base2_exponential_bucket_histogram

for name in "$OFF" "$GRPC" "$HTTP"; do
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

# get URL [curl args...] — send a request, body discarded.
get() {
	local url="$1"
	shift
	docker run --rm --network "$NET" "$CURL_IMAGE" -s -o /dev/null --max-time 20 "$@" "$url"
}

# Five requests to each server: two with one route, a 500 with another, one
# with a method nothing knows and one without a route.
for name in "$OFF" "$GRPC" "$HTTP"; do
	u="http://$name:80/route.php"
	get "$u?route=%2Fusers%2F%7Bid%7D"
	get "$u?route=%2Fusers%2F%7Bid%7D"
	get "$u?status=500&route=%2Fboom"
	get "$u" -X FOO
	get "$u"
done

GRPC_CONFIG="$(docker exec "$GRPC" wget -qO- http://127.0.0.1:9090/config)"
GRPC_METRICS="$(docker exec "$GRPC" wget -qO- http://127.0.0.1:9090/metrics)"

# Long enough for the HTTP server's one-second exports and the OFF server's
# span batches; far short of the GRPC server's one-hour interval.
sleep 6
RUNNING="$(docker logs "$COL" 2>&1)"

docker stop -t 20 "$OFF" "$GRPC" "$HTTP" >/dev/null
sleep 2
STOPPED="$(docker logs "$COL" 2>&1)"

# points LOGS — one line per data point of http.server.request.duration:
# service|scope|data type|temporality|count|method|route|status|scheme|
# protocol version|error.type|method_original|first bound|last bound
points() {
	printf '%s\n' "$1" | awk '
		function emit() {
			if (inpoint)
				print svc "|" scope "|" dtype "|" temp "|" count "|" a["http.request.method"] "|" \
					a["http.route"] "|" a["http.response.status_code"] "|" a["url.scheme"] "|" \
					a["network.protocol.version"] "|" a["error.type"] "|" \
					a["http.request.method_original"] "|" first "|" last
			inpoint = 0
			split("", a)
		}
		# The first line of a resource comes after the log prefix of the collector.
		/ResourceMetrics #|ResourceSpans #/ {
			emit(); inmetrics = ($0 ~ /ResourceMetrics #/); svc = ""; next
		}
		/-> service\.name: Str\(/ && !inpoint && svc == "" {
			v = $0; sub(/.*-> service\.name: Str\(/, "", v); sub(/\)$/, "", v); svc = v; next
		}
		/^InstrumentationScope / { emit(); scope = $2; next }
		/^Metric #/ { emit(); name = ""; dtype = ""; temp = ""; next }
		/-> Name: / && !inpoint { v = $0; sub(/.*-> Name: /, "", v); name = v; next }
		/-> DataType: / { v = $0; sub(/.*-> DataType: /, "", v); dtype = v; next }
		/-> AggregationTemporality: / {
			v = $0; sub(/.*-> AggregationTemporality: /, "", v); temp = v; next
		}
		/^(Exponential)?HistogramDataPoints #/ {
			emit()
			if (inmetrics && name == "http.server.request.duration") {
				inpoint = 1; count = ""; first = ""; last = ""
			}
			next
		}
		inpoint && /^ *-> / {
			k = $0; sub(/^ *-> /, "", k); v = k; sub(/: .*/, "", k); sub(/^[^:]*: /, "", v)
			a[k] = v; next
		}
		inpoint && /^Count: / { count = $2; next }
		inpoint && /^ExplicitBounds #/ { if (first == "") first = $3; last = $3; next }
		END { emit() }'
}

# spans LOGS SERVICE — how many spans SERVICE exported.
spans() {
	printf '%s\n' "$1" | awk -v s="$2" '
		/ResourceMetrics #|ResourceSpans #/ { inspans = ($0 ~ /ResourceSpans #/); svc = "" }
		/-> service\.name: Str\(/ && svc == "" { v = $0; sub(/.*Str\(/, "", v); sub(/\)$/, "", v); svc = v }
		inspans && /^Span #/ && svc == s { n++ }
		END { print n + 0 }'
}

# of LOGS SERVICE — the data points of SERVICE.
of() { points "$1" | awk -F'|' -v s="$2" '$1 == s'; }
# total LOGS SERVICE — the requests SERVICE's data points count.
total() { of "$1" "$2" | awk -F'|' '{ n += $5 } END { print n + 0 }'; }
# field LOGS SERVICE ROUTE METHOD N — field N of SERVICE's point for ROUTE
# (as the debug exporter prints it, or empty for none) and METHOD.
field() {
	of "$1" "$2" | awk -F'|' -v r="$3" -v m="$4" -v n="$5" '$7 == r && $6 == m { print $n; exit }'
}
# sum LOGS SERVICE ROUTE METHOD — the requests counted for ROUTE and METHOD.
sum() {
	of "$1" "$2" | awk -F'|' -v r="$3" -v m="$4" '$7 == r && $6 == m { n += $5 } END { print n + 0 }'
}

USERS='Str(/users/{id})'

echo "OFF: no OTEL_METRICS_EXPORTER"
is "its spans are exported" "$(spans "$STOPPED" off)" "5"
is "the metric is not, not even when it stops" "$(of "$STOPPED" off | wc -l | tr -d ' ')" "0"

echo "GRPC: spans sampled out, an hour's interval"
is "no spans" "$(spans "$STOPPED" grpc)" "0"
is "nothing before the interval is up" "$(of "$RUNNING" grpc | wc -l | tr -d ' ')" "0"
is "the server's stop exports every request" "$(total "$STOPPED" grpc)" "5"
is "one point counts both requests of a route" "$(sum "$STOPPED" grpc "$USERS" 'Str(GET)')" "2"
is "and is the only one for it" "$(of "$STOPPED" grpc | awk -F'|' -v r="$USERS" '$7==r && $6=="Str(GET)"' | wc -l | tr -d ' ')" "1"
is "the scope is oxphp" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 2)" "oxphp"
is "a histogram" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 3)" "Histogram"
is "cumulative by default" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 4)" "Cumulative"
is "the conventions' first bucket bound" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 13)" "0.005000"
is "and their last" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 14)" "10.000000"
is "the status code" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 8)" "Int(200)"
is "the scheme" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 9)" "Str(http)"
is "the protocol version" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 10)" "Str(1.1)"
is "no error.type below 500" "$(field "$STOPPED" grpc "$USERS" 'Str(GET)' 11)" ""
is "a 500 carries error.type" "$(field "$STOPPED" grpc 'Str(/boom)' 'Str(GET)' 11)" "Str(500)"
is "and its status code" "$(field "$STOPPED" grpc 'Str(/boom)' 'Str(GET)' 8)" "Int(500)"
is "an unknown method is _OTHER" "$(sum "$STOPPED" grpc '' 'Str(_OTHER)')" "1"
is "without its spelling" "$(field "$STOPPED" grpc '' 'Str(_OTHER)' 12)" ""
is "a request without a route has no http.route" "$(sum "$STOPPED" grpc '' 'Str(GET)')" "1"
case "$GRPC_CONFIG" in
*'"metrics_exporter":"otlp"'*) ok "/config shows the metrics exporter" ;;
*) bad "/config shows the metrics exporter ($GRPC_CONFIG)" ;;
esac
case "$GRPC_CONFIG" in
*'"metric_export_interval_ms":3600000'*) ok "/config shows the export interval" ;;
*) bad "/config shows the export interval ($GRPC_CONFIG)" ;;
esac
case "$GRPC_METRICS" in
*'oxphp_otel_metric_export_failures_total 0'*) ok "/metrics shows the failed metric export counter" ;;
*) bad "/metrics shows the failed metric export counter" ;;
esac

echo "HTTP: http/protobuf, one-second interval, delta, exponential"
is "its spans are exported" "$(spans "$STOPPED" http)" "5"
is "every request counted while it runs" "$(total "$RUNNING" http)" "5"
is "exponential histograms" "$(field "$RUNNING" http "$USERS" 'Str(GET)' 3)" "ExponentialHistogram"
is "delta temporality" "$(field "$RUNNING" http "$USERS" 'Str(GET)' 4)" "Delta"
is "nothing counted twice by the stop" "$(total "$STOPPED" http)" "5"

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
