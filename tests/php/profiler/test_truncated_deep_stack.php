<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// A profiled request whose call chain is deeper than the bridge's 128-entry
// open-frame mirror (140 nested frames of one recursive function) but whose
// span count stays far below PROFILER_MAX_SPANS. Frames past the mirror are
// not recorded and are counted as dropped; every recorded frame is closed by
// its own return. Nothing is cut the way the span cap cuts, so the run comes
// out with truncated=false. profiler/test_truncated_index asserts both halves.
//
// One recursive function rather than distinct ones: a frame the mirror could
// not record returns into a recorded frame of the same function, and that
// return must not close it. The outermost call sleeps after the whole chain
// has returned, so a recorded frame closed by an unrecorded one's return
// shows: the outermost span then ends before its sleep.

$t = new TestCase('truncated_deep_stack', 'profiler');

function _ds_rec(int $n): int
{
    $depth = $n === 0 ? 1 : _ds_rec($n - 1) + 1;
    if ($n === 139) {
        usleep(20 * 1000);
    }
    return $depth;
}

OxPHP\Profile\start();
$depth = _ds_rec(139);
$t->assertSame('chain ran to the bottom', $depth, 140);

$t->done();
