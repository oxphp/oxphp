<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';

// A stream ended at a write whose client has gone, made from inside a decorated
// function whose decorator's after() would run out of memory. The worker closes
// the decorated call before it gives back what the abandoned frames were
// holding, and the abandoned call gets no after(). What the request held is
// given back after that: a stream with a userland filter, whose onClose() runs
// as the stream closes.
//
// A stage of its own file for the reason
// fibers/test_write_cancel_in_a_fiber_releases_frames gives.

$t = new TestCase('oom_in_a_decorator_after_keeps_the_release', 'fibers');

if (write_cancel_stage($t, 'stream-decorated-oom', '?in=stream-decorated-oom')) {
    $reported = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$report !== null, 6.0);
    $report = OxphpWriteCancelProbe::$report ?? ['freed' => false];
    $t->meta('report', $report);

    $t->assertSame('the write it resumed into ended it', OxphpWriteCancelProbe::$stage, 'before-write');
    $t->assertTrue('the inner request reported from its shutdown function', $reported);
    $t->assertNull("the decorator's after() is not called for the abandoned call", OxphpWriteCancelProbe::$afterStage);
    $t->assertTrue('what the request held was given back', $report['freed']);
    $t->assertTrue('and the filter on its stream was closed', OxphpWriteCancelProbe::$filterClosed);
}

$t->done();
