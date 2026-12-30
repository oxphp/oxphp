<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/ini_probe_state.php';

// A directive that does not travel with its request, and that two requests
// changed, is put back once the last of them has ended.
//
// fibers/test_ini_is_the_requests_own, just before this in the suite, changed
// date.timezone and then had an inner request change it again while it was
// parked. That directive stays on the worker while a request that changed it is
// in flight, so the inner request could not put it back as it ended — the outer
// one, which had changed it too, was still running on it. The outer one put it
// back as it ended; this request is the next one in and must find the value the
// outer one found.
//
// The inner request also changed pcre.backtrack_limit, which the outer one left
// alone. That directive waits for the last request in flight, whoever changed
// it, and the outer one was the last: its end put it back as well.
//
// A worker that goes idle puts every directive back in the reset it runs before
// its next request, which would pass this test with the end of the last request
// doing nothing. The outer request left a task running to keep this worker
// busy, so this request is taken without that reset — as long as the task has
// not finished, which is the first thing checked.

$t = new TestCase('ini_the_worker_keeps_goes_back_with_the_last_request', 'fibers');

$t->assertTrue(
    'the task the test before this one left is still running, so no reset ran ahead of this request',
    !is_file(OxphpIniProbeState::TASK_DONE)
);
$t->assertNotNull(
    'the test before this one recorded the baseline',
    OxphpIniProbeState::$timezoneBaseline
);
$t->assertSame(
    'date.timezone is back at that baseline',
    ini_get('date.timezone'),
    OxphpIniProbeState::$timezoneBaseline
);
$t->assertNotNull(
    'the test before this one recorded the backtrack limit\'s baseline',
    OxphpIniProbeState::$backtrackBaseline
);
$t->assertSame(
    'pcre.backtrack_limit is back at its baseline',
    ini_get('pcre.backtrack_limit'),
    OxphpIniProbeState::$backtrackBaseline
);

// Left running, the task would keep the worker from going idle under the tests after
// this one, and fibers/test_ini_a_change_paused_past_an_idle_put_back needs it to.
for ($i = 0; $i < 500 && !is_file(OxphpIniProbeState::TASK_DONE); $i++) {
    usleep(10_000);
}
$t->assertTrue('the task has ended', is_file(OxphpIniProbeState::TASK_DONE));

$t->done();
