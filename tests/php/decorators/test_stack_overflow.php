<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('stack_overflow', 'decorators');

// At most 256 decorated calls can be open at once on one stack (the request's,
// or a Fiber's). A call past that is refused with
// OxPHP\Decorator\StackOverflowException, which propagates out of the deepest
// decorated call and is catchable by the caller with a normal try/catch,
// exactly like RejectedException.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class CountingDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static int $beforeCalls = 0;
    public static int $afterCalls = 0;
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$beforeCalls++;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$afterCalls++;
        self::$log[] = 'after:' . $ctx->getParams()[0];
    }
}

oxphp_register_decorator(CountingDecorator::class);

#[CountingDecorator]
function ox_recurse_decorated(int $depth): int
{
    try {
        if ($depth <= 0) {
            return 0;
        }
        return ox_recurse_decorated($depth - 1) + 1;
    } finally {
        CountingDecorator::$log[] = "finally:{$depth}";
    }
}

// Sanity: a safe nesting depth (well under 256) returns normally and never
// throws — the limit must not fire for ordinary nesting. On the non-throwing
// path every before() is matched by an after(), so the counters stay equal.
CountingDecorator::$beforeCalls = 0;
CountingDecorator::$afterCalls = 0;
$safe = null;
$safeError = null;
try {
    $safe = ox_recurse_decorated(10);
} catch (\Throwable $e) {
    $safeError = $e;
}
$t->assertNull('safe depth (10) does not throw', $safeError);
$t->assertSame('safe depth returns correct result', $safe, 10);
$t->assertGreaterThan('decorators actually ran at safe depth', CountingDecorator::$beforeCalls, 0);
$t->assertSame(
    'before()/after() balanced on the non-throwing path',
    CountingDecorator::$afterCalls,
    CountingDecorator::$beforeCalls
);

// Overflow: nesting past 256 decorated calls must throw StackOverflowException,
// caught here by the top-level caller.
CountingDecorator::$beforeCalls = 0;
CountingDecorator::$afterCalls = 0;
CountingDecorator::$log = [];
$caught = null;
try {
    ox_recurse_decorated(300);
} catch (\OxPHP\Decorator\StackOverflowException $e) {
    $caught = $e;
}

$t->assertNotNull('StackOverflowException thrown beyond 256 nesting levels', $caught);
$t->assertInstanceOf(
    'caught exception is StackOverflowException',
    $caught,
    \OxPHP\Decorator\StackOverflowException::class
);
$t->assertContains(
    'exception message describes the overflow',
    $caught?->getMessage() ?? '',
    'stack overflow'
);

// before() ran for every frame that fit under the limit (proving the overflow
// path executed deep, not a spurious early throw), and each of those frames
// gets its after() as the exception unwinds it. The refused call ran no
// before(), and gets no after().
$t->assertSame('before() ran for every frame under the limit', CountingDecorator::$beforeCalls, 256);
$t->assertSame(
    'after() runs for every frame the overflow unwinds',
    CountingDecorator::$afterCalls,
    CountingDecorator::$beforeCalls
);

// Each frame's after() comes after its own finally: the refused call, which
// has no record, does not end the call below it.
$expected = [];
for ($depth = 45; $depth <= 300; $depth++) {
    $expected[] = "finally:{$depth}";
    $expected[] = "after:{$depth}";
}
$t->assertSame('each frame unwinds through its finally, then its own after()', CountingDecorator::$log, $expected);

$t->done();
