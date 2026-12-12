<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Drives a profiled request past PROFILER_MAX_SPANS (500 in this profile,
// see compose.profiler.yml) so the observer stops recording. The run must
// come out with truncated=true and exactly the cap's worth of spans;
// profiler/test_truncated_index reads both back off index.json.
//
// The cap is reached inside _oc_run, which then calls itself once more, past
// the cap, and sleeps after that call returns. The return of the call the cap
// kept out must not close the recorded _oc_run: its span covers the sleep.

$t = new TestCase('truncated_over_cap', 'profiler');

function _oc_leaf(int $n): int { return $n & 1; }

function _oc_run(bool $outer): int
{
    if (!$outer) {
        return 0;
    }
    $sum = 0;
    for ($i = 0; $i < 2000; $i++) {
        $sum += _oc_leaf($i);
    }
    $sum += _oc_run(false);
    usleep(20 * 1000);
    return $sum;
}

OxPHP\Profile\start();
$t->assertSame('work ran', _oc_run(true), 1000);

$t->done();
