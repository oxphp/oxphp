---
title: Graceful Shutdown
description: How OxPHP handles SIGTERM and SIGINT signals to drain connections and shut down cleanly, with Kubernetes and Docker configuration examples.
---

# Graceful Shutdown

OxPHP handles `SIGTERM` and `SIGINT` signals to ensure in-flight requests complete before the process exits. This is essential for zero-downtime deployments and rolling updates in container orchestration.

## Signal Handling

OxPHP responds to two shutdown signals:

| Signal | Source | Behavior |
|--------|--------|----------|
| `SIGTERM` | Container orchestrators, `docker stop`, `kill` | Initiates graceful shutdown |
| `SIGINT` | Terminal Ctrl+C | Initiates graceful shutdown |

Both signals trigger the same shutdown sequence. Only the first signal is needed — the server begins draining immediately.

## Shutdown Sequence

When a shutdown signal is received, OxPHP follows this sequence:

1. **Stop taking new connections** — the server stops accepting connections on the main port and closes its listening socket, so a client that connects after the signal fails at once instead of waiting unanswered: on Linux a connection attempt is refused, and one the kernel had already completed but the server had not yet taken is reset. This holds when every connection `MAX_CONNECTIONS` allows is in use, too: a connection the server had taken while it waited for one to come free is closed unanswered. Take the instance out of rotation before the signal reaches it, so that clients do not see those failures — see [Kubernetes](#kubernetes). PHP workers continue running to process in-flight requests.
2. **Wind down live connections** — HTTP/2 clients receive a `GOAWAY` frame and idle HTTP/1.1 keep-alive connections are closed, so clients move to a healthy instance instead of multiplexing new requests into the dying one. Open streams are ended promptly — any response that has started flushing chunked output counts, finite downloads as well as SSE, including one whose flush is waiting for a slow client to make room. Each ends, as a rule, with the fatal error `Request cancelled (shutdown)`, so its shutdown functions run but its `finally` blocks do not, and, with `display_errors` off or an output buffer active, neither do the destructors of what it holds. Its transfer is cut short — the HTTP/1.1 connection closed before the chunk that ends the body, the HTTP/2 stream reset — so its client does not take it for a complete response; a stream whose script calls `oxphp_finish_request()` before the drain reaches it ends as complete. The connection of a client that has stopped reading can stay open, with what it has not read, until `SEND_TIMEOUT_SECONDS` passes without the client taking any of it or the server stops after the drain deadline, whichever comes first; see [Server-Sent Events](../features/sse.md#behaviour-on-shutdown).
3. **Drain in-flight requests** — ordinary active requests are left alone to finish with their full responses. The server checks for completion every 100ms. The internal health/metrics server remains available throughout the drain, so readiness probes continue to work. Work that a request keeps doing after `oxphp_finish_request()` counts as in-flight too, even though its connection is already gone.
4. **Enforce the drain deadline** — requests still running after `DRAIN_TIMEOUT_SECONDS` are cancelled (their `register_shutdown_function()` callbacks still run) and given ~2 seconds to unwind before the server proceeds. A request inside a blocking call — `sleep()`, a database query, a socket read — cannot be interrupted there, in traditional mode always and in worker mode unless `RUNTIME_HOOKS` turned that call into a fiber suspension. Its connection is closed on schedule, and the process does not wait for the call to return: a thread still running up to a second after those ~2 seconds is left behind, and the process exits without shutting the PHP engine down (see step 8).
5. **Flush plugins** — access-log entries and APM spans buffered during the drain window are flushed. With `OTEL_ENABLED=true` the spans not yet exported are sent to the collector, and the server waits up to 5 seconds for the export to finish; spans not sent by then are dropped.
6. **Shut down async pool** — the background async task pool is stopped. No task outlives the request that dispatched it: a request cancels the tasks it did not await when it ends (see [Async Promises](../features/async-promises.md)). What can still be running here is a cancelled task inside a call that cannot be interrupted, and its thread is left behind as in step 4. The PHP workers are still stopped and waited for, as the note below describes; one still waiting for that task to answer by then is left behind with it.
7. **Abort the internal server** — the health/metrics server is stopped after the drain completes.
8. **Exit** — the process exits with status code 0. Where a thread was left behind it exits with status 1 instead, and the PHP engine is not shut down: the extensions' module shutdown does not run.

> **Note:** PHP worker threads are not stopped at the start of the sequence — they are signalled to exit and joined at the very end, once the drain has finished and the process is on its way out. That is why the drain has to account for work still running on a worker even when no client connection is left. They are waited for until about 2 seconds after the drain deadline, or up to about a second longer when the drain itself ran up to that point, and one still running then — inside a blocking call, or in Worker mode in the code after `oxphp_worker()` — is left behind as in step 4. A worker that ends during the drain — one recycled by `Worker::scheduleExit()` or `WORKER_MAX_MEMORY_MIB`, say — is replaced only when it was the last one left, and a dynamic pool does not grow; the other workers serve what remains of the drain.

## Configuration

| Variable | Default | Description |
|----------|---------|-------------|
| `DRAIN_TIMEOUT_SECONDS` | `25` | Maximum seconds in-flight requests get to complete before being cancelled; the server stops serving about 2 seconds after the deadline, and the process exits within about another second, even with a request inside a blocking call (see step 4 above); with `OTEL_ENABLED=true` the final span export can add up to 5 seconds (step 5). The default leaves headroom for the post-deadline unwind and a prompt telemetry flush inside Kubernetes' default 30-second termination grace period |

Set `DRAIN_TIMEOUT_SECONDS` to accommodate your slowest expected request:

- **API servers** with fast responses: `10`–`15` seconds
- **Applications** with file uploads or long queries: `30`–`60` seconds
- **Worker mode** with background processing: match your longest expected operation

## Kubernetes

In Kubernetes, the shutdown flow during a rolling update is:

1. Kubernetes sends `SIGTERM` to the pod.
2. The pod is removed from the Service endpoint list.
3. OxPHP drains in-flight connections within `DRAIN_TIMEOUT_SECONDS`, then cancels stragglers and stops serving about 2 seconds later. The process exits within about a second of that.
4. If the pod is still running after `terminationGracePeriodSeconds`, Kubernetes sends `SIGKILL`.

Set `terminationGracePeriodSeconds` above `DRAIN_TIMEOUT_SECONDS` + 3, with headroom for the telemetry flush — with `OTEL_ENABLED=true` another 5 seconds, which the final span export waits for a collector that does not answer — so the drain, including the post-deadline unwind, completes before the forced kill:

```yaml
apiVersion: apps/v1
kind: Deployment
spec:
  template:
    spec:
      terminationGracePeriodSeconds: 45
      containers:
        - name: oxphp
          image: ghcr.io/oxphp/oxphp:0.18.0
          env:
            - name: DRAIN_TIMEOUT_SECONDS
              value: "30"
```

### Pre-Stop Hook

If your service receives traffic from external load balancers that propagate endpoint changes slowly, add a pre-stop hook to delay the shutdown sequence:

```yaml
lifecycle:
  preStop:
    exec:
      command: ["sleep", "5"]
```

This gives the load balancer time to remove the pod from its target list before OxPHP stops accepting connections: a connection routed to the pod after the signal fails (see step 1 of the [shutdown sequence](#shutdown-sequence)).

## Docker

Docker sends `SIGTERM` when you run `docker stop`. The default Docker stop timeout is 10 seconds, after which Docker sends `SIGKILL`.

To give OxPHP enough time to drain, increase the stop timeout:

```bash
docker stop --time 45 my-oxphp-container
```

Or set it in your Compose file:

```yaml
services:
  oxphp:
    image: ghcr.io/oxphp/oxphp:0.18.0
    stop_grace_period: 45s
    environment:
      DRAIN_TIMEOUT_SECONDS: "30"
```

## Log Messages

During a graceful shutdown, OxPHP emits structured log messages you can monitor:

**Successful drain:**

```json
{"timestamp":"2026-11-20T05:04:31.055060Z","level":"INFO","fields":{"message":"Received shutdown signal, draining connections"}}
{"timestamp":"2026-11-20T05:04:31.055124Z","level":"INFO","fields":{"message":"Draining in-flight connections","active_connections":3,"in_flight_requests":4}}
{"timestamp":"2026-11-20T05:04:31.771935Z","level":"INFO","fields":{"message":"All connections drained"}}
{"timestamp":"2026-11-20T05:04:31.772061Z","level":"INFO","fields":{"message":"Server stopped"}}
```

The event's own fields, `message` included, sit under `fields`, so a log pipeline reads the counts as `fields.active_connections` and `fields.in_flight_requests`.

The two counts overlap rather than partition: `active_connections` is live client connections, `in_flight_requests` is requests still executing on PHP workers, and a request holding a connection is counted in both. A request that ended its response early with `oxphp_finish_request()` appears only in `in_flight_requests` — its connection is already gone while its background work runs.

**Drain deadline reached:**

```json
{"timestamp":"2026-11-20T05:04:38.816253Z","level":"INFO","fields":{"message":"Received shutdown signal, draining connections"}}
{"timestamp":"2026-11-20T05:04:38.816346Z","level":"INFO","fields":{"message":"Draining in-flight connections","active_connections":1,"in_flight_requests":1}}
{"timestamp":"2026-11-20T05:04:40.850747Z","level":"WARN","fields":{"message":"Drain timeout reached, cancelling in-flight requests","remaining_connections":1,"in_flight_requests":1}}
{"timestamp":"2026-11-20T05:04:41.152304Z","level":"INFO","fields":{"message":"All connections drained"}}
{"timestamp":"2026-11-20T05:04:41.152411Z","level":"INFO","fields":{"message":"Server stopped"}}
```

Where a cancelled request does not unwind within the ~2 seconds that follow — one inside a blocking call (step 4 above) — a `WARN` `Forcing shutdown`, with the same two counts, takes the place of `All connections drained`.

**Thread left behind:**

```json
{"timestamp":"2026-12-16T23:09:02.494890Z","level":"INFO","fields":{"message":"Received shutdown signal, draining connections"}}
{"timestamp":"2026-12-16T23:09:02.495005Z","level":"INFO","fields":{"message":"Draining in-flight connections","active_connections":1,"in_flight_requests":1}}
{"timestamp":"2026-12-16T23:09:08.523413Z","level":"WARN","fields":{"message":"Drain timeout reached, cancelling in-flight requests","remaining_connections":1,"in_flight_requests":1}}
{"timestamp":"2026-12-16T23:09:10.568857Z","level":"WARN","fields":{"message":"Forcing shutdown","remaining_connections":1,"in_flight_requests":1}}
{"timestamp":"2026-12-16T23:09:10.712914Z","level":"INFO","fields":{"message":"Server stopped"}}
{"timestamp":"2026-12-16T23:09:11.215212Z","level":"ERROR","fields":{"message":"Thread still running at the exit deadline, left behind","thread":"php-worker-0"}}
{"timestamp":"2026-12-16T23:09:11.215298Z","level":"ERROR","fields":{"message":"Exiting with threads still running: the PHP engine was not shut down","threads":1}}
```

A thread still running when the process is about to exit — one inside a blocking call at the drain deadline — gets an `ERROR` line naming it, and a last `ERROR` line counts them before the process exits with status 1.

If you regularly see the "Drain timeout reached" warning, increase `DRAIN_TIMEOUT_SECONDS` or investigate long-running requests using the `oxphp_request_duration_us` histogram.

## See Also

- [Health Checks](health-checks.md) — readiness probes and shutdown interaction
- [Configuration Reference](configuration.md) — all environment variables including `DRAIN_TIMEOUT_SECONDS`
- [Metrics](metrics.md) — `oxphp_active_connections` tracks connections during drain
