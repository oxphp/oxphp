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
# the worker waits inside one, or while a Fiber of the same request is suspended
# inside one, which ext/soap turns into a SoapFault all the same; and one raised
# after the application caught the SoapFault of a timeout.
#
# So does the one the server ends a request with when the time to drain runs out.
#
# And for what ext/soap keeps on the thread for the length of a call: requests
# that wait inside SOAP calls on one worker each go on with their own, and with the
# description of the service they began with, whatever becomes of it in the worker's
# memory cache.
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
	docker rm -f "$NAME" "${NAME}_classic" "${NAME}_overlap" "${NAME}_no_server" >/dev/null 2>&1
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
# worker waits inside one: that request answers 500 and counts, as any fatal does,
# and the one that waits gets no fault of it.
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
if [ "$parked_meanwhile" = yes ] && [ "$parked" = "no-fault|200" ] && [ "$resp" = "500" ] \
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
docker run -d --name "${NAME}_overlap" -p "127.0.0.1:${port}:80" \
	-e WORKER_MODE_ENABLED=true \
	-e ENTRY_FILE=/var/www/html/soap_fault/overlap_worker.php \
	-e PHP_WORKERS=1 \
	-e ASYNC_WORKERS=1 \
	-e DRAIN_TIMEOUT_SECONDS=1 \
	-e LOG_LEVEL=warn \
	-v "$FIX:/var/www/html/soap_fault:ro" \
	"$SOAP_IMAGE" >/dev/null || { bad "overlap container started"; exit 1; }
for _ in $(seq 1 50); do
	curl -fs -o /dev/null "http://127.0.0.1:${port}/ping" && break
	sleep 0.2
done
ask() {
	curl -s -w '|%{http_code}' "http://127.0.0.1:${port}$1" | tr -d '\n'
}
# Sends $1, and $2 once $1 waits. The answers are left in $first and $second;
# $waited says whether $1 was still waiting when $2 was sent.
overlap() {
	local out pid
	out="$(mktemp)"
	ask "$1" >"$out" &
	pid=$!
	sleep 0.3
	kill -0 "$pid" 2>/dev/null && waited=yes || waited=no
	second=$(ask "$2")
	wait "$pid"
	first=$(cat "$out")
	rm -f "$out"
}
overlap_is() {
	overlap "$2" "$3"
	echo "  $2: $first; $3: $second (sent while the first waited: $waited)"
	if [ "$waited" = yes ] && [ "$first" = "$4" ] && [ "$second" = "$5" ]; then ok "$1"; else bad "$1"; fi
}

resp=$(ask /state)
if [ "$resp" = "off|200" ]; then
	ok "errors are no SOAP faults before any call"
else
	bad "errors are no SOAP faults before any call (got: $resp)"
fi
overlap_is "each of two calls that overlap reads its response with its own class map" \
	'/item?class=A&wait=0.6' '/item?class=B&wait=0.6' "SoapOverlapA|200" "SoapOverlapB|200"
overlap_is "each of two calls that overlap in the encoding writes its own references" \
	'/encode?wait=0.6' '/encode?wait=0.6' \
	"1 of 1 reference, 1 of 1 value|200" "1 of 1 reference, 1 of 1 value|200"
overlap_is "use_soap_error_handler() holds for its own request alone" \
	'/handler?wait=0.6' /state "on|200" "off|200"
overlap_is "a call a neighbour waits in turns no errors into SOAP faults here" \
	'/item?class=A&wait=0.6' /state "SoapOverlapA|200" "off|200"
resp=$(ask /tasks)
echo "  /tasks: $resp"
if [ "$resp" = "on off|200" ]; then
	ok "use_soap_error_handler() holds for its own task alone"
else
	bad "use_soap_error_handler() holds for its own task alone"
fi
overlap '/item?class=A&wait=0.6' /broken
echo "  /item beside a SoapServer that failed: $first (sent while the first waited: $waited)"
if [ "$waited" = yes ] && [ "$first" = "SoapOverlapA|200" ] && [ "${second##*|}" = 500 ]; then
	ok "a call goes on after a neighbour's SoapServer failed in the middle of a request"
else
	bad "a call goes on after a neighbour's SoapServer failed in the middle of a request (the neighbour: ${second##*|})"
fi
overlap_is "a client that waits keeps the description of its service as the cache lets go of it" \
	'/item?class=B&cached=1&wait=0.6' '/renew?times=20' "SoapOverlapB|200" "0|200"
overlap '/server?class=B&cached=1&wait=0.6' '/renew?times=20'
echo "  a cached /server beside /renew: ${first##*|} (sent while the first waited: $waited)"
if [ "$waited" = yes ] && [[ "$first" == *'xsi:type="ns1:Item"'*'|200' ]] && [ "$second" = "0|200" ]; then
	ok "a server that waits keeps the description of its service as the cache lets go of it"
else
	bad "a server that waits keeps the description of its service as the cache lets go of it (got: $first; $second)"
fi
overlap_is "a server being freed keeps the description of its service as the cache lets go of it" \
	'/release?cached=1&wait=0.6' '/renew?times=1' "released|200" "0|200"
resp=$(ask '/renew?times=3000')
echo "  a description made anew 3000 times: the process grew by ${resp%%|*} MB"
if [ "$resp" = "0|200" ]; then
	ok "a description no object holds any more is freed"
else
	bad "a description no object holds any more is freed (got: $resp)"
fi
resp="$(ask /leave) $(ask /state) $(ask '/item?class=B') $(ask /drop) $(ask /state)"
echo "  a request that ends with a call suspended in a Fiber of its own: $resp"
if [ "$resp" = "left|200 off|200 SoapOverlapB|200 dropped|200 off|200" ]; then
	ok "a call left suspended by a request that ended changes nothing for the next"
else
	bad "a call left suspended by a request that ended changes nothing for the next"
fi
resp=$(ask /fatal-beside)
failed=$(docker logs "${NAME}_overlap" 2>&1 | grep -F 'request failed' | tail -1)
if [ "${resp##*|}" = 500 ] \
	&& printf '%s\n' "$failed" | grep -qF 'request failed (bailout in the handler) — 1 in a row'; then
	ok "a fatal beside a call suspended in a Fiber of the same request answers 500 and counts"
else
	bad "a fatal beside a call suspended in a Fiber of the same request answers 500 and counts (got: $resp)"
	printf '%s\n' "$failed"
fi

# One request waits inside a SOAP call and another spins inside one as the server is
# told to stop. The deadline ends both, and neither is handed the end as a SoapFault.
ask '/cancelled?wait=30' >/dev/null &
waiting=$!
sleep 0.3
ask /cancelled >/dev/null &
spinning=$!
sleep 0.3
docker stop -t 10 "${NAME}_overlap" >/dev/null
wait "$waiting" "$spinning"
logs=$(docker logs "${NAME}_overlap" 2>&1)
ended=$(printf '%s\n' "$logs" | grep -c '"PHP: Request cancelled (shutdown)')
went_on=$(printf '%s\n' "$logs" | grep -c 'a request went on after')
echo "  requests inside a SOAP call the drain ended: $ended, of them went on: $went_on"
if [ "$ended" = 2 ] && [ "$went_on" = 0 ]; then
	ok "a request the server ends inside a SOAP call does not go on"
else
	bad "a request the server ends inside a SOAP call does not go on"
	printf '%s\n' "$logs" | tail -5
fi

# 8.5 has no disable_classes any more.
if [ "$(docker run --rm --entrypoint php "$SOAP_IMAGE" -r 'echo PHP_VERSION_ID;')" -lt 80500 ]; then
	port=$(free_port)
	docker run -d --name "${NAME}_no_server" -p "127.0.0.1:${port}:80" \
		-e WORKER_MODE_ENABLED=true \
		-e ENTRY_FILE=/var/www/html/soap_fault/overlap_worker.php \
		-e PHP_WORKERS=1 \
		-e LOG_LEVEL=warn \
		-v "$FIX:/var/www/html/soap_fault:ro" \
		-v "$FIX/no_server.ini:/usr/local/etc/php/conf.d/no_server.ini:ro" \
		"$SOAP_IMAGE" >/dev/null || { bad "container without SoapServer started"; exit 1; }
	for _ in $(seq 1 50); do
		curl -fs -o /dev/null "http://127.0.0.1:${port}/ping" && break
		sleep 0.2
	done
	resp="$(ask '/renew?times=1') $(ask '/renew?times=1')"
	if [ "$resp" = "0|200 0|200" ]; then
		ok "a description is made anew where disable_classes names SoapServer"
	else
		bad "a description is made anew where disable_classes names SoapServer (got: $resp)"
	fi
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
