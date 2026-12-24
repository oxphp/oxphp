---
title: Health Checks
description: Internal server endpoints for health monitoring, Kubernetes probes, Prometheus metrics, and runtime configuration inspection.
---

# Health Checks

OxPHP provides an internal HTTP server on a separate port for health monitoring, metrics collection, and configuration inspection. This server is isolated from application traffic so that monitoring does not compete with user requests.

## Setup

Set `INTERNAL_ADDR` to enable the internal server:

```bash
INTERNAL_ADDR=127.0.0.1:9090
```

When `INTERNAL_ADDR` is not set, the internal server does not start and no health endpoints are available.

> **Note:** A port-only `INTERNAL_ADDR` (`:9090` or `9090`) binds `127.0.0.1`; use an explicit `0.0.0.0:9090` to expose the internal server off-host. When it is reachable off-host, restrict access with `INTERNAL_ALLOW_IPS` (a CIDR/IP allow-list — `/metrics`, `/config`, and plugin paths return `403` to peers outside it, while health probes stay reachable); loopback is not implicit, so list `127.0.0.1/32` to keep localhost access. The server warns at startup if the listener is exposed with no allow-list set.

## Kubernetes Probes

OxPHP provides dedicated endpoints for each Kubernetes probe type. Each endpoint is also available under a short alias (`/healthz`, `/readyz`, `/startupz`).

| Endpoint | Alias | Checks | 200 | 503 |
|----------|-------|--------|-----|-----|
| `/health/liveness` | `/healthz` | None (alive if responding) | Always | Never |
| `/health/readiness` | `/readyz` | Not shutting down, worker threads running, pool not wedged, no failed plugins | Ready | Not ready |
| `/health/startup` | `/startupz` | Worker threads running | Ready | Not ready |

**Liveness** always returns `200 OK`. If the process can respond to the HTTP request, it is alive. No executor or plugin checks are performed — this prevents Kubernetes from restarting pods due to transient worker pool issues.

**Readiness** returns `503 Service Unavailable` when:
- The server is shutting down (graceful shutdown in progress)
- Every PHP worker thread has ended (the pool has nothing left to hand a request to)
- The pool is wedged: requests are waiting for workers that are idle and getting nothing done. Detected in worker mode only — see below
- Any plugin reports a failure

During graceful shutdown, readiness immediately returns `503`, causing Kubernetes to remove the pod from Service endpoints before the drain completes.

**Startup** returns `503 Service Unavailable` while no worker thread is running. Use this probe to prevent premature liveness kills during slow initialization — it reports the threads, which exist as soon as the pool is created, not the application's own bootstrap running inside them.

### The wedged-pool signal

A pool can stop taking work off its queue while every thread it owns is alive: requests pile up, no worker is busy, and nothing it has queued is ever run. They are still answered once each has spent its own wait budget — a `529`, or a `499` where the client stopped waiting first — so from outside it does not read as a hang: what has stopped is the serving, not the answering, and the queue those refusals leave behind fills anyway, because only a pickup releases an entry. Every other signal reads healthy through it — the threads are all there, the plugins are all fine, static files are served normally — and a pool still in that state a minute later is not generally getting out of it on its own, which is why readiness carries it.

The server detects it by watching for a combination a serving pool does not sustain: work waiting (queued requests, or admission refusals climbing) while at least one worker is idle and the pool has finished nothing since the previous scan. A worker counts as idle while it waits for requests with nothing in flight. One loading the application, at startup or after a recycle, or running its script's code after `oxphp_worker()`, does not count for its first minute there; past that it is not about to serve, and counts. Two consecutive one-second scans are enough for a log line, but readiness waits a further minute on top of them: the rule reads counters sampled a second apart rather than the workers themselves, and pulling a replica from rotation on a misreading would take away the very traffic it needs in order to show it is serving. Readiness turns back when a worker actually finishes a request — a lull is not recovery, and a wedged pool that has run out of traffic is not a recovered one. It also turns back after a minute in which the pool has not looked wedged at all, which needs no traffic: a wedge holds its queue, because requests leave the queue only as workers take them, so that is a condition a wedged pool cannot meet and a pool wrongly read as wedged can. Without it the state would be permanent — the `503` is exactly what stops the requests whose completion is the other way out.

This needs the count of requests the workers get through, which only worker mode (`WORKER_MODE_ENABLED=true`) keeps, so **the signal exists in worker mode alone**. Elsewhere readiness answers on the other three conditions, and `oxphp_pool_stalled` is not exported at all rather than being exported as a constant `0`.

### What the probes do not report

**Load.** An overloaded server stays `Ready`. Once the admission queue is full and the wait budget is spent, requests are refused with `529 Site is overloaded` — and a replica doing that is still answering, quickly, on a pool that is working. Taking it out of rotation would move its traffic onto its neighbours, and under an even overload that removes every replica in turn until the Service has no endpoints left: a degraded site becomes an unreachable one, with the load still there. Watch `oxphp_admission_refused_total{reason=...}` for it instead and add capacity — but read `oxphp_admission_wait_wasted_total` alongside `oxphp_admission_wait_budget_us`, because it counts only what arrived while that gauge was at its ceiling, and so goes still within a budget of the gauge coming off it — and because a `wait_timeout` refusal no longer implies a pool that is getting through its work: where the pool frees no worker for the whole of a request's wait, that counter moves too, and the remedy is the opposite one — shorten the wait budget rather than lengthen the pool. The server also says so in its log, which is where an operator already looking at the incident will be: a `WARN` on the scan that starts shedding, repeated about once a minute while it lasts, and an `INFO` once a whole minute has passed without a refusal. See [Prometheus Metrics](metrics.md) and [Diagnosing Overload](overload.md).

**An exhausted connection budget.** When `MAX_CONNECTIONS` permits run out the accept loop parks and new clients get no answer at all, but the internal listener does not go through that budget, so the probes keep responding. This is also load rather than a fault, and for the same reason it does not change readiness; `oxphp_accept_stalled` reports it.

**Slow responses.** Nothing here measures latency. A pool that answers everything late is `Ready`.

All probe endpoints return `Content-Type: text/plain` with the probe name as the body (e.g., `readiness`). Kubernetes only inspects the HTTP status code.

```bash
# Quick check
curl -s -o /dev/null -w '%{http_code}' http://localhost:9090/health/readiness
```

## GET /health

Returns the full server health status as JSON. Use this for dashboards and monitoring systems, not for Kubernetes probes.

```bash
curl http://localhost:9090/health
```

**Healthy response (200 OK):**

```json
{
  "active_connections": 7,
  "executor_healthy": true,
  "plugins": {},
  "pool_stalled": false,
  "status": "ok",
  "total_requests": 48203,
  "uptime_secs": 3612
}
```

**Degraded response (503 Service Unavailable):**

```json
{
  "active_connections": 7,
  "executor_healthy": false,
  "plugins": {},
  "pool_stalled": false,
  "status": "degraded",
  "total_requests": 48203,
  "uptime_secs": 3612
}
```

| Field | Type | Description |
|-------|------|-------------|
| `status` | string | `"ok"` when all subsystems are healthy, `"degraded"` otherwise. Load is not a subsystem fault: a server shedding `529` under overload reports `"ok"` |
| `uptime_secs` | integer | Seconds since the server started |
| `total_requests` | integer | Total HTTP requests processed on the main port |
| `active_connections` | integer | Currently open connections on the main port |
| `executor_healthy` | boolean | Whether any PHP worker thread is still running. `false` means the pool has no thread left to hand a request to |
| `pool_stalled` | boolean | Whether the pool is wedged: requests waiting for workers that are idle and getting nothing done. Always `false` outside worker mode, where the state is not detected — see [The wedged-pool signal](#the-wedged-pool-signal). `true` switches the HTTP status to 503 |
| `plugins` | `object<string, string>` | Per-plugin health: keys are plugin names, values are `"ok"`, `"degraded"`, or `"failed"`. Empty `{}` when no plugins report health. A `"failed"` plugin causes the HTTP status to switch to 503; `"degraded"` appears here but keeps the status at 200. |

## GET /metrics

Returns Prometheus-compatible metrics in text exposition format. See [Prometheus Metrics](metrics.md) for the full metric reference.

```bash
curl http://localhost:9090/metrics
```

## GET /config

Returns the active server configuration as JSON. TLS certificate and key paths, `internal_addr`, and `error_pages_dir` are scrubbed from the response for security.

```bash
curl -s http://localhost:9090/config | jq .
```

```json
{
  "access_log": "all",
  "async_in_flight_cap": 0,
  "async_max_fibers": 256,
  "async_queue_capacity": 0,
  "async_workers": 0,
  "brotli_level": 5,
  "deny_file": {"loaded": false},
  "document_root": "/var/www/html/public",
  "drain_timeout_seconds": 30,
  "entry_file": "/var/www/html/public/index.php",
  "entry_only": false,
  "executor_type": "sapi",
  "gzip_level": 6,
  "header_timeout_seconds": 5,
  "listen_addr": "0.0.0.0:80",
  "log_level": "info",
  "max_connections": 10000,
  "max_query_body": 524288,
  "php_workers": "8",
  "plugins": {},
  "queue_capacity": 1024,
  "queue_max_waiting": 1024,
  "queue_max_waiting_bytes": 67108864,
  "queue_wait_timeout_ms": 1000,
  "rate_limit": 100,
  "rate_window_seconds": 60,
  "response_buffer_bytes": 1048576,
  "response_spool_max_bytes": 1073741824,
  "runtime_hooks": [],
  "send_timeout_seconds": 60,
  "static_max_age": 2592000,
  "static_revalidate": false,
  "superglobals_enabled": true,
  "tls_enabled": true,
  "tls_min_version": "1.2",
  "tokio_workers": 4,
  "trace_context": false,
  "trusted_proxies": false,
  "worker_max_memory_mib": 0,
  "worker_mode_enabled": false,
  "zstd_level": 6
}
```

> **Note:** TLS certificate and key paths are never emitted (`tls_enabled` indicates whether TLS is active), and `internal_addr` and `error_pages_dir` are scrubbed from the served response.

## Kubernetes Integration

Use dedicated probe endpoints for each probe type:

```yaml
apiVersion: apps/v1
kind: Deployment
spec:
  template:
    spec:
      containers:
        - name: oxphp
          image: ghcr.io/oxphp/oxphp:latest
          env:
            - name: INTERNAL_ADDR
              value: "0.0.0.0:9090"
          ports:
            - containerPort: 8080
            - containerPort: 9090
          startupProbe:
            httpGet:
              path: /health/startup
              port: 9090
            initialDelaySeconds: 1
            periodSeconds: 2
            failureThreshold: 15
          livenessProbe:
            httpGet:
              path: /health/liveness
              port: 9090
            periodSeconds: 10
            failureThreshold: 3
          readinessProbe:
            httpGet:
              path: /health/readiness
              port: 9090
            periodSeconds: 5
            failureThreshold: 2
```

| Probe | Effect on failure |
|-------|-------------------|
| Startup | Kubernetes waits — does not kill the pod during initialization |
| Liveness | Kubernetes restarts the pod |
| Readiness | Kubernetes removes the pod from Service endpoints (no restart) |

The short aliases (`/healthz`, `/readyz`, `/startupz`) are fully equivalent and can be used instead.

## Docker Compose Health Check

```yaml
services:
  oxphp:
    image: ghcr.io/oxphp/oxphp:latest
    ports:
      - "8080:80"
    environment:
      INTERNAL_ADDR: "127.0.0.1:9090"
    healthcheck:
      test: ["CMD", "wget", "-qO-", "http://127.0.0.1:9090/health"]
      interval: 10s
      timeout: 5s
      retries: 3
      start_period: 5s
```

Docker marks the container as `unhealthy` after the configured number of retries fail, which can trigger restart policies or load balancer removal.

## See Also

- [Prometheus Metrics](metrics.md) — full reference for all exposed metrics
- [Graceful Shutdown](graceful-shutdown.md) — how health probes interact with shutdown draining
- [Configuration Reference](configuration.md) — all environment variables including `INTERNAL_ADDR`
