<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('userland_fibers_interleave_decorated_calls', 'decorators');

// Decorated calls on two stacks that end out of order: a() is suspended inside
// a Fiber, b() starts on the main stack and resumes it, a() returns before b()
// does. Each call gets after() once, with its own target and arguments, and a
// Rust decorator ends each call it began.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class InterleaveProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "before:{$ctx->target}:" . $ctx->getParams()[0];
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "after:{$ctx->target}:" . $ctx->getParams()[0];
    }
}

oxphp_register_decorator(InterleaveProbe::class);

#[InterleaveProbe]
#[\OxPHP\Test\Mark('mark-a')]
function interleave_a(int $x): int
{
    \Fiber::suspend();
    return $x;
}

#[InterleaveProbe]
#[\OxPHP\Test\Mark('mark-b')]
function interleave_b(int $x, \Fiber $fiber): int
{
    $fiber->resume();
    return $x;
}

\OxPHP\Test\decorator_outcomes();
$fiber = new \Fiber(static fn (): int => interleave_a(1));
$fiber->start();
$t->assertSame('b() returns', interleave_b(2, $fiber), 2);
$t->assertSame('a() returned inside the fiber', $fiber->getReturn(), 1);

$t->assertSame(
    'each call gets its own after(), in the order the calls ended',
    InterleaveProbe::$log,
    ['before:interleave_a:1', 'before:interleave_b:2', 'after:interleave_a:1', 'after:interleave_b:2']
);
$t->assertSame(
    'the Rust decorator ends each call it began, in the order they ended',
    \OxPHP\Test\decorator_outcomes(),
    'mark-a:ok,mark-b:ok'
);
$t->done();
