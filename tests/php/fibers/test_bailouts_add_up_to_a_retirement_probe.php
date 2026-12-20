<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/bailout_leak_probe.php';

// Follows fibers/test_bailouts_add_up_to_a_retirement: with ?after=2 on the worker its
// first two requests ran on, with ?after=3 on the one that replaced it.

$in = in_array($_GET['in'] ?? '', ['compile', 'among', 'cleared'], true) ? $_GET['in'] : 'usort';

$t = new TestCase('bailouts_add_up_to_a_retirement_probe', 'fibers');

if ( ($_GET['after'] ?? '') === '2') {
    OxphpBailoutLeak::assertKept($t, "adding_{$in}");
} else {
    $state = OxphpBailoutLeak::state("adding_{$in}") ?? [];
    $steps = [$state['step1'] ?? null, $state['step2'] ?? null, $state['step3'] ?? null];
    $t->assertSame('one worker ran all three', array_unique(array_column($steps, 'worker')), [$state['worker'] ?? '']);
    if ($in === 'among') {
        $t->assertTrue('what ran between left cycles to collect', ($state['roots'] ?? 0) >= OxphpBailoutLeak::CYCLES);
    }
    foreach (in_array($in, ['among', 'cleared'], true) ? [] : [1, 2] as $n) {
        $left = ($steps[$n]['heap'] ?? 0) - ($steps[$n - 1]['heap'] ?? 0);
        $t->assertTrue(
            "request {$n} left a part of the threshold ({$left} bytes)",
            $left > OxphpBailoutLeak::RETIRE_BYTES / 4 && $left < OxphpBailoutLeak::RETIRE_BYTES / 2
        );
    }
    OxphpBailoutLeak::assertRetired($t, "adding_{$in}");
}

$t->done();
