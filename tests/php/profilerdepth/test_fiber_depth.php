<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Profiled from request start, under PROFILER_MAX_DEPTH=3. The script's own
// frame is level 1. The fiber's closure and _pd_inner, where it suspends, are
// levels 2 and 3. _pd_a and _pd_b are levels 2 and 3 of the script's chain,
// so both are recorded although three calls are open when they begin.
// _pd_b resumes the fiber, whose calls return, and then calls _pd_c, at
// level 4: not recorded. profilerdepth/test_fiber_depth_index reads the run.

$t = new TestCase('fiber_depth', 'profilerdepth');

function _pd_inner(): void
{
    Fiber::suspend();
}

function _pd_c(): void
{
    // Not empty: OPcache removes the call of an empty function.
    static $calls = 0;
    ++$calls;
}

function _pd_b(Fiber $f): void
{
    $f->resume();
    _pd_c();
}

function _pd_a(Fiber $f): void
{
    _pd_b($f);
}

$f = new Fiber(function (): void {
    _pd_inner();
});
$f->start();
_pd_a($f);
$t->assertTrue('the fiber ran to its end', $f->isTerminated());

$t->done();
