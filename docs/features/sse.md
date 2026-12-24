---
title: Server-Sent Events (SSE)
description: Stream real-time data to browser clients using Server-Sent Events in OxPHP with built-in backpressure and connection management.
---

# Server-Sent Events (SSE)

OxPHP streams real-time data to clients using the Server-Sent Events protocol with built-in backpressure support. Set `Content-Type: text/event-stream` in your PHP script and call `oxphp_stream_flush()` — OxPHP handles the rest.

## How It Works

1. Your PHP script sets `Content-Type: text/event-stream` via `header()` and writes SSE-formatted lines using `echo`.
2. The first call to `oxphp_stream_flush()` sends the HTTP headers to the client and enters streaming mode. The client connection remains open.
3. Each subsequent call to `oxphp_stream_flush()` flushes buffered output as a new chunk, delivering it to the client immediately.
4. OxPHP holds up to 1 MiB of a stream between the PHP worker and the client, counting each flush as at least 16 KiB, so at most 64 small events wait at a time; a flush larger than 1 MiB waits for the buffer to empty and then goes in alone. When the buffer is full — because a slow client has not consumed earlier chunks — `oxphp_stream_flush()` waits until space becomes available. This prevents unbounded memory growth. In worker mode the wait suspends the request, as `oxphp_sleep()` does, until the client takes a chunk, so the worker goes on serving its other requests meanwhile; outside worker mode, in the places where `oxphp_sleep()` waits on the worker thread (see the note under [Suspension Points](fiber-multiplexing.md#suspension-points)), and while PHP is still compiling a script — when what is flushed is a diagnostic displayed mid-compilation that no error handler set with `set_error_handler()` was called for (on PHP 8.5 only a fatal error or one in code passed to `eval()`: an included file's other diagnostics are displayed once it is compiled) — the flush waits on the thread. Either way the wait ends when the client disconnects (see the next point) — or takes none of the stream for `SEND_TIMEOUT_SECONDS` (over HTTP/2, less than 64 KiB of it), which ends its connection or, over HTTP/2, its stream (see [Send timeout](timeouts.md#send-timeout)) — when the request runs out of `max_execution_time`, and when the server shuts down (see [Behaviour on shutdown](#behaviour-on-shutdown)). A flush made while PHP is displaying a `memory_limit` error does not wait at all, since PHP lifts the limit while it displays one — in worker mode for every request on the thread: in worker mode the error reaches the client after what is already in the buffer, at the end of the stream, and outside worker mode it is lost if the buffer is still full. In worker mode, outside a fiber the application started, a flush made while an exception is pending — one that an output handler threw, whose output PHP then flushes without it — does not wait either, so that the exception reaches the script: what it flushes goes out with the next flush, or at the end of the stream.
5. When the PHP script finishes, OxPHP ends the response, or cuts it short if the request failed after its headers went out or the server's drain ended it (see [When a stream fails](#when-a-stream-fails)). If the client disconnects mid-stream, the script finds out at the first flush after OxPHP sees the connection close: OxPHP sets PHP's `connection_aborted()` flag and, unless the script has called `ignore_user_abort(true)`, stops the script inside that flush — the call does not return, which is how PHP stops a script under PHP-FPM when its output can no longer be written. A script that has called `ignore_user_abort(true)` gets the flush back and keeps running, and checking `connection_aborted()` is what ends its loop (see [Detecting client disconnects](#detecting-client-disconnects)).

> **Note:** Keep event payloads small to maintain smooth throughput. Large payloads fill the 1 MiB buffer quickly, so that each flush has to wait for the client.

## PHP Examples

### Basic SSE stream

```php
<?php
header('Content-Type: text/event-stream');
header('Cache-Control: no-cache');
header('Connection: keep-alive');

// A stream outlives max_execution_time, which is 30 s unless the PHP configuration sets another value
set_time_limit(0);

for ($i = 0; $i < 100; $i++) {
    $data = json_encode(['counter' => $i, 'time' => microtime(true)]);
    echo "id: {$i}\n";
    echo "event: tick\n";
    echo "data: {$data}\n\n";
    oxphp_stream_flush();

    sleep(1);

    // Send a comment heartbeat every 15 seconds to keep proxies from closing idle connections
    if ($i % 15 === 0) {
        echo ": heartbeat\n\n";
        oxphp_stream_flush();
    }
}
```

### Checking streaming state

Use `oxphp_is_streaming()` to check whether the current request is already in streaming mode. This is useful in middleware or shared request handlers:

```php
<?php
if (!oxphp_is_streaming()) {
    header('Content-Type: text/event-stream');
    header('Cache-Control: no-cache');
}

echo "data: {\"status\": \"connected\"}\n\n";
oxphp_stream_flush();
```

### Detecting client disconnects

A stream that has sent its headers learns that its client has gone only when it flushes. By default that flush is where the script stops: `oxphp_stream_flush()` (or `flush()`) does not return, so a `while (!connection_aborted())` condition is never evaluated again, and every `finally` block the flush was inside is skipped. PHP-FPM stops a script whose output can no longer be written the same way. What still runs is the end of the request: `register_shutdown_function()` callbacks, in which `connection_aborted()` returns `1`, and the destructors of the objects that go away with the request. Unlike PHP-FPM, which discards whatever those write, OxPHP stops a callback at the first output it sends and skips the callbacks registered after it. The destructors still run. In worker mode, those of what the stopped code was holding — the script's variables at the flush that stopped it, a callback's at the output that stopped it — run to their end and what they write is discarded — for one second from the first write discarded there, after which each is stopped at its next write. So one that loops until its output fails has to check `connection_aborted()` instead, which returns `1` there. One that is stopped at a write, throws or calls `exit()` ends there, and the ones due after it still run, except those of objects held by the same array or object as its own, and, for one stopped at a write, by its own variables. Once a fatal error has been raised in that cleanup — in one of those destructors, say — any still to run stop at their first output again, and may not run at all: PHP runs no destructor of an object that was alive at a fatal error. Any other destructor — and outside worker mode, every one — is stopped at its first output the same way, with the destructors due after it skipped. Output held in an output buffer — one opened with `ob_start()`, or the one `output_buffering` in `php.ini` opens — is sent only when that buffer is flushed. Keep that cleanup free of output, or call `ignore_user_abort(true)` as below.

To clean up in the script itself — in a `finally` block, or after the loop — call `ignore_user_abort(true)` and let `connection_aborted()` end the loop. The flush that finds the client gone then returns, `connection_aborted()` returns `1` from that point on, and the loop leaves through its condition:

```php
<?php
header('Content-Type: text/event-stream');
header('Cache-Control: no-cache');

// A stream outlives max_execution_time, which is 30 s unless the PHP configuration sets another value
set_time_limit(0);

// Keep running when the client leaves, so that the loop below sees it and ends
ignore_user_abort(true);

$db = new PDO(/* ... */);

try {
    while (!connection_aborted()) {
        echo "data: " . json_encode(['ts' => time()]) . "\n\n";
        oxphp_stream_flush();
        sleep(1);
    }
} finally {
    $db = null; // also runs when the loop ends on a disconnect
}
```

With the call, that check is the only thing that ends the loop: the script keeps running after the client disconnects, what it writes is discarded, and `connection_aborted()` reports the disconnect. That is the same contract as under any other SAPI, and it means the loop needs a bound of its own — a stream that has asked to outlive its client and neither checks `connection_aborted()` nor ends by itself holds its worker until the server shuts down. The call applies to the request that makes it and to no other request on the same worker. The value a request *starts* with counts the same way, though: `ignore_user_abort = On` in `php.ini`, or an `ignore_user_abort(true)` in a worker script's bootstrap — the code before its request loop, which some worker examples begin with — is the baseline every request starts from, so every stream served there behaves as if it had made the call and needs its `connection_aborted()` check.

### Using native flush()

PHP's native `flush()` also works for streaming, but requires clearing all output buffer layers first. Prefer `oxphp_stream_flush()` — it manages output buffers automatically and integrates with OxPHP's backpressure system.

```php
<?php
header('Content-Type: text/event-stream');
header('Cache-Control: no-cache');

// A stream outlives max_execution_time, which is 30 s unless the PHP configuration sets another value
set_time_limit(0);

while (ob_get_level()) {
    ob_end_clean();
}

for ($i = 0; $i < 100; $i++) {
    echo "data: " . json_encode(['counter' => $i]) . "\n\n";
    flush();
    sleep(1);
}
```

### SSE with Worker Mode

SSE works in both standard and worker mode. Outside worker mode a stream holds its PHP worker for as long as it stays open. In worker mode a stream is one of the up to 256 requests a worker runs at once: while it waits at a [suspension point](fiber-multiplexing.md#suspension-points) — in `oxphp_sleep()`, in a flush waiting for the client to make room, or, with the matching [runtime hooks](runtime-hooks.md) on, in `sleep()` or a socket read — the worker runs its other requests. A wait the hooks do not cover — a native `sleep()` or a blocking read with the hooks off, a heavy native call — holds the whole worker until it returns (see [Blocking I/O](fiber-multiplexing.md#blocking-io)). The example below waits in a Redis read, so with the `streams` hooks off every open stream holds a worker for up to 25 s at a time.

In a broadcast every open stream has to receive every event, so the example reads them from a Redis Stream rather than popping them off a list. Reading a stream leaves its entries where they are and each reader keeps its own position, so every client reads every event the stream still holds. `BRPOP` on a list works the other way: it removes the element it returns, and that element goes to exactly one of the connections waiting on the list. That is the right shape for a work queue and the wrong one for a broadcast — with two streams open, each event would reach only one of them.

```php
<?php
require __DIR__ . '/../vendor/autoload.php';

oxphp_worker(function () {
    if (($_SERVER['HTTP_ACCEPT'] ?? '') !== 'text/event-stream') {
        http_response_code(400);
        echo json_encode(['error' => 'SSE only']);
        return;
    }

    header('Content-Type: text/event-stream');
    header('Cache-Control: no-cache');

    // A stream outlives max_execution_time, which is 30 s unless the PHP configuration sets another value
    set_time_limit(0);

    // One connection per stream: the blocking read below holds it for as long as the
    // stream lives. The last argument is the read timeout, which has to exceed the
    // 25 s the read blocks for.
    $redis = new Redis();
    $redis->connect('redis', 6379, 2.0, null, 0, 30.0);

    // The newest entry in the stream. It also finds out whether the key holds a stream at all,
    // while the answer can still be an error status: once the first frame is out the response is
    // a 200, and a browser reconnects after every close of one.
    $tail = $redis->xRevRange('events', '+', '-', 1);
    if ($tail === false) {
        error_log('SSE: ' . $redis->getLastError());
        http_response_code(500);
        return;
    }

    // Resume after the last event the browser saw (it sends the id back in Last-Event-ID).
    // A first connection, or a header that is not a stream id, starts after the newest entry.
    $last = $_SERVER['HTTP_LAST_EVENT_ID'] ?? '';
    if (!preg_match('/^\d{1,19}-\d{1,19}$/', $last)) {
        $last = $tail ? array_key_first($tail) : '0-0';
    }

    // Send the headers now; a quiet stream would otherwise send none until its first read returns.
    // This named event carries the starting id, which the browser takes as its Last-Event-ID before
    // the first event arrives; onmessage does not fire for it.
    echo "event: ready\nid: {$last}\ndata:\n\n";
    oxphp_stream_flush();

    while (true) {
        // Reading leaves the entries in the stream, so every open stream gets every one
        $read = $redis->xRead(['events' => $last], 100, 25000);
        if ($read === false) {
            // Redis refused the read, the key having been replaced by a non-stream, say. End the stream;
            // the browser reconnects and the check above answers it with an error status
            return;
        }
        foreach ($read['events'] ?? [] as $id => $fields) {
            echo "id: {$id}\ndata: {$fields['data']}\n\n";
            $last = $id;
        }
        if (!$read) {
            // No entry within 25 s — send heartbeat to keep the connection alive
            echo ": heartbeat\n\n";
        }
        oxphp_stream_flush();
    }
});
```

Publish from any PHP process — a request handler, a queue worker, a CLI script:

```php
$redis->xAdd('events', '*', ['data' => json_encode($payload)], 1000, true);
```

The last two arguments cap the stream at roughly 1000 entries (`MAXLEN ~ 1000`). Send JSON, or anything else without a line break, as `data`: the example writes it on a single `data:` line.

What the example relies on:

- **The entry id is the event id.** An id like `1790976033892-0` goes out as the event's `id:`, the browser returns the last one it saw in `Last-Event-ID` when it reconnects, and the stream continues after it (see [Behaviour on shutdown](#behaviour-on-shutdown)).
- **The first frame is an event that carries the starting id.** Safari and Firefox take an `id:` as the browser's `Last-Event-ID` only from a frame that has a `data:` line, so a bare `id:` would leave a browser cut off before its first event with no id to send: it would reconnect, start from the newest entry and miss whatever was published in between. The `ready` event, with an empty `data:` line, gives it one. `onmessage` does not fire for a named event and `addEventListener('ready', …)` does; a client library that hands every event to one callback has to skip it.
- **A stream that cannot start gets an error status, before its first frame.** Redis refuses to read a key that holds something other than a stream — a list left over from an earlier queue, say — and no id would make that read work, so the example finds it out with its first command, logs the message Redis gives and answers `500`. It has to be a status rather than a stream that just ends: once the first frame is out the response is a `200`, and a browser reconnects after every close of a `200` stream — every few seconds for as long as the page stays open, each time with a new Redis connection and nothing in the log. An `EventSource` does not retry after an error status; the page gets an `error` event with `readyState` at `EventSource.CLOSED` and has to open a new `EventSource` itself if it wants one. The same goes for a Redis that cannot be reached: `connect()` throws, the response is a `500`, and the `EventSource` is closed for good. A read that Redis refuses after the stream has started — the key replaced by a non-stream, say — ends it with a `return`, and the reconnect goes through the check above. Without that `return` the loop would take the `false` for a timeout and send nothing but heartbeats, back to back.
- **`Last-Event-ID` is checked for its format.** The header comes from the client and can hold anything, and Redis refuses a value that is not a stream id, `abc` for instance. The example treats such a value like a missing header and starts after the newest entry, the way a first connection does. The pattern admits up to 19 digits on each side of the dash, which keeps every value it accepts inside the range Redis reads.
- **A new stream reads the newest id once.** It does not pass `$` on every call: Redis resolves `$` to the newest id at the moment of each call, so entries added between two calls are skipped.
- **History is bounded.** A reader whose last event has since been trimmed away — a browser that was disconnected, or a stream held up by a slow client while more than the cap was published — continues from the oldest entry still there; the entries trimmed in between are not delivered, and nothing reports it. Size the cap to cover the longest outage you want a stream to resume from.
- **Each stream has its own connection, with a read timeout above the block time.** Without the timeout argument phpredis falls back to `default_socket_timeout`, and a read that blocks for longer than that fails with a `RedisException`. Do not open one connection per worker and hand it to every stream: with the `streams` [runtime hooks](runtime-hooks-shared-state.md) on, a worker runs other requests while a stream waits on a read, and a request that has used a connection keeps it until it ends. A second stream that reaches the same connection waits for the first. If the first is still open when the wait runs out — the bound comes from `max_execution_time` and `default_socket_timeout`, see the hooks section — phpredis throws a `RedisException` and the second stream fails.
- **The script switches off PHP's execution timer.** `max_execution_time` is 30 seconds unless the PHP configuration sets another value, and the release image's `php.ini` does not; a stream is meant to outlive it. With the timer left on, the script ends with a fatal error: the timer fires after 30 seconds and takes effect when the read in progress returns, so with the 25 second reads here a quiet stream ends at the 50th second. In worker mode the call switches off the limit of the stream's own request and no other; see [Request Deadlines](worker-mode.md#request-deadlines).
- **A client that has closed its connection is noticed at the next flush.** Until then its request, and the Redis connection with it, stays open — at most 25 s here, the block time, which is also the heartbeat interval.

Redis Pub/Sub also delivers each message to every connected subscriber, but it keeps nothing: a message published while a client is reconnecting is gone, and there is no id to resume from. Use it only where a missed event does not matter.

### Several instances behind a load balancer

A stream is one long connection to one instance, chosen once by the balancer. With more than one instance:

- **Events have to cross instances.** `OxPHP\Shared\*` objects live inside one process (see [Shared State](../shared-state/shared-state.md)), so a stream on one instance cannot see an event published on another through them. Both have to read the same external store, which is what the Redis Stream above is.
- **Capacity is counted per instance.** Each instance serves the streams its own worker pool leaves room for (see [Best Practices](#best-practices)). Prefer a balancing method that counts open connections, such as `least_conn` in nginx, over round-robin: round-robin balances connections by arrival, not by how long they stay open, and a stream stays open far longer than an ordinary request.
- **No sticky sessions needed.** A reconnecting browser may land on a different instance, which is fine as long as the first frame and every event carry an `id:` and every instance reads the same stream.
- **The proxy must not buffer the stream.** A buffering proxy holds events back until its buffer fills. In nginx, turn it off for the stream's location with `proxy_buffering off`, or send `X-Accel-Buffering: no` from the script, which nginx honours unless `proxy_ignore_headers` says otherwise.
- **Heartbeats must be more frequent than the balancer's idle timeout** — see [Intermediate proxies close idle SSE connections](#intermediate-proxies-close-idle-sse-connections).
- **Use HTTP/2 between the browser and the balancer.** Over HTTP/1.1 a browser allows about six open connections per host across all its tabs, and each stream takes one; HTTP/2 carries many streams over a single connection.

## Troubleshooting

### The client receives no data until the script ends

The PHP output buffer is capturing output instead of streaming it. This happens when OB layers are active and `oxphp_stream_flush()` is not called.

**Fix:** Call `oxphp_stream_flush()` after each event. This function flushes all PHP output buffer layers and sends the accumulated output as a chunk.

### SSE connections are closed after 30 seconds

PHP's `max_execution_time` is firing and terminating the script: it is 30 seconds unless the PHP configuration sets another value, and the release image's `php.ini` does not. SSE streams must run longer than the configured limit.

**Fix:** Disable the per-request execution timer at the top of the streaming script:

```php
set_time_limit(0);
```

This is preferred over setting `max_execution_time = 0` globally — it leaves the limit in place for non-SSE endpoints. Alternatively, if the entire instance is dedicated to long-lived streams:

```ini
; php.ini
max_execution_time = 0
```

### Intermediate proxies close idle SSE connections

Load balancers and proxies often close connections that carry no data for 30–60 seconds.

**Fix:** Send a comment heartbeat at regular intervals to keep the connection active:

```php
echo ": heartbeat\n\n";
oxphp_stream_flush();
```

### `oxphp_stream_flush()` returns `false`

`oxphp_finish_request()` was called earlier in the same request. Once the response is finished, streaming is not possible. Check your code for inadvertent calls to `oxphp_finish_request()` before streaming begins.

## Docker Example

SSE endpoints require PHP's execution timer to be disabled or set high. Outside worker mode each open stream holds one PHP worker for its whole life, so size `PHP_WORKERS` for the number of concurrent streams. In worker mode a stream that waits at a [suspension point](fiber-multiplexing.md#suspension-points) leaves its worker free meanwhile, and a worker runs up to 256 requests at once; one that waits in a blocking call holds its worker as above.

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "8080:8080"
    volumes:
      - ./src:/var/www/html
    environment:
      DOCUMENT_ROOT: "/var/www/html/public"
      ENTRY_FILE: "index.php"
      PHP_WORKERS: "32"
```

Each streaming script should call `set_time_limit(0)` at the top so the per-request timer does not fire mid-stream. This keeps the global `max_execution_time` in effect for non-SSE requests, in worker mode as well: there each request has a limit of its own, so a stream switching its off leaves the requests served beside it bounded (see [Worker Mode](worker-mode.md#request-deadlines)).

## Best Practices

- **Use `oxphp_stream_flush()` instead of native `flush()`** for automatic output buffer management and backpressure integration.
- **Send periodic comment heartbeats** (`: heartbeat\n\n`) every 20–30 seconds to keep intermediate proxies from closing idle connections and to detect client disconnections early.
- **Keep event payloads small.** Large payloads fill the 1 MiB buffer faster, causing PHP to stall on each flush. For large data, send an event ID and let the client fetch the full payload via a separate request.
- **Disable PHP's execution timer per-script** with `set_time_limit(0)` for long-lived SSE endpoints, or set `max_execution_time` high enough to cover your longest expected stream duration.
- **Size your worker pool for peak concurrent streams.** Outside worker mode, and in worker mode for a stream that waits in a blocking call, each open stream holds one PHP worker for its full duration: budget at least one worker per expected concurrent client, plus additional workers for regular non-SSE requests. In worker mode a stream that waits only at [suspension points](fiber-multiplexing.md#suspension-points) takes one of its worker's 256 request slots instead, and the worker serves other requests between its events.

## Notes

- OxPHP never compresses an event stream, by either of two independent rules: `text/event-stream` is not a compressible media type, and a response whose length is unknown when the headers go out is passed through whatever the client accepts. That holds for every coding OxPHP offers — Brotli, Zstandard and gzip alike — so no OxPHP setting can turn compression on for a stream. PHP's own compression is another matter: with `zlib.output_compression` on or `ob_gzhandler` named in `output_handler` in `php.ini`, PHP compresses a stream to a client that accepts gzip or deflate, and `oxphp_stream_flush()` sends each event compressed.
- `oxphp_stream_flush()` returns `false` if `oxphp_finish_request()` was already called on the same request.
- In worker mode, a stream occupies one of its worker's 256 request slots until the script exits; whether it also holds the worker between events depends on how it waits — see [SSE with Worker Mode](#sse-with-worker-mode).

## When a stream fails

Once a stream's headers have gone out its status cannot change, so a request that fails after that point cannot be answered with a `500`. OxPHP cuts the transfer short instead, so that the client does not take what it received for the whole response: over HTTP/1.1 the connection is closed before the chunk that ends the body, and over HTTP/2 the stream is reset with `RST_STREAM`, leaving the connection and its other streams up. `curl` typically reports this as error 18 over HTTP/1.1 and 92 over HTTP/2, `fetch()` rejects while the body is read, and `EventSource` reconnects as it does when a stream ends.

A request fails here on a fatal error — `max_execution_time` running out and running out of memory included — and on an uncaught exception: one that leaves the script, or in worker mode one that leaves the `oxphp_worker()` closure. `exit()` and `die()` are not failures: a script that calls one ends its stream as complete. A fatal error, or an exception no handler takes, that comes before the first flush is answered with its status instead, unless code that runs after it, such as a shutdown function, flushes the stream: the stream then goes out and is cut short.

An exception that leaves the script counts even when a handler set with `set_exception_handler()` takes it, which PHP then treats as handled, if PHP had sent the headers by the time the handler is called, so that it could no longer set the status. PHP sends them once output leaves its output buffers, or at the stream's first flush — output the script's unwinding sends included, such as the `finally` block of a generator a `foreach` was walking. Until then the handler's response, its status included, is the request's answer and is not cut short, so a framework that renders its error pages from such a handler gets them out whole as long as its output is buffered. In worker mode that handler is never given an exception that leaves the closure. An exception that leaves a shutdown function, or outside worker mode the destructor of an object PHP destroys as the request ends, cuts a stream still open then as well, whether or not a handler takes it.

Over HTTP/1.1 what the script wrote before it failed, flushed or not, reaches the client before the cut: the connection holds the cut back until it has sent all of it. Once the cut is next in line, the connection gives up on a client it could send nothing to for 10 to 20 seconds, because the client stopped reading or reads very slowly, and closes without the rest. Over HTTP/2 the reset discards what the stream still has queued, so the connection holds it back too, until it goes quiet: 50 ms in which it writes nothing although its socket would take more, or at most 10 seconds after the cut, however busy the connection's other streams keep it and however long its client goes without reading. What the script wrote before it failed then reaches a client that reads it, but this is not a guarantee: what the client's flow control still holds back is discarded with the reset, and on a server too busy to run the connection for those 50 ms the reset can go first, taking the stream's last writes with it and, for a stream that fails right after its first flush, its headers too. A client that sent its request over HTTP/1.0 gets the same wait, but its body ends when the connection closes, so it cannot tell a cut from the end.

## Behaviour on shutdown

When the server receives SIGTERM (a rolling deploy, a `docker stop`, a Kubernetes pod eviction), it drains gracefully:

- Each open SSE stream is ended, as a rule, with the fatal error `Request cancelled (shutdown)`. In worker mode a stream that waits at a [suspension point](fiber-multiplexing.md#suspension-points) — `oxphp_sleep()`, a flush waiting for room, a wait the runtime hooks took over — is ended there at once; any other stream at a flush, the one it is waiting in or its next one (see below). What runs then is what runs after any fatal error: `register_shutdown_function()` callbacks run, and `error_get_last()['message']` reads `Request cancelled (shutdown)` in them, but `finally` blocks do not run, and neither, as a rule, do the destructors of the objects the script holds. That is not what a client leaving does: that ends the script without an error, and those destructors run (see [Detecting client disconnects](#detecting-client-disconnects)). Three cases differ. In worker mode the destructor of an object that something besides the script's own variables still references — a global variable, say — runs when that reference goes. And with `display_errors` on and no output buffer — PHP's built-in default, which applies in the release image, as its `php.ini` sets neither — displaying the error ends the request before PHP marks its objects as destructed, and every destructor runs. And a stream whose next write after the flush that found the drain is made by a function rather than by the script's own `echo` or `print` — `printf()`, `var_dump()`, a `readfile()` or `fpassthru()` still sending — is ended at that write without an error, because such a function need not return to the script for as long as it has something to send: `error_get_last()` returns `null` in its shutdown functions, its `finally` blocks still do not run, and its destructors run as they do when a client leaves. A write by `echo` there — an event split over two `echo` statements under `ob_implicit_flush()`, say — is sent, and the stream ends with the same error as the rule says at its next loop iteration or function call, or as its script ends, ahead of its shutdown functions. Put cleanup that has to happen at shutdown in a shutdown function. In worker mode a shutdown function of a stream the drain ended may wait at a suspension point — `oxphp_sleep()`, `oxphp_async_await()` — as other code does, until the drain deadline.
- HTTP/2 clients receive a `GOAWAY` frame; HTTP/1.1 keep-alive connections are closed. The browser's `EventSource` reconnects automatically — to a healthy instance when a load balancer fronts the fleet.
- The stream does **not** receive a 503: its `200` headers were already sent, so the status cannot be rewritten. Its transfer is cut short instead, as that of a stream whose request fails is (see [When a stream fails](#when-a-stream-fails)), so a client does not mistake what it received for the whole response. Design clients to resume from the last event id (send `id:` with each event; on reconnect the browser sends it back as the `Last-Event-ID` request header, available in PHP as `$_SERVER['HTTP_LAST_EVENT_ID']`); the [worker-mode example](#sse-with-worker-mode) does exactly that.

Ordinary (non-streaming) requests in flight at SIGTERM are not interrupted: they get the whole drain window to finish normally, and only requests still running when `DRAIN_TIMEOUT_SECONDS` (default 25) expires are cancelled, with ~2 more seconds to unwind. Set the orchestrator's termination grace period above `DRAIN_TIMEOUT_SECONDS` + 3, plus 5 seconds with `OTEL_ENABLED=true` for the final span export — see [Graceful Shutdown](../operations/graceful-shutdown.md#shutdown-sequence).

"Streaming" here means any response in streaming mode: one that has flushed chunked output, and one that has called `oxphp_stream_start()` or set `Content-Type: text/event-stream` but not flushed anything yet — the server cannot tell a finite streaming download from an infinite event stream, so a large flushed download in flight at SIGTERM is ended early too, not just SSE. A request that called `oxphp_finish_request()` before SIGTERM counts as ordinary: its response is complete, and its remaining background work gets the drain window.

A handler blocked inside a single long-running **native** call (a native `sleep()`, a heavy `preg_match`, a blocking database query) cannot be interrupted until that call returns. In worker mode prefer the cooperative `oxphp_sleep()` in streaming loops — it yields to the fiber scheduler and is woken immediately on shutdown. Outside worker mode `oxphp_sleep()` falls back to a regular blocking sleep, so the stream reacts to shutdown at its next `flush` after the sleep returns.

A `flush` that is waiting for a slow client to make room in the buffer (see [How It Works](#how-it-works)) is ended by the drain too, the same way and with the same message. In worker mode the drain ends it where it waits, as it ends a stream suspended in `oxphp_sleep()`; where the flush waits on the worker thread instead, it notices the drain within a few milliseconds. A stream that called `oxphp_finish_request()` is the exception here as above: a flush of it that is waiting is left to finish within the drain window, and is cancelled with the other requests still running when `DRAIN_TIMEOUT_SECONDS` expires. Ending the request does not close its connection, though: that of a client that has stopped reading can stay open with what the client has not read, and the server waits for it as for any open connection. It closes once the client has taken none of it for `SEND_TIMEOUT_SECONDS` (see [Send timeout](timeouts.md#send-timeout)), or when the server stops, at least 2 seconds after `DRAIN_TIMEOUT_SECONDS`.

## See Also

- [Worker Mode](worker-mode.md) -- persistent PHP workers for reduced bootstrap overhead
- [Timeouts](timeouts.md) -- configuring or disabling the request timeout for long-lived connections
- [PHP Functions](../php/functions.md) -- full reference for `oxphp_stream_flush()` and `oxphp_is_streaming()`
- [Compression](compression.md) -- which responses are compressed, and with which coding
