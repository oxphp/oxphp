<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Triggered through the header. A Fiber the request creates suspends from a
// nested call, and the function that started it returns while the fiber's
// frames are still open. Its own return has to close its own span, and the
// calls made around the suspended fiber belong to the frames that made them —
// the first call of a second fiber started meanwhile included.
// profiler/test_observer_mirror_index reads the run back.

$t = new TestCase('userland_fiber_profiled', 'profiler');

function _uf_inner(): void { Fiber::suspend(); _uf_tail(1); }
function _uf_tail(int $n): int { return $n + 1; }
function _uf_helper(int $n): int { return $n + 2; }
function _uf_after(int $n): int { return $n + 3; }
function _uf_in_second(int $n): int { return $n + 4; }
function _uf_second(): void
{
    $second = new Fiber(function (): void { _uf_in_second(1); });
    $second->start();
}
function _uf_outer(): Fiber
{
    $fiber = new Fiber(function (): void { _uf_inner(); });
    $fiber->start();
    _uf_helper(1);
    return $fiber;
}

$fiber = _uf_outer();
_uf_after(1);
_uf_second();
$fiber->resume();

$t->assertTrue('fiber finished', $fiber->isTerminated());
$t->done();
