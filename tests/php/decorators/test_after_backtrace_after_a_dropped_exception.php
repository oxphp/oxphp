<?php

declare(strict_types=1);

// A function that throws, with two decorators. The inner one's after() throws as
// well, and that exception is dropped: the caller is owed the function's. The
// outer after() then takes a backtrace, which shows the call stopped where the
// function threw, not where the dropped exception was thrown.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('after_backtrace_after_a_dropped_exception', 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class BacktraceOuterDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static ?int $line = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        // The frame of this after() names the line its caller, the decorated
        // call, stopped at.
        foreach (debug_backtrace() as $frame) {
            if (($frame['class'] ?? '') === self::class && $frame['function'] === 'after') {
                self::$line = $frame['line'] ?? null;
            }
        }
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class BacktraceInnerDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static ?int $throwLine = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$throwLine = __LINE__ + 1;
        throw new \LogicException('from the inner after()');
    }
}

oxphp_register_decorator(BacktraceOuterDecorator::class);
oxphp_register_decorator(BacktraceInnerDecorator::class);

$functionThrowLine = null;

#[BacktraceOuterDecorator]
#[BacktraceInnerDecorator]
function backtrace_throws(): void
{
    global $functionThrowLine;
    $functionThrowLine = __LINE__ + 1;
    throw new \RuntimeException('from the function');
}

try {
    backtrace_throws();
    $caught = null;
} catch (\Throwable $e) {
    $caught = $e->getMessage();
}

$t->assertSame('the caller gets the function\'s exception', $caught, 'from the function');
$t->assertNotEqual('the inner after() threw on another line', BacktraceInnerDecorator::$throwLine, $functionThrowLine);
$t->assertSame(
    'the outer after() sees the call where the function threw',
    BacktraceOuterDecorator::$line,
    $functionThrowLine
);

$t->done();
