<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// A call the full open-frame mirror keeps out is cut with everything it calls,
// even once entries free up while it runs. A fiber suspended in _fc_hold holds
// two of the 128 entries; the chain of _fc_rec fills the other 126, down to
// _fc_rec(2). _fc_rec(1) and _fc_rec(0) are not recorded. _fc_rec(0) resumes
// the fiber, whose two frames return and free their entries, and then calls
// _fc_leaf and starts a second fiber running _fc_in_fiber: made inside a call
// that was cut, none of them is recorded either. Once the cut call has
// returned, _fc_rec(2) calls _fc_after, which is.
// profiler/test_truncated_index reads the run back.
//
// The script's own top-level frame takes no entry: its begin fires before
// start() raises the mode.
//
// None of these functions is empty: OPcache removes the call of an empty one.

$t = new TestCase('truncated_fiber_cut', 'profiler');

function _fc_hold(): void
{
    Fiber::suspend();
}

function _fc_leaf(): void
{
    static $calls = 0;
    ++$calls;
}

function _fc_after(): void
{
    static $calls = 0;
    ++$calls;
}

function _fc_in_fiber(): void
{
    static $calls = 0;
    ++$calls;
}

function _fc_rec(int $n, Fiber $g): void
{
    if ($n === 0) {
        $g->resume();
        _fc_leaf();
        (new Fiber(function (): void {
            _fc_in_fiber();
        }))->start();
        return;
    }
    _fc_rec($n - 1, $g);
    if ($n === 2) {
        _fc_after();
    }
}

OxPHP\Profile\start();
$g = new Fiber(function (): void {
    _fc_hold();
});
$g->start();
_fc_rec(127, $g);
$t->assertTrue('the fiber ran to its end', $g->isTerminated());

$t->done();
