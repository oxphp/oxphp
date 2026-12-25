#!/usr/bin/env bash
#
# Integration test for a SoapFault the application handles. ext/soap turns a
# fatal error raised inside a SoapClient call into a SoapFault, by bailing out
# to a catch of its own. No fatal reaches PHP, so the request answers what the
# application makes of it, in either mode; and in worker mode the bailout left
# behind is no failure of the request, so a run of them must not retire the
# worker through the consecutive-error breaker. The same holds for the fatal of
# a max_execution_time that runs out inside the call: the application's catch
# answers 502, in either mode, and the worker serves on.
#
# The images carry no ext/soap, so this builds one that does on top of IMAGE,
# and removes it afterwards. NOT wired into run_all.sh or CI for that reason.
#
# Usage: tests/worker_soap_fault.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FIX="$ROOT/tests/fixtures/soap_fault"
SOAP_IMAGE="oxphp-soap-fault-test-$$:latest"
NAME="soap_fault_$$"
PASS=0
FAIL=0

ok()  { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }

cleanup() {
	docker rm -f "$NAME" "${NAME}_classic" >/dev/null 2>&1
	docker rmi "$SOAP_IMAGE" >/dev/null 2>&1
}
trap cleanup EXIT

free_port() {
	python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()'
}

# Installed as the official images install it, which makes its ini sort ahead
# of the server's extension.ini, as in an image a user builds the same way. The
# legacy builder, because a BuildKit builder other than the default one does not
# see an image that exists only locally.
printf 'FROM %s\nUSER root\nRUN apk add --no-cache --virtual .soap-build $PHPIZE_DEPS libxml2-dev \\\n && docker-php-ext-install soap && apk del .soap-build\nUSER www-data\n' "$IMAGE" \
	| DOCKER_BUILDKIT=0 docker build -q -t "$SOAP_IMAGE" - >/dev/null || { echo "could not build an image with ext/soap"; exit 1; }

port=$(free_port)
docker run -d --name "$NAME" -p "127.0.0.1:${port}:80" \
	-e WORKER_MODE_ENABLED=true \
	-e ENTRY_FILE=/var/www/html/soap_fault/worker.php \
	-e PHP_WORKERS=1 \
	-e LOG_LEVEL=warn \
	-v "$FIX:/var/www/html/soap_fault:ro" \
	"$SOAP_IMAGE" >/dev/null || { bad "container started"; exit 1; }

for _ in $(seq 1 50); do
	curl -fs -o /dev/null "http://127.0.0.1:${port}/" && break
	sleep 0.2
done

# Four in a row: one past the breaker's threshold of three. Each answers the
# count of requests its worker has served, which goes up by one each time only
# while the same worker serves them.
counts=""
for i in 1 2 3 4; do
	resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/r$i" | tr -d '\n')
	counts="$counts $(printf '%s' "$resp" | sed -n 's/^fault \([0-9]*\)|200$/\1/p')"
	echo "  request $i: $resp"
done
set -- $counts
if [ "$#" -eq 4 ] && [ "$2" -eq $(($1 + 1)) ] && [ "$3" -eq $(($1 + 2)) ] && [ "$4" -eq $(($1 + 3)) ]; then
	ok "every request handled its SoapFault on the same worker"
else
	bad "every request handled its SoapFault on the same worker (counts:$counts)"
fi

resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/timeout" | tr -d '\n')
echo "  timeout: $resp"
if [ "$resp" = "timeout-fault|502" ]; then
	ok "a request that handled the SoapFault of its timeout answers its own 502"
else
	bad "a request that handled the SoapFault of its timeout answers its own 502 (got: $resp)"
fi
resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/r5" | tr -d '\n')
echo "  request 5: $resp"
if [ "$(printf '%s' "$resp" | sed -n 's/^fault \([0-9]*\)|200$/\1/p')" = "$((${4:-0} + 2))" ]; then
	ok "the worker that handled the timeout serves on"
else
	bad "the worker that handled the timeout serves on (got: $resp after count ${4:-none})"
fi

logs=$(docker logs "$NAME" 2>&1)
if printf '%s\n' "$logs" | grep -qF 'request failed'; then
	bad "no request was filed as failed"
	printf '%s\n' "$logs" | grep -F 'request failed' | head -3
else
	ok "no request was filed as failed"
fi

port=$(free_port)
docker run -d --name "${NAME}_classic" -p "127.0.0.1:${port}:80" \
	-e DOCUMENT_ROOT=/var/www/html/soap_fault \
	-e LOG_LEVEL=warn \
	-v "$FIX:/var/www/html/soap_fault:ro" \
	"$SOAP_IMAGE" >/dev/null || { bad "classic container started"; exit 1; }
resp=""
for _ in $(seq 1 50); do
	resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/classic.php" | tr -d '\n')
	[ -n "${resp%|000}" ] && break
	sleep 0.2
done
if [ "$resp" = "fault|200" ]; then
	ok "a classic request that handled its SoapFault answers 200"
else
	bad "a classic request that handled its SoapFault answers 200 (got: $resp)"
fi
resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/timeout.php" | tr -d '\n')
if [ "$resp" = "timeout-fault|502" ]; then
	ok "a classic request that handled the SoapFault of its timeout answers its own 502"
else
	bad "a classic request that handled the SoapFault of its timeout answers its own 502 (got: $resp)"
fi

echo
echo "passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
