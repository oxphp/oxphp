<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/recovery_probe.php';

// A decorated call that a fatal ends gets no after() when the worker recovers
// from the fatal, so a decorator's after() that would sleep runs no application
// code inside the recovery, and the worker serves the next request.
//
// The recovery runs with the fatal's marks still on the thread — the engine's
// note that the shutdown is unclean, the cycle collector held off — and a
// request handed the thread meanwhile would read them as a fatal of its own.
// This request polls while the inner one recovers, and seeing after() mid-sleep
// would be the thread having been handed over.

$t = new TestCase('recovery_skips_a_decorators_sleeping_after', 'fibers');

OxphpRecoveryProbe::reset();
$sock = recovery_inner_send('/tests/fibers/fixture_recovery_skips_decorator_after.php?case=sleep');
$t->assertTrue('inner request socket connected', $sock !== false);

if ($sock !== false) {
    $sawWindow = false;
    $deadline = microtime(true) + 5.0;
    while (microtime(true) < $deadline) {
        $stage = OxphpRecoveryProbe::$stage;
        if ($stage === 'after-sleeping') {
            $sawWindow = true;
        }
        if ($stage === 'after-slept') {
            break;
        }
        // Hooked: parks this request, which is what lets the inner one run.
        usleep(20_000);
    }
    $resp = recovery_inner_read($sock);
    $t->meta('response', $resp);

    $t->assertContains('the inner request fataled', $resp, ' 500 ');
    $t->assertSame(
        "the decorator's after() is not called in the recovery",
        OxphpRecoveryProbe::$stage,
        'calling'
    );
    $t->assertFalse('no other request ran while it slept', $sawWindow);
}

$t->done();
