#!/usr/bin/env bash
#
# Integration test for APM database auto-instrumentation.
#
# Exercises the real FFI hook path that the Rust unit tests (which feed strings
# into the pure attribute builders) cannot reach: the before/after callbacks
# reading live PDO arguments and the `$this` object handle, DSN parsing into
# connection metadata, SQL obfuscation into db.statement, the execute span
# reading its SQL from the statement's own queryString, the slow-query timing
# flag, and the db.params capture gate.
#
# Scenario: a script opens `new PDO('sqlite::memory:')` (pdo_sqlite ships in the
# base image — no external DB server), runs a direct query, a prepared
# statement, and a deliberately slow recursive-CTE query. The exported child
# spans must carry:
#   - db.statement (obfuscated — the email literal collapsed to `?`)
#   - db.operation = SELECT
#   - db.system = sqlite
#   - db.statement recovered on the prepared-statement execute span
#   - db.params = [1]   (OTEL_APM_DB_CAPTURE_PARAMS_ENABLED=true)
#   - oxphp.db.slow = true on the slow query (OTEL_APM_SLOW_QUERY_MS=1)
#
# A second scenario reuses the object handle of a connection that failed after
# its DSN was read, for a PDO made without its constructor. Its query span must
# not carry the dead connection's server.address: in one request, and on a
# worker across two requests, where a connection kept from the first request
# must still carry its own attributes in the second.
#
# Assertion is against an OpenTelemetry collector's debug exporter (stdout).
#
# NOT wired into run_all.sh or CI (like tests/graceful_drain.sh) — run manually
# after touching the APM DB hook path (ext/bridge/oxphp_bridge.c,
# src/plugins/ox_apm/hooks, src/plugins/ox_apm/{sql,connection_meta}.rs).
#
# Usage: tests/apm_db_spans.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/apm_db"
# Suffixed with the PID so two runs on one Docker host (two checkouts, two
# sessions) do not remove each other's containers and network.
NET="oxdb-net-$$"
COL="oxdb-col-$$"
SRV="oxdb-srv-$$"
SRVW="oxdb-srvw-$$"
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "$COL" "$SRV" "$SRVW" >/dev/null 2>&1
	docker network rm "$NET" >/dev/null 2>&1
}
trap cleanup EXIT

docker rm -f "$COL" "$SRV" "$SRVW" >/dev/null 2>&1
docker network rm "$NET" >/dev/null 2>&1
docker network create "$NET" >/dev/null

docker run -d --name "$COL" --network "$NET" \
	-v "$FIX/otelcol.yaml":/etc/otelcol/config.yaml:ro \
	otel/opentelemetry-collector:latest --config /etc/otelcol/config.yaml >/dev/null

docker run -d --name "$SRV" --network "$NET" \
	-v "$FIX/db.php":/var/www/html/public/db.php:ro \
	-v "$FIX/reuse.php":/var/www/html/public/reuse.php:ro \
	-v "$FIX/orphan.php":/var/www/html/public/orphan.php:ro \
	-v "$FIX/orphan_lib.php":/var/www/html/orphan_lib.php:ro \
	-e OTEL_ENABLED=true -e OTEL_APM_ENABLED=true \
	-e OTEL_APM_SLOW_QUERY_MS=1 \
	-e OTEL_APM_DB_CAPTURE_PARAMS_ENABLED=true \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
	-e INTERNAL_ADDR=0.0.0.0:9090 \
	-e LOG_LEVEL=error \
	"$IMAGE" >/dev/null

# One worker thread, so both requests of the worker scenario run on it.
docker run -d --name "$SRVW" --network "$NET" \
	-v "$FIX/orphan_worker.php":/var/www/html/worker.php:ro \
	-v "$FIX/orphan_lib.php":/var/www/html/orphan_lib.php:ro \
	-e WORKER_MODE_ENABLED=true -e ENTRY_FILE=/var/www/html/worker.php \
	-e PHP_WORKERS=1 \
	-e OTEL_ENABLED=true -e OTEL_APM_ENABLED=true \
	-e OTEL_EXPORTER_OTLP_ENDPOINT=http://"$COL":4317 \
	-e INTERNAL_ADDR=0.0.0.0:9090 \
	-e LOG_LEVEL=error \
	"$IMAGE" >/dev/null

# Wait for each server's internal health endpoint (max ~30s).
for srv in "$SRV" "$SRVW"; do
	ready=0
	for _ in $(seq 1 30); do
		if docker exec "$srv" wget -q --spider http://127.0.0.1:9090/health 2>/dev/null; then
			ready=1
			break
		fi
		sleep 1
	done
	[ "$ready" = 1 ] || { echo "$srv did not become healthy"; docker logs "$srv" | tail -20; exit 1; }
done

fetch() {
	docker run --rm --network "$NET" curlimages/curl:latest -s --max-time 30 "$1"
}

# Prints, one line each, the spans of the collector's debug output that hold
# the text $1, so the attributes of one span can be checked together.
spans_with() {
	awk -v want="$1" '
		/^Span #/ { if (hit) print blk; blk = ""; hit = 0; inspan = 1; next }
		/^(ScopeSpans|ResourceSpans) #/ { if (hit) print blk; blk = ""; hit = 0; inspan = 0 }
		inspan { blk = blk " " $0; if (index($0, want)) hit = 1 }
		END { if (hit) print blk }'
}

# Drive the fixtures. Capture bodies as positive controls so the span
# assertions can't false-pass off a 404 / parse error.
BODY="$(docker run --rm --network "$NET" curlimages/curl:latest \
	-s --max-time 30 "http://$SRV:80/db.php")"
echo "db.php body: $BODY"
[ "$BODY" = "ok" ] && ok "fixture ran (body=ok)" || bad "fixture ran (body=ok)"

RBODY="$(docker run --rm --network "$NET" curlimages/curl:latest \
	-s --max-time 30 "http://$SRV:80/reuse.php")"
echo "reuse.php body: $RBODY"
[ "$RBODY" = "ok" ] && ok "reuse fixture ran (body=ok)" || bad "reuse fixture ran (body=ok)"

# "ok" means an object made without its constructor took the dead connection's
# handle and ran its query; "missed" means the scenario did not happen.
OBODY="$(fetch "http://$SRV:80/orphan.php")"
echo "orphan.php body: $OBODY"
[ "$OBODY" = "ok" ] && ok "orphan: the dead connection's handle was taken" \
	|| bad "orphan: the dead connection's handle was taken"

W1="$(fetch "http://$SRVW:80/?step=open")"
W2="$(fetch "http://$SRVW:80/?step=query")"
echo "worker bodies: $W1 / $W2"
[ "$W1" = "ok" ] && [ "$W2" = "ok" ] \
	&& ok "orphan worker: the handle was taken in the next request" \
	|| bad "orphan worker: the handle was taken in the next request"

# Let the batch span processor flush to the collector.
sleep 8

LOGS="$(docker logs "$COL" 2>&1)"

# db.statement is obfuscated — the email literal must become `?`.
echo "$LOGS" | grep -qF 'db.statement: Str(SELECT * FROM users WHERE email = ?)' \
	&& ok "query: obfuscated db.statement" || bad "query: obfuscated db.statement"

echo "$LOGS" | grep -qF 'db.operation: Str(SELECT)' \
	&& ok "query: db.operation" || bad "query: db.operation"

# db.system comes from parsing the PDO DSN and looking it up by object handle.
echo "$LOGS" | grep -qF 'db.system: Str(sqlite)' \
	&& ok "connection: db.system=sqlite" || bad "connection: db.system=sqlite"

# The prepared statement's SQL appears on the prepare span (read from args[0])
# and, for PDO, on the execute span (read from PDOStatement::queryString).
echo "$LOGS" | grep -qF 'db.statement: Str(SELECT * FROM users WHERE id = ?)' \
	&& ok "prepared: db.statement (prepare + execute)" \
	|| bad "prepared: db.statement (prepare + execute)"

# db.params captured because OTEL_APM_DB_CAPTURE_PARAMS_ENABLED=true.
echo "$LOGS" | grep -qF 'db.params: Str([1])' \
	&& ok "prepared: db.params captured" || bad "prepared: db.params captured"

# The recursive-CTE query exceeds the 1ms threshold → slow flag.
echo "$LOGS" | grep -qF 'oxphp.db.slow: Str(true)' \
	&& ok "slow: oxphp.db.slow=true" || bad "slow: oxphp.db.slow=true"

# Regression (object-handle reuse): the sensitive statement ($s1, `SELECT ssn`)
# must appear no more often than the benign one ($s2, `SELECT id`) — each on its
# own prepare + execute spans. A leak of $s1's SQL onto $s2's recycled-handle
# execute (the old handle-keyed store's bug) would make `ssn` outnumber `id`.
SSN="$(echo "$LOGS" | grep -cF 'db.statement: Str(SELECT ssn FROM secrets WHERE id = ?)')"
ID="$(echo "$LOGS" | grep -cF 'db.statement: Str(SELECT id FROM secrets WHERE id = ?)')"
echo "reuse: ssn=$SSN id=$ID (expect equal, >= 1)"
[ "$SSN" = "$ID" ] && [ "$SSN" -ge 1 ] \
	&& ok "reuse: no stale-SQL leak across recycled handle" \
	|| bad "reuse: no stale-SQL leak across recycled handle"

# The query span of the object that took the dead connection's handle exists
# and carries none of that connection's attributes.
for sql in 'SELECT ? AS orphan' 'SELECT ? AS orphan_worker'; do
	SPANS="$(echo "$LOGS" | spans_with "db.statement: Str($sql)")"
	if [ -z "$SPANS" ]; then
		bad "$sql: query span exported"
	elif echo "$SPANS" | grep -qF 'stale.invalid'; then
		bad "$sql: no attributes of the dead connection"
		echo "$SPANS" | grep -oE '(server\.address|server\.port|db\.system|db\.name): [A-Za-z]+\([^)]*\)'
	else
		ok "$sql: no attributes of the dead connection"
	fi
done

# A connection the worker kept from its first request keeps its own.
echo "$LOGS" | spans_with 'db.statement: Str(SELECT ? AS kept)' | grep -qF 'db.system: Str(sqlite)' \
	&& ok "worker: a kept connection keeps db.system across requests" \
	|| bad "worker: a kept connection keeps db.system across requests"

echo
echo "apm_db_spans: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
