---
title: Worker Recycling
description: When OxPHP recycles a worker-mode worker — memory, scheduleExit(), OPcache restarts, consecutive failures — and what happens to its other requests.
---

# Worker Recycling

A [worker-mode](worker-mode.md) worker is replaced when its memory, its run of failed requests or the application says it should be. This page lists the conditions, which failed requests count towards the error limit, and what recycling does to the other requests the worker was serving.

## Recycling

Workers are automatically recycled — the worker's loop ends and its PHP state is torn down; whether a fresh worker comes up in its place is decided by the pool, under the rules in [What happens when a worker is recycled](#what-happens-when-a-worker-is-recycled) — when any of the following conditions are met:

- **Max memory exceeded** — the worker's PHP memory usage exceeds `WORKER_MAX_MEMORY_MIB` MiB
- **Application requested exit** — the handler called [`Worker::scheduleExit()`](../php/worker-class.md#scheduleexit). Useful for app-controlled hot reload, file-mtime-based reload, or per-request bootstrap re-execution
- **An OPcache restart** — a worker that holds a restart OPcache has scheduled (one that booted with the cache, for instance) is recycled at its next moment with no request in flight. A worker that booted while the restart waited runs without the cache, and is recycled at such a moment once the restart has run or nothing else holds it. Both are counted under `oxphp_worker_recycles_by_reason_total{reason="scheduled"}`, and not while the server is shutting down. A worker that a steady load leaves no such moment stops taking new requests for at most 5 seconds to reach one, in turn with the other workers. See [OPcache Restarts](../php/opcache.md#opcache-restarts)
- **Consecutive errors** — the worker took 3 consecutive requests that came apart: a fatal error, an out-of-memory, or one of two failures around the fiber the request runs in. Three in a row say the worker rather than any one request is at fault, and a worker that keeps coming apart is replaced rather than patched up again — see below for what does and does not count
- **Requests that were ended mid-way left a lot behind** — a fatal error or a cancellation (`max_execution_time` elapsing, say) stops the code where it stands, and the worker cannot give back everything it was using. One request can leave a lot when it is ended inside an internal function: `usort()` sorts a copy of the array, and the copy keeps every element alive. How the worker measures that, and what it misses: [Memory left behind by ended requests](#memory-left-behind-by-ended-requests).
- **An out-of-memory error left more than `memory_limit` in use** — PHP builds the `Allowed memory size … exhausted` report with the limit set aside, since the report needs memory of its own, and on PHP 8.5.0 to 8.5.11 that report includes a backtrace of every frame on the stack (`fatal_error_backtraces`, on by default; from 8.5.12 the backtrace of this error stops at its first frame). After a runaway recursion that backtrace can be larger than the limit itself: a recursion 400,000 calls deep under `memory_limit=128M` left about 290 MiB counted as in use. How the worker gets that memory back, and when it is recycled for it: [Memory left in use after an out-of-memory error](#memory-left-in-use-after-an-out-of-memory-error).
- **A request ended inside a cURL transfer** — anything that ends a request from inside one of a transfer's callbacks (`CURLOPT_WRITEFUNCTION`, `CURLOPT_HEADERFUNCTION`, `CURLOPT_READFUNCTION`, `CURLOPT_XFERINFOFUNCTION` and the rest) while `curl_exec()`, `curl_multi_exec()`, `curl_pause()`, `curl_multi_remove_handle()` or `curl_multi_close()` is running (the last two call the progress callback once more when they end a transfer that has connected but not finished) — a fatal error, the request's time limit, or output written to a client that has already left in a streaming response — leaves the transfer's handle unusable: `curl_reset()` and `curl_close()` throw `Attempt to reset cURL handle from a callback` (or `close`), and libcurl fails every later transfer on it, and every later `curl_multi_exec()` on its multi handle, with `API function called from within callback`. That matters to a handle that outlives the request — an HTTP client built once at boot and kept in the worker's state — and the worker cannot tell whether one did, so it is recycled whenever this happens, at its next moment with no request in flight, with a warning in the log that names the reason, under `oxphp_worker_recycles_by_reason_total{reason="scheduled"}`. This applies from a worker's first request, but not while the server is shutting down. A time limit noticed only after `curl_exec()` has returned does not count, nor does a callback libcurl runs outside those calls — as a handle is destroyed, or a `CURLOPT_DEBUGFUNCTION` that `curl_setopt()` calls with `CURLOPT_VERBOSE` on — and the request itself is answered and counted as its ending says, as with any other fatal error or time limit. A thread of the [async pool](async-promises.md) is not recycled for this.

### Which failed requests count

Not every failed request counts, because not every failure says the worker is unfit to serve:

| Outcome | Effect on the count |
|---|---|
| Fatal error, out-of-memory — raised in the request handler, in a shutdown function, or in a destructor that runs as those shutdown functions are released or as the request lets go of what it left in a superglobal or in the closure of an `oxphp_async()` task it never awaited and that had not started | Counts |
| The fiber the request runs in would not start — the engine could not allocate its C stack, so the handler never ran | Counts |
| The request would not stop suspending that fiber from userland, and the server ended it | Counts |
| Uncaught exception (answered `500`) — from the request handler or from a shutdown function | Neutral |
| Cancelled request — `max_execution_time` elapsed, the server is shutting down, the client of a streaming response that has not called `ignore_user_abort(true)` hung up | Neutral |
| Request completed, `exit()`/`die()` included | Clears the count |

Running out of C stack is an uncaught exception here, not a fatal: `Maximum call stack size … reached` is an `Error` the engine throws, so it is neutral unless caught. A PHP function that calls itself directly does not use up the C stack, since the engine does not nest on it; it runs into `memory_limit` instead, and that out-of-memory counts. Under an extension that wraps every call, such as Xdebug in any mode but `off`, it does nest, and ends in an uncaught `Error`, which is neutral. The stack running out while PHP compiles a file is a fatal error and counts.

"Neutral" means exactly that: one of those in the middle of a run of fatals neither adds to the count nor clears it, so `fatal, exception, fatal, fatal` still recycles the worker.

A failure in a shutdown function is read the same way as one in the request handler. PHP runs shutdown functions under protection of its own, so the worker sees a request that failed inside one return normally. But a fatal there is a request coming apart on its own, exactly as one in the handler is, so it counts the same; an exception there unwinds as cleanly as one from the handler, so it is neutral the same way.

What decides is why a request ended and not what it left behind. Whatever raised the bailout, the worker picks the abandoned frames back up and rewinds the VM stack the same way, so a deadline that expires while a shutdown function runs is cleaned up exactly as a fatal there is and leaves the worker in the same state. It is still neutral, because the question the count answers is whether this worker is at fault, and a request the server itself cut short is not evidence against it. So a cancellation is neutral whether it lands on the handler — a deadline expiring mid-render, the server shutting down — or in a shutdown function, provided the request had not already hit a fatal.

A client hanging up is not an outcome of its own in worker mode, outside a streaming response: it does not end the request, which is free to finish and run its own cleanup, and the request is then read by how it ended like any other — reaching its end clears the count, a fatal counts, an uncaught exception is neutral. That is deliberate. A request that ran its handler to the end is evidence the worker can serve whether or not anyone was left to read the response, and a worker that fatals on every request fatals on this one too, so a client leaving cannot keep such a worker alive.

A deadline that expires in a shutdown function of a handler that came apart leaves that failure counted: what the worker answers for is having come apart, and a deadline afterwards does not take that back.

Shutting the server down is the one cancellation that is neutral unconditionally — a worker on its way out is not a worker being judged.

The last two rows are about the fiber a request runs in rather than the code inside it, and they count for the reason a fatal does: the request did not reach the end of its own work, and it was not the server cutting it short on a client's or a deadline's behalf. A fiber does not start when the engine cannot allocate the C stack it runs on — `fiber.stack_size` set below the platform minimum of two memory pages, or the process unable to map more memory — and the handler is never reached at all. The other is the application's own doing and leaves the response looking ordinary: the server drives a request's fiber itself, so a userland `Fiber::suspend()` on it is refused with a `FiberError`, and a handler that catches that and retries in a loop is ended rather than argued with indefinitely — an ending userland cannot catch, which still runs the request's `finally` blocks, destructors and shutdown functions, and still sends what the request had produced under the status the handler had set. The `WARN` line for a counted failure names which of the two it was, as `fiber would not start` or `fiber refused to park`. A fiber that would not start has one more `WARN` line just before it, `request fiber would not start: …`, with the reason the engine gave — `Fiber stack size is too small, it needs to be at least 8192 bytes`, say.

What none of this does is diagnose a worker that has wedged rather than failed: a request stuck in a syscall is reported through `oxphp_worker_stuck_total` for an operator to act on, not cancelled and not counted. Nothing in the server ends such a request automatically — no recycle, no cancellation — so a wedged worker stays wedged until the call returns or the process is restarted. `max_execution_time` is not a backstop for it either: a time limit ends a request only where PHP code runs, which a request stuck in a syscall does not reach until the call returns — see [Request Deadlines](worker-mode.md#request-deadlines).

### Memory left behind by ended requests

A fatal error, a time limit or a cancellation ends a request without letting its code return. The worker gives back what that code was holding: its variables, the arguments of its calls, the generators and fibers it was running. Some memory it cannot reach: what an internal function had allocated for itself, the text of a file that failed to compile, the message of the error itself, 100 to 200 bytes each time.

So the worker compares its memory usage between two moments when no request is in flight, and where a request was ended that way in between, adds the difference to a sum it keeps. Once the sum passes 4 MiB, the worker is recycled, with a warning in the log that names the reason. A request ended inside an internal function can pass it alone. One that was ended in PHP code, with no internal function in the calls that led there, adds 2 MiB at most, so that a worker that had just filled a cache is not recycled for a single timeout. A request ended just as an internal function such as `curl_exec()` returned counts as ended inside it, because a time limit is noticed while that call is still on the stack.

The stacks of fibers the worker created in that time are not counted, since it keeps them for as long as it lives. Garbage that only the cycle collector can free is collected first and is not counted, the cycles let go of when the ended request's variables were given back included — except with `zend.enable_gc=0` in php.ini, where there is no collector to run and such garbage counts.

No request is in flight at that moment, so none is ended by it, and the recycle is counted under `oxphp_worker_recycles_by_reason_total{reason="scheduled"}`. It does not depend on `WORKER_MAX_MEMORY_MIB`.

What decides is the growth, so anything else that grew the worker's memory in the same stretch counts too, such as a cache filled for the first time.

What it does not catch:

- a leak in a request that ran to its end, which adds up until `WORKER_MAX_MEMORY_MIB` is passed or, without it, until requests start failing against PHP's `memory_limit`;
- a leak in the first stretch in which a worker is busy, which is not judged because what a fresh worker builds for itself in its first requests would otherwise recycle every replacement in turn while timeouts keep coming;
- anything while the server is shutting down;
- a worker that is never without a request in flight, where the check waits for the first such moment;
- what a failed task leaves on a thread of the [async pool](async-promises.md), which is not checked.

### Memory left in use after an out-of-memory error

Up to PHP 8.4.26 / 8.5.11, while the allocator counts more than the limit as in use it refuses nothing, for any request on the worker. PHP-FPM gets that memory back by shutting the request down. A worker shuts no request down, so it hands the memory back and puts the limit back in force as the failing request ends — after its shutdown functions. A request the worker serves while one of them is suspended (in `oxphp_async_await()`, `oxphp_sleep()`/`oxphp_usleep()`, or a `sleep()`, `usleep()` or socket wait taken over by `RUNTIME_HOOKS`) therefore runs with no limit as well.

Where what the worker still holds is more than the limit even then — a shutdown function of that request kept that much, say — the worker is recycled at its next moment with no request in flight, with a warning in the log that names the reason, under `oxphp_worker_recycles_by_reason_total{reason="scheduled"}`. The requests it serves until then run without `memory_limit` in force — as a rule with no limit at all.

From PHP 8.4.27 / 8.5.12 the allocation that takes a request past `memory_limit` is granted and the error is reported just after it, so a request can also leave more than the limit behind in what outlives it — the worker's shared state or a static variable it was filling, say — and the worker is recycled for that the same way. On those releases, while more than the limit is counted as in use, a request that needs memory the worker does not already hold fails with `Allowed memory size … exhausted` instead of running with no limit.

Those releases also have a hard limit, `memory_hard_limit_percent` of `memory_limit` (by default twice the limit, or the limit plus 1 GiB for a limit above 1 GiB). An allocation that would take the worker's memory past it ends the whole server process with exit code 137 (see [Memory limits](../getting-started/docker.md#memory-limits) for the setting that moves it), and a worker that already holds more than `memory_limit` is that much closer to it.

Unlike the [check for what ended requests left](#memory-left-behind-by-ended-requests), this recycle applies from a worker's first request, but not while the server is shutting down. A thread of the [async pool](async-promises.md) hands the memory back as the failing task ends and, where that is not enough, tries again as each later task ends; it is not recycled.

`fatal_error_backtraces=0` leaves the backtrace out, and with it most of what the report takes.

### What happens when a worker is recycled

When a worker is recycled, that worker's loop ends and its replacement re-executes the outer scope of the worker script. Workers are OS threads inside the single OxPHP process rather than separate processes, so nothing the operating system sees restarts and `getmypid()` returns the same value in every worker, before and after. Whether a replacement arrives at once depends on the pool: a static pool (`PHP_WORKERS=N`) starts it as soon as the old worker's thread has ended, so the replacement is one-for-one, while a dynamic pool (`PHP_WORKERS=MIN:MAX`) refills only to `MIN` — a worker recycled above the minimum leaves the pool one smaller until ordinary scale-up grows it again. For memory-based and scheduled exit, the current request completes normally before the worker exits. For error-based recycling, the worker exits after the failed request, and its replacement waits for the pool's next scan, up to half a second later, as for a worker that died: a worker that fails every request, or a bootstrap that fails every time, is not restarted as fast as it fails. Once the server has begun its graceful shutdown, a worker that ends is replaced only when no other worker is left, and then by one, and a dynamic pool no longer scales up.

Requests go to the idle worker that finished last, not to each worker in turn, so in a pool larger than its load a few workers serve most requests. Their request counts and memory therefore grow apart, and a per-worker limit — `WORKER_MAX_MEMORY_MIB`, or a request count your script passes to `scheduleExit()` — comes due for one worker at a time rather than for the whole pool at once, which would leave nobody serving while the replacements boot. Per-worker metrics are uneven for the same reason.

A memory-based or scheduled recycle is logged at `INFO`: the worker writes `Worker mode thread recycled` with `reason` set to the label `oxphp_worker_recycles_by_reason_total` counts it under — `max_memory`, together with `memory_bytes` (the usage that passed the limit) and `max_memory_bytes` (the limit), or `scheduled`, which covers `Worker::scheduleExit()` and the recycles the worker schedules for itself — and the pool follows with `Recycled workers detected`. A worker recycled after consecutive errors is logged at `WARN` as `Worker mode thread retired after consecutive request failures`, and the pool reports it, like any worker thread that ends without choosing to, as `Dead workers detected, respawning`. So at `LOG_LEVEL=warn` a recycle on `WORKER_MAX_MEMORY_MIB` or on `Worker::scheduleExit()` leaves no line of its own: a worker that recycles on memory often is a leak worth chasing, and the place to see that is the rate of `oxphp_worker_recycles_by_reason_total{reason="max_memory"}`.

Retirement is not recycling and is not counted as such. A dynamic pool retiring an idle worker (see [Dynamic Pool](../architecture/overview.md#dynamic-pool)) also ends that worker's loop and also runs the code after `oxphp_worker()`, but it is scaling down rather than replacing: nothing is spawned to replace it, neither `oxphp_worker_recycles_total` nor `oxphp_worker_recycles_by_reason_total` moves, and it is `oxphp_workers_retired_total` that counts it instead. Application teardown placed after `oxphp_worker()` therefore runs on a healthy, serving pool as well — see [`oxphp_worker()`](../php/functions.md#oxphp_worker).

Other requests the same worker was serving concurrently — suspended in `oxphp_async_await()`, `oxphp_sleep()`/`oxphp_usleep()`, or a `sleep()`, `usleep()` or socket wait taken over by `RUNTIME_HOOKS` — do not get to finish: each is cancelled where it is suspended and answered with `503 Service Unavailable` and a `Retry-After`, after running its own shutdown functions. Recycling is therefore visible to clients whose requests happen to be in flight, which is worth knowing when choosing `WORKER_MAX_MEMORY_MIB` or calling `scheduleExit()` on a worker that serves concurrent requests. A full server shutdown is different: there, in-flight requests get the drain window to finish normally.

## See Also

- [Worker Mode](worker-mode.md) — how workers boot, serve requests and are configured
- [Worker State Between Requests](worker-state.md) — what a worker resets after each request and what it keeps
- [`Worker::scheduleExit()`](../php/worker-class.md#scheduleexit) — recycling a worker on demand
- [Prometheus Metrics](../operations/metrics.md#worker-mode-metrics) — `oxphp_worker_recycles_total` and the per-worker gauges
