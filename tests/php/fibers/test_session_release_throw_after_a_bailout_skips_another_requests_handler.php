<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';
require_once __DIR__ . '/recovery_probe.php';

// An exception handler one request installs is not called for a throw that a
// step of another request's session release makes after an earlier step of it
// ended in a bailout, and the frame that bailout left is still given back.
//
// The handler is kept on the thread, and the thread carries every request a
// worker multiplexes. This request installs one and stays parked while the
// inner request ends: its session write finds its client gone, which is a
// bailout, and the release goes on to let go of $_SESSION, whose object throws
// from its destructor. After a bailout there is no frame for that throw to
// unwind into, and the engine hands such a throw to the handler on the thread.

$t = new TestCase('session_release_throw_after_a_bailout_skips_another_requests_handler', 'fibers');

OxphpRecoveryProbe::reset();
set_exception_handler(static function (\Throwable $e): void {
    OxphpRecoveryProbe::$foreignHandlerRan = true;
    echo "ANOTHER-REQUESTS-EXCEPTION-HANDLER\n";
});

if (write_cancel_stage($t, 'session', '', 'fixture_write_cancel_session.php')) {
    $thrown = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$stageAtDestruct !== null, 6.0);

    // Without these two the last one proves nothing: no bailout ahead of the
    // throw, or no throw.
    $t->assertSame('the session write found the client gone and went no further', OxphpWriteCancelProbe::$stage, 'session-write');
    $t->assertTrue('the release let go of $_SESSION after it, which ran the destructor', $thrown);

    $t->assertFalse("this request's exception handler was not called for the throw", OxphpRecoveryProbe::$foreignHandlerRan);

    // The throw is reported uncaught, and the report must not take the place of
    // the frame the write was left from: the recovery after the release gives
    // back what that frame was holding only when it walks from there.
    $t->assertTrue(
        "what the save handler's write was holding is freed after the release",
        write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::freed(), 6.0)
    );
}

restore_exception_handler();
// The inner request's error handler, when it got as far as installing one: on
// a worker every test shares, a pop with nothing of its own on top would take
// off an earlier test's.
if (OxphpWriteCancelProbe::$errorHandlerLeft) {
    restore_error_handler();
}

$t->done();
