<?php

declare(strict_types=1);

// A fatal error inside a decorated call abandons its frame: the call never
// returns or throws. after() is not called for it, and a Rust decorator is told
// the call failed. ?in=fiber makes the call inside a Fiber, whose frames the
// engine closes as the Fiber dies; otherwise it is made directly in the request.
// ?in=after makes the call return and its after() raise the fatal: the Rust
// decorator, which ended before after() ran, is told once that it succeeded.
//
// The shutdown function that reports is registered before TestCase's own, which
// would otherwise report the fatal as the test's error and end the request.

ini_set('display_errors', '0');

$mode = match ($_GET['in'] ?? '') {
    'fiber' => 'fiber',
    'after' => 'after',
    default => 'request',
};
$t = null;
register_shutdown_function(static function () use (&$t, $mode): void {
    if ($mode === 'after') {
        $t->assertSame('the body returned, and after() ran up to the fatal', FatalProbeDecorator::$log, ['before', 'body', 'after']);
        $t->assertSame(
            'the Rust decorator is told once that the call succeeded',
            \OxPHP\Test\decorator_outcomes(),
            'fatal-probe:ok'
        );
        $t->done();
        return;
    }
    $t->assertSame(
        'the body ran up to the fatal, and after() was not called',
        FatalProbeDecorator::$log,
        ['before', 'body']
    );
    $t->assertSame(
        'the Rust decorator is told the call failed',
        \OxPHP\Test\decorator_outcomes(),
        'fatal-probe:fail'
    );
    $t->done();
});

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase("fatal_in_a_decorated_function_{$mode}", 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class FatalProbeDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];
    public static bool $fatalInAfter = false;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'before';
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'after';
        if (self::$fatalInAfter) {
            fatal_probe_compile_error();
        }
    }
}

oxphp_register_decorator(FatalProbeDecorator::class);

// Declaring the same class twice is E_COMPILE_ERROR: a fatal no handler
// intercepts.
function fatal_probe_compile_error(): void
{
    require __DIR__ . '/../breaker/breaker_redeclare.php';
    require __DIR__ . '/../breaker/breaker_redeclare.php';
}

#[FatalProbeDecorator]
#[\OxPHP\Test\Mark('fatal-probe')]
function fatal_probe_dies(int $x): void
{
    FatalProbeDecorator::$log[] = 'body';
    fatal_probe_compile_error();
}

#[FatalProbeDecorator]
#[\OxPHP\Test\Mark('fatal-probe')]
function fatal_probe_returns(int $x): int
{
    FatalProbeDecorator::$log[] = 'body';
    return $x;
}

\OxPHP\Test\decorator_outcomes();

if ($mode === 'after') {
    FatalProbeDecorator::$fatalInAfter = true;
    fatal_probe_returns(1);
} elseif ($mode === 'fiber') {
    $fiber = new \Fiber(static function (): void {
        fatal_probe_dies(1);
    });
    $fiber->start();
} else {
    fatal_probe_dies(1);
}
