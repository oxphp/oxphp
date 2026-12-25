---
title: Worker Class
description: Reference for the OxPHP\Server\Worker class — a unified runtime handle for worker introspection, the worker entry point, and per-thread metrics.
---

# Worker Class

`OxPHP\Server\Worker` is the unified runtime handle for everything that relates to a single OxPHP OS worker thread. It is a final, stateless wrapper over the bridge thread-local state and is registered by the SAPI extension itself, so it is always available — both in traditional mode and in [worker mode](../features/worker-mode.md). Each call reads live state directly from the runtime; the object itself caches nothing.

`Worker::current()` returns one instance per PHP request: every call a request makes returns the same instance until OxPHP has finished with the request. In worker mode the worker's whole lifetime is a single PHP request, so the instance stays the same across every HTTP request the worker serves. In traditional mode each HTTP request is a PHP request of its own, and PHP frees the objects a request created when it ends, so each request gets a new instance — and so does a call made once OxPHP has finished with the request: a session save handler registered with `session_set_save_handler($handler, false)`, for one, writes the session at that point.

## Quick reference

| Method | Description |
|--------|-------------|
| `Worker::current(): self` | Returns the handle for the current OS thread — one instance per PHP request. |
| `Worker::isWorkerMode(): bool` | Returns `true` if the server is running in worker mode (i.e. `WORKER_MODE_ENABLED=true`). |
| `id(): int` | Numeric worker identifier in the range `0..N-1` for the current OS thread. |
| `startTime(): float` | Unix timestamp (seconds) when this OS worker thread was spawned. |
| `requestCount(): int` | 1-based count of requests handled by this OS thread. Increases in both modes. |
| `memoryUsage(): int` | Live PHP memory usage in bytes (`zend_memory_usage(0)`). |
| `rss(): int` | Process resident set size in bytes. Uncached — call at most once per request. |
| `maxMemoryBytes(): int` | Configured memory cap in bytes. `0` means unlimited. |
| `scheduleExit(): void` | Marks the worker for graceful exit: it takes no further request and leaves once the requests in flight on it have finished, or a second later. No-op in traditional mode. |
| `isExitScheduled(): bool` | Returns `true` once an exit has been scheduled for the current worker, by `scheduleExit()` or by the worker itself. Always `false` in traditional mode. |
| `exitReason(): ?string` | Pending exit reason: `'scheduled'` (an exit was scheduled, by `scheduleExit()` or by the worker itself in one of the cases listed under [Recycling](../features/worker-recycling.md#recycling)), `'max_memory'`, `'error'`, or `null` when no exit is pending. Always `null` in traditional mode. |
| `serve(callable $h): void` | Enters the request loop. Throws `InvalidServeContextException` outside worker mode. |

## Mode matrix

| Method | Traditional mode | Worker mode |
|--------|------------------|-------------|
| `current()` | One instance per request; the next request on the thread gets a new one. | One instance for the worker's whole lifetime. |
| `isWorkerMode()` | `false` | `true` |
| `id()` | OS-thread index in the worker pool. | OS-thread index in the worker pool. |
| `startTime()` | Time the OS thread was spawned (typically server start). | Time the OS thread was spawned. |
| `requestCount()` | 1-based, increments across requests reusing the same OS thread (`1, 2, 3, …`). | 1-based, increments per request handled by the worker. |
| `memoryUsage()` | Live PHP memory at the moment of the call. | Live PHP memory at the moment of the call. |
| `rss()` | Live process RSS. | Live process RSS. |
| `maxMemoryBytes()` | `0` (no recycle cap applies). | Value of `WORKER_MAX_MEMORY_MIB` × 1 MiB, or `0` if unset. |
| `scheduleExit()` | No-op (the script is exiting anyway). | Sets the exit flag; the worker takes no further request, and its loop stops once the requests in flight on it have finished, or a second later. |
| `isExitScheduled()` | Always `false`. | `true` once an exit has been scheduled for this worker, by `scheduleExit()` or by the worker itself. |
| `exitReason()` | Always `null`. | `null` until an exit is pending; then one of `'scheduled'`, `'max_memory'`, `'error'`. |
| `serve(callable)` | Throws `OxPHP\Server\Exception\InvalidServeContextException`. | Enters the request loop. |

## Examples

### Per-worker logging context

Tag every log line with the worker id and per-thread request counter so you can correlate request traffic with a specific worker.

```php
<?php
$worker = OxPHP\Server\Worker::current();

$logger->info('handling request', [
    'worker_id'      => $worker->id(),
    'request_number' => $worker->requestCount(),
]);
```

### Bootstrap once per OS thread

`requestCount()` is 1-based, so the first request handled by any thread sees the value `1`. This is a portable place to run lazy, per-thread initialization that should happen exactly once.

```php
<?php
$worker = OxPHP\Server\Worker::current();

if ($worker->requestCount() === 1) {
    bootstrap();
}
```

The count goes up as a request starts, so if `bootstrap()` can suspend (`oxphp_sleep()`, or any hooked wait under `RUNTIME_HOOKS`), a request let in during the wait sees `2`, skips the call and finds whatever has been built so far. With runtime hooks on, a worker [runs its first request alone](../features/runtime-hooks-shared-state.md#hooked-waits-and-shared-application-state) until it ends or 250 ms after it first waits. Anything that can take longer belongs in the worker script before `oxphp_worker()`.

### scheduleExit

Application-driven worker recycling. The worker takes no further request, and the requests in flight on it, the one that called `scheduleExit()` included, get up to a second to finish; a response it is streaming is ended at once, and a request still suspended when the second is up is answered with `503` — see [What happens when a worker is recycled](../features/worker-recycling.md#what-happens-when-a-worker-is-recycled). The supervisor brings a fresh worker up in its place, re-running the outer scope of the worker file — as soon as the old worker's thread has ended for a static pool, even while it holds back the replacements of worker scripts that end before their serve loop, and on a dynamic one only while the pool is at or below its minimum; see [Recycling](../features/worker-recycling.md#recycling).

```php
<?php
$worker = OxPHP\Server\Worker::current();

handleRequest();

// Reload bootstrap on every request when developing locally.
if (getenv('OXPHP_DEV') === '1') {
    $worker->scheduleExit();
}
```

`scheduleExit()` is idempotent and a no-op outside worker mode. Use cases:

- **Hot reload during development** — exit after every request so the outer-scope bootstrap re-runs.
- **RSS-based recycling** — `WORKER_MAX_MEMORY_MIB` measures only the Zend allocator. With extension-heavy stacks (curl, mysqli) you can additionally recycle when the process RSS crosses your own threshold:

  ```php
  if ($worker->rss() > 256 * 1024 * 1024) {
      $worker->scheduleExit();
  }
  ```

- **Coordinated rolling restarts** — gate the call on a sentinel file or signal so an external orchestrator can drain workers cleanly.
- **Recycling after a number of requests** — the habit `pm.max_requests` taught under PHP-FPM. Spread the threshold per worker rather than using one number for all:

  ```php
  $limit = random_int(9_000, 11_000);   // in the outer scope, once per worker

  // after each request:
  if ($worker->requestCount() >= $limit) {
      $worker->scheduleExit();
  }
  ```

  In a pool larger than its load the idle worker that finished last takes the next request, so the counts drift apart by themselves. A load that keeps every worker busy can make them rise together, and a shared threshold then recycles them all within a short time: their replacements run the bootstrap at the same time, and until the first of them finishes nothing serves. A spread threshold keeps the recycles apart whatever the load.

### Worker entry point

In a worker bootstrap script, call `serve()` to enter the request loop.

```php
<?php
require __DIR__ . '/../vendor/autoload.php';

OxPHP\Server\Worker::current()->serve(function () {
    handleRequest();
});
```

### RSS observability

`rss()` returns the live process resident set size in bytes. The call is a real syscall — cheap, but not free. Read it at most once per request.

```php
<?php
$worker = OxPHP\Server\Worker::current();
$rss = $worker->rss();

$metrics->gauge('php_worker_rss_bytes', $rss, [
    'worker_id' => (string) $worker->id(),
]);
```

## Migration from `oxphp_*` functions

The legacy free functions remain available and route through the same internal state — they are not deprecated. New code should prefer the class API for discoverability and consistency.

| Legacy function | Class API |
|-----------------|-----------|
| `oxphp_is_worker()` | `OxPHP\Server\Worker::isWorkerMode()` |
| `oxphp_worker_id()` | `OxPHP\Server\Worker::current()->id()` |
| `oxphp_worker(callable)` | `OxPHP\Server\Worker::current()->serve(callable)` |

## Caveats

- **`rss()` is uncached.** Each call performs a syscall (`/proc/self/statm` read on Linux, `getrusage(RUSAGE_SELF)` on macOS). Cheap but not free — call it at most once per request, typically inside a metrics handler, not on every log line.
- **Cloning is forbidden.** `clone $worker` throws `\Error("Cloning OxPHP\\Server\\Worker is not allowed")`. The worker handle represents OS-thread identity; cloning it would create the misleading impression of a second handle for the same thread.
- **Outside an OxPHP host** (e.g. when an extension that links the SAPI is loaded into PHP CLI), `Worker::current()` still returns an instance, but every accessor returns its zero-state value: `id()` is `0`, `startTime()` is the process start time, `requestCount()` is `0`, `rss()` is the live RSS, and `serve()` throws `InvalidServeContextException`.

## See Also

- [Worker Mode](../features/worker-mode.md) — overview of persistent PHP workers and the bootstrap-once pattern
- [PHP Functions](functions.md) — reference for the legacy `oxphp_*` free functions
- [Request API](request-api.md) — `OxPHP\Http\RequestInterface::startTime()` for per-request timing
