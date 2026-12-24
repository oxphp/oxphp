---
title: Architecture Overview
description: How OxPHP works: async HTTP handling, PHP worker pool, request flow, worker mode, and built-in safety guarantees — from a user's perspective.
---

# Architecture Overview

OxPHP is a single-binary HTTP server that replaces the traditional nginx + PHP-FPM stack. It handles HTTP parsing, TLS termination, routing, PHP execution, compression, and observability in one process with no external dependencies at runtime.

## How OxPHP Works

OxPHP combines two runtime layers in a single process:

1. **Async HTTP layer** — an event-driven network layer accepts TCP connections, performs TLS handshakes, parses HTTP requests, and sends responses. It handles thousands of concurrent connections using non-blocking I/O, so one slow client never blocks another.
2. **PHP worker pool** — a pool of dedicated PHP workers executes your PHP scripts. In standard mode, each worker handles one request at a time. In [Worker mode](../features/worker-mode.md) with [fiber multiplexing](../features/fiber-multiplexing.md) enabled, a single worker can serve multiple concurrent requests — when a script calls `oxphp_sleep()` or `oxphp_async_await()`, the fiber yields the thread and the worker switches to the next request.
3. **Async pool** (optional) — separate OS threads for tasks submitted via `oxphp_async()`. Enabled by setting `ASYNC_WORKERS > 0`. Isolated from the worker pool so background tasks do not block HTTP request handling.

The two layers communicate through a bounded queue. When an HTTP request arrives that needs PHP execution, the async layer places it in the queue. An available PHP worker picks it up, executes the script, and returns the response to the async layer for delivery to the client. Of the idle workers, the one that finished last takes the next request, so a pool larger than its load keeps the same few workers busy and leaves the rest idle.

This separation means that network I/O — accepting connections, reading headers, compressing responses, serving static files — never competes with PHP execution for resources. Each layer scales independently.

## Worker Pool

The PHP worker pool determines how many PHP scripts can execute concurrently. OxPHP supports two pool modes.

### Static Pool

A fixed number of workers start at boot and remain running for the lifetime of the server. This is the default mode.

```bash
PHP_WORKERS=8    # exactly 8 workers
PHP_WORKERS=0    # auto-detect (default): twice the available CPU cores, minimum 1, maximum 32
```

### Dynamic Pool

Workers scale up and down based on demand. Specify a minimum and maximum count separated by a colon:

```bash
PHP_WORKERS=2:16    # start with 2, scale up to 16 under load
```

When all current workers are busy and requests are waiting in the queue, OxPHP spawns new workers up to the maximum, until a [graceful shutdown](../operations/graceful-shutdown.md) begins. When a worker has been idle for longer than `PHP_WORKERS_IDLE_SECONDS` (default: 30 seconds), it is retired back down toward the minimum. Because the worker that finished last takes the next request, light load stays on a few workers and the rest reach that limit.

Retirement is taken at a moment when the worker has nothing in flight, so a request it is still serving always runs to its own response. The same rule sets the boundary: a worker holding a request that never ends — an open stream, a read from a peer that stops answering — never reaches such a moment, and so is not retired while it holds it.

### Queue and Backpressure

Between the async HTTP layer and the worker pool sits a bounded queue. Its capacity defaults to the initial worker count multiplied by 128 and can be overridden with `QUEUE_CAPACITY`. For a static pool, the initial count is the configured worker count. For a dynamic pool (`MIN:MAX`), the initial count is the minimum.

A request that arrives at a full queue is not rejected outright — it waits for a slot for up to `QUEUE_WAIT_TIMEOUT_MS` (default: 1000 ms) and is admitted as soon as a worker picks up the request ahead of it. That setting is the ceiling on the wait rather than its length: the server shortens the budget while the work the waiting admits is finishing for clients who have already gone, and restores it once the queue drains, so under overload the deadline stamped on an arrival is the shortened one. Waiting requests are admitted in arrival order. The budget is a single deadline stamped on arrival and it follows the request into the queue: when it passes the request is answered with a 529, and a worker that reaches one past it refuses rather than executes it. Where the client has closed the connection by then the answer is a `499` instead: there is nobody left to receive the refusal, and counting one would make the overload series a statement about how long clients were prepared to wait. The budget therefore bounds the whole wait rather than its admission half — which matters because the queue is deep enough that reaching its tail on a slow pool takes far longer than any budget an operator would set, and because a queue nothing is being taken off has no pickup to enforce anything at. Load is therefore shed on elapsed wait time rather than on the queue depth at the instant the request arrived: a burst that drains in microseconds is served, while a pool that genuinely cannot keep up still sheds.

What the budget bounds is waiting, not execution. A request a worker picked up while its deadline still had time left is left alone however long the handler then runs — the check is what the request is waiting for, not how long it has taken — so response time under load is the wait plus execution time, and the budget is a ceiling on the first term only. It is a ceiling on the whole of that term, though: a request still waiting when its deadline passes is answered then, whether it is waiting for a queue slot or sitting in the queue for a worker.

`QUEUE_MAX_WAITING` caps how many requests may be waiting at once (default: initial workers × 128, capped at half of `MAX_CONNECTIONS`); past it, admission goes back to rejecting immediately. Waiting is not free — a waiting request holds its connection, and its already-buffered body, until it is admitted or the budget runs out — so an uncapped waiting set would consume every connection permit under sustained overload, block the accept loop, and leave the server dropping new connections instead of answering them. The default approximates how many requests the pool can actually admit inside the budget: waiting past that only defers a rejection while holding those resources.

The `MAX_CONNECTIONS` / 2 ceiling bounds the waiting set alone, which is not by itself headroom for the accept loop: a queued request holds its connection until a worker reaches it or its budget runs out, and a running one holds it too — its queue slot was released at pickup — while `QUEUE_CAPACITY` has no connection-derived ceiling at all. So `PHP_WORKERS` + `QUEUE_CAPACITY` + `QUEUE_MAX_WAITING` has to stay below `MAX_CONNECTIONS`, and once it reaches the budget the accept loop parks with every permit taken — a client arriving then gets no response rather than a 529.

The server warns about that at startup, and reports the park itself while it is happening:

- a `WARN` when the loop parks and an `INFO` with the duration when it resumes — rate-limited, so a server flapping at the ceiling does not turn its own log into the outage;
- the `oxphp_accept_stalled` gauge and the `oxphp_accept_stalls_total` counter, which are updated on every park, including the ones the rate limit passes over, and are served by the internal listener, outside this budget; see the [metrics reference](../operations/metrics.md).

Clearing the startup warning is necessary rather than sufficient: connections that never reach PHP hold permits too, and a park they cause is one the startup check cannot predict.

Note that the terms are sized in connections while the budget is spent by requests: over HTTP/2 one connection carries many requests, so an h2-heavy deployment reaches the cap from a fraction of its connection budget, should set `QUEUE_MAX_WAITING` explicitly, and can legitimately sit above the sum.

The waiting set is bounded twice, because a cap counted in requests says nothing about the memory they hold: the same number of waiters costs nothing on bodyless `GET`s and gigabytes on uploads. `QUEUE_MAX_WAITING_BYTES` (default 64 MiB) bounds the request-body bytes parked at once — past it a request carrying a body is refused immediately rather than parked, while bodyless ones keep waiting normally. Two things it does not cover, both of which predate the wait budget: bodies already handed to the queue, bounded in requests by `QUEUE_CAPACITY` and not in bytes, and the memory a body occupies while it is still being read off the connection, which no aggregate limit bounds at all.

OxPHP returns a `529 Site is Overloaded` response with a `Retry-After` header when a request cannot be served rather than merely delayed: the wait budget ran out, or one of the caps above refused it a place to wait in. Status code 529 (non-standard, used by Cloudflare and others) clearly distinguishes overload from application errors (500) and maintenance (503), making it easier to configure alerts and load balancers. Setting `QUEUE_WAIT_TIMEOUT_MS=0` disables the wait and rejects the moment the queue is full.

Because waiting requests occupy a connection rather than a queue slot, the concurrency ceiling under overload is set by `MAX_CONNECTIONS` rather than `QUEUE_CAPACITY` — and over HTTP/2 by `MAX_CONNECTIONS` multiplied by `H2_MAX_CONCURRENT_STREAMS`, since each stream carries a request of its own. Size the wait budget with that in mind: the request body is already buffered by the time a request reaches the queue, so a longer budget means a genuinely overloaded server holds proportionally more requests — and their bodies — in memory before answering.

## Request Flow

Every request passes through the same pipeline, regardless of whether it serves a static file or executes PHP:

```text
Client
  │
  ▼
TLS termination (if configured)
  │
  ▼
HTTP parsing + Request ID assignment
  │
  ▼
Trusted proxy resolution (if TRUSTED_PROXIES set)
  │
  ▼
Rate limiting check
  │
  ▼
Route resolution
  │
  ├── Static file ──► File cache / disk read
  │                         │
  │                         ▼
  │                    Compression + Response headers
  │                         │
  │                         ▼
  │                    Response to client
  │
  └── PHP request ──► Bounded queue (529 if full)
                         │
                         ▼
                    PHP worker executes script
                         │
                    ┌────┼─────────────────┐
                    ▼    ▼                 ▼
                 Normal  SSE streaming   Early response
                 response (chunked)      (finish_request)
                    │       │                │
                    ▼       ▼                ▼
                 Compression Chunks ──► client Response to client
                    │                      + background work
                    ▼
                 Response to client
```

1. **TLS termination** — if `TLS_CERT` and `TLS_KEY` are configured, OxPHP handles TLS directly. No separate reverse proxy is needed.
2. **HTTP parsing and request ID** — the request is parsed and a unique request ID is generated (or an incoming `X-Request-ID` header is preserved).
3. **Trusted proxy resolution** — if `TRUSTED_PROXIES` is set and the connecting IP is trusted, OxPHP extracts the real client IP, protocol, and host from `Forwarded` (RFC 7239) or `X-Forwarded-*` headers; with the `cloudflare` keyword, the client IP of a request whose forwarding chain shows it arrived from a Cloudflare edge comes from `CF-Connecting-IP`. The resolved IP is used for all subsequent steps including rate limiting and access logging. See [Trusted Proxies](../security/trusted-proxies.md).
4. **Rate limiting** — if `RATE_LIMIT` is set, the client's IP is checked against the per-IP request counter. Requests that exceed the limit receive a `429 Too Many Requests` response immediately.
5. **Route resolution** — the URL is matched against the configured routing mode (traditional, framework, or SPA). The result is either a static file, a PHP script, or a 404. Worker mode, if enabled, changes how PHP executes the resolved script but does not change route resolution itself.
6. **Static files** — served directly from an in-memory cache (for frequently accessed files) or streamed from disk. OxPHP adds `ETag`, `Last-Modified`, and `Cache-Control` headers automatically.
7. **PHP execution** — the request is placed in the bounded queue and picked up by an available worker. If the queue is full, the client receives 529 immediately.
8. **Compression** — text-based responses are compressed before being sent, with whichever of Brotli, Zstandard, and gzip the client's `Accept-Encoding` ranks highest; on a tie, cached static files get Brotli and everything else gets Zstandard (configurable via `COMPRESSION_ENCODINGS` and the per-coding level variables).
9. **SSE streaming** — if the script sets `Content-Type: text/event-stream` or calls `oxphp_stream_start()` or `oxphp_stream_flush()`, OxPHP switches to streaming mode: each `flush()` call sends a chunk to the client immediately without buffering the entire response. In Worker mode, SSE works cooperatively with [fiber multiplexing](../features/fiber-multiplexing.md).
10. **Early response** — calling `oxphp_finish_request()` sends the HTTP response to the client immediately. The script continues executing in the background — for writing logs, updating caches, sending notifications — without holding the connection open.
11. **Response delivery** — the completed response is sent back over the connection, and if [access logging](../features/access-logging.md) is enabled, a log entry is written. A PHP response that holds more than `RESPONSE_BUFFER_BYTES` (1 MiB by default) before it is sent — a stream, before its first flush — is collected in a temporary file rather than in memory; see [Response Buffering](../operations/configuration.md#response-buffering).

## Worker Mode vs Standard Mode

OxPHP supports two PHP execution models:

**Standard mode** (default) creates a fresh PHP environment for every request. Autoloaders, configuration, and database connections are initialized on each request and torn down afterward. This model is compatible with all PHP applications out of the box.

**Worker mode** keeps PHP workers alive across requests. Your application bootstraps once — loading the autoloader, configuration, and establishing database connections — and then enters a request loop. Between requests, OxPHP automatically resets superglobals, output buffers, and response headers while preserving the bootstrapped state. `$_ENV` is the deliberate exception: with PHP's default `auto_globals_jit=1` it is not reset, so it is worker state rather than request state — a value written there during one request is read by every later request that worker serves. See [Superglobals](../php/superglobals.md#_env).

Worker mode eliminates per-request startup overhead, which can reduce response times significantly for framework-based applications (Laravel, Symfony, etc.) where bootstrapping is expensive.

To enable worker mode, set `WORKER_MODE_ENABLED=true` and point `ENTRY_FILE` at a PHP script that calls `oxphp_worker()`:

```php
<?php
require __DIR__ . '/../vendor/autoload.php';
$app = new MyApp\Application();

oxphp_worker(function () use ($app) {
    $app->handle();
});
```

For a detailed guide, see [Worker Mode](../features/worker-mode.md).

## Internal Server

If the `INTERNAL_ADDR` variable is set, OxPHP starts a separate HTTP server on the specified port. It serves three endpoints:

| Endpoint | Description |
|----------|-------------|
| `GET /health` | Health status in JSON (uptime, request counters, connections, worker state). Returns `200` during normal operation, `503` during degradation. |
| `GET /metrics` | Prometheus-format metrics — request counters, response time, queue wait time, worker statistics, compression savings. |
| `GET /config` | Snapshot of the active configuration in JSON. TLS file paths are redacted. |

The internal server does not go through the PHP worker pool or the bounded queue — it responds directly from the async HTTP layer, so it remains accessible even when the PHP pool is fully loaded. This makes it suitable for Kubernetes probes — pointed at the dedicated endpoints, `/health/liveness`, `/health/readiness` and `/health/startup`, rather than at the aggregate `/health`, which answers `503` on states a restart does not fix and does not track the shutdown flag a draining server sets.

For details, see [Internal Server](../features/internal-server.md).

## Safety

OxPHP provides several guarantees to keep your application running reliably in production:

- **Request isolation** — a fatal error in a PHP script ends the request that raised it, and the server goes on handling the others; a worker that has to be replaced is brought back as described below. Outside Worker mode, a fatal error raised inside an extension's own cleanup at the end of a request also costs the PHP worker thread it ran on: the thread is retired and replaced, so that the extension state the interrupted cleanup left half-done on that thread is never used by a later request. In Worker mode, though, a worker whose third request in a row comes apart is recycled, and the other requests it was serving concurrently are cancelled where they are suspended, as a rule with `503 Service Unavailable` — see [Recycling](../features/worker-recycling.md#recycling). Some failures end the whole server process instead — an allocation past PHP's hard memory limit, on PHP 8.4.27 / 8.5.12 and later (see [Memory limits](../getting-started/docker.md#memory-limits)), and a native crash, such as a segmentation fault in PHP or in an extension — and bringing it back is left to the container runtime or process supervisor.
- **Automatic worker respawn** — OxPHP monitors the health of all PHP workers and replaces one that dies unexpectedly, without manual intervention. A static pool refills to its configured count, so the replacement is one-for-one; a dynamic pool refills only to its minimum, and a worker lost above that is regained by ordinary scale-up. The exception is a bug in OxPHP itself that brings down a worker, or an `oxphp_async()` pool thread, while a PHP request is open on it: that stops the whole server, because the request cannot be shut down safely, and restarting it is left to the container runtime or process supervisor.
- **Backpressure protection** — the bounded request queue prevents overload. When the server is at capacity, new requests receive a 529 response with a `Retry-After` header rather than queueing indefinitely and causing cascading timeouts.
- **Path traversal protection** — all URL paths are sanitized before filesystem access. Percent-encoded traversal attempts, `..` segments, and paths that escape the document root are blocked.
- **Graceful shutdown** — on SIGTERM or SIGINT (Ctrl+C), OxPHP closes its listening socket, so new connections fail at once (see [Graceful Shutdown](../operations/graceful-shutdown.md)), and waits for in-flight requests to complete (up to a configurable drain timeout) before exiting.

## See Also

- [Worker Mode](../features/worker-mode.md) — persistent PHP workers and the `oxphp_worker()` API
- [Fiber Multiplexing](../features/fiber-multiplexing.md) — hundreds of concurrent requests on a single worker
- [SSE Streaming](../features/sse.md) — streaming events from PHP
- [Early Response](../features/early-response.md) — `oxphp_finish_request()` and background processing
- [Async Promises](../features/async-promises.md) — `oxphp_async()` / `oxphp_async_await()`
- [Internal Server](../features/internal-server.md) — health, metrics, config
- [Routing](../features/routing.md) — three routing modes and how URLs are resolved
- [Configuration Reference](../operations/configuration.md) — complete list of environment variables
- [Metrics](../operations/metrics.md) — observing the worker pool and request pipeline
- [Quick Start](../getting-started/quick-start.md) — get OxPHP running in under 5 minutes
