<?php

declare(strict_types=1);

// A shutdown function has no PHP code around it. A Fiber started as one, for a function of
// PHP's own that loads a file, runs the file without a table of variables, and the file that
// one includes as well. A cycle collection goes past the two.

require_once __DIR__ . '/../test_helper.php';

set_include_path(__DIR__);

$fiber = new \Fiber('spl_autoload');
register_shutdown_function([$fiber, 'start'], 'fixture_waits_two_files_deep', '.inc');
register_shutdown_function(static function () use ($fiber): void {
    $t = new TestCase('collection_passes_a_fiber_whose_files_have_no_variables', 'sapi');
    $t->assertTrue('the Fiber waits in the files', $fiber->isSuspended());
    $touched = [$fiber];
    unset($touched);
    gc_collect_cycles();
    $fiber->resume();
    $t->assertTrue('it goes on after a collection', $fiber->isTerminated());
    $t->done();
});
