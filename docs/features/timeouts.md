---
title: Timeouts
description: Configure header read timeouts and PHP execution timeouts in OxPHP to protect against slow clients and runaway PHP scripts.
---

# Timeouts

OxPHP enforces three independent timeouts that protect against slow clients and runaway requests. The header timeout guards the connection phase at the server level, and the [send timeout](#send-timeout) the response: how long it may wait for a client that takes none of it. PHP execution time is bounded by PHP's own `max_execution_time` ini directive (and the `set_time_limit()` runtime function). One property of that limit differs from PHP-FPM and is easy to be caught out by: OxPHP runs a thread-safe (ZTS) PHP build, where the limit measures wall-clock time rather than CPU time. See [Wall-clock, not CPU time](#wall-clock-not-cpu-time).

## How It Works

Each request passes through these phases:

1. **Connection accepted** — the header timeout starts. OxPHP waits for the client to send a complete set of HTTP headers.
2. **Headers received** — the header timeout ends. The request is dispatched to a PHP worker.
3. **PHP processes the request** — application code runs under PHP's own `max_execution_time`, armed as a per-thread POSIX timer. When the limit is reached, PHP ends the request with its own fatal error, `Maximum execution time of N seconds exceeded`, and OxPHP answers it with `504 Gateway Timeout` in place of any status the script had set, unless the response's headers have already gone out, as a streamed response's have: such a response is cut short instead, so its client sees the transfer fail (see [When a stream fails](sse.md#when-a-stream-fails)). In worker mode each request keeps a limit of its own, including one the worker takes while it is carrying others, and a request suspended in a wait when its limit runs out is ended as it resumes — see [Worker Mode → Request Deadlines](worker-mode.md#request-deadlines).
4. **Response sent** — on keep-alive connections, the cycle repeats from step 1.

```text
TCP connect (+ TLS handshake if enabled)
  |
  +-- [HEADER_TIMEOUT_SECONDS] --> headers received
                                   |
                                   +-- [max_execution_time] --> response sent
                                                                    |
                                                                    +-- next request (keep-alive)
```

On keep-alive connections, both timeouts apply independently to each request in the connection.

> **Note:** When TLS is enabled, the header timeout starts after the TLS handshake completes, not when the TCP connection is accepted.

The header timeout protects against slowloris-style attacks, where a client sends headers one byte at a time to hold connections open indefinitely.

PHP execution timing is delegated entirely to PHP. When `max_execution_time` is exceeded, PHP ends the script with the fatal error `Maximum execution time of N seconds exceeded`, and:

- `connection_status() & PHP_CONNECTION_TIMEOUT` is set, so userland code can detect the cause.
- All `register_shutdown_function()` callbacks run, exactly as under PHP-FPM, and without a time limit of their own. What they write goes to the client after what the script had written, and the error message where `display_errors` is on. A `504.html` in `ERROR_PAGES_DIR` replaces all of it. If the client leaves meanwhile, they learn of it as the script would: see [Detecting client disconnects](sse.md#detecting-client-disconnects).
- OxPHP returns HTTP `504 Gateway Timeout` in place of any status the script had set, unless the response's headers had already gone out — a streamed response is then cut short instead (see [When a stream fails](sse.md#when-a-stream-fails)) — and the fatal error is written to the error log.

Inside a `SoapClient` call whose `exceptions` option is on, ext/soap turns that fatal error into a `SoapFault` instead, and the script goes on. Where ext/soap is loaded before OxPHP's extension, as `docker-php-ext-install soap` loads it, a request that catches the `SoapFault` answers with the status it sets; see [Which failed requests count](worker-recycling.md#which-failed-requests-count).

### Wall-clock, not CPU time

`max_execution_time` measures how long the request has been alive, not how much CPU it has burned. Every second spent waiting counts: a slow database query, an HTTP call to another service, a blocking `fread()` on a socket, a `sleep()`.

This differs from PHP-FPM, and the difference is in the PHP build rather than in OxPHP. A thread-safe (ZTS) build — which OxPHP requires, since it runs many PHP interpreters as threads of one process — arms the limit as a per-thread POSIX timer on a monotonic clock. A non-thread-safe build, which is what PHP-FPM runs, arms it with `setitimer(ITIMER_PROF)`, a timer that only advances while the process is on CPU. Hence the familiar rule of thumb that "waiting on the database doesn't count against `max_execution_time`" — it holds for PHP-FPM and does not hold here.

The practical consequence shows up when migrating an existing application:

| Request: 25s waiting on a report query, 2s rendering | Charged against a 30s limit |
|------------------------------------------------------|-----------------------------|
| PHP-FPM (non-thread-safe build) | ~2s — the limit is effectively unreachable |
| OxPHP (thread-safe build) | 27s — the limit is one slow query away |

So an application that never once hit `max_execution_time` under PHP-FPM can start returning `504` on its slowest endpoints after moving to OxPHP, with no change to the value of the directive. Size the limit against total request latency, including everything the request waits on, and raise it for endpoints that block on external systems.

### Cancellation status codes

OxPHP cancels a request for several distinct reasons. Each maps to a wire status that reflects the actual condition rather than a generic `500`:

| Cause | Status | Notes |
|-------|--------|-------|
| `max_execution_time` / `set_time_limit()` exceeded | `504 Gateway Timeout` | Server-side execution-time exhaustion. |
| Server graceful shutdown drained the request | `503 Service Unavailable` | Adds `Retry-After: 5` so clients retry against a recovered or replacement instance. |
| Client closed the connection mid-request | `499` | nginx-style "Client Closed Request". The connection is already gone, so this status only ever appears in access logs and metrics — it is never written to the wire. Surfaces client-driven aborts as non-`5xx` so they don't pollute server-error alerts. |

There is no fourth cause. A request the supervisor observes running past its threshold is reported through `oxphp_worker_stuck_total` and `oxphp_worker_long_running_total` and left running — the server never cancels it.

If your `ERROR_PAGES_DIR` only ships a `500.html`, add `504.html`, `503.html`, and (optionally) `499.html` to keep the styled pages consistent across cancellation causes.

## Send timeout

A response waits for its client to take it: a buffered one while it is sent, a spooled one keeping its spool file until then, and a stream at a flush once the client has not read what came before (see [How It Works](sse.md#how-it-works) in Server-Sent Events). `SEND_TIMEOUT_SECONDS` (default `60`) bounds how long the client may take none of it. The limit is on silence, not on duration: the clock starts over each time the client takes something, so one that reads slowly keeps its response however long it takes, as long as it reads at least once in that time — over HTTP/2, as long as at least 64 KiB of a stream goes out in that time (see below). nginx's `send_timeout` works the same way.

- **The connection.** When the socket accepts no bytes for the whole limit, the connection is closed. That holds for HTTP/1.1 and HTTP/2 alike, over TLS too.
- **An HTTP/2 stream.** A client can keep its connection busy and still hold one stream's flow-control window shut, so that its socket takes everything the server sends while that stream's response goes nowhere. A stream that gets less than 64 KiB of its response out in the whole limit while more of it waits — its window stays shut, or its client reads more slowly than that — can be reset with `RST_STREAM`, and the connection and its other streams stay up. One that gets at least 64 KiB out in every such span is not. A client that returns its flow-control window only in large steps sends the server nothing between them, and that wait counts too. This covers responses that are streamed, spooled, or sent from a file as it is read; a response the server already holds in memory — buffered PHP output up to `RESPONSE_BUFFER_BYTES`, a static file of up to 1 MiB, a compressed body — stays until its client takes it or the connection ends.

Either way the request sees its client leave: a flush that waits for room ends as it does for a client that disconnected (see [Detecting client disconnects](sse.md#detecting-client-disconnects)), and what the response held — memory, or its share of `RESPONSE_SPOOL_MAX_BYTES` — is let go. `0` disables the timeout, and a client that stops reading then holds its response for as long as its connection stays open.

## Configuration

| Variable | Default | Description |
|----------|---------|-------------|
| `HEADER_TIMEOUT_SECONDS` | `5` | Maximum seconds to receive request headers after the connection is accepted. Protects against slowloris attacks. `0` is **not** treated specially — it passes through to hyper as a zero-second timeout, which fires immediately. To disable the timeout, unset the variable rather than setting it to `0` |
| `SEND_TIMEOUT_SECONDS` | `60` | Maximum seconds a response may wait for a client that takes none of it (over HTTP/2, less than 64 KiB of a stream); see [Send timeout](#send-timeout). `0` disables it |

PHP execution time is configured via `php.ini`, not OxPHP env vars:

```ini
; php.ini
max_execution_time = 30
```

Or per-script at runtime:

```php
set_time_limit(60);  // 60 seconds from now
set_time_limit(0);   // disable for this request
```

## Recommended Values

| Scenario | Header Timeout | `max_execution_time` |
|----------|----------------|----------------------|
| API server | 5s | 30s |
| General web serving | 5s | 60s |
| File uploads | 10s | 300s |
| SSE / long-polling | 5s | 0 (disabled, set per-script) |

Adjust these values based on your application's characteristics. For SSE endpoints, call `set_time_limit(0)` at the top of the streaming script rather than disabling `max_execution_time` globally.

## Troubleshooting

### Clients receive 504 and the log shows `Maximum execution time of N seconds exceeded`

The PHP execution-time limit fired before the script finished.

If these requests were fine under PHP-FPM and started failing after the move to OxPHP, the cause is most likely the timer semantics described in [Wall-clock, not CPU time](#wall-clock-not-cpu-time): time the request spends waiting on a database or an upstream service now counts against the limit.

**Fix:** Raise `max_execution_time` for the affected script, or call `set_time_limit($seconds)` to extend it at runtime:

```php
// at the top of a slow script
set_time_limit(300);
```

For SSE or streaming endpoints where connections must stay open indefinitely, disable the timer for that script:

```php
set_time_limit(0);
```

### Connections are dropped before headers arrive

The header timeout is too short for clients on high-latency links or behind slow load balancers.

**Fix:** Increase the header timeout:

```bash
HEADER_TIMEOUT_SECONDS=15
```

### OPcache causes the first request after a script change to timeout

OPcache recompilation adds latency on the first request after a file change. This is more common in development environments with many files. Raise `max_execution_time` or disable it during development.

## Docker Example

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "8080:8080"
    environment:
      HEADER_TIMEOUT_SECONDS: "5"
    volumes:
      - ./app:/var/www/html:ro
      - ./php.ini:/usr/local/etc/php/conf.d/zz-app.ini:ro
```

With `php.ini` containing:

```ini
max_execution_time = 30
```

## Best Practices

- **Never set `max_execution_time = 0` globally in production** unless you have SSE or long-polling endpoints that require indefinite connections. Prefer `set_time_limit(0)` per-script.
- **Use shorter limits for API servers.** APIs have predictable response times. A 30-second `max_execution_time` catches stuck requests quickly without affecting normal traffic. Size it against your slowest downstream dependency rather than against the CPU work the script does — waiting counts.
- **Combine with rate limiting.** Timeouts protect individual requests; rate limiting protects against high request volume. Together they provide comprehensive protection against slow and fast attack patterns.

## See Also

- [Rate Limiting](rate-limiting.md) -- per-IP request rate limiting
- [Server-Sent Events (SSE)](sse.md) -- guidance on disabling timeouts for streaming endpoints
- [Configuration Reference](../operations/configuration.md) -- complete environment variable reference
