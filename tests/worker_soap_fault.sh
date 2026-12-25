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
# What stays a fatal: one raised outside any SOAP call while another request on
# the worker waits inside one, which ext/soap turns into a SoapFault all the
# same, and one raised after the application caught the SoapFault of a timeout.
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

# A fatal error outside any SOAP call, sent while another request on the same
# worker waits inside one. ext/soap keeps what turns a fatal into a SoapFault
# per thread, so it throws one into the failing request too, where nothing
# catches it: that request answers 500 and counts, as any fatal does.
park_out="$(mktemp)"
curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/park" >"$park_out" &
park_pid=$!
sleep 0.4
resp=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:${port}/fatal")
kill -0 "$park_pid" 2>/dev/null && parked_meanwhile=yes || parked_meanwhile=no
wait "$park_pid"
parked=$(tr -d '\n' <"$park_out")
rm -f "$park_out"
failed=$(docker logs "$NAME" 2>&1 | grep -F 'request failed')
echo "  fatal beside a parked SOAP call: $resp (parked call still waiting: $parked_meanwhile, it answered: $parked)"
if [ "$parked_meanwhile" = yes ] && [ "$parked" = "parked-fault|200" ] && [ "$resp" = "500" ] \
	&& [ "$(printf '%s\n' "$failed" | grep -c .)" = 1 ] \
	&& printf '%s\n' "$failed" | grep -qF 'request failed (bailout in the handler) — 1 in a row'; then
	ok "a fatal beside a request waiting inside a SOAP call answers 500 and counts"
else
	bad "a fatal beside a request waiting inside a SOAP call answers 500 and counts (got: $resp; parked meanwhile: $parked_meanwhile, $parked)"
	printf '%s\n' "$failed"
fi

# The SoapFault of a timeout caught, then a fatal error, three times: the
# timeout the application caught does not make the fatal after it a
# cancellation, so the three count, and the breaker retires the worker. The
# next request is the first of a new one.
for i in 1 2 3; do
	resp=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:${port}/timeout-fatal$i")
	echo "  timeout caught, then a fatal $i: $resp"
done
resp=$(curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/r6" | tr -d '\n')
echo "  request 6: $resp"
logs=$(docker logs "$NAME" 2>&1)
if [ "$resp" = "fault 1|200" ] \
	&& printf '%s\n' "$logs" | grep -qF 'request failed (bailout in the handler) — 3 in a row' \
	&& printf '%s\n' "$logs" | grep -qF 'retired after consecutive request failures'; then
	ok "a fatal after a caught timeout counts, and three retire the worker"
else
	bad "a fatal after a caught timeout counts, and three retire the worker (request 6: $resp)"
	printf '%s\n' "$logs" | grep -F 'request failed' | tail -4
fi

# Answers the count of requests the worker serving it has served.
served_count() {
	curl -s -w '|%{http_code}' "http://127.0.0.1:${port}/$1" | tr -d '\n' | sed -n 's/^fault \([0-9]*\)|200$/\1/p'
}
retires() {
	docker logs "$NAME" 2>&1 | grep -cF 'retired after consecutive request failures'
}

# A deadline that runs out after the application caught the SoapFault of an
# earlier one is a cancellation again: three in a row leave the worker serving.
before=$(served_count r7)
for i in 1 2 3; do
	curl -s -o /dev/null "http://127.0.0.1:${port}/timeout-twice$i"
done
after=$(served_count r8)
echo "  three deadlines after caught timeouts: count $before, then $after"
if [ -n "$before" ] && [ "$after" = "$((before + 4))" ]; then
	ok "a deadline after a caught timeout is still a cancellation"
else
	bad "a deadline after a caught timeout is still a cancellation (count $before, then ${after:-none})"
fi

# A fatal in a shutdown function after a caught timeout counts as well.
retired=$(retires)
for i in 1 2 3; do
	curl -s -o /dev/null "http://127.0.0.1:${port}/timeout-shutdown-fatal$i"
done
after=$(served_count r9)
echo "  three shutdown fatals after caught timeouts: count $after, retires $retired then $(retires)"
if [ "$after" = "1" ] && [ "$(retires)" -eq $((retired + 1)) ]; then
	ok "a fatal in a shutdown function after a caught timeout counts"
else
	bad "a fatal in a shutdown function after a caught timeout counts (count ${after:-none})"
fi

# A request whose shutdown function catches the SoapFault of a timeout ends as
# one that ran to its end: it clears the count, and the fatal after it is the
# first of a new run.
before=$(served_count r10)
curl -s -o /dev/null "http://127.0.0.1:${port}/fatal1"
curl -s -o /dev/null "http://127.0.0.1:${port}/fatal2"
caught=$(curl -s "http://127.0.0.1:${port}/shutdown-timeout" | tr '\n' ' ')
curl -s -o /dev/null "http://127.0.0.1:${port}/fatal3"
after=$(served_count r11)
echo "  two fatals, a timeout caught in a shutdown function ($caught), a fatal: count $before, then $after"
if [ "$caught" = "shutdown-timeout caught " ] && [ -n "$before" ] && [ "$after" = "$((before + 5))" ]; then
	ok "a timeout caught in a shutdown function clears the count"
else
	bad "a timeout caught in a shutdown function clears the count (count $before, then ${after:-none})"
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
