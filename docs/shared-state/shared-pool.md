---
title: Shared\Pool
description: Process-wide bounded object pool for expensive per-thread resources — database connections, JSON parsers, HTTP clients — with strict budget, per-thread affinity, and idle-timeout eviction.
---

# Shared\Pool

`OxPHP\Shared\Pool` is a bounded pool of per-thread resources. It is the primitive for managing objects that are expensive to create, cannot be recreated cheaply, and should not exist in unlimited numbers — typically database connections, prepared-statement caches, reusable JSON decoders, or HTTP client sessions.

A Pool gives each PHP worker thread its own lane of ready-to-use resources, enforces a strict maximum across the whole pool, and recycles idle slots automatically so you do not pay for capacity you do not use.

## Overview

- **Strict budget.** `maxSize` is a hard cap across the whole pool. When the pool is saturated, an acquire either waits, returns `null`, or throws — depending on which acquire method you call.
- **Per-thread affinity.** Each worker thread has its own idle queue. An acquire pulls from the local queue first and never hands a slot minted on thread A to thread B (v1).
- **Factory runs in the acquiring worker.** Resources are minted lazily on first demand per thread, not at pool construction. An acquire inside an `oxphp_async()` task runs it on the task's thread, where the functions and classes of your script do not exist and a factory whose code is not in OPcache's shared memory is refused — see [Factory and destroy semantics](#factory-and-destroy-semantics).
- **Destroy callback on eviction.** An optional `destroy($resource)` closure runs when the pool drops a slot on the thread holding it (idle timeout, manual eviction, the pool going away there). It does not run at server stop unless you ask for it — see [When the destroy callback is skipped](#when-the-destroy-callback-is-skipped).
- **Idle-timeout eviction.** In worker mode, slots sitting idle longer than `idleTimeoutMs` are destroyed by the worker thread holding them, which a background scheduler wakes for it. Set `idleTimeoutMs: 0` to disable idle eviction entirely. Slots held elsewhere are not evicted this way — see [Idle-timeout eviction](#idle-timeout-eviction).
- **RAII handles.** `acquire()` returns a `Handle`; the slot returns to the pool automatically when the handle goes out of scope (including on exception), or earlier via `$handle->release()`.
- **Shareable.** In worker mode a pool survives request boundaries and is shared by handle (`use ($pool)` in closures). Its factory and destroy callback still end with the worker that created the pool — see [When the worker that created a pool exits](#when-the-worker-that-created-a-pool-exits). Outside worker mode a pool lasts only as long as the request that creates it — see [Outside worker mode](#outside-worker-mode).

## API Reference

```php
namespace OxPHP\Shared;

final class Pool implements Shareable
{
    public function __construct(
        callable  $factory,                  // fn(): object — create a resource
        ?callable $destroy       = null,     // fn(object): void — tear down a resource
        int       $maxSize       = 32,       // hard cap on live slots; > 0
        int       $idleTimeoutMs = 300_000,  // idle ms before eviction; 0 disables it
    );

    // acquire family — millisecond timeout trichotomy
    public function acquire(): Pool\Handle;                 // wait forever
    public function tryAcquire(): ?Pool\Handle;             // non-blocking; null if saturated
    public function acquireTimeout(int $ms): Pool\Handle;   // bounded; $ms > 0

    // with family — scope-guard around the raw resource
    public function with(callable $body): mixed;                 // wait forever
    public function withTimeout(callable $body, int $ms): mixed; // bounded; $ms > 0

    public function stats(): Pool\Stats;   // point-in-time snapshot of counters
    public function evict(): int;          // force-evict the idle slots of the calling thread now; returns count
    public function id(): int;
}

namespace OxPHP\Shared\Pool;

class Handle
{
    public function get(): mixed;     // the underlying resource (throws after release)
    public function release(): void;  // return the slot now; idempotent; also runs on destruct
}

final class Stats
{
    public function inUse(): int;    // slots currently checked out
    public function idle(): int;     // free slots on every thread; acquire() takes only its own thread's
    public function waiting(): int;  // callers waiting in acquire
    public function size(): int;     // inUse() + idle() (live slots)
    public function maxSize(): int;  // configured cap

    public function utilization(): float;  // inUse() / maxSize(), 0.0 if maxSize() == 0
}
```

| Method            | Returns       | Use case                                                               |
|-------------------|---------------|------------------------------------------------------------------------|
| `acquire`         | `Handle`      | Check out a resource, waiting forever for a free slot.                  |
| `tryAcquire`      | `?Handle`     | Non-blocking check-out. Returns `null` immediately if the pool is saturated. |
| `acquireTimeout`  | `Handle`      | Check out within a bounded budget of `$ms` (`> 0`); throws `OperationTimeoutException` on expiry. |
| `with`            | mixed         | Scope-guard: acquire (forever), run `$body($resource)` with the raw resource, release even on exception. The closure's return value passes through. |
| `withTimeout`     | mixed         | Like `with`, but the acquire is bounded by `$ms`.                       |
| `stats`           | `Pool\Stats`  | Point-in-time snapshot of pool counters.                                |
| `evict`           | int           | Force-evict all idle slots of the calling thread now (regardless of `idleTimeoutMs`); returns the count dropped. |
| `id`              | int           | Registry identifier; useful for logging / observability.               |
| `Handle::get`     | mixed         | The underlying resource. Throws `StaleHandleException` after release.   |
| `Handle::release` | void          | Return the slot to the pool now. Idempotent; also runs automatically on destruct (RAII). |

Timeouts follow the same trichotomy as `Shared\Mutex` and `Shared\Channel`: a bare method waits forever, a `try*` method is non-blocking, and a `*Timeout(int $ms)` method waits a bounded number of milliseconds. There is no float-seconds timeout.

## Examples

### Database connection pool

```php
<?php
$db = new OxPHP\Shared\Pool(
    factory: function () {
        return new PDO(
            getenv('DB_DSN'),
            getenv('DB_USER'),
            getenv('DB_PASS'),
            [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION],
        );
    },
    destroy: function (PDO $conn) {
        // Nothing to do — PDO closes on destruct. The callback exists
        // for resources that need explicit teardown (sockets, handles).
    },
    maxSize: 16,
    idleTimeoutMs: 60_000,     // free idle connections after 1 min
);

// In a request handler
$users = $db->with(function (PDO $conn) use ($userId) {
    $stmt = $conn->prepare('SELECT * FROM users WHERE id = ?');
    $stmt->execute([$userId]);
    return $stmt->fetch();
});
```

`with()` is the shortest-lifetime pattern: acquire happens on entry, release happens on return *or* on exception — you cannot leak a handle. It also hands your closure the **raw resource** directly, so you skip the `Handle::get()` step.

### Manual acquire / release

```php
<?php
$h = $pool->acquire();        // waits forever for a free slot

$conn = $h->get();
$conn->beginTransaction();
doWork($conn);
$conn->commit();

$h->release();                // or just let $h fall out of scope (RAII)
```

The handle returns its slot automatically when it is destroyed — including if an exception unwinds the stack — so an explicit `release()` is optional. Reach for a manual handle (over `with()`) only when the resource must survive multiple calls in a handler sequence.

### Reusable parser pool

```php
<?php
$parsers = new OxPHP\Shared\Pool(
    factory: fn () => new JsonMachine\Parser(),
    maxSize: 8,
);

$doc = $parsers->with(fn ($p) => $p->parse($body));
```

### Non-blocking acquire with fallback

```php
<?php
$h = $pool->tryAcquire();
if ($h === null) {
    // Pool saturated — degrade gracefully without waiting.
    http_response_code(503);
    header('Retry-After: 1');
    return;
}
// ... use $h->get(); slot returns on scope exit.
```

### Bounded acquire with a timeout

```php
<?php
try {
    $h = $pool->acquireTimeout(100);   // wait up to 100 ms
} catch (OxPHP\Shared\OperationTimeoutException $e) {
    http_response_code(503);
    header('Retry-After: 1');
    return;
}
// ... use $h->get();
```

## Factory and destroy semantics

The factory runs **lazily** on the acquiring worker thread. A pool with `maxSize: 32` does not pre-allocate 32 resources; it mints them as demand arrives, bounded by `maxSize` across all threads combined.

- The pool keeps its own copy of a closure passed as the factory or destroy callback, and calls the copy: the same code, `$this` and captured variables. A `static` variable declared in the closure's body that a call of the closure had already set when the pool was created is shared by the two; one not set by then is set separately by the closure and by the copy, unless the closure was made from a function or method (`make(...)`), whose `static` variables are that function's. This holds on the thread that created the pool; another thread runs a closure with copies of these variables, and one made from a function or a static method, where it can, as that function — see below.
- The pool holds the object a callable calls its method on — `$object` in `[$object, 'make']`, or the `$this` that PHP calls `[self::class, 'make']` on when the pool is created in a non-static method — for as long as it keeps the callable: until the pool goes away or the request that created it ends. Unsetting the variables that hold the object does not destroy it before then, and neither does PHP's cycle collector when the object holds the pool in turn, in a property say.
- The factory must return a PHP object. Returning a non-object surfaces as `TypeException` from the acquire call, and the slot is not counted against the budget.
- A factory that throws propagates its own exception to the acquire caller unchanged, and the slot is not counted against the budget.
- A fatal error inside the factory ends the request, and the slot is not counted against the budget either.
- The destroy callback (if supplied) runs when the pool drops a slot on the thread holding it, while PHP code is running there: idle timeout expiry, explicit `evict()`, or the pool's last reference going away on that thread. It runs on a worker thread (not on the Tokio thread driving the eviction scheduler), so PHP is safe to call. It does not run at server stop, nor for a slot another thread holds — see [When the destroy callback is skipped](#when-the-destroy-callback-is-skipped).
- An exception a destroy callback throws is swallowed: neither the caller nor the server log sees it. It does not poison the pool either — the slot is already being destroyed, so there is nothing useful to roll back. Swallowing it releases the exception object, and a destructor that runs then — the exception's own `__destruct()`, or that of an object it holds — runs as it would at the point in your code that dropped the slot: an exception it throws is thrown there, by the `unset()`, the `evict()` call or the call of a function that returned holding the pool, for instance. Idle-timeout eviction runs between requests, and drops that exception as well.
- In worker mode an acquire inside an `oxphp_async()` task runs the factory on the task's thread of the `ASYNC_WORKERS` pool, and the destroy callback for the slots that thread holds runs on it as well — when `evict()` is called inside a task, for one. That thread never ran your script, so nothing your script declares exists on it; built-in functions and classes and [those loaded by `opcache.preload`](../features/async-promises.md#your-own-functions-and-classes-in-tasks) do. What a callback is refused for there, and what that check covers: [What a callback may reach on another thread](#what-a-callback-may-reach-on-another-thread).
- In worker mode the same check runs on every worker thread. A pool shared between them — bound to a name with `Registry::pool()`, say — runs its factory on each worker thread that acquires from it, and its destroy callback on the thread that holds the slot, so a closure runs there as on a task's thread: with copies of what it captured and of its `static` variables or, made from a function or a static method, as that function where it can — see below. If either callback — or a method or closure [the check](#what-the-check-covers) follows it to — is written in a file that only some requests include, and calls a function declared in that file or declares a class, the callback is refused the same way on a worker thread that never included that file, even if it already ran on another one.
- On a PHP thread other than the one that created the pool — a task's thread or another worker thread, as above, which only happens in worker mode and for a pool created inside a task — a callback written in PHP runs only when its code is in OPcache's shared memory: the code of the closure, or of the function or method the callable names — or `__invoke()`, `__call()` or `__callStatic()`, when that is what the call runs. Which code that leaves out, and what happens to a callback in it: [Callbacks whose code is outside OPcache's shared memory](#callbacks-whose-code-is-outside-opcaches-shared-memory).
- On such a thread, a closure passed as the factory or destroy callback — other than one made from a function or method, which [Closures made from a function or method](#closures-made-from-a-function-or-method) covers — runs as a closure of that thread's own, with copies of the variables the closure had when the pool was created: what it captured, by value or by reference, and its `static` variables. What such a closure may carry, and how other callables run there: [Closures and callables on another thread](#closures-and-callables-on-another-thread).
- A fatal error in the destroy callback that `evict()` runs ends the request or the task, as it would anywhere else. The slot being destroyed counts as dropped, and the idle slots `evict()` had not reached yet stay in the pool. The object in the dropped slot is not freed, though, unless the error was running out of memory: in worker mode, and in a pool created inside an `oxphp_async()` task, it stays alive until its thread exits, so a connection in it stays open all that time without counting against `maxSize`. `evict()` holds no lock of the pool while the callback runs, so the callback can call `tryAcquire()` and `release()` on that same pool.
- A fatal error in the destroy callback that the idle-timeout eviction runs has no request to end: it retires the worker, which logs a warning saying so, and the pool starts a replacement. The slot being destroyed counts as dropped, and the eviction stops there: it calls no destroy callback after the one that failed, and the idle slots it had not reached on that worker, in this pool and in any other, are released when the worker exits.
- A fatal error in the destroy callback that runs when the pool's last reference goes away — an `unset()` of the last variable holding it, or a `Shared\Map` letting go of it — ends the request or the task, as it would anywhere else. The slot being destroyed counts as dropped. The pool's other idle slots on that thread go without `$destroy`, and so do those of any other pool the same call lets go of — two pools a map's `clear()` removes, say. Unless the error was running out of memory, none of these objects is freed, and neither are the pool's factory and destroy callbacks: outside worker mode PHP frees them along with the rest of the request the error ended, but in worker mode, and in an `oxphp_async()` task, they stay alive until the thread exits, so a connection in one stays open all that time without counting against `maxSize`.

### What a callback may reach on another thread

A factory or destroy callback that calls a function declared in its own file, or declares a class — anonymous or named — inside its body, is refused on a task's thread before its first statement runs, even if it already ran on a worker thread. A refused factory throws `Error` from the acquire call, and the slot is not counted against the budget. A refused destroy callback is skipped the way one that throws is: the slot is dropped all the same, and `evict()` counts it.

#### What the check covers

Besides the callback's own body and the closures it declares, the check covers what the callback carries with it:

- `$this`, if the callback uses `$this`;
- the classes `self` and `static` stand for in the callback — both of them, whichever of `self::`, `static::` or `parent::` the callback uses — if the callback's body:
  - calls a method or creates an object through one of them (`self::make()`, `new static()`);
  - names `forward_static_call()` or `forward_static_call_array()`, which pass the called class on to the method they call;
  - runs `eval()`, `include` or `require`, whose code takes the classes `self` and `static` stand for in the callback (`eval('return self::make();')`);
  - creates one in a parameter's default value (`$maker = new self()`);
  - holds a callable string or array that names a class that way:
    - captured by the callback's closure, or written in its code (`call_user_func('static::make')`, `['self', 'make']`, `'static::' . $method`);
    - as the initial value of a `static` variable of the callback or of a closure it declares;
    - as the value of any constant, the default value of any static property or the default value of any other property that names a constant (`public array $onSave = ['self', MODE];`), of those classes, of their parents or of the interfaces they inherit a constant from — once the callback reads a constant or a static property through `self::`, `static::` or `parent::` (`call_user_func(static::CALLBACK)`);
    - as a parameter's default value (`$callback = ['static', self::METHOD]`);
- the class a built-in static method is called on, such as `[MyDate::class, 'createFromInterface']` with `MyDate` extending `DateTime`, since such a method can create an object of that class, whose `__destruct()` runs once nothing holds it;
- on PHP 8.5, the closures in the constant expressions of those classes, their parent classes and the interfaces they inherit a constant from — the values of their constants and the default values of their properties — if the callback's body reads a constant or a static property through `self::`, `static::` or `parent::`;
- the class whose `__call()` or `__callStatic()` method a callback ends up in when it names a method its class does not have or one the code creating the pool cannot call, directly or through a closure made from it such as `$object->make(...)`;
- the closure behind a `[$closure, '__invoke']` callback.

Callable strings and those two function names are looked for among all the strings the callback's code is compiled with and in all the values above, so one that is `self`, `static` or `parent`, or starts with one of them and `::`, for another reason — the property name in `$node->parent`, the value in `['rel' => 'self']`, a captured `$mode = 'static'` — has the classes `self` and `static` stand for there checked as well.

A class is checked whole, every method and property hook it and its parent classes declare, `__destruct()` included, and on PHP 8.5 the closures in their constant expressions and in those of the interfaces they inherit a constant from, whichever of them the callback calls. So a callback that names a class that way, or runs `eval()`, `include` or `require`, is refused on such a thread when any method or property hook of the classes `self` and `static` stand for in it, or of their parent classes, calls a function declared in the file it is written in, or declares a class. A closure that captured an object or a closure is refused on such a thread for that alone, whatever the object's class calls — see [What a closure may carry](#what-a-closure-may-carry).

#### Enums and other classes linked in request memory

An enum the callback reaches this way — through `self::` in the enum's own method, such as `self::Primary`, or through a callable such as `[Suit::class, 'cases']` — is refused on such a thread unless `opcache.preload` loads it, whatever its methods call, even on a thread that has loaded the same enum itself: every request that loads any other enum has a copy of its own, cases included, and the callback reaches the copy of the request that created the pool. Reading a case there from another thread would create it from that thread's enum, or hand that request's case to that thread, and PHP crashes creating a case on a thread that does not have the enum at all.

Any other class each request links in its own memory is refused on such a thread the same way, when the callback reaches it through `self::`, `static::`, `parent::`, `new static` or `forward_static_call()`, when it runs `eval()`, `include` or `require` while `self` or `static` stands for it, or when its `__call()` or `__callStatic()` answers.

Such a class can be:

- one whose parent class, interface or trait OPcache does not keep in its shared memory — one declared in `eval()`, say;
- one `opcache.preload` compiled but did not link, most of which PHP names at startup in a `Can't preload unlinked class` warning: have the preload script load it through the autoloader instead (see [Preloading](../php/opcache.md#preloading));
- one with a method whose type PHP checks against such a class or against an enum `opcache.preload` does not load when it links the class — a method returning that enum where the interface declares `\UnitEnum`, say;
- one linked while that memory is full.

Its static properties, and the `static` variables and run-time caches of the methods it declares or takes from a trait, are in the memory of the request that created the pool, and another thread would write its own memory there. `opcache.preload` avoids this when it loads both the class and what it depends on.

#### Callables resolved at run time

A callable string or array with `self`, `static` or `parent` as its class (`'static::make'`, `['self', 'make']`), or an array that names a class and then `self::` or `parent::` as its method (`[Base::class, 'self::make']`, which runs that method with the called class of the code making the call), can be out of [the check's](#what-the-check-covers) reach: the code can make it at run time from what it reads — such as a property, a function's result, a value an `OxPHP\Shared` object holds or a global constant (`call_user_func(MAKE_CB)`) — or a `static` variable or a static property can hold it once a call has set it. Such a callable is checked when PHP resolves it: as the code calls it, or earlier, when something such as `is_callable()` or a `callable` parameter of a PHP function looks at it.

If the class of the code making the call, or the class `static` stands for there, is not one this thread has loaded itself, that class is checked whole, as a class [the check](#what-the-check-covers) reaches is; when something is missing the method does not start and `Error` is thrown.

What reads the callable may report it as invalid on top of that, with a `TypeError` that has this `Error` as its `getPrevious()`: `Closure::fromCallable()` does, and so do `call_user_func()` and `call_user_func_array()` where PHP compiles them to an opcode of their own — as it does for `\call_user_func()` and in the global namespace — with `must be a valid callback, (null)`. So this refusal comes at that point rather than before the callback's first statement: what the callback did up to there has happened, and it can catch the exception and go on.

An error handler set for the deprecation PHP raises for these callables is not called for a call refused this way; with no handler set, that deprecation is reported as `error_reporting` allows, next to the exception.

On PHP 8.5 and 8.6 such a callable is not checked while OPcache compiles a file, because PHP only records the deprecation until the compile ends. A stream wrapper can run then, while it serves an included file OPcache has to compile: `stream_read()`, for one, of a wrapper registered in place of `file` or `phar`, or of one an `include_path` entry leads to. So such a callable is not refused there. On a task's thread the method it reaches is still checked as the thread enters it (see [The check as a task's thread enters a function](#the-check-as-a-tasks-thread-enters-a-function)), and does not start when something is missing; on another worker thread it starts, and a call there to a function this thread lacks can crash the server. If the method returns, the code doing the `include` can get the `Error` from it once the compile ends.

#### Built-in functions that resolve a callable as they call it

A built-in function that resolves a callable only as it calls it — `filter_var()` with `FILTER_CALLBACK` on PHP 8.4 and 8.5, for one, or a stream notifier on PHP 8.4 — still enters the method of an array that names a class and then `self::` or `parent::` as its method, and the method leaves before its first statement, through none of its own `try` blocks, so neither its `catch` nor its `finally` runs.

On PHP 8.6, `filter_var()`, `filter_var_array()`, `filter_input()` and `filter_input_array()` check a `FILTER_CALLBACK` of any of these forms as they are called, before any filter runs: when the check fails they throw the `Error` and call nothing, even if the input they would filter is not there, and a callable PHP would reject — `parent::` in a class without a parent, a method that does not exist — gets that `Error` in place of PHP's `TypeError`. A callback held through a reference, whole or in part, is checked whatever it holds, and a filter id held through one counts as `FILTER_CALLBACK`: code that runs during the call — an earlier callback, a value's `__toString()`, an error handler — can rewrite either before PHP reads it, the callback into one of these forms and the id into `FILTER_CALLBACK`.

PHP also still reports such an array as a valid callable once the `Error` is thrown, so a built-in function that keeps a callable to call it later keeps this one while it throws: `ob_start()`, for one, which calls it when the buffer is flushed or cleaned. The method is then called without the check on its class, with the called class of the code that passed the array. On a task's thread it is still checked as the thread enters it (see [The check as a task's thread enters a function](#the-check-as-a-tasks-thread-enters-a-function)); on another worker thread a call there to a function this thread lacks can crash the server.

#### What is not checked before the callback starts

Anything the callback reaches another way is not checked before it starts and must be built in or preloaded as well. For example: an object held in a property, a static property, a class constant or a `static` variable of a function or method, or inside a built-in object such as `ArrayObject`, `SplObjectStorage` or a `Generator`.

#### The check as a task's thread enters a function

On a task's thread a function of your script is checked again as the thread enters it, whichever way it was reached, for the calls and class declarations in its body. One that calls a function of its own file this thread has not loaded, or declares a class, does not start, and the code calling it gets the `Error`. A generator function's generator is made, and its body does not start when it first resumes; the code resuming the generator gets the `Error`. It is checked whole, so such a call in a branch it does not take refuses it as well.

Another extension that runs PHP code as such a function is entered can let one call through unchecked while its own code runs:

- one loaded after OxPHP that does so from the engine's interrupt hook, such as `pcntl` with `pcntl_async_signals()`;
- one whose function-call observer runs after OxPHP's — a hook it adds at run time to a function that has already been called, or the observer of a Zend extension it registers itself.

On another worker thread a call from there to a function of your script still crashes the server.

#### Run-time caches of code outside OPcache's shared memory

For code outside OPcache's shared memory that still runs on such a thread — the callbacks of a pool created inside a task from code the task was handed, as under [Callbacks whose code is outside OPcache's shared memory](#callbacks-whose-code-is-outside-opcaches-shared-memory) — a closure that code declares has one run-time cache for every thread: until the closure has run a class it names throws when missing, and from then on PHP reuses the class found then, on every thread. That cache also holds whether a function of such code is checked as a task's thread enters it, decided by the first thread that runs the function: one that a worker thread, or a task's thread with nothing missing, ran first is not checked on a task's thread after that. The callback's own closure, and a method that runs as a closure of that thread's own, look a class up again on such a thread on every call, so for them a missing one always throws.

### Callbacks whose code is outside OPcache's shared memory

Code OPcache does not keep in its shared memory is in the memory of the request that compiled it, and so are the arrays and strings written in it, which another thread must not count or keep:

- every script with `opcache.enable=0` or `opcache.file_cache_only=1`;
- code passed to `eval()`;
- a script OPcache compiles without caching it — a blacklisted one, say, one changed too recently for OPcache to cache it, under `opcache.file_update_protection` (in Worker Mode, one changed after the worker started: see [File Times in Worker Mode](../php/opcache.md#file-times-in-worker-mode)), or one compiled while OPcache's shared memory is full;
- a script OPcache reads from `opcache.file_cache` into the request's own memory, which it does while its shared memory is full or restarting.

A factory or destroy callback whose code is in such memory runs only on the thread that created the pool. On every other thread it is refused before its first statement runs, the same way as under [What a callback may reach on another thread](#what-a-callback-may-reach-on-another-thread): an acquire that would run the factory throws an `Error` — saying that the code is not in OPcache's shared memory, unless [that check](#what-the-check-covers) refuses it first — and the destroy callback is skipped. So without OPcache's shared memory a pool whose factory is written in PHP makes slots only on the thread that created it.

What is checked here is the function or method the call runs first. A method of a parent class or a trait whose code is outside OPcache's shared memory, called through `parent::`, `self::` or `static::` from code in it — a class in a cached file that extends one in a blacklisted file, say — does not run there either: such a class is linked in request memory and is refused for that, as under [Enums and other classes linked in request memory](#enums-and-other-classes-linked-in-request-memory).

Nor is a pool created inside a task from code the task was handed covered: on that task's thread its callbacks run from the memory of the request that dispatched the task, which can end before the pool does.

### Closures and callables on another thread

A closure passed as the factory or destroy callback — other than one made from a function or method, which [Closures made from a function or method](#closures-made-from-a-function-or-method) covers — runs on another thread with copies of its variables, and every call there starts from the values they had when the pool was created. A change a call makes to one of them lasts until the call returns, and neither the creating request nor another thread sees it: a `static $n = 0; $n++;` counter in a destroy callback counts to `1` on every such call. Nor does a call there see what the creating request changes after creating the pool, in a variable captured by reference among them. The copies are made on every call, so a large captured array costs that much each time.

#### What a closure may carry

A factory or destroy closure that runs on another thread can carry only null, booleans, numbers, strings, arrays of these and `OxPHP\Shared` objects. An `OxPHP\Shared` object is not copied but shared — the same counter or map the creating request holds — so keep state the calls should share in one.

A closure that captured, or keeps in a `static` variable, any other object — an enum case included — a closure, a resource or an array that holds itself, at any depth of an array, is refused on such a thread before its first statement runs, with an `Error` naming the variable. So is a closure bound to an object when its body, or a closure declared in it, uses `$this`.

#### Other callables

A callable that is not such a closure — the name of a function or method, `[$object, 'method']` or an object with an `__invoke()` method — runs on such a thread as it is, unless it calls a method on an object other than an `OxPHP\Shared` one or names a method of a class each request links in its own memory, which [Methods of a class linked in request memory](#methods-of-a-class-linked-in-request-memory) covers.

That includes a callable naming a non-static method by its class, such as `[self::class, 'make']`, when the pool is created in a non-static method of that class or of a class extending it: PHP calls it on that method's `$this`.

Such a callable is refused there whatever the method does, `__call()` and `__invoke()` included, and so is `[$closure, '__invoke']` for a closure made from a method of an object, such as `[$object->make(...), '__invoke']`: a method written in PHP can reach its object without naming `$this` — through a non-static method it calls with `self::`, `parent::`, `static::` or a class name, a closure it declares or `debug_backtrace()`. A method of a built-in class — `[$queue, 'dequeue']`, `$queue->dequeue(...)`, `[$closure, 'call']`, `[$reflection, 'invoke']` — can hand out an object the creating request holds, or run that request's closure.

A static method runs there — `[Maker::class, 'make']`, or `[$maker, 'make']` when `make()` is static. A refused factory throws the `Error` from the acquire call, and a refused destroy callback is skipped, the same way as under [What a callback may reach on another thread](#what-a-callback-may-reach-on-another-thread).

A closure that calls a non-static method through `parent::`, `self::`, `static::` or a class name has no `$this` there, and PHP throws `Error: Non-static method … cannot be called statically`.

#### Closures made from a function or method

A closure made from a function or a static method — `make(...)`, `Maker::make(...)`, `Closure::fromCallable('make')` — runs there as that function, as its name would: with the `static` variables the function has on that thread.

Each thread has its own, which start from their initial values the first time the thread calls the function, by its name or through such a closure, and keep what every call there leaves:

- on another worker thread, until that worker exits;
- on a task's thread, for as long as that thread runs;
- on a thread serving a request outside worker mode, until that request ends.

On the thread that created the pool the closure shares them with the function.

A closure made from a method of an object, such as `$object->make(...)`, is refused on another thread as `[$object, 'make']` is.

#### Methods of a class linked in request memory

A method that keeps its `static` variables and run-time cache in the memory of the request that created the pool cannot run on such a thread as itself: a method declared by a class each request links in its own memory, or taken from a trait by one, such as:

- an enum that `opcache.preload` does not load;
- a class whose parent class, interface or trait OPcache does not keep in its shared memory — one declared in `eval()`, say;
- a class linked while that memory is full.

Its name, such as `[Suit::class, 'make']`, and a closure made from it, such as `Suit::make(...)`, are refused there when the method declares `static` variables. When it declares none, each call there runs it as a closure of that thread's own, with a run-time cache that lasts for that call, unless what it reaches of its class has it refused, as [the check](#what-the-check-covers) does. A method such a class only inherits from a parent OPcache keeps linked in its shared memory is that parent's: with or without `static` variables it runs there with what each thread has of its own, as its name would, unless what it reaches of the class has it refused in the same way.

## Per-thread affinity

v1 pools are strict per-thread: a slot minted on worker thread A cannot be acquired on worker thread B. Practically this means `stats()->idle()` can be non-zero on worker A while worker B is waiting in `acquire()`. This keeps slots hot in the thread that uses them (DB connections, OPcache-primed objects) and avoids shuffling resources across cores.

Cross-thread work stealing is a v1.x candidate. Until then, size `maxSize` against the number of worker threads × expected per-thread concurrency, not just aggregate demand.

> **An undersized `maxSize` can leave an acquire waiting for good.** Once `maxSize` slots exist, a thread that holds none of them gets one only after a slot is destroyed: a slot given back stays with the thread it was made on, however long it sits idle there. In worker mode with `maxSize: 1` and two workers, for instance, a request on the second worker waits while the first worker's slot sits idle, with `stats()` reporting `idle()` 1 and `inUse()` 0. The wait ends when idle-timeout eviction destroys that slot on the first worker — `idleTimeoutMs` after it was last given back at the earliest, and only once that worker has no request in flight — when `evict()` is called there, or when that worker exits. If the worker that exits is the one that created the pool, the waiting call throws `ClosedException` instead of getting a slot — see [When the worker that created a pool exits](#when-the-worker-that-created-a-pool-exits). With `idleTimeoutMs: 0`, or for slots idle on a thread of the `ASYNC_WORKERS` pool, which idle-timeout eviction does not reach (see [Idle-timeout eviction](#idle-timeout-eviction)), `acquire()` and `with()` can wait until the server shuts down. Where the pool can run short, use `acquireTimeout()` or `withTimeout()`.

## Outside worker mode

With traditional, Framework or SPA routing every HTTP request is a PHP request of its own, and when it ends PHP frees every object it created — including the pool's factory and destroy closures and every object the factory returned. A pool a request creates there is tied to that request:

- Only that request can acquire from it. `acquire()`, `tryAcquire()`, `acquireTimeout()`, `with()` and `withTimeout()` called from any other request — one that reached the pool through a `Shared\Map`, say — or from a task started with `oxphp_async()`, which runs on a thread of the `ASYNC_WORKERS` pool, throw `ClosedException`.
- When the request ends, the pool closes. The objects still idle in it are freed by PHP along with the rest of the request, like any other object the request created; `$destroy` is not called for them. Any later acquire throws `ClosedException`.
- If the pool's last reference goes away in another request or in a task while the creating request still runs, the pool closes then, and `$destroy` is not called for its idle objects either: PHP frees them when the creating request ends.
- `Registry::pool()` called from a request throws `SharedException` without calling its factory, and `Registry::global()` throws it when its factory returns a pool: a registry name outlives every request that could use the pool. In a task the request hands its pool to, both throw it when their factory returns that pool.
- `idleTimeoutMs` has no effect: no slot outlives the request.

A pool created inside a task started with `oxphp_async()` is not tied to a request — the task's thread runs a single PHP request for as long as it lives — and a task can bind it to a name with `Registry::pool()`. Its idle slots are not evicted by `idleTimeoutMs`, though — see [Idle-timeout eviction](#idle-timeout-eviction). A request that calls `Registry::pool()` with that name still gets `SharedException`. Handing such a pool to HTTP requests served without worker mode gains them nothing, though: each object such a request gets from it is one that request's own call to the factory created, it is reused only within that request, and when the request ends PHP frees it along with the rest of the request, without `$destroy`. Without worker mode, use such a pool from tasks only.

`oxphp run` executes the whole script as one request, so there a pool the script creates — `Registry::pool()` included — serves it from start to finish and closes when it ends, without `$destroy` for the objects still idle at that point, and `idleTimeoutMs` has no effect on it. A task started with `oxphp_async()` cannot acquire from it or bind it to a name there either.

To keep database connections open across requests without worker mode, use the driver's persistent connections instead of a pool — for PDO, `PDO::ATTR_PERSISTENT => true`, which keeps a connection open in each PHP worker thread for the next request on that thread that connects with the same DSN and credentials. To share one pool across requests, run the application in [worker mode](../features/worker-mode.md).

## When the worker that created a pool exits

A pool's factory and destroy callback belong to the PHP request that created the pool, like every closure that request makes, and PHP frees them when that request ends. In worker mode that request is the worker's script, which runs for as long as the worker does, so it ends when the worker is [recycled](../features/worker-recycling.md#recycling), when a dynamic pool retires it, and when the server stops. In a task started with `oxphp_async()` it is the request of the task's thread, which lasts as long as that thread. The pool itself lives on wherever another worker still holds it — under a name, in a `Shared\Map`, or in a variable of its own — so the callbacks end before the pool does:

- Once the script of the request that created the pool has run to its end — `oxphp_worker()` has returned and the code after it has run — that request waits for the calls other threads are making into the factory or the destroy callback to return. Only then do its shutdown functions and destructors run and PHP free its memory. The wait has no limit: a callback that waits in turn for something the exiting worker gives up only as it shuts down — a lock it releases in a destructor, say — keeps that worker from exiting at all. After 5 seconds of waiting the server logs a warning.
- From then on no other thread calls them. The slots that already exist are still handed out and given back as before. An acquire that has to make a new slot throws `ClosedException`, saying that the pool's factory belonged to a request that has ended. A slot that another thread destroys — with `evict()` or by idle eviction — goes without `$destroy`, and is counted in `oxphp_shared_pool_destroy_skipped_total{reason="request_ended"}`.
- The request that created the pool can still call them itself while it shuts down, in its shutdown functions and its destructors.

A pool bound to a name gets new callbacks from the next call to `Registry::pool()` or `Registry::global()` for that name that is made in a request that is not shutting down. That call runs its factory, and the bound pool takes the factory and the destroy callback of the pool the factory returns — not its `maxSize` or its `idleTimeoutMs` — when that pool was created by the request making the call; a pool the factory got from elsewhere, such as another name, gives it none. The call returns the bound pool, as on any other hit. From then on new slots come from the new factory, and the new destroy callback is called for every slot of the pool, including the slots the old factory made. If the factory returns anything but a pool, the call throws `TypeException`, and if it throws, the exception propagates; either way the bound pool keeps the callbacks it had. When the workers call `Registry::pool()` for the name as they boot, the replacement of the worker that created the pool gives it new callbacks as soon as it boots. Until then, the other workers can only use the slots that exist; one that calls `Registry::pool()` again — inside the request handler, say — gives the pool its own callbacks first:

```php
oxphp_worker(function () {
    $db = Registry::pool('db', fn () => new Pool(
        factory: fn () => new PDO(getenv('DB_DSN')),
        maxSize: 16,
    ));
    // ...
});
```

A pool not bound to a name never gets new callbacks: once the request that created it has ended, it hands out the slots it has, and an acquire that needs a new one throws `ClosedException`.

## Idle-timeout eviction

Idle-timeout eviction works in worker mode. A background scheduler looks at every pool twice a second, and when a worker holds a slot that has been idle longer than `idleTimeoutMs`, it wakes that worker. As soon as the worker has no request in flight it destroys every slot of its own that has been idle that long, in every pool, calling `$destroy` for each, and the budget is released at the same point. A worker waiting for its next request does this at once and serves no request for it; one that always has a request in flight — one carrying long-lived streams, say — does it the next time it has none. Once the server has begun its graceful shutdown the eviction no longer runs, so that a fatal error in `$destroy` cannot retire a worker and have the pool boot a replacement in the middle of the drain: a slot that goes stale during the drain stays in the pool like every other idle slot, and the server's stop does not call `$destroy` for it — see [When the destroy callback is skipped](#when-the-destroy-callback-is-skipped).

`$destroy` runs there between requests, on the worker's own PHP engine. What it outputs there, buffered or not, belongs to no response and is discarded, and a shutdown function it registers there is dropped without running. `max_execution_time` does not apply to it, so a callback that never returns stops that worker from serving, and a fatal error in it retires the worker — see [Factory and destroy semantics](#factory-and-destroy-semantics).

Slots held anywhere else are not evicted by `idleTimeoutMs`: they stay until `evict()` is called on the thread holding them, or until that thread or the pool goes away. That covers the slots a task started with `oxphp_async()` acquires and releases, which park on the task's thread, and every pool under `oxphp run`. Without worker mode a pool a request creates closes with that request anyway — see [Outside worker mode](#outside-worker-mode).

Tune `idleTimeoutMs` to the cost of recreation:

- **Cheap to re-mint** (JSON decoder, string pool): set 10_000–60_000 ms; free memory fast when traffic dies down.
- **Expensive to re-mint** (DB connection, TLS session): set 300_000 ms (default) to 900_000 ms; pay recreation cost less often.
- **Never evict**: pass `0`. Idle slots then live until the pool is dropped.

`$pool->evict()` force-evicts **all** idle slots of the calling thread right now — regardless of `idleTimeoutMs` — and returns how many were dropped. It is the operational "flush idle now" escape hatch (e.g. a downstream service restarted and you want the next acquire to mint fresh resources). In-use slots are untouched.

## When the destroy callback is skipped

`$destroy` is called only on the thread that holds the slot, and only while PHP code is running there: every PHP thread has a memory heap of its own, which no other thread may free into, and a callback with no PHP code to return to would turn an exception it throws into a fatal error, or hand it to your exception handler from inside the pool's teardown. Anywhere else the slot is let go without it, and PHP frees the object in it when the request of the thread holding it ends, as it frees every object still alive at that point:

- **Server stop.** The shutdown closes every pool but destroys no slot: it runs on a thread that holds none. In worker mode, to have `$destroy` called for the slots a worker holds, call `evict()` after `oxphp_worker()` returns — the code after it runs on that worker once its loop has ended, the server's stop among the reasons:

  ```php
  $pool = new Pool(factory: ..., destroy: ...);

  oxphp_worker(function () use ($pool) {
      // ... handle the request
  });

  // The loop has ended: hand the slots this worker holds to $destroy.
  $pool->evict();
  ```

  On a pool bound to a name with `Registry::pool()`, the destroy callback belongs to the worker that created the pool, or to the one that last gave it new callbacks, and a worker whose loop ends after that worker's script has ended — at a stop, one that was still finishing a request — lets its slots go without it: see the next case.

- **The request that created the pool has ended.** In worker mode and in tasks started with `oxphp_async()`, once the request that created the pool has begun to shut down, no other thread calls its destroy callback, and the slots other threads destroy go without it — see [When the worker that created a pool exits](#when-the-worker-that-created-a-pool-exits).

- **The end of a request.** A pool whose last reference goes away while its request is ending — once a worker's script has run to its end, say — goes away with no PHP code running, so `$destroy` is not called for the slots of its own thread either. Outside worker mode this is how a pool a request creates ends, unless the request lets go of it earlier — see [Outside worker mode](#outside-worker-mode).
- **Slots another thread holds.** When the pool's last reference goes away on one thread, the idle slots another thread holds — another worker's, or a task's started with `oxphp_async()` — are let go there and then. Their objects stay alive until that thread's request ends, which for a worker or a task's thread is when the thread exits, and until then a connection in one stays open without counting against `maxSize`.
- **A fatal error while a pool goes away.** Once `$destroy` has failed with a fatal error in the teardown of a pool whose last reference went away, no PHP code runs until the error has ended the request, so the slots that teardown had not reached yet — and those of any other pool the same call lets go of — go without it. See [Factory and destroy semantics](#factory-and-destroy-semantics).
- **Memory has run out.** After an `Allowed memory size …` error PHP calls no callback before the script's shutdown functions. The slots of a pool whose last reference goes away meanwhile — one that the function that ran out held in a local variable, say — are freed without it. `evict()` called meanwhile drops nothing and returns `0`.

Each slot let go in one of these ways, when its pool was given a destroy callback, is counted in `oxphp_shared_pool_destroy_skipped_total` — see [Observability](#observability).

## Budget & acquire semantics

Every acquire variant first tries to satisfy the request immediately — reuse an idle slot of the calling thread, or (if the pool is below `maxSize`) mint a new one via the factory. Only when the pool is **saturated** — no idle slot on the calling thread **and** at `maxSize` — does the behaviour differ:

| State at call time                          | `acquire()`           | `tryAcquire()`     | `acquireTimeout($ms)`                     |
|---------------------------------------------|-----------------------|--------------------|-------------------------------------------|
| Idle slot in the local thread's queue       | reused immediately    | reused immediately | reused immediately                        |
| No idle slot, but below `maxSize`           | factory mints a slot  | factory mints a slot | factory mints a slot                    |
| Saturated (at `maxSize`, none idle on this thread) | waits **forever** | returns `null`     | waits up to `$ms`, then `OperationTimeoutException` |

Once the request that created the pool has ended, the factory is no longer called, and the second row throws `ClosedException` instead — see [When the worker that created a pool exits](#when-the-worker-that-created-a-pool-exits).

`$ms` must be `> 0`; `0` or negative raises `TypeException`. There is deliberately no float-seconds form and no "infinite" sentinel argument — use the bare `acquire()` for an unbounded wait.

### What a wait holds

In worker mode, and in a task started with `oxphp_async()`, a wait on a saturated pool suspends the fiber running the request or the task, and the thread goes on running the others — the one holding the slot being waited for among them, when it is on the same thread. A suspended wait looks for a free slot again after 1 ms, then after 2 ms, then every 4 ms, so a slot given back on its thread reaches it within a few milliseconds of the thread being free to resume it. Waiters are not served in the order they arrived; the next free slot goes to whichever looks first.

Where a fiber switch is not possible, the wait holds the thread instead, as it does in a request served without worker mode: inside a fiber your code starts itself, with `new Fiber` or through a scheduler such as Revolt or AMPHP, and in the other places where `oxphp_sleep()` waits on the thread — see the note under [Suspension Points](../features/fiber-multiplexing.md#suspension-points). There a slot held by anything else suspended on the same thread — another request, or another fiber of that scheduler — cannot come back while the wait lasts. Unless a slot is destroyed meanwhile, leaving room for a new one — by `evict()` or idle eviction on another thread, for instance — `acquireTimeout()` throws `OperationTimeoutException` once its `$ms` are up. `acquire()` and `with()` have no such end: inside a fiber your code starts itself they can wait until the server shuts down, and in those other places, where the code running [cannot be suspended](shared-channel.md#fiber-vs-blocking-behaviour), they throw `OxPHP\Shared\SharedException` at once instead of waiting. A free slot is still handed out there. Use the bounded forms in all such code.

A task cancelled while its wait is suspended — because the side awaiting it gave up or the request that started it ended, for instance — is resumed, and its acquire throws `OxPHP\Async\AsyncException`.

## Exceptions

| Exception                  | Raised by                                                            |
|----------------------------|----------------------------------------------------------------------|
| `OperationTimeoutException` | `acquireTimeout` / `withTimeout` exceeded `$ms` without a free slot. **Extends `Async\AsyncException`, not `SharedException`.** |
| `TypeException`            | Non-positive `maxSize`, negative `idleTimeoutMs`, `$ms <= 0`, or a factory that returned a non-object. |
| `CapacityException`        | `new Pool()` past `SHARED_MAX_ENTRIES` or `SHARED_MAX_BYTES`.        |
| `StaleHandleException`     | `Handle::get()` after the handle was released.                       |
| `ClosedException`          | Any acquire on a closed pool (server shutdown); an acquire that has to make a new slot once the request that created the pool has ended — see [When the worker that created a pool exits](#when-the-worker-that-created-a-pool-exits); and outside worker mode any acquire on a pool a request created that is not made by that request while it runs — see [Outside worker mode](#outside-worker-mode). |
| `SharedException`          | `acquire()` or `with()` that would have to wait where the code running cannot be suspended — see [What a wait holds](#what-a-wait-holds). `Registry::pool()` called from an HTTP request served without worker mode, and `Registry::global()` there when its factory returns a pool; either of them in a task when the factory returns a pool such a request created — see [Outside worker mode](#outside-worker-mode). |
| `UninitializedException`   | A method call on a pool wrapper that has not finished `__construct`. |
| `Async\AsyncException`     | An acquire in an `oxphp_async()` task that was cancelled while its wait was suspended — see [What a wait holds](#what-a-wait-holds). |

`tryAcquire()` does **not** throw on saturation — it returns `null`. Because `OperationTimeoutException` extends `OxPHP\Async\AsyncException` (not `SharedException`), a `catch (SharedException)` will **not** catch an acquire timeout; use `catch (OxPHP\Async\AsyncException)` or catch `OperationTimeoutException` directly.

**Why this differs from `Mutex::tryWithLock()`.** Both are non-blocking `try*` calls, but `Pool` returns `null` on contention while `Mutex` throws `ContentionException`. The split is structural, not stylistic. `Pool` is **handle-first**: every acquire hands back a `Handle`, so the "saturated" outcome has a natural carrier — `?Handle`, where `null` means "no slot" and never collides with a real value (a `Handle` is never itself a user value). `Mutex` is **closure-only** by design — it deliberately never hands a lock guard back to PHP, so a held lock cannot leak past the closure. That leaves `tryWithLock` with no object to return as nullable, and the closure's own `mixed` result may legitimately be `null` — so `null` cannot double as "not acquired". With neither a handle nor a free sentinel, the only unambiguous contention signal left is an exception. Catch accordingly: `tryAcquire` → test for `null`; `tryWithLock` → `catch (ContentionException)`.

Exceptions thrown inside the factory propagate to the acquire caller unchanged and do not consume budget. Exceptions inside the `with()` / `withTimeout()` body propagate to the caller after the slot is released. A fatal error inside the body ends the request, and the slot goes back to the pool all the same, in whatever state the body left it: as after a throw, except that no `finally` block in the body has run. If a body can be ended halfway through an exchange — a reply not yet read, a transaction still open — start each body by putting the resource back into a known state.

## Observability

See [Shared Observability](shared-observability.md) for the full tour. Quick references:

- `GET /__ox_shared/entry?id=N` exposes `type: "Pool"` and, under `type_specific`, `{ count, in_use, idle, waiting, max_size, idle_by_thread, rebalance_strategy }`.
- `GET /__ox_shared/summary` includes a `Pool` bucket with `count`, `bytes`, and `ops`. Per-pool gauges like `waiting` and the `evicted_total` counter are exposed on `/metrics` (below), not aggregated in the summary.
- Prometheus metrics per pool:
  - `oxphp_shared_pool_count{pool_id="…"}`           — gauge, total slots (in-use + idle).
  - `oxphp_shared_pool_in_use{pool_id="…"}`          — gauge.
  - `oxphp_shared_pool_idle{pool_id="…"}`            — gauge.
  - `oxphp_shared_pool_waiting{pool_id="…"}`         — gauge, queued acquires.
  - `oxphp_shared_pool_acquire_total{pool_id="…",result="ok|timeout|closed|saturated"}` — counter. `saturated` counts non-blocking `tryAcquire` calls that found the pool full (distinct from `timeout`, which means a wait elapsed).
  - `oxphp_shared_pool_evicted_total{pool_id="…",reason="idle_timeout|evict|shutdown"}` — counter.
  - `oxphp_shared_pool_wait_seconds_*{pool_id="…"}`  — acquire-wait histogram (bucket / sum / count).
- Prometheus metric for all pools together: `oxphp_shared_pool_destroy_skipped_total{reason="no_frame|other_thread|request_ended"}` — counter of the slots let go without the destroy callback their pool was given, in the cases listed under [When the destroy callback is skipped](#when-the-destroy-callback-is-skipped).

Alert-worthy combinations: rising `waiting` with flat `count` means the pool is saturated and should be resized; rising `acquire_total{result="timeout"}` with normal `in_use` means the factory is slow (or blocking); rising `acquire_total{result="saturated"}` means callers keep hitting `tryAcquire` on a full pool (backpressure firing).

## When not to use

- **Cheap or immutable resources.** A pool's overhead is larger than re-creating a simple object. Use it for resources where creation costs milliseconds or kilobytes.
- **Objects that cannot be reused safely.** If the resource accumulates per-request state (open transactions, pending reads) and you cannot reliably reset it, pooling leaks state between requests. Return slots to a known state in your request-finishing code, or do not pool.
- **Cross-host resources.** A pool is in-process. For multi-host connection pooling, prefer a connection-bucket service or a sidecar (pgbouncer, proxy-sql).
- **Unbounded fan-out.** If you need one connection per in-flight HTTP call, that is not a pool — that is an N-per-request problem. Use a `Shared\Channel` to serialise work behind a bounded pool instead.
- **Resources with their own pool semantics.** Many client libraries already pool internally (e.g. Guzzle's connection pool). Stacking a `Shared\Pool` on top is double bookkeeping; prefer the library's own pooling.

## Related

- [Shared State](shared-state.md) — overview and mental model.
- [Shared\Once](shared-once.md) — when you need exactly one resource (not a pool of N).
- [Shared\Channel](shared-channel.md) — pair with a pool for producer/consumer pipelines.
- [Shared\Map](shared-map.md) — one `Pool` per tenant keyed by name.
- [Worker Mode](../features/worker-mode.md) — pool handles across requests within one worker thread.
