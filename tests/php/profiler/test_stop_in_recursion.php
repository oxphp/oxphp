<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Triggered through the header. stop() is called from a frame whose function
// then calls itself: the calls made after it are not recorded, and the return
// of each has to leave the recorded frames of the same function alone.
// rec_f(3) takes ~120 ms and rec_f(2) ~80 ms of wall time; if an unrecorded
// return closes a recorded frame early, both read short.
// profiler/test_observer_mirror_index reads the run back.

$t = new TestCase('stop_in_recursion', 'profiler');

function _sr_rec(int $n): void
{
    if ($n === 2) {
        OxPHP\Profile\stop();
    }
    if ($n > 0) {
        usleep(20000);
        _sr_rec($n - 1);
        usleep(20000);
    }
}

_sr_rec(3);

$t->assertFalse('capture stopped', OxPHP\Profile\is_active());
$t->done();
