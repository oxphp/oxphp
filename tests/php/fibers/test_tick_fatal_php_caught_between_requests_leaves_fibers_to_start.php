<?php

declare(strict_types=1);

// PHP blocks fiber switching for the length of a declare(ticks) function and
// lifts the block as it returns. A fatal inside one that PHP catches itself —
// here in the close() of a session that session_destroy() ends — leaves the block
// up and the code after it running. Where that code is a destructor the worker
// runs between two requests, no request's end lifts the block: left up, no Fiber
// starts on the worker again, and what waits holds the thread. The tick function
// stays marked as running with it, which PHP refuses to unregister.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/tick_probe.php';

$marks = ['destroy_returned', 'fiber_ran'];
OxphpDestructProbe::reset($marks);
OxphpTickProbe::$armed = false;
$calls = OxphpTickProbe::$calls;
$t = new TestCase('tick_fatal_php_caught_between_requests_leaves_fibers_to_start', 'fibers');

$inner = fiber_inner_request('/tests/fibers/fixture_tick_fatal_between_requests.php', 10.0);
for ($i = 0; $i < 100 && !OxphpDestructProbe::destructed('destroy_returned'); $i++) {
    usleep(20_000);
}
$error = null;
try {
    (new Fiber(static fn () => OxphpDestructProbe::mark('fiber_ran')))->start();
} catch (FiberError $e) {
    $error = $e->getMessage();
}
$stuck = null;
try {
    unregister_tick_function([OxphpTickProbe::class, 'tick']);
} catch (Error $e) {
    $stuck = $e->getMessage();
}

$t->assertContains('the inner request ran to its end', $inner, 'dispatched');
$t->assertTrue('the tick function was called after it', OxphpTickProbe::$calls > $calls);
$t->assertTrue('and fatalled', !OxphpTickProbe::$armed);
$t->assertTrue('and PHP went on after the fatal', OxphpDestructProbe::destructed('destroy_returned'));
$t->assertSame('a Fiber starts on the worker after that', $error, null);
$t->assertTrue('and runs', OxphpDestructProbe::destructed('fiber_ran'));
$t->assertSame('the tick function can be taken off', $stuck, null);

OxphpDestructProbe::reset($marks);
$t->done();
