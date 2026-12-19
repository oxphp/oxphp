<?php

declare(strict_types=1);

// Letting go of a request's session can run a destructor, and PHP can catch a
// fatal in there itself: here one inside a declare(ticks) function, for the
// length of which PHP blocks fiber switching. The marks of that fatal go with the
// request they were raised in: a Fiber starts on the worker after it, the tick
// function can be taken off, and what the worker holds keeps its destructors.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/session_inner_request.php';
require_once __DIR__ . '/tick_probe.php';

$marks = ['destroy_returned', 'late_fiber_ran', 'fiber_ran', 'kept'];
OxphpDestructProbe::reset($marks);
OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');
$calls = OxphpTickProbe::$calls;
$t = new TestCase('tick_fatal_php_caught_as_a_session_goes_leaves_fibers_to_start', 'fibers');

$body = session_inner_request('/tests/fibers/fixture_session_object_caught_tick_fatal.php', str_repeat('7c', 16));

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
OxphpDestructProbe::$kept = null;

$t->meta('body', $body);
$t->assertTrue('the tick function was called as the session went', OxphpTickProbe::$calls > $calls);
$t->assertTrue('and fatalled', !OxphpTickProbe::$armed);
$t->assertTrue('and PHP went on after the fatal', OxphpDestructProbe::destructed('destroy_returned'));
$t->assertTrue('a Fiber starts as the rest of that request goes', OxphpDestructProbe::destructed('late_fiber_ran'));
$t->assertSame('and on the worker after that', $error, null);
$t->assertTrue('and runs', OxphpDestructProbe::destructed('fiber_ran'));
$t->assertSame('the tick function can be taken off', $stuck, null);
$t->assertTrue('an object the worker held has its destructor run', OxphpDestructProbe::destructed('kept'));

OxphpDestructProbe::reset($marks);
$t->done();
