<?php

declare(strict_types=1);

// A declare(ticks) function that a request fatalled inside goes with that request,
// as one that request ended normally would: a later request does not call it, and
// nothing of it is left that refuses to be unregistered. PHP marks one as running
// for the length of its call and takes the mark off only as it returns, which a
// fatal inside it never lets it do. One the worker script registered and a
// request fatalled inside is called again: see
// test_loop_in_a_tick_function_outlives_a_caught_fatal.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/tick_probe.php';

$t = new TestCase('tick_function_a_fatal_ends_in_goes_with_its_request', 'fibers');

OxphpTickProbe::$calls = 0;
$body = fiber_inner_request('/tests/fibers/fixture_tick_fatal.php');
$before = OxphpTickProbe::$calls;
$again = fiber_inner_request('/tests/fibers/fixture_tick_fatal.php?again=1');
$after = OxphpTickProbe::$calls;

$refused = null;
try {
    unregister_tick_function([OxphpTickProbe::class, 'tick']);
} catch (\Error $e) {
    $refused = $e->getMessage();
}

$t->assertNotContains('an inner request fails', $body, 'went on');
$t->assertGreaterThan('inside the tick function', $before, 0);
$t->assertContains('a later one reaches its end', $again, 'went on');
$t->assertSame('and does not call it', $after, $before);
$t->assertNull('nothing of it refuses to be unregistered', $refused);

$t->done();
