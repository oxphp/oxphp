<?php

declare(strict_types=1);

// A declare(ticks) function that a request fatalled inside is called again on the
// worker, and can be unregistered. PHP marks one as running for the length of its
// call, to keep it from being entered again, and takes the mark off only as it
// returns, which a fatal inside it never lets it do.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/tick_probe.php';

$t = new TestCase('tick_function_outlives_a_fatal_inside_it', 'fibers');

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
$t->assertGreaterThan('and the function is called in it', $after, $before);
$t->assertNull('it can be unregistered', $refused);

$t->done();
