<?php

declare(strict_types=1);

// A Fiber made of a function of PHP's own that loads a file runs the file in the table of
// variables of the code that started it. A cycle collection while it waits in there leaves
// them to that code, which is running.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/include_wait_probe.php';

$t = new TestCase('collection_spares_the_code_around_a_fiber_that_loads_a_file', 'fibers');

$start = static function () use ($t): void {
    $mine = new IncludeWaitProbe('mine');
    $fiber = new Fiber('spl_autoload');
    $fiber->start('fixture_waits_without_variables', '.inc');
    $t->assertTrue('the Fiber waits in the file', $fiber->isSuspended());
    $touched = [$fiber, $mine];
    unset($touched);
    IncludeWaitProbe::$destroyed = [];
    gc_collect_cycles();
    $t->assertSame('a collection takes nothing of the function that runs', IncludeWaitProbe::$destroyed, []);
    $t->assertTrue('the Fiber still waits', isset($fiber) && $fiber->isSuspended());
    if (isset($fiber) && $fiber->isSuspended()) {
        $fiber->resume();
    }
};

$path = (string) set_include_path(__DIR__ . '/../sapi');
$start();
set_include_path($path);
$t->done();
