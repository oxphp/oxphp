<?php

declare(strict_types=1);
declare(ticks=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('results_under_ticks', 'decorators');

// Under declare(ticks) PHP puts an opcode after every statement, also between
// the end of a function's body and the return it adds there. after() must still
// be told that the call returned.

#[\Attribute(\Attribute::TARGET_ALL)]
final class TicksProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $results = [];

    public function before(\OxPHP\Decorator\Context $ctx): void {}

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$results[] = $ctx->hasResult() ? [$ctx->getResult()] : 'none';
    }
}

oxphp_register_decorator(TicksProbe::class);

#[TicksProbe]
function ticks_void(): void
{
    $x = 1;
}

#[TicksProbe]
function ticks_untyped()
{
    $x = 1;
}

#[TicksProbe]
function ticks_empty(): void {}

#[TicksProbe]
function &ticks_by_reference()
{
    $x = 1;
}

#[TicksProbe]
function ticks_some_paths(bool $early)
{
    if ($early) {
        return 'early';
    }
    $x = 1;
}

#[TicksProbe]
function ticks_finally(): void
{
    try {
        $x = 1;
    } finally {
        $x = 2;
    }
}

#[TicksProbe]
function ticks_returns(): int
{
    return 7;
}

#[TicksProbe]
function ticks_throws(): void
{
    throw new \DomainException('thrown');
}

#[TicksProbe]
function ticks_misses_its_return(): int
{
    $x = 1;
}

#[TicksProbe]
function ticks_generator(): \Generator
{
    yield 1;
    $x = 1;
}

final class TicksObject
{
    #[TicksProbe]
    public function __construct()
    {
        $x = 1;
    }
}

function ticks_results(callable $call): array
{
    TicksProbe::$results = [];
    try {
        $call();
    } catch (\DomainException | \TypeError) {
    }
    return TicksProbe::$results;
}

set_error_handler(static fn(): bool => true, E_NOTICE);
$null = [[null]];
$t->assertSame('void', ticks_results(ticks_void(...)), $null);
$t->assertSame('no return type', ticks_results(ticks_untyped(...)), $null);
$t->assertSame('no statements', ticks_results(ticks_empty(...)), $null);
$t->assertSame('by reference', ticks_results(ticks_by_reference(...)), $null);
$t->assertSame('past an early return', ticks_results(static fn() => ticks_some_paths(false)), $null);
$t->assertSame('an early return', ticks_results(static fn() => ticks_some_paths(true)), [['early']]);
$t->assertSame('finally', ticks_results(ticks_finally(...)), $null);
$t->assertSame('constructor', ticks_results(static fn() => new TicksObject()), $null);
$t->assertSame('return', ticks_results(ticks_returns(...)), [[7]]);
$t->assertSame('throw', ticks_results(ticks_throws(...)), ['none']);
$t->assertSame('no value for its return type', ticks_results(ticks_misses_its_return(...)), ['none']);
$t->assertSame(
    'generator',
    ticks_results(static fn() => iterator_to_array(ticks_generator())),
    [[1], [null]],
);

// Code OPcache has not been over.
$t->assertSame('eval', ticks_results(eval(
    'declare(ticks=1); return #[TicksProbe] static function (): void { $x = 1; };'
)), $null);
restore_error_handler();

$t->done();
