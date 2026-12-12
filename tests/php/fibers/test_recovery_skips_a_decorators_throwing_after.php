<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/recovery_probe.php';

// A decorated call that a fatal ends gets no after() when the worker recovers
// from the fatal: a decorator's after() that would throw an exception whose
// __destruct fatals runs no application code inside the recovery, and the fatal
// costs the request that raised it, not the worker. This request is parked on
// the same worker while the inner one runs, so getting to its assertions on the
// worker it started on is what says the worker kept serving.

$t = new TestCase('recovery_skips_a_decorators_throwing_after', 'fibers');

$worker = OxPHP\Server\Worker::current();
$started = $worker->startTime();
$served = $worker->requestCount();

OxphpRecoveryProbe::reset();
$sock = recovery_inner_send('/tests/fibers/fixture_recovery_skips_decorator_after.php?case=throw');
$t->assertTrue('inner request socket connected', $sock !== false);

if ($sock !== false) {
    $resp = recovery_inner_read($sock);
    $t->meta('response', $resp);

    $t->assertContains('the inner request fataled', $resp, ' 500 ');
    $t->assertSame(
        "the decorator's after() is not called in the recovery",
        OxphpRecoveryProbe::$stage,
        'calling'
    );
}

$t->assertSame('the worker that ran it is still serving', OxPHP\Server\Worker::current()->startTime(), $started);
$t->assertGreaterThan('and served the inner request', OxPHP\Server\Worker::current()->requestCount(), $served);

$t->done();
