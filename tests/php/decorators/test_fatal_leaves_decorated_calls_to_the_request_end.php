<?php

declare(strict_types=1);

// A shutdown function fatals inside a decorated call, after the engine's walk of
// the calls a bailout abandons. The fatal skips the destructors, which leaves
// Fibers suspended inside other decorated calls never destroyed, one of them in
// a closure of eval() code, which the engine frees as the request ends. Every
// one of these calls ends with the request, and a Rust decorator is told each
// failed. That happens after
// this request has answered: the next line of the suite,
// decorators/test_calls_a_fatal_left_end_with_the_request, reads what the
// decorator was told.

ini_set('display_errors', '0');

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('fatal_leaves_decorated_calls_to_the_request_end', 'decorators');

final class LeftByAFatal
{
    public static array $log = [];
}

// Declaring the same class twice is E_COMPILE_ERROR: a fatal no handler
// intercepts.
function left_by_a_fatal_compile_error(): void
{
    require __DIR__ . '/../breaker/breaker_redeclare.php';
    require __DIR__ . '/../breaker/breaker_redeclare.php';
}

#[\OxPHP\Test\Mark('suspended-in-a-fiber')]
function left_by_a_fatal_suspends(): void
{
    LeftByAFatal::$log[] = 'suspended';
    \Fiber::suspend();
    LeftByAFatal::$log[] = 'resumed';
}

// A closure, not a named function: a release build ends the request without
// freeing the code of named functions, only that of the closures it frees.
$suspendsInEvalCode = eval(<<<'PHP'
    return #[\OxPHP\Test\Mark('suspended-in-eval-code')] static function (): void {
        LeftByAFatal::$log[] = 'suspended in eval code';
        \Fiber::suspend();
    };
    PHP);

#[\OxPHP\Test\Mark('fataled-in-shutdown')]
function left_by_a_fatal_in_shutdown(): void
{
    left_by_a_fatal_compile_error();
}

\OxPHP\Test\decorator_outcomes();

// Runs after done() below has answered, and after TestCase's own shutdown
// function, which would report the fatal as the test's error.
register_shutdown_function('left_by_a_fatal_in_shutdown');

$fiber = new \Fiber('left_by_a_fatal_suspends');
$fiber->start();
$evalFiber = new \Fiber($suspendsInEvalCode);
$evalFiber->start();

$t->assertSame('the Fibers stopped inside their decorated calls', LeftByAFatal::$log, ['suspended', 'suspended in eval code']);
$t->assertSame('nothing has ended yet', \OxPHP\Test\decorator_outcomes(), '');
$t->done();
