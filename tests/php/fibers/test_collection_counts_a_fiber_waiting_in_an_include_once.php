<?php

declare(strict_types=1);

// An included file uses the variables of the function that includes it, and a Fiber that
// waits in one has them once for both. A cycle collection that counts them twice takes a
// Fiber one of them names, and what the others hold, for garbage while something else
// still holds it; and once nothing does, for something in use.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/include_wait_probe.php';

$t = new TestCase('collection_counts_a_fiber_waiting_in_an_include_once', 'fibers');

IncludeWaitProbe::$shared = new IncludeWaitProbe('shared');
gc_collect_cycles();

foreach (include_wait_ways() as $where => $way) {
    $around = str_contains($where, 'another') || str_contains($where, 'included one') ? ['around'] : [];

    IncludeWaitProbe::$destroyed = [];
    IncludeWaitProbe::$fiber = new Fiber($way);
    $touched = [IncludeWaitProbe::$fiber];
    IncludeWaitProbe::$fiber->start();
    unset($touched);
    gc_collect_cycles();
    $t->assertSame("$where: a collection takes nothing of a Fiber in use", IncludeWaitProbe::$destroyed, []);
    $suspended = IncludeWaitProbe::$fiber->isSuspended();
    $t->assertTrue("$where: the Fiber still waits", $suspended);
    if ($suspended) {
        IncludeWaitProbe::$fiber->resume();
        $t->assertSame("$where: and goes on", IncludeWaitProbe::$fiber->getReturn(), 'went on');
    }

    IncludeWaitProbe::$fiber = new Fiber($way);
    IncludeWaitProbe::$fiber->start();
    IncludeWaitProbe::$destroyed = [];
    IncludeWaitProbe::$fiber = null;
    gc_collect_cycles();
    $destroyed = IncludeWaitProbe::$destroyed;
    sort($destroyed);
    $t->assertSame("$where: and all that only a Fiber nobody has holds", $destroyed, [...$around, 'own']);
}

IncludeWaitProbe::$shared = null;
$t->done();
