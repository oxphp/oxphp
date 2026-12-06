<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('after_called_when_the_function_throws', 'decorators');

// A decorated function that throws still gets after(), with hasResult() false,
// in reverse order of before(). The caller then receives the exception the body
// threw. An exception after() throws while the body's is in flight is dropped,
// and the remaining after() calls still run. On a normal return, an exception
// from after() reaches the caller and the after() calls outside it are skipped.

#[\Attribute(\Attribute::TARGET_FUNCTION | \Attribute::IS_REPEATABLE)]
class ThrowProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function __construct(public string $tag = 'p', public bool $throwInAfter = false)
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "before:{$this->tag}";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "after:{$this->tag}:" . ($ctx->hasResult() ? 'result' : 'no-result');
        if ($this->throwInAfter) {
            throw new \LogicException("thrown by after() of {$this->tag}");
        }
    }
}

oxphp_register_decorator(ThrowProbe::class);

#[ThrowProbe('outer')]
#[ThrowProbe('inner')]
function throw_probe_throws(int $x): int
{
    try {
        ThrowProbe::$log[] = 'body';
        throw new \DomainException("from body {$x}");
    } finally {
        ThrowProbe::$log[] = 'own-finally';
    }
}

#[ThrowProbe('outer')]
#[ThrowProbe('inner', throwInAfter: true)]
function throw_probe_throws_and_after_throws(int $x): int
{
    throw new \DomainException("from body {$x}");
}

#[ThrowProbe('outer')]
#[ThrowProbe('inner', throwInAfter: true)]
function throw_probe_returns_and_after_throws(int $x): int
{
    return $x;
}

// 1. The body throws: both after() run, inner first, without a result, and
//    after the body's own finally.
$caught = null;
try {
    throw_probe_throws(1);
} catch (\DomainException $e) {
    $caught = $e;
}
$t->assertSame('the caller gets the exception the body threw', $caught?->getMessage(), 'from body 1');
$t->assertSame(
    'after() runs for a throwing body, in reverse order, after its finally',
    ThrowProbe::$log,
    ['before:outer', 'before:inner', 'body', 'own-finally', 'after:inner:no-result', 'after:outer:no-result']
);

// 2. The caller keeps running where its catch left it, call after call.
ThrowProbe::$log = [];
$messages = [];
for ($i = 0; $i < 3; $i++) {
    try {
        throw_probe_throws($i);
        $messages[] = 'returned';
    } catch (\DomainException $e) {
        $messages[] = $e->getMessage();
    }
}
$t->assertSame('each call throws to the caller', $messages, ['from body 0', 'from body 1', 'from body 2']);
$t->assertCount('every call got both after()', array_filter(ThrowProbe::$log, fn ($l) => str_starts_with($l, 'after:')), 6);

// 3. after() throws while the body's exception is in flight: dropped, and the
//    outer after() still runs.
ThrowProbe::$log = [];
$caught = null;
try {
    throw_probe_throws_and_after_throws(2);
} catch (\Throwable $e) {
    $caught = $e;
}
$t->assertSame('the caller gets the body\'s exception, not after()\'s', $caught?->getMessage(), 'from body 2');
$t->assertNull('no exception is chained onto the body\'s', $caught?->getPrevious());
$t->assertSame(
    'the outer after() runs after the inner one threw',
    ThrowProbe::$log,
    ['before:outer', 'before:inner', 'after:inner:no-result', 'after:outer:no-result']
);

// 4. Normal return, after() throws: that exception reaches the caller and the
//    outer after() does not run.
ThrowProbe::$log = [];
$caught = null;
try {
    throw_probe_returns_and_after_throws(3);
} catch (\Throwable $e) {
    $caught = $e;
}
$t->assertSame('after()\'s exception reaches the caller on a normal return', $caught?->getMessage(), 'thrown by after() of inner');
$t->assertSame(
    'after() of the outer decorator is skipped once an inner one threw',
    ThrowProbe::$log,
    ['before:outer', 'before:inner', 'after:inner:result']
);

// 5. Generator::throw() resumes a decorated generator with the exception already
//    in flight: the generator catches it at the yield it is paused at and goes
//    on, and every before() still has its after().
#[ThrowProbe('gen')]
function throw_probe_generator(): \Generator
{
    try {
        yield 1;
    } catch (\DomainException $e) {
        ThrowProbe::$log[] = 'caught:' . $e->getMessage();
    }
    yield 2;
}

ThrowProbe::$log = [];
$gen = throw_probe_generator();
$gen->current();
$next = $gen->throw(new \DomainException('into the generator'));
$t->assertSame('Generator::throw(): the generator goes on to its next yield', $next, 2);
$t->assertContains(
    'Generator::throw(): caught at the yield',
    implode(',', ThrowProbe::$log),
    'caught:into the generator'
);
$t->assertSame(
    'Generator::throw(): before() and after() stay paired',
    count(array_filter(ThrowProbe::$log, fn ($l) => str_starts_with($l, 'after:'))),
    count(array_filter(ThrowProbe::$log, fn ($l) => str_starts_with($l, 'before:')))
);

$t->done();
