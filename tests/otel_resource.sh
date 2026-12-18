#!/usr/bin/env bash
#
# Integration test for what an exported span says about the process and the
# request: its resource, the address attributes of its root span, the value
# length limit, and the parent of a child span.
#
#   MAIN  OTEL_SERVICE_NAME next to a service.name in OTEL_RESOURCE_ATTRIBUTES,
#         whose other value is percent-encoded and longer than the value length
#         limit, behind TRUSTED_PROXIES=private.
#           resource: the variable's service.name, the decoded value whole, a
#           service.instance.id that /config shows, telemetry.sdk.language rust,
#           process.runtime.name php and the PHP_VERSION PHP reports.
#           root span: url.scheme, server.address, server.port as $_SERVER has
#           them, from Host, from a trusted proxy's X-Forwarded-* and from an
#           HTTP/2 :authority, and neither for an empty X-Forwarded-Host;
#           network.protocol.version; user_agent.original cut to the limit.
#           child span: its parent is the root span.
#   BAD   OTEL_RESOURCE_ATTRIBUTES with a value that does not decode: the whole
#         list is dropped and logged, and service.name is oxphp.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# Not part of run_all.sh: CI runs it from .github/workflows/e2e.yml against a
# dev image built for each supported PHP version.
#
# Usage: tests/otel_resource.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
COLLECTOR_IMAGE="otel/opentelemetry-collector:0.161.0"
CURL_IMAGE="curlimages/curl:8.22.0"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/otel_resource"
# Suffixed with the PID so two runs on one Docker host do not remove each
# other's containers and network.
NET="oxres-net-$$"
COL="oxres-col-$$"
MAIN="oxres-main-$$"
BAD="oxres-bad-$$"
# Longer than any host name the requests use, shorter than the user agent.
LIMIT=24
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }
# is LABEL GOT WANT
is() {
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi
}

cleanup() {
	docker rm -f "$COL" "$MAIN" "$BAD" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

cleanup
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$ROOT/tests/fixtures/otel_sampling/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	"$COLLECTOR_IMAGE" --config /etc/otelcol/config.yaml >/dev/null

# server NAME RESOURCE_ATTRIBUTES [extra docker args...]
server() {
	local name="$1" attributes="$2"
	shift 2
	docker run -d --name "$name" --network "$NET" \
		-e OTEL_ENABLED=true -e OTEL_APM_ENABLED=true \
		-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
		-e OTEL_TRACES_SAMPLER=always_on \
		-e OTEL_RESOURCE_ATTRIBUTES="$attributes" \
		-e INTERNAL_ADDR=0.0.0.0:9090 \
		-e LOG_LEVEL=error \
		-v "$FIX/origin.php":/var/www/html/public/origin.php:ro \
		"$@" "$IMAGE" >/dev/null
}

server "$MAIN" "service.name=from-attrs,deployment.environment=e2e%20run%2Cone%2Ctwo%2Cthree%2Cfour" \
	-e OTEL_SERVICE_NAME=from-var \
	-e OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT="$LIMIT" \
	-e TRUSTED_PROXIES=private
server "$BAD" "deployment.environment=prod,bad=%zz"

for name in "$MAIN" "$BAD"; do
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
T_HOST=00000000000000000000000000000201
T_FWD=00000000000000000000000000000202
T_H2=00000000000000000000000000000203
T_UA=00000000000000000000000000000204
T_BAD=00000000000000000000000000000205
T_EMPTY=00000000000000000000000000000206
PARENT=00000000000000b1

# get URL TRACE_ID [curl args...] — the response body, CR stripped.
get() {
	local url="$1" trace="$2"
	shift 2
	docker run --rm --network "$NET" "$CURL_IMAGE" -s --max-time 20 \
		-H "traceparent: 00-$trace-$PARENT-01" "$@" "$url" | tr -d '\r'
}
# line KEY — the value origin.php printed for KEY, from get's output on stdin.
line() { sed -n "s/^$1=//p" | head -1; }

RESP_HOST="$(get "http://$MAIN:80/origin.php" "$T_HOST" -H 'Host: shop.example:8080')"
RESP_FWD="$(get "http://$MAIN:80/origin.php" "$T_FWD" \
	-H 'X-Forwarded-Proto: https' -H 'X-Forwarded-Host: [2001:db8::1]')"
RESP_H2="$(get "http://$MAIN:80/origin.php" "$T_H2" --http2-prior-knowledge)"
# curl sends a header given as `Name;` with an empty value.
get "http://$MAIN:80/origin.php" "$T_EMPTY" -H 'X-Forwarded-Host;' >/dev/null
get "http://$MAIN:80/origin.php" "$T_UA" -A 'abcdefghijklmnopqrstuvwxyz0123456789' >/dev/null
get "http://$BAD:80/origin.php" "$T_BAD" >/dev/null
CONFIG="$(docker exec "$MAIN" wget -qO- http://127.0.0.1:9090/config)"
PHP_VERSION_REPORTED="$(printf '%s\n' "$RESP_HOST" | line php)"

# Let the batch span processors flush to the collector.
sleep 8
LOGS="$(docker logs "$COL" 2>&1)"

# span TRACE_ID KIND — the debug exporter's block for the span of kind KIND
# (Server, Internal) in TRACE_ID.
span() {
	printf '%s\n' "$LOGS" | awk -v t="$1" -v k="$2" '
		function flush() { if (trace && kind) { printf "%s", block; done = 1 } }
		/^Span #|^ScopeSpans #|ResourceSpans #/ {
			flush(); if (done) exit
			block = ""; trace = 0; kind = 0
		}
		{ block = block $0 "\n" }
		$0 ~ "Trace ID +: " t "$" { trace = 1 }
		$0 ~ "Kind +: " k "$" { kind = 1 }
		END { if (!done) flush() }'
}
root() { span "$1" Server; }
child() { span "$1" Internal; }
# resource TRACE_ID — the resource attributes of the batch that carries
# TRACE_ID, as "key: Value(...)" lines.
resource() {
	printf '%s\n' "$LOGS" | awk -v t="$1" '
		# A log line of the exporter, timestamp first, opens each batch.
		/ResourceSpans #/ { res = ""; inres = 0 }
		/^Resource attributes:/ { inres = 1; next }
		/^ScopeSpans #/ { inres = 0 }
		inres { res = res $0 "\n" }
		$0 ~ "Trace ID +: " t "$" { printf "%s", res; exit }' | sed 's/^ *-> //'
}
# attr KEY — the value of attribute KEY in a block on stdin, as Str(...) etc.
attr() { sed -n "s/^ *-> $1: //p" | head -1; }
# res KEY — the same for resource lines on stdin.
res() { sed -n "s/^$1: //p" | head -1; }

echo "MAIN: resource"
RES="$(resource "$T_HOST")"
is "service.name is OTEL_SERVICE_NAME's" "$(printf '%s\n' "$RES" | res service.name)" "Str(from-var)"
is "a percent-encoded value is decoded and kept whole, past the length limit" \
	"$(printf '%s\n' "$RES" | res deployment.environment)" "Str(e2e run,one,two,three,four)"
is "telemetry.sdk.language is rust" "$(printf '%s\n' "$RES" | res telemetry.sdk.language)" "Str(rust)"
is "process.runtime.name is php" "$(printf '%s\n' "$RES" | res process.runtime.name)" "Str(php)"
is "process.runtime.version is the PHP_VERSION PHP reports" \
	"$(printf '%s\n' "$RES" | res process.runtime.version)" "Str($PHP_VERSION_REPORTED)"
INSTANCE="$(printf '%s\n' "$RES" | res service.instance.id | sed -n 's/^Str(\(.*\))$/\1/p')"
if printf '%s' "$INSTANCE" | grep -qE '^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$'; then
	ok "service.instance.id is a UUID v4"
else
	bad "service.instance.id is a UUID v4 (got '$INSTANCE')"
fi
case "$CONFIG" in
*"\"service_instance_id\":\"$INSTANCE\""*) ok "/config shows the same service.instance.id" ;;
*) bad "/config shows the same service.instance.id ($CONFIG)" ;;
esac
case "$CONFIG" in
*'"service_name":"from-var"'*) ok "/config shows the service.name exported" ;;
*) bad "/config shows the service.name exported ($CONFIG)" ;;
esac
case "$CONFIG" in
*"\"span_attribute_value_length_limit\":$LIMIT"*) ok "/config shows the value length limit" ;;
*) bad "/config shows the value length limit ($CONFIG)" ;;
esac

# origin TRACE_ID RESPONSE LABEL SCHEME ADDRESS PORT VERSION PHP_NAME
origin() {
	local block
	block="$(root "$1")"
	is "$3: url.scheme" "$(printf '%s\n' "$block" | attr url.scheme)" "Str($4)"
	is "$3: server.address" "$(printf '%s\n' "$block" | attr server.address)" "Str($5)"
	is "$3: server.port" "$(printf '%s\n' "$block" | attr server.port)" "Int($6)"
	is "$3: network.protocol.version" \
		"$(printf '%s\n' "$block" | attr network.protocol.version)" "Str($7)"
	is "$3: REQUEST_SCHEME agrees" "$(printf '%s\n' "$2" | line scheme)" "$4"
	is "$3: SERVER_NAME agrees" "$(printf '%s\n' "$2" | line name)" "$8"
	is "$3: SERVER_PORT agrees" "$(printf '%s\n' "$2" | line port)" "$6"
}

echo "MAIN: root span address"
origin "$T_HOST" "$RESP_HOST" "Host" http shop.example 8080 1.1 shop.example
origin "$T_FWD" "$RESP_FWD" "X-Forwarded-*" https 2001:db8::1 443 1.1 '[2001:db8::1]'
origin "$T_H2" "$RESP_H2" "HTTP/2 :authority" http "$MAIN" 80 2 "$MAIN"
EMPTY="$(root "$T_EMPTY")"
if [ -n "$EMPTY" ]; then
	is "an empty X-Forwarded-Host: no server.address" "$(printf '%s\n' "$EMPTY" | attr server.address)" ""
	is "an empty X-Forwarded-Host: no server.port" "$(printf '%s\n' "$EMPTY" | attr server.port)" ""
else
	bad "an empty X-Forwarded-Host: no server.address (no root span)"
fi

echo "MAIN: value length limit"
is "user_agent.original is cut to $LIMIT characters" \
	"$(root "$T_UA" | attr user_agent.original)" "Str(abcdefghijklmnopqrstuvwx)"

echo "MAIN: child span"
ROOT_ID="$(root "$T_HOST" | sed -n 's/^ *ID *: //p' | head -1)"
if [ -n "$ROOT_ID" ]; then
	is "the child's parent is the root span" \
		"$(child "$T_HOST" | sed -n 's/^ *Parent ID *: //p')" "$ROOT_ID"
else
	bad "the child's parent is the root span (no root span)"
fi

echo "BAD: a resource attribute list that does not decode"
RES="$(resource "$T_BAD")"
is "service.name is the default" "$(printf '%s\n' "$RES" | res service.name)" "Str(oxphp)"
if [ -n "$RES" ]; then
	is "no attribute of the list is kept" "$(printf '%s\n' "$RES" | res deployment.environment)" ""
else
	bad "no attribute of the list is kept (no resource)"
fi
if docker logs "$BAD" 2>&1 | grep -q 'OTEL_RESOURCE_ATTRIBUTES'; then
	ok "the dropped list is logged"
else
	bad "the dropped list is logged"
fi

echo
echo "$PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
