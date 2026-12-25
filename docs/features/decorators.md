---
title: Decorators
description: Intercept PHP function and method calls with attribute-based decorators for logging, timing, caching, and access control.
---

# Decorators

OxPHP decorators intercept PHP function and method calls using PHP 8 attributes. Add an attribute to any function or method, and OxPHP calls your decorator's `before()` and `after()` methods around every invocation — with zero changes to the original code.

## How It Works

1. **Define** a concrete decorator class (not abstract, not an enum) that implements `OxPHP\Decorator\AttributeInterface` and is annotated with `#[Attribute]`
2. **Register** it once at bootstrap with `oxphp_register_decorator(ClassName::class)`
3. **Apply** the attribute to any function, method, or class
4. On the first call to a function with an attribute, OxPHP looks up which of its attributes are registered decorators
5. On every subsequent call, `before()` runs before the function and `after()` runs after it returns or throws, with the exceptions listed under [Multiple Decorators](#multiple-decorators)

## Writing a Decorator

A decorator class needs two things: the `#[Attribute]` annotation and the `AttributeInterface` implementation.

```php
<?php

use OxPHP\Decorator\AttributeInterface;
use OxPHP\Decorator\Context;

#[Attribute(Attribute::TARGET_FUNCTION | Attribute::TARGET_METHOD)]
class Timer implements AttributeInterface
{
    private float $start;

    public function __construct(
        public readonly string $label = '',
    ) {}

    public function before(Context $ctx): void
    {
        $this->start = hrtime(true);
    }

    public function after(Context $ctx): void
    {
        $elapsed = (hrtime(true) - $this->start) / 1e6;
        error_log(sprintf('[Timer] %s: %.2fms', $this->label ?: $ctx->target, $elapsed));
    }
}
```

Register the decorator during bootstrap, before any decorated function is called:

```php
<?php
require __DIR__ . '/../vendor/autoload.php';

oxphp_register_decorator(Timer::class);
```

Apply it to functions and methods:

```php
<?php

#[Timer]
function processOrder(int $orderId): void
{
    // Timer::before() runs before this
    // Timer::after() runs after this
}

#[Timer(label: 'db-query')]
function fetchUser(int $id): array
{
    return $db->query('SELECT * FROM users WHERE id = ?', [$id]);
}

class PaymentService
{
    #[Timer(label: 'payment')]
    public function charge(float $amount): bool
    {
        // ...
    }
}
```

The attribute's arguments reach the decorator's constructor as `ReflectionAttribute::newInstance()` passes them: named arguments by name, and `self::` in an argument means the decorated method's class, as it does in the method's body.

### Class-Level Decorators

Apply an attribute to a class to decorate all its methods:

```php
<?php

#[Attribute(Attribute::TARGET_CLASS | Attribute::TARGET_METHOD)]
class Audit implements AttributeInterface
{
    public function before(Context $ctx): void
    {
        error_log("Calling {$ctx->target}");
    }

    public function after(Context $ctx): void
    {
        $status = $ctx->hasResult() ? 'ok' : 'error';
        error_log("Finished {$ctx->target}: {$status}");
    }
}

// Register
oxphp_register_decorator(Audit::class);

// Every method in this class is now audited
#[Audit]
class OrderService
{
    public function create(array $data): int { /* ... */ }
    public function cancel(int $id): void { /* ... */ }
}
```

The class is the one the method is declared in. A closure declared in one of its methods counts as one of them. One declared outside any class, or in a class with no attributes, and bound to it with `Closure::bind()` does not: only an attribute of the closure's own decorates it.

An attribute on a parameter, a promoted constructor parameter included, does not decorate the function.

## The Context Object

Both `before()` and `after()` receive an `OxPHP\Decorator\Context` object with information about the decorated call.

### Properties

| Property | Type | Description |
|----------|------|-------------|
| `$target` | `string` | Full target name: `App\Service::method` or `my_function` |
| `$class` | `string` | Class name, or `""` for standalone functions |
| `$method` | `string` | Method name, or `""` for standalone functions |
| `$function` | `string` | Function name for standalone functions, or `""` for methods |
| `$objectId` | `int` | `spl_object_id()` of the called object, `0` for functions and static methods |
| `$requestId` | `string` | Current request ID |
| `$traceId` | `string` | Current W3C trace ID. Empty string when distributed tracing is not active |

### Methods

| Method | Available in | Description |
|--------|-------------|-------------|
| `getParams(): array` | `before()` and `after()`, and a `Fiber` they start or resume | Arguments passed to the decorated function. Read anywhere else — after the call has ended, on another thread, in another `Fiber` — returns an empty array |
| `getResult(): mixed` | `after()` only | Return value of the decorated function. Returns `null` in `before()` or after an exception |
| `hasResult(): bool` | `after()` only | `true` if the function returned successfully without throwing |

### Inspecting Arguments

`getParams()` returns the arguments as a numerically-indexed array. `before()` runs once the function has received its parameters, so in `before()` the values are those the function sees: converted to the declared types, with the arguments past the declared parameters at the end. Parameters the call left to their defaults are not among them, except those before a later one passed by name: for `function f($a = 1, $b = 2)`, `f(b: 5)` gives `[1, 5]`. A call with too few arguments or one of the wrong type fails with its `ArgumentCountError` or `TypeError` before any decorator runs. In a constructor, promoted properties are already set when `before()` runs.

```php
<?php

#[Attribute(Attribute::TARGET_FUNCTION)]
class ValidateArgs implements AttributeInterface
{
    public function before(Context $ctx): void
    {
        $params = $ctx->getParams();
        foreach ($params as $i => $value) {
            if ($value === null) {
                throw new \InvalidArgumentException(
                    "Argument {$i} of {$ctx->target} must not be null"
                );
            }
        }
    }

    public function after(Context $ctx): void {}
}
```

## Multiple Decorators

Stack multiple decorators on the same function. They execute in declaration order for `before()` and reverse order for `after()`:

```php
<?php

#[RateLimit(maxCalls: 100, windowSeconds: 60)]
#[Timer]
#[Cache(ttl: 300)]
function getProduct(int $id): array
{
    // Execution order:
    // 1. RateLimit::before()
    // 2. Timer::before()
    // 3. Cache::before()
    // 4. getProduct() executes
    // 5. Cache::after()
    // 6. Timer::after()
    // 7. RateLimit::after()
}
```

`after()` runs when the decorated function throws as well as when it returns, with `hasResult()` returning `false`, and the caller then receives the function's exception. An exception thrown by `after()` while the function's exception is on its way to the caller is discarded, and the remaining `after()` calls still run. When the function returned, an exception from `after()` reaches the caller instead of the result, and the decorators declared before the one that threw get no `after()`.

If `before()` throws an exception, the call is refused: none of the decorated function's body runs — not its first statement, not its own `try`, `catch` or `finally` — and the caller receives the exception. `after()` runs in reverse order on the decorators that completed their `before()`, and **not** on the decorator whose `before()` threw; an exception one of them throws is discarded. A decorator whose constructor throws refuses the call the same way, with the constructor's exception — for example `ArgumentCountError`, or the `Error` an attribute argument naming a parameter the constructor does not have raises. A decorator class that cannot be found takes no part in the call; an exception an autoloader throws while looking for it refuses the call.

For a generator each resume by `current()`, `next()`, `send()` or `foreach` is a call. When a `yield` or `yield from` throws an exception the generator catches — `Generator::throw()` puts one into a `yield`, and the generator or iterator a `yield from` reads from can throw one of its own — what the generator then runs, up to its next `yield` or its end, belongs to no call: it gets no `before()` and no `after()`, a value it returns there included, and no `#[Trace]` span. At a `yield from`, `hasResult()` returns `false` in `after()`. A refused resume receives the exception where the generator is paused: before its first statement on the first resume, and at the `yield` it stopped at after that, as `Generator::throw()` delivers one, so a `try` around that `yield` can catch it.

An exception `after()` throws at a `yield` goes to the caller that resumed the generator. The generator ends there: its `finally` blocks run, but none of its own `catch` blocks sees the exception, and the yielded value is lost. A generator destroyed while it is paused runs its `finally` blocks with no `before()` and no `after()`.

A call that a fatal error ends — `max_execution_time` running out, a compile error in a file it includes — does not return, and `after()` is not called for it. Neither is it for a call that a stream's flush ends when the stream's client has gone (see [Detecting client disconnects](sse.md#detecting-client-disconnects)). In worker mode, a decorated call in the script around `oxphp_worker()` that is still running when the worker recovers from a fatal error raised between requests, in a destructor the garbage collector runs there for example, counts as ended by that error: it gets no `after()` when it later returns.

A call that `exit()` or `die()` ends inside the decorated function, nested calls included, or that a `Fiber` suspended inside it ends by being destroyed, does not return, and `after()` is not called for it. The request ends as `exit()` ends any request: its shutdown functions run and the response is sent. A script that destroys such a fiber carries on from there. Unlike `exit()`, destroying the fiber runs the `finally` blocks it was suspended in. A `finally` block of the decorated function itself that returns makes the call return as usual, and `after()` is called. One that throws ends the call with that exception. A `finally` block that returns from a function the decorated one called returns from that function only: the decorated function goes on running in the fiber being destroyed, and its next `Fiber::suspend()` throws a `FiberError`.

## Stopping Execution

A decorator can refuse a call by throwing `OxPHP\Decorator\RejectedException` from `before()`. The exception propagates to the caller, and the decorated function does not run:

```php
<?php

#[Attribute(Attribute::TARGET_METHOD)]
class RequireRole implements AttributeInterface
{
    public function __construct(
        public readonly string $role,
    ) {}

    public function before(Context $ctx): void
    {
        if (!current_user_has_role($this->role)) {
            throw new \OxPHP\Decorator\RejectedException(
                "Access denied: requires role '{$this->role}'"
            );
        }
    }

    public function after(Context $ctx): void {}
}
```

## Worker Mode Behavior

In worker mode a decorator instance lives as long as the worker. The instance cache is kept per worker and is not cleared between the requests it serves: an instance goes when the worker stops or is replaced, or, once the code it decorates is freed, as `eval()` code can be, the next time the worker creates a decorator instance. In the other modes every request starts with fresh instances. In worker mode this means:

- Constructor logic runs once per decorated function per worker — at that function's first call on the worker — and the attribute arguments are evaluated then
- Instance state in properties carries over from one request to the next, and those requests can come from different clients: keep nothing that belongs to one request in a property past the call that set it
- Do not call `oxphp_http_request()` in the constructor. That object belongs to the request the constructor ran in, so in every later request its methods throw `NoActiveRequestException`. Call it in `before()` or `after()`, which run in the request of the call they wrap

Design decorators to be stateless between calls. One instance serves every call of the function it decorates, and those calls can overlap: a recursive call, a call suspended in a `Fiber` while another one runs, and calls from the requests a worker serves at the same time while one of them waits (see [Fiber Multiplexing](fiber-multiplexing.md)). A single property set in `before()` and read in `after()` is overwritten by the call that began next. To carry state from `before()` to `after()` of the same call, keep one stack per `Fiber`: a call's `before()` and `after()` run on the same fiber, and the calls on one fiber end in the reverse order they began.

```php
<?php

#[Attribute(Attribute::TARGET_METHOD)]
class RequestTimer implements AttributeInterface
{
    /** @var array<int, list<int>> start times of the open calls, per fiber */
    private array $starts = [];

    public function before(Context $ctx): void
    {
        $this->starts[self::fiber()][] = hrtime(true);
    }

    public function after(Context $ctx): void
    {
        $fiber = self::fiber();
        $elapsedMs = (hrtime(true) - array_pop($this->starts[$fiber])) / 1e6;
        if ($this->starts[$fiber] === []) {
            unset($this->starts[$fiber]);
        }
        // ...
    }

    private static function fiber(): int
    {
        $fiber = \Fiber::getCurrent();
        return $fiber === null ? 0 : spl_object_id($fiber);
    }
}
```

`after()` is not called for a call that `exit()` or a fatal error ends, so the start time of such a call stays in `$starts` for as long as the instance lives. The calls that follow are still timed correctly, but in a worker each call ended that way adds one more entry. Do not use this pattern on code that regularly ends in `exit()`, or to hold anything larger than a number.

## Built-in Decorators

### #[OxPHP\Apm\Trace]

When the APM plugin is enabled (`OTEL_APM_ENABLED=true`), OxPHP registers a built-in decorator for the `#[OxPHP\Apm\Trace]` attribute. It automatically creates a span on function entry and closes it on exit — no manual `oxphp_apm_start()` / `oxphp_apm_end()` calls needed.

```php
<?php
use OxPHP\Apm\Trace;

#[Trace]
function processOrder(int $orderId): void
{
    // A span named "processOrder" is created automatically.
    // If this function throws, the span is marked as error
    // and an "exception" event is recorded with the class name.
}

class PaymentService
{
    #[Trace]
    public function charge(float $amount): bool
    {
        // Span named "PaymentService::charge"
        return true;
    }

    #[Trace(name: 'payment.refund')]
    public function refund(float $amount): bool
    {
        // Span named "payment.refund"
        return true;
    }
}
```

A call ended by `exit()` or `die()`, or by the destruction of a `Fiber` suspended inside it, closes its span as a call that finished: no error status, no `exception` event. A call ended by running past `memory_limit`, or ended in one of those ways while that overrun is still unwinding the request, closes its span with an error status and without an `exception` event, as there is no exception to describe.

The `#[Trace]` attribute targets both functions and methods. It works on user-defined PHP code (not internal C functions — those are handled by the APM auto-instrumentation hooks).

No `oxphp_register_decorator()` call is needed — the APM plugin registers this decorator automatically during server initialization. The decorator is available in both standard and worker modes.

For more on APM tracing, see [Distributed Tracing & APM](distributed-tracing.md).

## Limitations

- **User functions only** — built-in PHP functions cannot be decorated. Only functions and methods defined in PHP code are interceptable. Code an extension loads already compiled, as the loader of an encoder does, is not interceptable either
- **Registration before first call** — decorators must be registered before the first invocation of any function they target. Register during bootstrap
- **Missing return value** — a function with a declared return type that ends without a `return` ends its call for the decorators first, with `hasResult()` returning `false`, and only then throws the `TypeError`: `#[Trace]` does not record it as an error
- **Backtraces** — a backtrace taken in `before()` or `after()` can show an internal `oxphp_decorator_*()` function between the decorator and the decorated function
- **`assert()` messages** — PHP builds the message of a failed `assert()` from the code as OxPHP compiles it. When the asserted expression contains a closure or an arrow function that has an attribute, or that is written in a trait or in a class with an attribute, the message shows `oxphp_decorator_*()` calls in its body. The assertion itself works as written
- **`declare(ticks)`** — in a file that declares ticks, each call that ends without a `return`, of a function or method that has an attribute or whose class or trait has one, gives one more tick than PHP would. It comes after the function's `after()` calls
- **Scalar constructor arguments** — attribute constructor arguments are evaluated once at first call. Complex expressions or runtime values in attributes are not supported
- **Max 256 nesting levels** — up to 256 decorated calls can be open at once on one stack: the request's, or a `Fiber`'s. A call past that is refused with `OxPHP\Decorator\StackOverflowException`
- **Up to 8 built-in decorators per call** — of the server's own decorators (`OxPHP\Profile\Mark`, `SlowThreshold`, `MemoryThreshold`, `OxPHP\Apm\Trace`), the first 8 on a function take part in each call; the ones past the eighth are not run

## Troubleshooting

### Decorator not intercepting calls

The decorator is registered after the function was already called, or the attribute is not recognized.

**Check:** Ensure `oxphp_register_decorator()` is called before any decorated function is invoked. In worker mode, register in the outer scope before `oxphp_worker()`.

### "Class not found" when registering

The decorator class is not loaded when `oxphp_register_decorator()` is called.

**Fix:** Ensure the autoloader is registered first:

```php
<?php
require __DIR__ . '/../vendor/autoload.php';

// Now the class can be found
oxphp_register_decorator(Timer::class);
```

### Constructor arguments not updating between requests

Attribute arguments are source-level literals, evaluated when the decorator instance is constructed: at the decorated function's first call in each request, or in worker mode its first call on each worker. They are not runtime values, so mutating application data cannot change them — they only change when you edit the attribute in code.

**Fix:** Use `before()` for per-request initialization, not the constructor. The constructor should only accept the static configuration declared in the attribute.

## PHP Examples

### Caching Decorator

```php
<?php

#[Attribute(Attribute::TARGET_FUNCTION | Attribute::TARGET_METHOD)]
class Cache implements AttributeInterface
{
    private static array $store = [];

    public function __construct(
        public readonly int $ttl = 60,
    ) {}

    public function before(Context $ctx): void
    {
        $key = $ctx->target . ':' . serialize($ctx->getParams());
        if (isset(self::$store[$key]) && self::$store[$key]['expires'] > time()) {
            // Skip function execution — return cached value
            // Note: you cannot short-circuit execution from PHP decorators.
            // Use this pattern with an external cache check in the function itself.
        }
    }

    public function after(Context $ctx): void
    {
        if ($ctx->hasResult()) {
            $key = $ctx->target . ':' . serialize($ctx->getParams());
            self::$store[$key] = [
                'value' => $ctx->getResult(),
                'expires' => time() + $this->ttl,
            ];
        }
    }
}
```

### Logging Decorator with Request Context

```php
<?php

#[Attribute(Attribute::TARGET_METHOD)]
class LogCall implements AttributeInterface
{
    public function before(Context $ctx): void
    {
        error_log(json_encode([
            'event' => 'call_start',
            'target' => $ctx->target,
            'request_id' => $ctx->requestId,
            'params' => $ctx->getParams(),
        ]));
    }

    public function after(Context $ctx): void
    {
        error_log(json_encode([
            'event' => 'call_end',
            'target' => $ctx->target,
            'request_id' => $ctx->requestId,
            'success' => $ctx->hasResult(),
        ]));
    }
}
```

## See Also

- [PHP Functions](../php/functions.md) -- `oxphp_register_decorator()` reference
- [Worker Mode](worker-mode.md) -- how persistent workers affect decorator instance lifetime
- [Distributed Tracing](distributed-tracing.md) -- using decorators with trace context for custom spans
