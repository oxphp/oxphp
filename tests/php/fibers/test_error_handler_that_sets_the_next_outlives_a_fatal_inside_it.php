<?php

declare(strict_types=1);

// The server records a limited number of calls of an error handler, with a
// reference to each. A handler that sets the next one inside its call replaces
// itself with no handler standing, so the call it makes way for has to be let go
// of there, or such calls fill the list while none of them is running: the next
// goes unrecorded, and after a fatal in it an earlier handler, which PHP has let
// go of, is taken for it and put on the worker.
//
// The inner request has nine such handlers in a row, and the ninth fatals. With
// ?closure=1 they are closures, which are told apart; the methods are not.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$closure = isset($_GET['closure']);
$t = new TestCase(
    'error_handler_that_sets_the_next_outlives_a_fatal_inside_it' . ($closure ? '_closure' : ''),
    'fibers'
);

$run = bin2hex(random_bytes(4));
$outer = OxphpErrorHandlerFatalProbe::handler('outer', $run);
set_error_handler($outer);
OxphpErrorHandlerFatalProbe::$heard = [];
OxphpErrorHandlerFatalProbe::$alive = 0;
OxphpErrorHandlerFatalProbe::$mostAlive = 0;

$body = fiber_inner_request(
    "/tests/fibers/fixture_error_handler_renews.php?run=$run" . ($closure ? '&closure=1' : ''),
    10.0
);
$heardInner = OxphpErrorHandlerFatalProbe::$heard;
$mostAlive = OxphpErrorHandlerFatalProbe::$mostAlive;

// Taken off and put back twice, as requests after it would: each lets go of a
// reference of its own.
OxphpErrorHandlerFatalProbe::standing();
OxphpErrorHandlerFatalProbe::standing();
OxphpErrorHandlerFatalProbe::$heard = [];
trigger_error("after-$run", E_USER_WARNING);
$heardAfter = OxphpErrorHandlerFatalProbe::$heard;

for ($i = 0; $i < 9; $i++) {
    restore_error_handler();
}
$below = OxphpErrorHandlerFatalProbe::standing();
restore_error_handler();

$t->assertNotContains('the inner request failed before its end', $body, 'not reached');
$t->assertSame(
    'each handler heard one error in it',
    $heardInner,
    array_map(static fn (int $n): string => "$n:renew-$run", range(1, 9))
);
$t->assertTrue('each was let go of as the next but one was set', $mostAlive <= 3);
$t->assertSame('the ninth stands on the worker, and hears the next error', $heardAfter, ["9:after-$run"]);
$t->assertTrue("this request's handler stands under them", $below === $outer);

$t->done();
