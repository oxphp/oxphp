---
title: OPcache and JIT
description: Configure OPcache and JIT compilation for optimal PHP performance with OxPHP, including preloading and development settings.
---

# OPcache and JIT

OPcache works out of the box with OxPHP. All PHP worker threads share a single OPcache memory segment — scripts are compiled once at first execution and served from the cache by every worker thereafter. No special setup is required to enable this sharing.

## How OPcache Works with OxPHP

OxPHP registers itself as a named SAPI, and OPcache treats it identically to other server SAPIs. The key characteristics are:

- **Shared cache across workers**: all PHP worker threads use the same compiled opcode cache. One worker compiles a file; all workers benefit.
- **No per-request compilation**: after the first request for each script, subsequent requests skip the parse and compile step entirely. In Worker Mode with `file_update_protection` above `0`, a script modified after the worker started is the exception: see [File Times in Worker Mode](#file-times-in-worker-mode).
- `opcache.enable_cli` does not affect the OxPHP server — that setting applies only to SAPIs named `cli` and `phpdbg`. The server registers with the SAPI name `cli-server`, so OPcache is controlled solely via `opcache.enable`. [`oxphp run`](../getting-started/cli.md) registers as `cli`, so a script run that way is cached only with `opcache.enable_cli=1`. The `opcache.enable_cli` setting is useful if you run PHP CLI in the same container (e.g., for migrations or Artisan commands). The official OxPHP image ships PHP CLI alongside the server binary, so you can set `opcache.enable_cli=1` if your CLI scripts benefit from caching.

To enable OPcache, at minimum:

```ini
[opcache]
opcache.enable=1
```

> **Note:** OPcache is already loaded in the official OxPHP Docker image. On PHP 8.5 and 8.6 it is compiled into the PHP binary; on PHP 8.4 it is a shared extension that the PHP base image loads from `conf.d/docker-php-ext-opcache.ini`. Do NOT add `zend_extension=opcache` to your INI file — on 8.4 PHP reports that OPcache is already loaded, and on 8.5 and 8.6 there is no `opcache.so` to load, so either way the line costs a message on every PHP startup. Only the `[opcache]` configuration section is needed.

## Recommended Production Settings

These settings are optimized for production container deployments where PHP files do not change at runtime. Disable timestamp validation and preload compiled files at startup for maximum throughput.

```ini
[opcache]
opcache.enable=1
opcache.memory_consumption=128
opcache.interned_strings_buffer=16
opcache.max_accelerated_files=10000
opcache.validate_timestamps=0
opcache.revalidate_freq=0
opcache.file_update_protection=0
opcache.jit_buffer_size=64M
opcache.jit=tracing
```

| Setting | Recommended Value | Description |
|---------|-------------------|-------------|
| `memory_consumption` | `128` | Shared memory in MB for compiled scripts. Increase if `opcache_get_status()` shows low free memory. |
| `interned_strings_buffer` | `16` | Memory in MB for interned strings shared across all workers. |
| `max_accelerated_files` | `10000` | Maximum number of cached scripts. Set this higher than your total `.php` file count. |
| `validate_timestamps` | `0` | When `0`, OPcache never checks the filesystem for changes. Restart the container to pick up code changes. `opcache_reset()` picks them up too, at the cost described in [OPcache Restarts](#opcache-restarts). |
| `revalidate_freq` | `0` | Seconds between filesystem checks. Has no effect when `validate_timestamps=0`. In Worker Mode, see [File Times in Worker Mode](#file-times-in-worker-mode). |
| `file_update_protection` | `0` | Seconds after file modification before the file is eligible for caching. Set to `0` to cache immediately at startup. In Worker Mode, see [File Times in Worker Mode](#file-times-in-worker-mode). |

### File Checks Answered From the Cache

With `opcache.enable_file_override=1`, `file_exists()`, `is_file()` and `is_readable()` on a script OPcache already holds answer from the cache, without asking the filesystem; for any other path they work as usual. A framework's autoloader probes for class files exactly this way. On a Yii3 page in classic mode it removed 239 of the 366 system calls per request and cut the CPU per request from 2.1 to 1.67 ms (measured under Docker Desktop, where file checks on a bind-mounted directory cost more than on a local disk).

The OxPHP production image sets it in its `php.ini`. The price is that these three functions answer `true` for what OPcache holds, where PHP would look at the file:

- A cached script that is deleted still exists for them until OPcache next checks it — up to `revalidate_freq` seconds with `validate_timestamps=1` (in Worker Mode, see [File Times in Worker Mode](#file-times-in-worker-mode) for when that is), and until a restart or `opcache_reset()` with `validate_timestamps=0`.
- A cached script whose read permission is taken away stays readable for `is_readable()` as long as OPcache keeps it, whatever `validate_timestamps` says: OPcache compares only the modification time, and `chmod` leaves it as it was.
- A relative name that a script included through `include_path` exists for them in that script too, while PHP's own functions look for a relative name in the current directory only.

Set `opcache.enable_file_override=0` under `conf.d` where code relies on any of these answers.

## Development Settings

For development, enable timestamp validation so code changes take effect without restarting the container. Disable JIT to get clearer stack traces during debugging.

```ini
[opcache]
opcache.enable=1
opcache.memory_consumption=128
opcache.interned_strings_buffer=16
opcache.max_accelerated_files=10000
opcache.validate_timestamps=1
opcache.revalidate_freq=0
opcache.jit_buffer_size=0
opcache.jit=disable
```

With `validate_timestamps=1` and `revalidate_freq=0`, OPcache checks a file's modification time each time the file is included. This adds a small per-request overhead but lets you edit PHP files and see changes on the next request.

**This is the recommended development-mode reload strategy for OxPHP.** OPcache performs the check inline on every include, so code edits are picked up at the next request with no container restart and no external file-watcher daemon. In Traditional, Framework and SPA modes, `revalidate_freq=2` checks a file at most every two seconds instead, which saves file checks when your `DOCUMENT_ROOT` is on a slow bind mount (Docker on macOS/Windows). In Worker Mode keep `revalidate_freq` at `0` (see [File Times in Worker Mode](#file-times-in-worker-mode)), and expect an edit on the next request only in a file each request includes again: a worker keeps [the classes it has loaded](#what-is-not-reloaded-by-validate_timestamps).

Leave `file_update_protection` at PHP's default of `2` for development, in every mode. OPcache compares modification times in whole seconds, so with `0` a file saved twice within one second, with a request in between, keeps running its first version until it is saved again.

### File Times in Worker Mode

OPcache reads the time once per PHP request, as the request starts, and compares file modification times with it. In Traditional, Framework and SPA modes every HTTP request starts a PHP request of its own, so that clock is current. A worker starts its PHP request once and serves every HTTP request inside it, so for OPcache a worker's clock stands at the moment the worker started. Two settings compare against it:

- **`revalidate_freq` above `0`** (PHP's default is `2`), with `validate_timestamps=1`. Checking a script, or caching it, puts its next check `revalidate_freq` seconds past the clock of the thread that did it. Only a thread whose clock is past that point checks the script, so a running worker checks a script for changes at most once, and never one it cached itself. An edit shows once a worker that started more than `revalidate_freq` seconds after the one that last checked or cached the script includes it: that worker drops the old version from the shared cache, and every worker runs the new one from then on. On a pool whose workers all started together, that takes a worker being replaced. Set `revalidate_freq=0` for OPcache to check on every include, or `validate_timestamps=0` when files do not change.
- **`file_update_protection` above `0`** (PHP's default is `2`). OPcache does not cache a script modified less than that many seconds before its clock — for a worker, a script modified after the worker started, such as a template a framework compiles at run time. The worker compiles it again on every include until a worker started later caches it, and its code is in the memory of the request that compiled it, which limits what [`oxphp_async()`](../features/async-promises.md#limitations) and [`Shared\Pool`](../shared-state/shared-pool.md#callbacks-whose-code-is-outside-opcaches-shared-memory) can do with it. Set `file_update_protection=0` to have such scripts cached. The setting is OPcache's guard against caching a file it reads while the file is still being written, and against missing a second change made within the same second. Without it, have the application write the PHP files it generates under another name, rename them into place and then call `opcache_invalidate($file, true)`.

The threads that run `oxphp_async()` tasks start their PHP request once too, in every mode. In Traditional, Framework and SPA modes that matters only for a script no HTTP request includes: a task finds a script that a request has cached.

In Worker Mode the server logs a warning at startup for each of these two settings that is in effect. With the development settings above, the one about `file_update_protection` is expected: a script you edit is compiled on every include, which is also why its edits always show.

### What is NOT reloaded by `validate_timestamps`

A few classes of changes still require a container restart (or worker recycle) even with `validate_timestamps=1`:

- **Preloaded files** (`opcache.preload`) are linked into the server at startup and are never revalidated. Edit a preloaded file — restart the container.
- **Worker Mode bootstrap state** — in [Worker Mode](../features/worker-mode.md), the autoloader, DI container, and any objects built in the outer scope live in worker memory. OPcache will recompile changed class files, but the worker will not re-run its bootstrap. For dev worker loops, call [`Worker::scheduleExit()`](worker-class.md#scheduleexit) at the end of each request (e.g. behind an `OXPHP_DEV` env flag) to recycle the worker, which re-executes the outer scope and picks up all changes.
- **Classes, functions and `require_once` files a worker has loaded** — in Worker Mode they stay as they were loaded for the life of the worker, whether the outer scope or a request loaded them. An edit to a controller or a service the autoloader has loaded shows once the worker is replaced; an edit to a file the handler includes on every request, such as a template, shows on the next one.
- **Framework-level caches** — compiled Symfony container, Laravel route/config/view cache, Composer optimized classmap. These are `.php` files OPcache revalidates, but the values inside them reference stale class paths or container IDs. Run the framework's `cache:clear` command; OPcache alone is not enough.
- **Non-PHP files** — `.env`, `composer.json`, YAML/JSON config, template files compiled outside OPcache. OPcache tracks only files it compiled; everything else needs a restart.

## JIT Compilation

OPcache's JIT compiler translates PHP opcodes into native machine code at runtime. Use `tracing` mode for the best optimization:

```ini
opcache.jit=tracing
opcache.jit_buffer_size=64M
```

JIT provides the most benefit for CPU-bound PHP code — math-heavy loops, string processing, image manipulation, and template rendering. For I/O-bound applications that spend most of their time waiting on database queries or external API calls, the improvement is minimal.

To disable JIT:

```ini
opcache.jit=disable
opcache.jit_buffer_size=0
```

## Preloading

OPcache preloading compiles and caches PHP files at server startup, before any requests are handled. This eliminates first-request compilation cost entirely and makes classes and functions available globally without any `require` or autoload overhead.

Configure preloading in your INI file:

```ini
opcache.preload=/var/www/html/preload.php
opcache.preload_user=www-data
```

Where the kernel refuses the server's own switch to `www-data`, as in a container started as root with `cap_drop: ALL`, the server stays root, PHP is refused the same switch for preloading, and the server does not start. Set `opcache.preload_user=root` there, or see [When the drop is refused](../getting-started/docker.md#when-the-drop-is-refused) for how to keep the drop.

Create a `preload.php` script that loads your most frequently used classes:

```php
<?php
// preload.php — runs once at server startup

require __DIR__ . '/vendor/autoload.php';

// The autoloader loads each class together with its parent class, interfaces
// and traits, which PHP needs in order to preload it
$classes = [
    Symfony\Component\HttpKernel\HttpKernel::class,
    App\Controller\ApiController::class,
    App\Service\UserService::class,
];
foreach ($classes as $class) {
    class_exists($class);
}
```

PHP preloads a class only when its parent class, interfaces and traits are built in or preloaded as well. `opcache_compile_file()` compiles a file without running it and loads nothing the file depends on, so use it for files that declare functions, or once everything their classes need is loaded. A class left out is named at startup in a `Can't preload unlinked class` warning. One that is declared inside a condition or a function and has a parent class, interfaces or traits is left out by `opcache_compile_file()` whatever else is loaded, and without a warning. A class left out still works when your code loads its file, but every request that does links it again, and any class that extends, implements or uses it too, where OPcache keeps the linked form of other classes. A `Shared\Pool` callback that reaches such a class through `self` or `static` is refused on other threads, see [Enums and other classes linked in request memory](../shared-state/shared-pool.md#enums-and-other-classes-linked-in-request-memory).

> **Note:** Preloaded classes and functions are permanently available to all requests. They cannot be changed without restarting the server.

> **Worker Mode and preloading:** If you use [Worker Mode](../features/worker-mode.md), your application is already initialized once — the autoloader, configuration, and database connections persist between requests. OPcache preloading complements this by eliminating opcode compilation overhead, but it does not replace application initialization. The two mechanisms work independently and can be used together.

## Applying the PHP Configuration

OxPHP reads PHP configuration from the standard `conf.d` directory. Use a Docker volume or a `COPY` instruction to supply your custom INI file.

**Docker run:**

```bash
docker run -p 80:80 \
  -v ./custom.ini:/usr/local/etc/php/conf.d/custom.ini:ro \
  ghcr.io/oxphp/oxphp:0.18.0
```

**Dockerfile:**

```dockerfile
FROM ghcr.io/oxphp/oxphp:0.18.0

COPY custom.ini /usr/local/etc/php/conf.d/custom.ini
COPY --chown=www-data:www-data . /var/www/html
```

**Docker Compose:**

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    volumes:
      - ./custom.ini:/usr/local/etc/php/conf.d/custom.ini:ro
      - ./src:/var/www/html
```

## Monitoring Cache Status

Inspect the live OPcache status from PHP to verify it is working:

```php
<?php
$status = opcache_get_status();

echo "Cached scripts: " . $status['opcache_statistics']['num_cached_scripts'] . "\n";
echo "Cache hits: "     . $status['opcache_statistics']['hits'] . "\n";
echo "Cache misses: "   . $status['opcache_statistics']['misses'] . "\n";
echo "Free memory: "    . $status['memory_usage']['free_memory'] . " bytes\n";
```

If `free_memory` is consistently low, increase `opcache.memory_consumption`.

## OPcache Restarts

OPcache restarts its shared memory — drops every cached script and starts over — when `opcache_reset()` is called, and when its memory (`opcache.memory_consumption`) or its table of scripts (`opcache.max_accelerated_files`) is full while at least `opcache.max_wasted_percentage` of the memory (5 % by default) is taken by scripts it has discarded, such as files that changed after it cached them. A restart must not run while code from that memory is still running. Under PHP-FPM, OPcache waits until no other process is still running a request that has used the cache. All of OxPHP's PHP threads are one process: OPcache counts its threads that run a request started with the cache, but not code one thread hands another, such as an `oxphp_async()` task or a `Shared\Pool` callback, and a worker's request lasts as long as the worker. So on Linux OxPHP holds the restart itself, through the lock file OPcache creates: a `memfd` named `opcache_lock`, or a `.ZendSem.` file in `opcache.lockfile_path`. Where `memfd_create` is unavailable, as under a seccomp profile that denies it, OPcache can fall back to an unnamed file this server does not recognise; OxPHP then logs `OPcache restarts not coordinated` at `warn` when it starts, and holds no restart: a worker or pool thread that started with the cache keeps the restart waiting until it is replaced for another reason, and a restart can run under a task or a `Shared\Pool` callback that runs code from the cache on a thread that started without it. Where OxPHP holds it:

- Requests that start after OPcache has scheduled the restart run without the cache, as under PHP-FPM: they compile what they include, or load it from `opcache.file_cache` when that is set, and do not wait. Such a request runs without the cache to its end, even once the restart has run, and from then on holds the next restart: with `opcache.file_cache`, a script it includes after the restart that the file cache already holds is loaded from there into the cache's new memory.
- The restart runs in the startup of the first request to start once nothing that can run code from the cache is left. Each of these holds it until it ends: a request that started with the cache, an [`oxphp_async()`](../features/async-promises.md) task whose closure came from the cache, a pool thread that has run such a task, a worker or pool thread that has called the factory or destroy callback of a `Shared\Pool` another thread created, and a request that started while an earlier restart waited. The restart keeps what `opcache.preload` loaded, so a task whose closure it loaded holds nothing, unless the task runs in a class it did not load. A `Shared\Pool` callback whose code it loaded does not make the thread that runs it hold the restart either, unless the callback runs in or is called on a class that OPcache keeps in its shared memory and `opcache.preload` did not load: a method a cached class takes from a preloaded trait, say, or `[Child::class, 'make']` where only the parent that declares `make()` was preloaded. Requests that start after it use the cache again.
- In [Worker Mode](../features/worker-mode.md), a worker keeps the PHP request it opened at boot until it exits, so a worker that booted with the cache holds the restart and is retired at its next moment with no request in flight. A worker that booted while the restart waited runs without the cache, and is retired at such a moment once the restart has run, or once nothing else holds it, so that its replacement runs the restart. Each replacement runs the worker script's bootstrap again: a restart costs up to two rounds of worker replacement, plus one each time a worker that booted while the restart waited calls such a `Shared\Pool` callback, one that holds the restart as above, before the restart has run. Workers are retired one at a time, so that the others serve while a replacement boots: the next goes once the replacement of the last is ready to take requests, or 5 seconds after the last went, whichever comes first. A replacement that is due for replacement itself by the time it is ready does not count, since it would leave at once. One that holds the restart only because it called such a callback is not due while a request that holds the restart for code it loaded itself is still open, a worker that booted with the cache for one: the restart waits for that one anyway, and another replacement would only call the callback again. The 5 seconds are there because a dynamic pool above its minimum size does not replace the worker. With a bootstrap longer than that, replacements boot side by side, and with `PHP_WORKERS=2` the pool can be left without a worker ready for as long as the bootstrap outlasts those 5 seconds. Until its turn, a worker due for replacement serves on. A round of replacement therefore takes the workers' boots one after another, and the restart waits for the first round: about the number of workers times the time one takes to boot, or times 5 seconds when that is longer. Where the workers call such a callback as they boot, from a pool they share by name for instance, the replacements that called it are replaced too before the restart runs, which can take as long again. With many workers that can outlast `opcache.force_restart_timeout`: 64 workers that boot in 3 seconds take over 3 minutes, and the server logs the warning below while workers still wait for their turn. Every worker that boots meanwhile runs without the cache. Workers are not retired during a graceful shutdown.
- The threads of the `oxphp_async()` pool are replaced at a moment they run no task too, but not in turn: a pool thread starts its own replacement as it leaves, and the replacement has no bootstrap to run. A thread that started while the restart waited and, before the restart has run, runs a task that holds the restart as above holds it too, and is replaced again. A replacement that cannot start — the system refuses a new thread, or the new thread's PHP request fails to start — is tried again after 100 ms, then after twice as long each time up to 5 seconds, until it starts or the server stops; the pool has a thread fewer meanwhile, and with `ASYNC_WORKERS=1` tasks stay on the queue.
- A worker or pool thread that a steady load leaves no such moment stops taking new requests or tasks to reach one, for at most 5 seconds, and does not try again for that restart if what it runs outlasts them. Threads of a kind do this in turn while the others carry the load: the next starts when a new thread of that kind is ready, or once the wait of the last one has run out without it going, or 5 seconds after it went. A thread that started while the restart waited and holds it because it ran a task or a `Shared\Pool` callback from the cache does this only after 5 seconds without another, since while they keep coming its replacement would hold the restart again. With `PHP_WORKERS=1` or `ASYNC_WORKERS=1` nothing else takes the work meanwhile, which can come twice per restart and lasts until the replacement has started: requests wait and are refused once `QUEUE_WAIT_TIMEOUT_MS` has passed, and tasks stay on the queue, where a task dispatched while it is full is refused as usual.

A holder that does not end — a Server-Sent Events stream or a long poll that started with the cache, a task in an endless loop that holds it — keeps the restart waiting for as long as it runs. So does a request or task on a worker or pool thread that lasts longer than those 5 seconds: the thread goes back to taking work and is replaced at its next moment with nothing in flight, which a steady load may not leave it. With `ASYNC_WORKERS=1` that includes a task waiting for another task, which cannot start while the thread takes none. OxPHP stops none of them. `opcache.force_restart_timeout` (180 seconds by default), after which OPcache kills the processes that still hold a restart under PHP-FPM, only makes the server log a warning once a restart has waited that long, with the number of requests and tasks holding it (`holders`); `0` turns the warning off. Until the restart runs, requests run without the cache.

The log at `info` level records each restart and each thread it replaces:

| Message | When |
|---------|------|
| `OPcache restart scheduled` | The request that scheduled the restart has ended. `reason` is `opcache_reset()`, `out of memory` or `hash overflow`. |
| `Worker retiring: …`, `Async worker thread retiring: …` | A worker or pool thread is replaced: `an OPcache restart is waiting for it`, or `it opened while an OPcache restart was pending`. |
| `oxphp: worker N stays: the server began to drain before it could retire for an OPcache restart` (`warn`, a `PHP log` event) | A graceful shutdown began just after the worker logged `Worker retiring`; the worker is not replaced and serves until the drain ends. |
| `Worker taking no new requests …`, `Async worker thread taking no new tasks …` | A worker or pool thread has stopped taking new work to reach a moment with none in flight. |
| `Worker taking requests again: …`, `Async worker thread taking tasks again: …` | It has gone back to taking work, because what it runs outlasted the wait or going without work no longer helps the restart. |
| `OPcache restart done` | The restart has run; `waited_ms` is how long it waited. |
| `could not start a thread to replace a retired async worker thread` (`error`) | The system refused a thread to replace a pool thread; `retry_in` is how long the pool waits before it tries again. A replacement whose PHP request fails to start logs `php_request_startup() failed in async worker` (`error`) instead, and is tried again the same way. |
| `could not let go of the OPcache restart lock: …` (`error`) | OxPHP could not release the lock it holds restarts with: the pending restart will not run, and requests run without the cache until the server restarts. |
| `OPcache restart still waiting, …` (`warn`) | The restart has waited longer than `opcache.force_restart_timeout`. |
| `OPcache restarts not coordinated: …` (`warn`) | At startup: OPcache runs with shared memory, but OxPHP has not found its lock file or could not lock it, and holds no restart. |

With `opcache.preload` and a JIT mode that compiles code while requests run — `opcache.jit=tracing`, which `on` also selects, or a four-digit mode whose third digit is `3` or `5` — a request that started while the restart waited — on a worker or pool thread, the tasks and `Shared\Pool` callbacks it runs included — can still be running JIT code of a preloaded function when the restart runs: neither OPcache nor OxPHP counts such a request as holding it. The restart discards the JIT code compiled since startup, and code compiled after it can be written over code that request is still running, which then computes wrong results. With `opcache.jit=function`, preloaded functions are compiled as `opcache.preload` loads them, and that code survives a restart: when restarts can happen under load, use it with preloading.

The startup of the request that runs a restart is the only one running: other requests start once it has. Code that runs in a request's startup — with `session.auto_start`, the `__wakeup()` or `__unserialize()` of a preloaded class whose object is in the session — and waits for a request to this same server holds up every request that starts meanwhile, the one it waits for included, until that wait gives up.

To deploy new code, prefer replacing the container: `opcache_reset()` runs every request without the cache until the restart and, in Worker Mode, boots every worker again.

## See Also

- [Docker Guide](../getting-started/docker.md) -- container setup and mounting configuration files
- [Configuration Reference](../operations/configuration.md) -- environment variables for OxPHP
- [Worker Mode](../features/worker-mode.md) -- persistent PHP workers that benefit most from OPcache
