<?php

// No strict_types: the APM functions refuse a value of another type in either
// mode, so the coercive one, where PHP's own functions would convert it, is the
// one that shows it.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('argument_errors', 'apm');

/** The class and message of what $call throws, or "nothing thrown". */
function thrown(callable $call): string
{
    try {
        $call();
    } catch (\Throwable $e) {
        return get_class($e) . ': ' . $e->getMessage();
    }
    return 'nothing thrown';
}

final class Name
{
    public function __toString(): string
    {
        return 'name';
    }
}

$type = static fn (string $message): string => 'TypeError: ' . $message;
$count = static fn (string $message): string => 'ArgumentCountError: ' . $message;

// Each function, the arguments it is called with, and what it throws: the
// engine's own messages, as a function parsing its parameters raises them.
$cases = [
    ['oxphp_apm_trace', [42, static fn () => null],
        $type('oxphp_apm_trace(): Argument #1 ($name) must be of type string, int given')],
    ['oxphp_apm_trace', ['t', static fn () => null, 'attrs'],
        $type('oxphp_apm_trace(): Argument #3 ($attributes) must be of type ?array, string given')],
    ['oxphp_apm_trace', ['t'],
        $count('oxphp_apm_trace() expects at least 2 arguments, 1 given')],
    ['oxphp_apm_start', [null],
        $type('oxphp_apm_start(): Argument #1 ($name) must be of type string, null given')],
    ['oxphp_apm_start', [new Name()],
        $type('oxphp_apm_start(): Argument #1 ($name) must be of type string, Name given')],
    ['oxphp_apm_start', ['s', 'attrs'],
        $type('oxphp_apm_start(): Argument #2 ($attributes) must be of type ?array, string given')],
    ['oxphp_apm_start', [],
        $count('oxphp_apm_start() expects at least 1 argument, 0 given')],
    ['oxphp_apm_start', ['s', null, 3],
        $count('oxphp_apm_start() expects at most 2 arguments, 3 given')],
    ['oxphp_apm_end', ['1'],
        $type('oxphp_apm_end(): Argument #1 ($span_id) must be of type int, string given')],
    ['oxphp_apm_end', [1.0],
        $type('oxphp_apm_end(): Argument #1 ($span_id) must be of type int, float given')],
    ['oxphp_apm_end', [],
        $count('oxphp_apm_end() expects exactly 1 argument, 0 given')],
    ['oxphp_apm_attribute', [true, 'v'],
        $type('oxphp_apm_attribute(): Argument #1 ($key) must be of type string, true given')],
    ['oxphp_apm_attribute', ['k', 'v', '1'],
        $type('oxphp_apm_attribute(): Argument #3 ($span_id) must be of type ?int, string given')],
    ['oxphp_apm_attribute', ['k'],
        $count('oxphp_apm_attribute() expects at least 2 arguments, 1 given')],
    ['oxphp_apm_event', [1],
        $type('oxphp_apm_event(): Argument #1 ($name) must be of type string, int given')],
    ['oxphp_apm_event', ['e', 'attrs'],
        $type('oxphp_apm_event(): Argument #2 ($attributes) must be of type ?array, string given')],
    ['oxphp_apm_event', ['e', null, 'id'],
        $type('oxphp_apm_event(): Argument #3 ($span_id) must be of type ?int, string given')],
    ['oxphp_apm_error', [new \RuntimeException('x'), 'id'],
        $type('oxphp_apm_error(): Argument #2 ($span_id) must be of type ?int, string given')],
    ['oxphp_apm_error', [],
        $count('oxphp_apm_error() expects at least 1 argument, 0 given')],
    ['oxphp_apm_status', ['2'],
        $type('oxphp_apm_status(): Argument #1 ($code) must be of type int, string given')],
    ['oxphp_apm_status', [2, 500],
        $type('oxphp_apm_status(): Argument #2 ($description) must be of type ?string, int given')],
    ['oxphp_apm_status', [2, null, null, 4],
        $count('oxphp_apm_status() expects at most 3 arguments, 4 given')],
    ['oxphp_apm_trace_id', [1],
        $count('oxphp_apm_trace_id() expects exactly 0 arguments, 1 given')],
    ['oxphp_apm_span_id', [1],
        $count('oxphp_apm_span_id() expects exactly 0 arguments, 1 given')],
    ['oxphp_apm_header', [1],
        $count('oxphp_apm_header() expects exactly 0 arguments, 1 given')],
    ['oxphp_apm_route', [42],
        $type('oxphp_apm_route(): Argument #1 ($route) must be of type string, int given')],
];

foreach ($cases as [$function, $arguments, $expected]) {
    $shown = implode(', ', array_map(
        static fn (mixed $value): string => get_debug_type($value),
        $arguments,
    ));
    $t->assertSame(
        "$function($shown)",
        thrown(static fn () => $function(...$arguments)),
        $expected,
    );
}

// A refused call does not run: the callback of a trace whose name is refused
// is not called.
$ran = false;
thrown(static function () use (&$ran): void {
    oxphp_apm_trace(42, static function () use (&$ran): void {
        $ran = true;
    });
});
$t->assertFalse('a refused trace does not run its callback', $ran);

// A mixed parameter takes any value, and a nullable one takes null.
$t->assertSame(
    'an array as an attribute value and null for the span id',
    thrown(static fn () => oxphp_apm_attribute('k', [1, 2], null)),
    'nothing thrown',
);
$t->assertSame(
    'a string as the error and null for the span id',
    thrown(static fn () => oxphp_apm_error('gateway timeout', null)),
    'nothing thrown',
);

$t->done();
