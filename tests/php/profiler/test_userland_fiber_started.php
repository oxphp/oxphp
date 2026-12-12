<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Untriggered: start() is called in the script's own top-level frame, which
// had begun by then and is not recorded. A Fiber started there suspends inside
// a call; a top-level call made meanwhile has no recorded caller, and belongs
// at the root of the profile rather than under the suspended fiber's frame.
// profiler/test_observer_mirror_index reads the run back.

$t = new TestCase('userland_fiber_started', 'profiler');

function _ufs_inner(): void { Fiber::suspend(); }
function _ufs_after(int $n): int { return $n + 1; }

OxPHP\Profile\start();
$fiber = new Fiber(function (): void { _ufs_inner(); });
$fiber->start();
_ufs_after(1);
$fiber->resume();

$t->assertTrue('fiber finished', $fiber->isTerminated());
$t->done();
