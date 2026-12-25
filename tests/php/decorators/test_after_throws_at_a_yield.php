<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('after_throws_at_a_yield', 'decorators');

// An exception after() throws at a yield belongs to whoever resumed the
// generator: the generator's own catch blocks must not see it.

#[\Attribute(\Attribute::TARGET_FUNCTION | \Attribute::TARGET_METHOD)]
final class YieldLimit implements \OxPHP\Decorator\AttributeInterface
{
    /** @var list<string> */
    public static array $log = [];
    /** The call whose after() throws, from 1. */
    public static int $refused = 1;
    public static int $calls = 0;
    public static ?\WeakReference $thrown = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'before';
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'after:' . ($ctx->hasResult() ? json_encode($ctx->getResult()) : 'none');
        if (++self::$calls === self::$refused) {
            $e = new \DomainException('limit');
            self::$thrown = \WeakReference::create($e);
            throw $e;
        }
    }
}

oxphp_register_decorator(YieldLimit::class);

final class YieldNoise
{
    public function __destruct()
    {
        YieldLimit::$log[] = 'destructor';
    }
}

/** Runs $body; returns what it returned or "class: message", and the log. */
$run = static function (callable $body, int $refused = 1): array {
    YieldLimit::$log = [];
    YieldLimit::$refused = $refused;
    YieldLimit::$calls = 0;
    try {
        $outcome = $body();
    } catch (\Throwable $e) {
        $outcome = $e::class . ': ' . $e->getMessage();
        unset($e);
    }
    return [$outcome, implode(' ', YieldLimit::$log)];
};
$limit = 'DomainException: limit';

#[YieldLimit]
function yl_catch(): \Generator
{
    try {
        yield 1;
    } catch (\Throwable $e) {
        YieldLimit::$log[] = 'caught';
        yield 'fallback';
    }
}
$gen = yl_catch();
$t->assertSame('the caller gets it', $run(static fn() => $gen->current()), [$limit, 'before after:1']);
$t->assertFalse('the generator is over', $gen->valid());
$t->assertNull('the exception is released', YieldLimit::$thrown?->get());

// One the caller resumes later, with each way to resume.
#[YieldLimit]
function yl_loop(): \Generator
{
    while (true) {
        try {
            $got = yield 1;
        } catch (\Exception | \Error $e) {
            YieldLimit::$log[] = 'caught';
        }
    }
}
foreach (['next', 'send'] as $how) {
    $gen = yl_loop();
    $t->assertSame("{$how}()", $run(static function () use ($gen, $how) {
        $gen->current();
        $how === 'send' ? $gen->send(5) : $gen->next();
    }, 2), [$limit, 'before after:1 before after:1']);
    $t->assertFalse("{$how}(): the generator is over", $gen->valid());
}
$t->assertSame('foreach', $run(static function () {
    foreach (yl_loop() as $_) {
        YieldLimit::$log[] = 'item';
    }
}, 2), [$limit, 'before after:1 item before after:1']);

#[YieldLimit]
function yl_finally(): \Generator
{
    try {
        try {
            yield 1;
        } catch (\Throwable $e) {
            YieldLimit::$log[] = 'caught';
        } finally {
            YieldLimit::$log[] = 'inner';
        }
    } catch (\Throwable $e) {
        YieldLimit::$log[] = 'caught';
    } finally {
        YieldLimit::$log[] = 'outer';
    }
}
$t->assertSame('finally blocks run', $run(static fn() => yl_finally()->current()), [$limit, 'before after:1 inner outer']);

// PHP 8.6 deprecates a return in a finally as it compiles one.
set_error_handler(static fn(): bool => true, E_DEPRECATED);
$body = eval('return #[YieldLimit] function () { try { yield 1; } finally { return "kept"; } };');
restore_error_handler();
$gen = $body();
$t->assertSame('a finally that returns replaces it', $run(static function () use ($gen) {
    $gen->current();
    return $gen->getReturn();
}), ['kept', 'before after:1']);
$t->assertNull('a finally that returns: the exception is released', YieldLimit::$thrown?->get());

#[YieldLimit]
function yl_finally_throws(): \Generator
{
    try {
        try {
            yield 1;
        } finally {
            throw new \LogicException('from finally');
        }
    } catch (\LogicException $e) {
        YieldLimit::$log[] = 'caught ' . $e->getMessage();
    }
    yield 2;
}
$t->assertSame('a finally that throws replaces it', $run(static fn() => yl_finally_throws()->current()), [2, 'before after:1 caught from finally']);

#[YieldLimit]
function yl_finally_yields(): \Generator
{
    try {
        yield 1;
    } finally {
        yield 'cleanup';
    }
}
$gen = yl_finally_yields();
$t->assertSame('a finally that yields puts it off', $run(static function () use ($gen) {
    YieldLimit::$log[] = $gen->current();
    $gen->next();
}), [$limit, 'before after:1 cleanup before after:none']);
$gen = yl_finally_yields();
$t->assertSame('a finally that yields, then destroyed', $run(static function () use (&$gen) {
    YieldLimit::$log[] = $gen->current();
    $gen = null;
}), [null, 'before after:1 cleanup']);
$t->assertNull('a finally that yields, then destroyed: the exception is released', YieldLimit::$thrown?->get());

// Values the statement and the loops around it hold.
#[YieldLimit]
function yl_held(): \Generator
{
    foreach ([new YieldNoise()] as $k => $_) {
        unset($_);
        try {
            var_dump(new YieldNoise(), yield 1);
        } catch (\Throwable $e) {
            YieldLimit::$log[] = 'caught';
        }
    }
}
$t->assertSame('values held around the yield are freed', $run(static fn() => yl_held()->current()), [$limit, 'before after:1 destructor destructor']);

#[YieldLimit]
function &yl_by_ref(): \Generator
{
    $v = 1;
    try {
        yield $v;
    } catch (\Throwable $e) {
        YieldLimit::$log[] = 'caught';
        yield $v;
    }
}
$t->assertSame('a generator by reference', $run(static fn() => yl_by_ref()->current()), [$limit, 'before after:1']);

#[YieldLimit]
function yl_from(): \Generator
{
    try {
        yield from [1, 2];
    } catch (\Throwable $e) {
        YieldLimit::$log[] = 'caught';
        yield 'fallback';
    }
}
$t->assertSame('yield from', $run(static fn() => yl_from()->current()), [$limit, 'before after:none']);

// To an undecorated generator that delegates, it is an exception of the inner one.
function yl_outer(): \Generator
{
    try {
        yield from yl_catch();
    } catch (\DomainException $e) {
        yield 'outer caught ' . $e->getMessage();
    }
}
$t->assertSame('a delegating generator is the caller', $run(static fn() => yl_outer()->current()), ['outer caught limit', 'before after:1']);

$t->assertSame('an arrow function', $run(static fn() => (#[YieldLimit] fn() => yield 1)()->current()), [$limit, 'before after:1']);

#[YieldLimit]
function yl_return(): \Generator
{
    try {
        return 1;
        yield;
    } catch (\Throwable $e) {
        YieldLimit::$log[] = 'caught';
    }
}
$t->assertSame('at the return', $run(static fn() => yl_return()->current()), [$limit, 'before after:1']);

// An exception of the generator itself is still its own to catch.
#[YieldLimit]
function yl_own(): \Generator
{
    try {
        $x = yield 1;
        throw new \RuntimeException('own');
    } catch (\RuntimeException $e) {
        yield 'caught ' . $e->getMessage();
    }
}
$t->assertSame('the generator still catches its own', $run(static function () {
    $gen = yl_own();
    $gen->current();
    return $gen->send(null);
}, 0), ['caught own', 'before after:1 before after:"caught own"']);

$gen = yl_finally();
$t->assertSame('destroyed while paused: finally runs in no call', $run(static function () use (&$gen) {
    $gen->current();
    $gen = null;
}, 0), [null, 'before after:1 inner outer']);

// What ends a destroyed fiber is not taken for an exception kept back.
$t->assertSame('a fiber destroyed in after()', $run(static function () {
    $fiber = new \Fiber(static function () {
        foreach ((#[YieldLimit] function () {
            try {
                \Fiber::suspend();
                yield 1;
            } catch (\Throwable $e) {
                YieldLimit::$log[] = 'caught';
            } finally {
                YieldLimit::$log[] = 'finally';
            }
        })() as $_) {
        }
    });
    $fiber->start();
    unset($fiber);
    gc_collect_cycles();
}, 0), [null, 'before finally']);

$t->done();
