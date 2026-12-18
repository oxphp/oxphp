<?php

declare(strict_types=1);

// Application code the worker runs while it releases a session, after a
// declare(ticks) function fatalled inside the save handler's write(), may start a
// Fiber.
//
// The engine blocks fiber switching for the length of a tick function and lifts
// the block only as it returns, which the fatal never lets it do. The steps of the
// release that follow run application code: here an error handler, handed the
// warning the session module raises when it refuses the close.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/session_inner_request.php';
require_once __DIR__ . '/recovery_probe.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('session_release_after_a_tick_fatal_may_start_a_fiber', 'fibers');

OxphpRecoveryProbe::reset();
OxphpDestructProbe::reset(['fiber_ran']);
$body = session_inner_request('/tests/fibers/fixture_session_write_tick_fatal.php', str_repeat('9e', 16));
// The inner request left its error handler installed; this takes it off.
restore_error_handler();

$t->meta('body', $body);
// Without it the last two prove nothing: no warning, no code run in the release.
$t->assertTrue('the release went on to the close and the session module refused it', OxphpRecoveryProbe::$warned);
$t->assertNull('no FiberError stopped the Fiber the error handler started', OxphpRecoveryProbe::$stage);
$t->assertTrue('which ran', OxphpDestructProbe::destructed('fiber_ran'));

OxphpDestructProbe::reset(['fiber_ran']);
$t->done();
