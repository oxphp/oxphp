<p align="center">
  <img src="logo.svg" alt="OxPHP" width="300">
</p>

<h3 align="center">Multithreaded PHP application server built for cloud-native infrastructure.</h3>

<p align="center">
  OxPHP is an asynchronous PHP application server written in Rust —<br>
  built for production workloads that demand low latency, high concurrency, and zero-config observability.
</p>

<p align="center">
  Documentation:
  <a href="https://oxphp.dev/en/docs/">English</a> ·
  <a href="https://oxphp.dev/ru/docs/">Русский</a> ·
  <a href="https://oxphp.dev/zh/docs/">中文</a> ·
  <a href="https://oxphp.dev/fr/docs/">Français</a> ·
  <a href="https://oxphp.dev/pl/docs/">Polski</a> ·
  <a href="https://oxphp.dev/ja/docs/">日本語</a>
</p>

<p align="center">
  <a href="#quick-start">Quick Start</a> · <a href="#why-oxphp">Why OxPHP</a> · <a href="#migration">Migration</a> · <a href="#features">Features</a> · <a href="#configuration">Configuration</a> · <a href="#roadmap">Roadmap</a>
</p>

<p align="center">
  <img alt="Rust" src="https://img.shields.io/badge/rust-powered-orange">
  <img alt="PHP" src="https://img.shields.io/badge/php-8.4%20%7C%208.5%20%7C%208.6-blue">
  <img alt="License" src="https://img.shields.io/github/license/oxphp/oxphp">
  <img alt="Release" src="https://img.shields.io/github/v/release/oxphp/oxphp">
  <img alt="Stars" src="https://img.shields.io/github/stars/oxphp/oxphp?style=flat">
  <img alt="Docker" src="https://img.shields.io/badge/docker-ghcr.io-2496ED?logo=docker&logoColor=white">
  <img alt="HTTP/2" src="https://img.shields.io/badge/HTTP%2F2-supported-brightgreen">
  <img alt="TLS" src="https://img.shields.io/badge/TLS-1.3-brightgreen">
</p>

---

> [!WARNING]
> **OxPHP is not production-ready yet.** The project is under active development — APIs may change, edge cases are still being uncovered, and there is no SLA. It **is** ready for evaluation, staging environments, and early adopters who want to test it on real workloads and report what breaks. Feedback, bug reports, and benchmarks against your stack are exactly what we need right now — open an issue or start a discussion on GitHub.

## Quick Start

Two lines. That's it.

```dockerfile
FROM ghcr.io/oxphp/oxphp:0.18.0

COPY --chown=www-data:www-data . /var/www/html/public
```

> **Note:** By default, `DOCUMENT_ROOT` is `/var/www/html/public` — the snippet above copies your app directly into the document root. For Laravel, Symfony, Slim, or any project that already ships a `public/` subdirectory, use `COPY --chown=www-data:www-data . /var/www/html` instead: the framework's own `public/` lines up with the default `DOCUMENT_ROOT`.

```bash
docker build -t my-app . && docker run -p 80:80 my-app
curl http://localhost/
```

No nginx config. No PHP-FPM pool tuning. No process manager. Just your app.

See the full [Quick Start guide](docs/getting-started/quick-start.md) for more details.

---

## Why OxPHP?

OxPHP replaces nginx + PHP-FPM with a single container. The server works out of the box — TLS, compression, rate limiting, Prometheus metrics, health checks, and structured JSON logs are configured via environment variables.

- **One process instead of a stack.** HTTP/1.1, HTTP/2, TLS, static files, compression and PHP execution live in one binary. There are no FastCGI sockets, pool files or process managers to keep in sync between containers.
- **Threads, not processes.** PHP workers are OS threads of a single process (PHP ZTS) and share one OPcache: one worker compiles a file, every worker runs the cached bytecode — see [OPcache and JIT](docs/php/opcache.md).
- **Persistent workers when you want them.** [Worker mode](docs/features/worker-mode.md) keeps the autoloader, service container and DB connections alive between requests, and [fiber multiplexing](docs/features/fiber-multiplexing.md) lets one worker carry many requests while each waits on I/O. It is opt-in: the default mode starts every request from a clean PHP state, as PHP-FPM does.
- **Concurrency primitives built in.** [Async promises](docs/features/async-promises.md) for parallel work, and [`Shared\*`](docs/shared-state/shared-state.md) in-process counters, maps, channels and mutexes that cover single-host coordination without Redis or APCu.
- **Defined behaviour under overload.** Requests wait in a bounded queue; one that waits longer than `QUEUE_WAIT_TIMEOUT_MS` is refused with `529` and `Retry-After` rather than queuing without limit.
- **Observability without sidecars.** Prometheus `/metrics`, liveness/readiness/startup probes, JSON access logs, W3C Trace Context, OpenTelemetry export, APM auto-instrumentation of PDO, mysqli, cURL and Redis, and a per-request profiler all ship in the binary.
- **Safe defaults.** Hidden files (`.env`, `.git/`) return 404, symlink escapes are blocked, a deny-list stops `.php` execution in upload directories, `X-Forwarded-*` is honoured only from trusted proxies, and a process started as root drops to `www-data` before serving a request, unless the kernel refuses the switch.
- **Familiar routing.** Three of the four [routing modes](docs/features/routing.md) mirror an nginx `try_files` setup for a front-controller framework, a classic multi-entry app and a SPA.
- **Rust where it matters.** The HTTP layer (Tokio, rustls) is Rust; PHP is the stock engine from the official `php:*-zts` images, so the extensions and OPcache are the ones you already know.

See the full [documentation](docs/index.md) for details.

---

## Migration

Most PHP applications move from nginx + PHP-FPM without code changes: the default mode runs each request from a clean PHP state, so the work is translating configuration. The [migration guide](docs/getting-started/migration.md) covers:

- picking a routing mode from your `try_files` and building the image;
- an nginx / PHP-FPM → OxPHP configuration mapping, including where `php.ini` settings go;
- behaviour differences to check after the move: wall-clock `max_execution_time`, `php_sapi_name()`, default frame headers;
- porting FrankenPHP and RoadRunner workers, and tracking memory instead of restarting on a request count;
- what does not carry over: reverse proxy and WebSocket, HTTP/3, one protocol per port, Linux only.

---

## Benchmarks

> Formal benchmarks are coming soon. We are working on a reproducible test suite covering req/s, latency (p50/p99), memory usage, and worker throughput under concurrent load.
 
---

## Features

### PHP Runtime
- **Native PHP execution** — PHP runs directly inside the server process, in a dedicated thread pool
- **Full superglobals** support: `$_SERVER`, `$_GET`, `$_POST`, `$_COOKIE`, `$_FILES`, `php://input` — see [Superglobals](docs/php/superglobals.md)
- **HTTP Object API** — `oxphp_http_request()` returns a typed, lazy-loading request object with built-in JSON body parsing, content-detected MIME types for uploads, and a mutable attributes container for middleware — see [HTTP Request API](docs/php/request-api.md)
- **Worker Runtime API** — `OxPHP\Server\Worker::current()` exposes per-thread introspection (`id`, `requestCount`, `startTime`, `memoryUsage`, `rss`, `maxMemoryBytes`) and the worker entry point (`serve`) — see [Worker class](docs/php/worker-class.md)
- **Shared OPcache** across all workers — one worker compiles a file, every worker uses the cached bytecode — see [OPcache and JIT](docs/php/opcache.md)
- **PHP extension functions** — `oxphp_*()` helpers for streaming, early response, async, tracing, and request access — see [PHP functions reference](docs/php/functions.md)
- **Plugin system** with typed event dispatch, priority ordering, and PHP function registration
- **Attribute-based decorators** — intercept function/method calls via PHP 8+ attributes; supports `TARGET_FUNCTION`, `TARGET_METHOD`, `TARGET_CLASS` — see [Decorators](docs/features/decorators.md)
- **Fatal-error isolation** — a fatal error in one request does not take down the server. The exception is PHP's hard memory limit, on PHP 8.4.27 / 8.5.12 and later: an allocation past it ends the whole process — see [Memory limits](docs/getting-started/docker.md#memory-limits). A native crash, such as a segmentation fault in PHP or in an extension, is not a fatal error and ends the whole process as well

### Worker Model
- **Worker mode** — persistent PHP workers that stay alive across requests; autoloaders, service containers, and DB connections are initialized once and reused — see [Worker mode](docs/features/worker-mode.md)
- **Fiber multiplexing** — each worker handles multiple concurrent requests via PHP Fibers; `oxphp_sleep()` and `oxphp_async_await()` yield the current fiber instead of blocking the worker thread — see [Fiber multiplexing](docs/features/fiber-multiplexing.md)
- **Runtime hooks** — `RUNTIME_HOOKS=sleep,streams,net,curl` makes native `sleep()`/`usleep()`, blocking TCP reads, `stream_select()`, connects, TLS waits, reads on local sockets and cURL transfers suspend the fiber instead of the worker thread, so unmodified PDO MySQL, mysqli, phpredis and Guzzle code benefits, provided the application's own shared state [tolerates overlapping requests](docs/features/runtime-hooks-shared-state.md#hooked-waits-and-shared-application-state) — see [Runtime hooks](docs/features/runtime-hooks.md)
- **Automatic recycling** — in worker mode a worker is recycled when it passes `WORKER_MAX_MEMORY_MIB`, when the application calls `Worker::scheduleExit()`, after three consecutive requests come apart, a fatal error being the usual one, and when it schedules its own exit — see [Recycling](docs/features/worker-recycling.md#recycling) for every case
- **Worker health monitoring** — workers that die unexpectedly are automatically detected and replaced; a static pool refills to its configured count, a dynamic one to its minimum
- **Early response** via `oxphp_finish_request()` — send the response and keep running background work — see [Early response](docs/features/early-response.md)

### Async Promises
See the full [Async promises guide](docs/features/async-promises.md).

- **`oxphp_async()` / `oxphp_async_await()`** — dispatch closures to a dedicated thread pool for true parallel execution
- **Portable serialization** for `use` variables, arguments, and return values — safe cross-thread binary transfer
- Supported types: scalars, strings, arrays (nested), and `Shared\*` / `OxPHP\Shared\Shareable` objects. Resources and plain objects are rejected — see [Limitations](docs/features/async-promises.md#limitations)
- **Exception & die() safety** — exceptions, `die()`, and `exit()` are caught and re-thrown as `OxPHP\Async\AsyncException`
- **Timeout support** — per-task timeouts with `OxPHP\Async\TimeoutException`
- **`oxphp_async_await_all()` / `oxphp_async_await_race()` / `oxphp_async_await_any()`** — batch, race (first settled), and any (first fulfilled, JS `Promise.any` style) primitives

### Shared State (`OxPHP\Shared\*`)
Process-wide concurrent primitives that let PHP workers coordinate mutable state without Redis, Memcached, or APCu. Everything lives in-process — per-op cost is microseconds, not network round-trips. See the full [Shared state guide](docs/shared-state/shared-state.md) and [observability reference](docs/shared-state/shared-observability.md).

- **`Shared\Counter`** — atomic int64 accumulator (`get`, `set`, `add`, `compareAndSet`) — see [Counter](docs/shared-state/shared-counter.md)
- **`Shared\Atomic`** — full lock-free int64 primitive (`load`, `store`, `swap`, `compareAndSet`, `fetchAdd/Sub/And/Or/Xor`) with explicit memory ordering — see [Atomic](docs/shared-state/shared-atomic.md)
- **`Shared\Flag`** — atomic bool with `compareAndSet` for one-shot transitions — see [Flag](docs/shared-state/shared-flag.md)
- **`Shared\Once`** — run-once container with reentrancy-safe factory — see [Once](docs/shared-state/shared-once.md)
- **`Shared\Mutex`** — poisoning mutex over a stored value, with reentrancy and cross-thread deadlock detection — see [Mutex](docs/shared-state/shared-mutex.md)
- **`Shared\Channel`** — bounded MPMC queue, fiber-aware (blocking recv yields the current fiber) — see [Channel](docs/shared-state/shared-channel.md)
- **`Shared\Map`** — concurrent `int|string`-keyed store with batched `setMany`/`getMany` and cycle-checked nested values — see [Map](docs/shared-state/shared-map.md)
- **`Shared\Pool`** — bounded object pool with strict per-thread affinity, idle-timeout eviction, and chaos-reclaim on worker death — see [Pool](docs/shared-state/shared-pool.md)
- **`Shared\Registry`** — name-keyed handles (`Registry::counter('hits', fn() => ...)`) so every worker and every request converges on the same entry without external stores — see [Registry](docs/shared-state/shared-registry.md)
- **Built-in observability** — `oxphp_shared_*` Prometheus counters and `/__ox_shared/{summary,entries,entry,preview,types,graph}` JSON endpoints on the internal port
- **Refcount + lifecycle safety** — handles cannot outlive the registry entry; cycle detector rejects graphs that would leak memory
- When you outgrow it, see [Migrating to an external store](docs/shared-state/migrating-to-external-store.md)

### HTTP & Networking
- **HTTP/1.1 + HTTP/2 on one port** — the protocol is auto-detected per connection: prior-knowledge h2c over cleartext, or `h2` via ALPN under TLS, with transparent HTTP/1.1 fallback. Flow-control windows are tuned for typical PHP response sizes — see [HTTP/2](docs/features/tls.md#http2)
- **TLS 1.3** with ALPN — both HTTP/2 and HTTP/1.1 over TLS — see [TLS](docs/features/tls.md)
- **4 routing modes** — Traditional (file mapping + always-on PATH_INFO), Framework (every request to `index.php`; the original path is in `REQUEST_URI`, `PATH_INFO` only for `/index.php/extra`), SPA (`index.html` for no-extension paths, hard 404 for missing assets), Worker (static assets from disk, everything else to the persistent worker entry). The first three mirror a familiar nginx `try_files` configuration — see [Routing](docs/features/routing.md)
- **SSE streaming** via `Content-Type: text/event-stream` auto-detection or `oxphp_stream_flush()`, and any other response streamed as it is written with `oxphp_stream_start()` — cooperative with fiber multiplexing — see [Server-Sent Events](docs/features/sse.md)
- **Timeouts** — header read (`HEADER_TIMEOUT_SECONDS`, slowloris protection); script execution is bounded by PHP's own `max_execution_time` / `set_time_limit()`, answered with 504 — see [Timeouts](docs/features/timeouts.md)

### Performance
- **LRU file cache** for static files (in-memory ≤1 MiB, streaming for larger) — see [Static files](docs/features/static-files.md)
- **HTTP caching** with ETag, Last-Modified, and 304 Not Modified
- **Compression** for text responses (256 B – 3 MiB range) — Brotli, Zstandard and gzip, negotiated per client — see [Compression](docs/features/compression.md)
- **mimalloc** allocator for lower allocation latency under contention
- **Configurable HTTP server threads** — CPU/2 worker threads by default (single-threaded on hosts with fewer than 4 CPUs), tunable via `TOKIO_WORKERS`

### Observability
Full guide: [Distributed tracing](docs/features/distributed-tracing.md).

- **W3C Trace Context** — automatic `traceparent`/`tracestate` propagation, `$_SERVER['OXPHP_TRACE_ID']` for PHP log correlation
- **OpenTelemetry** — OTLP span export (gRPC/HTTP) with semantic conventions, configurable sampling, batch processing, and the `http.server.request.duration` metric for every request the server handles, sampled or not (`OTEL_METRICS_EXPORTER=otlp`)
- **APM auto-instrumentation** — internal PHP functions across PDO, mysqli, cURL, Redis, Memcached, and file I/O hooked at the engine level; every call becomes a span with zero code changes
- **`#[OxPHP\Apm\Trace]` decorator** — annotate any function or method with a PHP 8 attribute to create spans automatically
- **PHP tracing SDK** — 11 `oxphp_apm_*()` functions (`start`, `end`, `attribute`, `event`, `error`, `status`, `header`, `trace`, `trace_id`, `span_id`, `route`) for manual span creation, attributes, events, error recording, trace context propagation, and naming the request's span by its route
- **Prometheus metrics** at `/metrics` — per-worker, zero dependencies — see [Metrics](docs/operations/metrics.md)
- **Health checks** at `/health/liveness`, `/health/readiness` and `/health/startup`, with `/health` aggregating them for dashboards — see [Health checks](docs/operations/health-checks.md)
- **Internal server** on a separate port for health, metrics, and runtime config — see [Internal server](docs/features/internal-server.md)
- **Structured error logging** — PHP errors appear in the server log with `php_error_type`, `php_file`, `php_line` fields
- **JSON access logging** with optional `trace_id`/`span_id` fields (levels: `all`, `error`, off via `ACCESS_LOG`) — see [Access logging](docs/features/access-logging.md)
- **Request ID** generation + pass-through (`X-Request-ID`); trace-derived when OTel enabled — see [Request IDs](docs/features/request-ids.md)

### Profiling (`plugin-profiler` feature)

Full guide: [Profiling](docs/features/profiling.md).

- **Per-request profile capture** — triggered by header (`X-OxPHP-Profile`) or statistical sampling (`PROFILER_SAMPLE_RATE`); constant-time token compare
- **Two export formats** — collapsed stacks (speedscope.app, FlameGraph) and xhprof JSON
- **Rich per-span data** — wall-time, CPU time, memory (start/end), events, attributes — nanosecond precision throughout
- **PHP SDK** — 5 functions (`OxPHP\Profile\{start, stop, mark, metric, is_active}`) + 3 decorator attributes (`#[Mark]` / `#[SlowThreshold]` / `#[MemoryThreshold]`)
- **Shared tree with APM** — both plugins read one `Arc<SpanTree>`; no double collection; APM continues to export only explicit spans to OTel while the profiler keeps the full tree
- **In-memory LRU + disk retention** — last `PROFILER_RETENTION_COUNT` runs always retrievable, token-bucket rate-limited writes, 5 s atomic-rename background trimmer
- **HTTP push** — ship profiles to any collector; a push that meets a network error, `5xx`, `408` or `429` is tried up to 3 times, waiting 100 ms, then 200 ms, between attempts, within a 5 s wallclock cap
- **Internal HTTP routes** at `/__profiler/` — 4 endpoints (list / metadata / raw / config) with optional bearer-token auth and path-traversal validation
- **Prometheus metrics** — 8 counters + 1 gauge (runs, spans, bytes, disk drops, disk/HTTP saturation drops, push failures, truncated, in-memory runs) via `/metrics`

### Reliability & Operations
- **Admission control** — a request waits up to `QUEUE_WAIT_TIMEOUT_MS` for a PHP worker and is refused with `529` + `Retry-After` past it; the waiting set itself is bounded — see [Configuration](docs/operations/configuration.md)
- **Per-IP rate limiting** with `X-RateLimit-*` headers and 429 responses — see [Rate limiting](docs/features/rate-limiting.md)
- **Custom error pages** — pre-loaded at startup, zero I/O on the hot path — see [Error pages](docs/features/error-pages.md)
- **Graceful shutdown** — on SIGTERM/SIGINT in-flight requests get up to `DRAIN_TIMEOUT_SECONDS` to finish, then are cancelled — see [Graceful shutdown](docs/operations/graceful-shutdown.md)
- **Path traversal protection** — symlink escape detection — see [Symlink allow paths](docs/security/symlink-allow-paths.md)
- **Trusted proxy support** — real client IP extraction from `Forwarded` (RFC 7239), `X-Forwarded-*` and, behind Cloudflare, `CF-Connecting-IP` headers with CIDR-based trust — see [Trusted proxies](docs/security/trusted-proxies.md)
- **Dot-path blocking** — returns 404 for hidden files (`.env`, `.git/`) with `.well-known` exception (RFC 8615) — see [Dot-path blocking](docs/security/dot-path-blocking.md)
- **Privilege drop** — the container starts as root so it can bind port 80, and `oxphp` drops to `www-data` (UID 82; 33 in the [Debian image](docs/getting-started/installation.md#debian-glibc-image)) before handling any request, or logs a warning and stays root where the kernel refuses the switch; `--user` overrides the target

---

## Architecture

```mermaid
flowchart TD
    Client([Client])
    HTTP["Async HTTP server<br/>single- or multi-threaded"]
    Route{Route dispatch}
    Static["Static file<br/>LRU cache"]
    Queue[("Bounded queue<br/>529 on wait timeout")]
    NF["404 Not Found"]
    Pool["Async pool<br/>oxphp_async / oxphp_async_await"]

    Client --> HTTP
    HTTP --> Route
    Route -->|static| Static
    Route -->|miss| NF
    Route -->|PHP| Queue
    Queue --> PhpWorkers
    PhpWorkers -.-> Pool
    Pool --> AsyncWorkers

    subgraph PhpWorkers [PHP workers — dedicated OS threads]
        direction BT
        W1[Worker]
        W2[Worker]
        W3[Worker]
    end

    subgraph AsyncWorkers [Async workers — dedicated OS threads]
        direction BT
        A1[Worker]
        A2[Worker]
        A3[Worker]
    end
```

- **Async HTTP server** — multi-threaded by default, tunable via `TOKIO_WORKERS`
- **PHP worker pool** — each worker is a dedicated OS thread; a fatal error in one worker does not affect the others, except an allocation past PHP's hard memory limit on PHP 8.4.27 / 8.5.12 and later, which ends the whole process — see [Memory limits](docs/getting-started/docker.md#memory-limits)
- Requests wait in a bounded queue between the HTTP server and the PHP workers; a request that waits longer than `QUEUE_WAIT_TIMEOUT_MS` for a worker is refused with 529
- **Async pool** — separate threads for `oxphp_async()` tasks, preventing slowdowns in the main worker pool
- **Worker mode** — persistent PHP workers that stay alive between requests; autoloaders and DB connections are shared across all requests handled by that worker

### Internal Server

When `INTERNAL_ADDR` is set, a lightweight HTTP server starts on a separate port:

| Endpoint | Description |
|----------|-------------|
| `GET /health` | Aggregate JSON health status (uptime, requests, connections); `503` when a plugin fails, no worker thread is alive, or the pool is stalled |
| `GET /health/liveness`, `/health/readiness`, `/health/startup` | Orchestrator probes (aliases `/healthz`, `/readyz`, `/startupz`) — see [Health checks](docs/operations/health-checks.md) |
| `GET /metrics` | Prometheus text format metrics |
| `GET /config` | JSON runtime configuration (TLS paths redacted; `internal_addr` and `error_pages_dir` omitted) |

A port-only `INTERNAL_ADDR` (e.g. `:9090`) binds loopback; bind `0.0.0.0:9090` only to expose it. When the listener is reachable off-host without `INTERNAL_ALLOW_IPS`, the server warns at startup. Access control is by network isolation plus the `INTERNAL_ALLOW_IPS` CIDR allow-list — there is no bearer token by design, since a token invites exposing the port "because it's protected." Health probes are always reachable so orchestrator liveness/readiness checks never break.

### Tracing pipeline (`plugin-otel` + `plugin-apm`)

APM depends on OTel and shares its batch span processor via the plugin service registry. Span collection happens on the PHP worker thread; OTLP export runs off the hot path.

```mermaid
flowchart LR
    subgraph Tokio1 ["Tokio thread — request start"]
        TC["Trace context handler<br/>(priority -95)<br/>generates trace_id / span_id"]
        OTR["OtelRequestHandler (-80)<br/>records start_us,<br/>sets X-Request-ID"]
    end

    subgraph PHP ["PHP worker thread"]
        SDK["PHP tracing SDK<br/>oxphp_apm_*()"]
        DEC["#[OxPHP\\Apm\\Trace]<br/>decorator"]
        HOOKS["APM hooks (34 fn)<br/>PDO · mysqli · cURL<br/>Redis · Memcached · file I/O"]
        STACK[("SpanTree<br/>per request")]
        PHPERR["PHP errors"]
    end

    subgraph Tokio2 ["Tokio thread — request end"]
        OTC["OtelCompleteHandler<br/>builds root server span"]
        APC["ApmCompleteHandler (-70)<br/>reads child spans,<br/>links to root span"]
    end

    subgraph Export ["Background export"]
        BATCH["BatchSpanProcessor<br/>(shared span pipeline)"]
        OTLP["OTLP exporter<br/>gRPC :4317 / HTTP :4318"]
    end

    TC --> OTR
    OTR --> SDK
    OTR --> DEC
    OTR --> HOOKS
    SDK --> STACK
    DEC --> STACK
    HOOKS --> STACK
    STACK -->|Arc<SpanTree> via profile_tree| APC
    PHPERR -->|structured log| APC
    OTR --> OTC
    OTC --> BATCH
    APC --> BATCH
    BATCH --> OTLP
```

- **Trace context** is generated first (priority `-95`) when `TRACE_CONTEXT=true` (auto-enabled by OTel). OTel's request handler at `-80` records `start_us`; APM's handler runs at `-70`.
- **One span tree per request** — APM hooks, the `#[Trace]` decorator, and the `oxphp_apm_*()` span functions record into the same per-request span tree, handed to the complete handler as `Arc<SpanTree>`. `oxphp_apm_route()` records nothing there: the route travels with the response, to the request's own span.
- **Shared span pipeline** — OTel registers `otel.spans` as a plugin service; APM fetches the same `Arc<OnceLock<SpanPipeline>>` so both plugins export through the same batch processor. Neither asks the sampler at export: OTel hands it to the trace context handler, which asks it once per request, and both export a request's spans only when its trace flags say sampled.
- **Off-hot-path export** — OTel enqueues the root span into the `BatchSpanProcessor`, which exports on its own thread, and APM exports child spans from a `tokio::spawn` task; the HTTP response is returned to the client before spans are sent.
- **Provider lifecycle** — OTel initializes the `BatchSpanProcessor`, and the periodic reader of the request duration metric when it is enabled, in `on_ready()` (after the Tokio runtime starts). On shutdown, the processor's `shutdown()` exports the pending spans while the reader exports the metric a last time. Plugins shut down on a thread of their own, so a gRPC export can still use the Tokio runtime.

---

## Configuration

All settings are via environment variables — no config files required.

The essentials — what most deployments need to get a service up:

| Variable | Default | Description |
|---|---|---|
| `LISTEN_ADDR` | `0.0.0.0:80` | Address and port to bind |
| `DOCUMENT_ROOT` | `/var/www/html/public` | Filesystem path to serve files from. `false` switches it off: every request goes to `ENTRY_FILE` — see [No Document Root](docs/features/routing.md#no-document-root) |
| `ENTRY_FILE` | *(unset)* | Single canonical entry script. Unset or without an extension = Traditional, `*.php` = Framework, any other extension = SPA. Resolved against `DOCUMENT_ROOT`; must be absolute when it is switched off |
| `WORKER_MODE_ENABLED` | `false` | Enable persistent worker mode. Requires `ENTRY_FILE` to point at a `.php` script |
| `INTERNAL_ADDR` | *(unset)* | Internal server for health/metrics/config. A port-only value like `:9090` binds `127.0.0.1`; use `0.0.0.0:9090` to expose it off-host |
| `INTERNAL_ALLOW_IPS` | *(unset)* | Comma-separated CIDRs allowed to reach `/metrics`, `/config` and other internal paths. Health endpoints (`/health`, `/healthz`, `/readyz`, `/startupz`, …) are always allowed. Empty = allow all. Loopback is not implicit — list `127.0.0.1/32` to keep localhost access |
| `TLS_CERT` | *(unset)* | Path to TLS certificate PEM file |
| `TLS_KEY` | *(unset)* | Path to TLS private key PEM file |
| `SUPERGLOBALS_ENABLED` | `true` | Build `$_SERVER` and `$_GET`; set `false` to skip that and read the request through `oxphp_http_request()`. `$_POST`, `$_FILES` and `$_COOKIE` are built either way |
| `ASYNC_WORKERS` | `0` (disabled) | Dedicated async worker threads for `oxphp_async()` |

Worker pool, queue, rate limiting, timeouts, TLS tuning, static file caching, compression, access logs, trusted proxies, PHP-execution deny rules, and every plugin-scoped variable live in the consolidated reference — see [Configuration](docs/operations/configuration.md) for the full table.

> **Boolean values** (case-insensitive, trimmed): truthy = `on` / `true` / `1` / `yes`; falsy = `off` / `false` / `0` / `no`. Any non-empty value outside that set — typos like `ture` — fails fast at startup with an error naming the variable. An unset variable or empty assignment (`FOO=`) falls back to the default, so Docker Compose / Kubernetes substitutions like `FOO=${FOO}` work cleanly when the host variable is missing.

### OpenTelemetry, APM, and Shared State

Plugin-scoped env vars (the `OTEL_*`, `OTEL_APM_*`, and `SHARED_*` families) live in the consolidated configuration reference so there is one source of truth:

- **OpenTelemetry** (`plugin-otel`): [Configuration → OpenTelemetry](docs/operations/configuration.md#opentelemetry). For the export pipeline end-to-end, see the [Distributed tracing guide](docs/features/distributed-tracing.md).
- **APM** (`plugin-apm`): [Configuration → APM](docs/operations/configuration.md#apm). Requires `OTEL_ENABLED=true`.
- **Shared State** (`plugin-shared`): [Configuration → Shared State](docs/operations/configuration.md#shared-state). Concept-level walkthrough lives in the [Shared state guide](docs/shared-state/shared-state.md).

---

## Build

```bash
# Host (without PHP — stub executor, no PHP execution)
cargo build --release --no-default-features

# Docker (with PHP — full functionality)
docker compose build
```

### Run locally (static files only)

```bash
LISTEN_ADDR=127.0.0.1:8080 DOCUMENT_ROOT=./www/public ./target/release/oxphp
```

## Roadmap

> Items are not ordered by priority. Presence on this list does not guarantee implementation.

| Feature | Description |
|---|---|
| ~~**Trace Context (W3C)**~~ | ✅ Implemented — automatic propagation of `traceparent` / `tracestate` headers (W3C spec), enabled via `TRACE_CONTEXT=true` |
| ~~**OpenTelemetry**~~  | ✅ Implemented — OTLP trace export via `plugin-otel` feature, W3C context propagation, per-request spans with standard semantic conventions |
| ~~**APM & Auto-Instrumentation**~~ | ✅ Implemented — `plugin-apm` feature: automatic tracing of internal PHP functions across PDO, mysqli, cURL, Redis, Memcached, and file I/O, `#[OxPHP\Apm\Trace]` decorator, 11 `oxphp_apm_*()` SDK functions, PHP error capture |
| **Custom Metrics** | PHP API for registering application-defined Prometheus metrics from userland code |
| ~~**Built-in PHP Profiler**~~ | ✅ Implemented — `plugin-profiler` feature: per-request profiling with xhprof and collapsed formats, PHP SDK, in-memory LRU + disk retention, HTTP push, `/__profiler/` internal routes, Prometheus metrics — see [Profiling](docs/features/profiling.md) |
| ~~**Debian image in releases**~~ | ✅ Implemented — every release from 0.13.0 on is also published on Debian trixie (glibc) as `:trixie`, `:php8.5-trixie` and the release's other tags with a `-trixie` suffix, an alternative to the default Alpine image — see [Debian (glibc) Image](docs/getting-started/installation.md#debian-glibc-image) |
| **Non-Docker Install** | *(speculative)* Native installation via system package managers (apt, brew, etc.) |
| **HTTP/3** | QUIC-based HTTP/3 support |
| **HTTP 103 Early Hints** | Send `103 Early Hints` responses to allow clients to preload resources before the final response |
| **Ecosystem Plugins** | Expanded plugin system: more lifecycle hooks, richer PHP API, and documentation for third-party plugin authors |
| ~~**Shared Async Runtime**~~ | ✅ Implemented — the same async runtime powers both the HTTP server and `oxphp_async()` / `oxphp_async_await()` with timeouts, result delivery, and race coordination |
| ~~**Promise API**~~ | ✅ Implemented — `oxphp_async()` / `oxphp_async_await()` with dedicated thread pool, portable serialization, and exception safety |
| ~~**Fiber Multiplexing**~~ | ✅ Implemented — each worker handles multiple concurrent requests via PHP Fibers; `oxphp_sleep()` / `oxphp_usleep()` and `oxphp_async_await()` yield the fiber cooperatively |
| **Diagnostics** | Production doctor: checks OS limits (ulimit, TCP backlog, epoll/kqueue, container settings), identifies performance bottlenecks (worker queue depth, lock contention, GC/alloc pressure, ZTS stats), and gives specific actionable recommendations |
| **TLS hot-reload** | Reload TLS certificate and key without restart — compatible with cert-manager / SPIRE / istiod short-lived rotation, removes the rolling-restart-per-rotation workaround |
| **SPIFFE Workload API** | Native client for SPIFFE/SPIRE workload identity: streaming SVIDs over Unix socket with cryptographic node attestation, as an opt-in alternative to file-mount cert distribution |
| **FIPS-validated TLS** | Cargo-feature switch from `rustls` + `ring` to `rustls` + `aws-lc-rs` with the `fips` feature for FIPS 140-2 / 140-3 compliance in regulated deployments |

## Documentation

[oxphp.dev](https://oxphp.dev/) — [English](https://oxphp.dev/en/docs/) · [Русский](https://oxphp.dev/ru/docs/) · [中文](https://oxphp.dev/zh/docs/) · [Français](https://oxphp.dev/fr/docs/) · [Polski](https://oxphp.dev/pl/docs/) · [日本語](https://oxphp.dev/ja/docs/)

The English source of the documentation also lives in this repository under [`docs/`](docs/).

## License

[AGPL-3.0](LICENSE)

---

<p align="center"><sub><i>Built and evolved with AI under careful human guidance.</i></sub></p>