---
title: Fiber Multiplexing
description: Handle hundreds of concurrent requests on a single PHP worker thread using cooperative multitasking with fibers.
---

# Fiber Multiplexing

OxPHP uses PHP Fibers to handle multiple HTTP requests concurrently on a single worker thread. When a request calls `oxphp_sleep()` or `oxphp_async_await()` (when the async pool is enabled), it suspends and the worker thread immediately picks up the next request. This allows one worker to manage hundreds of in-flight requests without additional threads. A few contexts are excepted, and are listed under [Suspension Points](#suspension-points). With runtime hooks on, a worker also [runs its first request alone](runtime-hooks-shared-state.md#hooked-waits-and-shared-application-state) for a bounded time.

## How It Works

1. A request arrives and the scheduler assigns it to a fiber — a lightweight execution context with its own stack and PHP state
2. The fiber runs the `oxphp_worker()` handler. If the handler completes without suspending, the response is sent and the fiber is recycled — zero overhead compared to a single-request worker
3. If the handler calls a suspending function (`oxphp_sleep()`, `oxphp_usleep()`, `oxphp_async_await()`), the fiber yields back to the scheduler
4. The scheduler picks up new incoming requests (creating new fibers) and resumes suspended fibers whose wait conditions are met (timer expired, async result ready)
5. Each fiber's PHP state is saved on suspension and restored on resumption, so a resuming fiber finds its own rather than whatever ran in the window. That state includes:

   - `$_GET`, `$_POST`, `$_COOKIE`, `$_SERVER`, `$_FILES`, `$_REQUEST`, the input `filter_input()` reads and the body `php://input` reads;
   - the response code, the response headers, the callback `header_register_callback()` set and whether PHP still adds a `Content-Type` of its own;
   - output buffers, where output started (`headers_sent($file, $line)`), the `ob_implicit_flush()` setting and whether output has gone out;
   - the VM stack;
   - the last error `error_get_last()` reports, with its `trace` on PHP 8.5 and later;
   - the mode a call such as `new PDO()` or `new SplFileObject()` runs its open in, in which PHP turns a warning the open raises into the call's exception instead of handing it to the error handler;
   - the request's shutdown functions and its `declare(ticks)` functions;
   - `connection_status()`;
   - what `http_get_last_response_headers()` reports;
   - the string `strtok()` continues;
   - the coding zlib chose from the client's `Accept-Encoding` for `ob_gzhandler` and zlib's compression, and the stream `ob_gzhandler()` called as a function compresses into;
   - the classes autoloaders are loading;
   - the ini directives the request changed, except those that stay on the worker while their request is paused (see [Worker State Between Requests](worker-state.md#what-gets-reset-between-requests)).

   The state of a `serialize()` or `unserialize()` call in progress, and the comparison callback of a `usort()` or similar call in progress, are kept per fiber rather than per request, a userland `Fiber` included — unless other extensions have used up the handles the engine reserves for extensions, in which case they are shared as in PHP.

   Other state is, as a rule, not parked: while two requests overlap on a thread, they share it. That includes everything the application keeps for the life of the worker, such as its container and singletons, and with runtime hooks on, an overlap can begin at any hooked wait inside framework code; [Hooked waits and shared application state](runtime-hooks-shared-state.md#hooked-waits-and-shared-application-state) covers what that means for an application.

   The error handler `set_error_handler()` installs is not on that list: it is worker state, as it is in PHP. PHP takes it off the thread while a call of it runs, so that an error the handler raises is not handed back to it; while a request is paused inside such a call, OxPHP puts it back for the requests the worker runs meanwhile, and takes it off again when the paused request resumes. A handler one of them installs in that window is the one that stays once the paused call returns. To have the handler to put back, OxPHP holds a reference of its own to each handler a request calls, until the request next calls `set_error_handler()` or `restore_error_handler()` after that call has returned, or ends. So a handler those functions replace or remove is released when PHP releases it, but one that PHP lets go of on its own — a handler whose call returned after installing another — is released, with everything it holds, only at the next of those calls or at the end of the request. The handler is not put back while the pause is in a destructor that runs as the handler returns, in a handler PHP reaches through `__call()` or `__callStatic()` that names its class under another name than the class's own, such as an alias or `self`, or that PHP calls on `$this` because the error was raised in a method of an object of that class — and possibly in one whose `__call()` or `__callStatic()` has changed its own `$name` or `$arguments` — in code PHP runs on its own — a destructor, a magic method, a stream wrapper's method — straight from the place in a handler where one of its errors went to a handler it had installed, or in a request that has been inside more than eight calls at once, each made inside the one before it. In each of these OxPHP cannot tell which handler the paused call will leave standing, and lends none rather than one the request has since replaced. The same goes for an `oxphp_async()` task and the other tasks on its thread.

   The session is not on that list, but it is not shared either: `$_SESSION`, the session id and the open session behind them are one set per worker thread in PHP, so OxPHP takes them off the thread when their request suspends and puts them back when it resumes, open or closed, together with the save handler and serializer an open one was opened with. It also keeps one session open per worker at a time: while a request is paused with its session open, the scheduler admits no new request, and `session_start()` in a request it is already running waits until that session is closed. See [Worker State Between Requests](worker-state.md#a-worker-has-one-session-open-at-a-time).

   `$_ENV` goes further — it is worker state rather than request state by design, so a write one request makes there is read by every other request that worker serves, overlapping or not — see [Superglobals](../php/superglobals.md#_env)

```text
Worker Thread
  │
  ├─ Fiber A: handling /api/users ──── oxphp_sleep(0.5) ──── [suspended] ──── [resumed] ──── response
  │
  ├─ Fiber B: handling /api/orders ──── oxphp_async_await($p) ──── [suspended] ──── [resumed] ──── response
  │
  └─ Fiber C: handling /health ──── response (no suspension, zero overhead)
```

## Configuration

Fiber multiplexing activates automatically when worker mode is enabled. There are no additional environment variables.

| Variable | Default | Description |
|----------|---------|-------------|
| `WORKER_MODE_ENABLED` | `false` | Set to `true` and point `ENTRY_FILE` at a `.php` bootstrap to enable worker mode and fiber multiplexing |
| `PHP_WORKERS` | CPU × 2 (min 1, max 32) | Number of worker threads. Each thread runs its own independent scheduler with up to 256 concurrent fibers |

The maximum number of concurrent fibers per worker thread is 256. With 4 worker threads, OxPHP can handle up to 1,024 in-flight requests simultaneously.

## Suspension Points

These functions suspend the current fiber and let other requests run on the same thread:

| Function | What happens |
|----------|-------------|
| `oxphp_sleep(float $seconds)` | Suspends the fiber for the given duration. Other fibers continue running — except in the contexts the note below lists, where the call waits on the worker thread instead |
| `oxphp_usleep(int $microseconds)` | Same as `oxphp_sleep()` with microsecond granularity (minimum 1 ms) |
| `oxphp_async_await(int $promise_id)` | Suspends the fiber until the async task completes on the background thread pool. Subject to the same contexts as `oxphp_sleep()` above, where it waits on the worker thread instead |
| `oxphp_stream_flush()` | Sends a chunk to the client and returns, without suspending. Only when the client reads more slowly than the script writes and the stream's 1 MiB buffer is full does it suspend the fiber until the client takes a chunk — except in the same contexts as `oxphp_sleep()` and the few more [Server-Sent Events](sse.md#how-it-works) lists, where it waits on the worker thread instead. `flush()` in a streaming response waits the same way. Use with `oxphp_sleep()` in SSE loops |

These functions do **not** suspend the fiber:

| Function | Behavior |
|----------|----------|
| `oxphp_finish_request()` | Sends the complete response and continues PHP execution. Does not yield. In a streaming response it ends the stream, handing the output not sent yet to the server as the last chunk without waiting for room in the stream's buffer — though under `ob_implicit_flush()` the flushes its output buffers make as it closes them wait as `oxphp_stream_flush()` does |

> **Note:** PHP's built-in `sleep()` and `usleep()` block the entire worker thread by default. Either use `oxphp_sleep()` / `oxphp_usleep()`, or set `RUNTIME_HOOKS=sleep` to make the native builtins suspend the fiber as well — useful when third-party code calls `sleep()` directly. The `oxphp_*` pair and the hooked builtins alike suspend only where a fiber switch is possible; where it is not, they wait on the worker thread instead, and the hooked builtins hand the call to the native `sleep()`/`usleep()` there, so the wait is the builtin's and so is what `sleep()` gives back when a signal cuts it short. That covers a `declare(ticks)` handler, pcntl's signal dispatch, a request's input build, a `FILTER_CALLBACK` from `filter_input_array()`, `array_multisort()` while it compares, and the destructors run after a request comes apart — an open list, carried in full under [Runtime Hooks](runtime-hooks.md#where-hooks-do-not-suspend). A fiber the application starts itself, by `new Fiber` or through a scheduler it drives, is a separate case: OxPHP cannot resume a context it does not own, so a sleep inside one holds a worker thread, and that share of the load has to be sized as if the hook were off. To confirm the server picked the setting up, read `runtime_hooks` from `oxphp_server_info()` or from the internal server's `/config`; an unrecognised environment variable is not an error anywhere. See [Runtime Hooks](runtime-hooks.md#checking-that-hooks-are-active).

Requests that overlap at these points share the worker's container, singletons, static properties and connections. For what that does to a framework that keeps the current request there, and to a transaction on a shared connection, see [Overlapping Requests and Framework State](overlapping-requests.md).

## PHP Examples

### Basic Concurrent Handling

Requests that don't suspend run at full speed with zero fiber overhead:

```php
<?php
oxphp_worker(function () {
    $path = parse_url($_SERVER['REQUEST_URI'], PHP_URL_PATH);

    if ($path === '/health') {
        echo json_encode(['status' => 'ok']);
        return; // No suspension — runs at full speed
    }

    if ($path === '/slow') {
        oxphp_sleep(2.0); // Yields for 2 seconds — other requests run
        echo "Done after 2s delay";
        return;
    }

    echo "Hello";
});
```

### Non-Blocking API Calls

Combine `oxphp_async()` with `oxphp_async_await()` to make external API calls without blocking the worker:

```php
<?php
oxphp_worker(function () {
    // Dispatch two API calls to the async thread pool
    $p1 = oxphp_async(fn() => file_get_contents('https://api.example.com/users'));
    $p2 = oxphp_async(fn() => file_get_contents('https://api.example.com/orders'));

    // Await both — the fiber suspends, other requests run on this thread
    $users  = oxphp_async_await($p1);
    $orders = oxphp_async_await($p2);

    header('Content-Type: application/json');
    echo json_encode(['users' => json_decode($users), 'orders' => json_decode($orders)]);
});
```

### SSE with Cooperative Sleep

Interleave Server-Sent Events with other requests using `oxphp_stream_flush()` and `oxphp_sleep()`. The time a request spends suspended counts towards its `max_execution_time`, so a stream switches its limit off; in worker mode that is the limit of its own request only (see [Request Deadlines](worker-mode.md#request-deadlines)):

```php
<?php
oxphp_worker(function () {
    header('Content-Type: text/event-stream');
    header('Cache-Control: no-cache');

    // A stream outlives max_execution_time, which is 30 s unless the PHP configuration sets another value
    set_time_limit(0);

    for ($i = 0; $i < 30; $i++) {
        echo "data: " . json_encode(['count' => $i, 'time' => time()]) . "\n\n";
        oxphp_stream_flush(); // Send chunk now (suspends only while the buffer is full)
        oxphp_sleep(1.0);     // Yield for 1 second (other requests run)
    }
});
```

## Blocking I/O

Fiber multiplexing is **cooperative, not preemptive**. A fiber that calls a blocking function freezes the entire worker thread — no other fibers on that thread can make progress.

### Functions That Block the Worker

- `file_get_contents()`, `fopen()`, `fread()`
- `curl_exec()`, `curl_multi_select()` (or enable `RUNTIME_HOOKS=curl`)
- PDO queries, `mysqli_query()`
- PHP's `sleep()`, `usleep()` (use `oxphp_sleep()` instead, or enable `RUNTIME_HOOKS=sleep` — within the limits given under [Suspension Points](#suspension-points))
- DNS resolution (`gethostbyname()`)
- Any synchronous network or disk I/O

Socket **reads** and **`stream_select()`** are the exception once `RUNTIME_HOOKS=streams` is enabled: both suspend the fiber instead of the thread, which covers clients that block on a PHP stream read (mysqlnd, phpredis, the HTTP stream wrappers) as well as loops waiting on several sockets at once. Writes, `socket_select()`, ext/curl, connecting and DNS resolution still block under `streams` alone; the `net` category also suspends connecting (persistent connects excepted), TLS handshakes and reads, reads on `unix://`, `udp://` and `udg://` sockets, socket pairs and the streams exported from sockets that are not TCP, and writes that wait for room, while `socket_select()` and DNS resolution still block. The `curl` category suspends the waits of a cURL transfer, in `curl_exec()` and `curl_multi_select()`. Whether the categories were installed at all is reported as `runtime_hooks` by `oxphp_server_info()` and by `/config`. See [Runtime Hooks](runtime-hooks.md#checking-that-hooks-are-active).

### How to Avoid Blocking

Wrap blocking operations in `oxphp_async()` to run them on the async thread pool:

```php
<?php
// WRONG — blocks the entire worker thread
$html = file_get_contents('https://example.com');

// CORRECT — runs on async pool, fiber yields
$promise = oxphp_async(fn() => file_get_contents('https://example.com'));
$html = oxphp_async_await($promise);
```

For database queries:

```php
<?php
$db = new PDO('mysql:host=db;dbname=app', 'root', 'secret');

// WRONG — blocks the worker
$users = $db->query('SELECT * FROM users WHERE active = 1')->fetchAll();

// CORRECT — query runs on async thread, fiber yields
$promise = oxphp_async(function () {
    $db = new PDO('mysql:host=db;dbname=app', 'root', 'secret');
    return $db->query('SELECT * FROM users WHERE active = 1')->fetchAll();
});
$users = oxphp_async_await($promise);
```

> **Note:** Database connections cannot be passed to `oxphp_async()` because objects are not serializable across threads. Create the connection inside the async closure, or use the direct query in the fiber if the query is fast enough that blocking is acceptable.

> **Important:** `oxphp_async()` requires `ASYNC_WORKERS > 0`. When the async pool is disabled (the default), calling `oxphp_async()` throws `OxPHP\Async\AsyncException`.

## How Fibers Are Recycled

Fiber C stacks are allocated once and reused across requests. When a fiber finishes handling a request, it is not destroyed — it suspends back to the scheduler and is added to a free list. The next request reuses the existing C stack, avoiding expensive memory allocation.

PHP VM stacks (used for function call frames) are kept the same way: each fiber's is allocated when the fiber first starts and reused by every request it serves. A request whose call chain outgrows it gets further pages, which are given back when those calls end.

## Docker Example

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    environment:
      - DOCUMENT_ROOT=/var/www/html/public
      - WORKER_MODE_ENABLED=true
      - ENTRY_FILE=worker.php
      - PHP_WORKERS=4
      - ASYNC_WORKERS=8
```

With this configuration, each of the 4 worker threads can handle up to 256 concurrent fibers, and blocking I/O is offloaded to 8 async worker threads.

## Troubleshooting

### Requests become slow when one request does heavy I/O

A fiber is calling a blocking function (database query, HTTP request, file read) without `oxphp_async()`. This blocks the entire worker thread.

**Fix:** Wrap blocking calls in `oxphp_async()`:

```php
<?php
$promise = oxphp_async(fn() => file_get_contents($url));
$result = oxphp_async_await($promise);
```

### "Async pool is disabled. Set ASYNC_WORKERS > 0 to enable."

The async pool is not configured. When `ASYNC_WORKERS=0` (the default), all async functions throw `OxPHP\Async\AsyncException`.

**Fix:** Set `ASYNC_WORKERS` to a positive value:

```bash
ASYNC_WORKERS=8
```

### "Failed to dispatch async task" when using oxphp_async()

The async pool is running but at capacity.

**Fix:** Increase `ASYNC_WORKERS` or `ASYNC_QUEUE_CAPACITY`:

```bash
ASYNC_WORKERS=8
ASYNC_QUEUE_CAPACITY=512
```

### oxphp_sleep() not yielding to other requests

Fiber multiplexing only works in worker mode. In traditional mode, `oxphp_sleep()` falls back to a blocking `usleep()`.

**Fix:** Enable worker mode by setting `WORKER_MODE_ENABLED=true`.

With worker mode already on, the call is somewhere a fiber switch is refused or OxPHP does not own the context, as listed under [Suspension Points](#suspension-points). A fiber the application started itself — by `new Fiber`, or through a scheduler it drives inside the request — is the common way to land there, and no setting changes it. With `RUNTIME_HOOKS` on, other requests may also be held back behind a worker's [first request](runtime-hooks-shared-state.md#hooked-waits-and-shared-application-state) for up to 250 ms after it first waits.

### High memory usage with many concurrent requests

Each fiber runs on a C stack of its own, sized by PHP's `fiber.stack_size` ini setting as it stands when the worker starts serving — from `php.ini`, or as the entry script set it before calling `oxphp_worker()`; 2 MiB on 64-bit platforms when the setting is left unset — plus a PHP VM stack of its own. An `ini_set('fiber.stack_size', …)` inside a request does not resize them; it applies to the `Fiber` objects the application creates itself. At the limit of 256 fibers per worker thread that comes to 512 MiB of C stack per thread, but as address space mapped from the operating system rather than memory in use: a page of a fiber's stack becomes resident only once code running on that fiber reaches it. A worker keeps every fiber it creates, stacks included, until it exits, and reuses them for later requests — so a fiber whose request once recursed deeply keeps those pages for as long as the worker lives.

**Fix:** If no request needs a deeper C stack than the size you pick, lower `fiber.stack_size` in `php.ini` to cap how much of its stack any one fiber can hold:

```ini
fiber.stack_size = 512K
```

That also shrinks the address space, to 128 MiB per worker thread at the fiber limit. Resident memory falls only where a request would have gone deeper than the new size — and that request now fails instead: the call that would go deeper throws `Error: Maximum call stack size of … bytes … reached`.

## Limitations

- **Worker mode only** — fiber multiplexing is not available in traditional mode
- **256 fibers per worker** — hard limit, not configurable at runtime
- **Cooperative only** — CPU-bound code (tight loops, heavy computation) starves other fibers. There is no preemption
- **Blocking I/O blocks the thread** — all blocking calls must be wrapped in `oxphp_async()` for true concurrency
- **No `Fiber` switch inside `array_multisort()`** — starting, suspending or resuming a `Fiber` in the code `array_multisort()` runs as it compares — a `__toString()`, an error handler or a destructor, say — throws `FiberError` wherever OxPHP's extension is loaded (every routing mode, `oxphp run`, and the image's `php` command), where stock PHP lets it through, and a sleep or a wait there holds the thread (in a Worker-mode request or an `oxphp_async()` task, `Shared\Channel::send()` and `recv()` throw instead where they would have to wait — see [Shared Channel](../shared-state/shared-channel.md#fiber-vs-blocking-behaviour)): the sort keeps its comparison functions in one place per thread for the length of the call, and a sort another request or another `Fiber` started on the thread meanwhile could leave it comparing through the wrong ones or none, which crashes stock PHP as well
- **No `Fiber` switch in a `file` stream wrapper that reads a script OPcache caches** — with a wrapper of your own registered over `file`, starting, suspending or resuming a `Fiber` from its `stream_read()` while OPcache compiles and caches the included file throws `FiberError` where the `include` runs in a `Fiber` the application started, in every routing mode, and a sleep or a wait there holds the thread: OPcache counts the functions and classes the file declares meanwhile, and another request's would be counted with them
- **PHP's native `sleep()`/`usleep()` are not fiber-aware** — use `oxphp_sleep()`/`oxphp_usleep()`, or `RUNTIME_HOOKS=sleep`; neither of those suspends where a fiber switch is refused or a userland scheduler owns the context (see [Suspension Points](#suspension-points))

## See Also

- [Worker Mode](worker-mode.md) -- persistent PHP workers and the `oxphp_worker()` API
- [Async Promises](async-promises.md) -- background thread pool for offloading blocking I/O
- [SSE](sse.md) -- real-time streaming combined with fiber-based cooperative sleep
- [PHP Functions](../php/functions.md) -- `oxphp_sleep()`, `oxphp_usleep()`, and other fiber-aware functions
- [Configuration Reference](../operations/configuration.md) -- `WORKER_MODE_ENABLED`, `ENTRY_FILE`, `PHP_WORKERS`, `ASYNC_WORKERS`
