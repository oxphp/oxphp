<?php

declare(strict_types=1);

// While OPcache compiles a file to cache it, a Fiber of the application's cannot be
// suspended, whatever user code runs in the middle: here a stream wrapper that reads the
// text. OPcache compiles under settings that are the thread's, and counts what the file
// declares by how far the thread's tables grow.
//
// ?beside=neighbour: a request that runs while the other's Fiber would have been suspended
// hears its own errors, and compiles as it does alone.
// ?beside=failing: one whose compile fails meanwhile, and goes off those tables, leaves
// the file whole.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$beside = (string) ($_GET['beside'] ?? '');
$t = new TestCase("a_file_opcache_caches_is_read_without_a_fiber_switch ({$beside})", 'fibers');

$fixture = '/tests/fibers/fixture_include_read_by_a_wrapper.php';
// Compiled ahead: the first request for it would end what OPcache has in progress.
thread_cell_read(thread_cell_send("{$fixture}?role=neighbour", 10.0), 10.0);

if ($beside === 'failing') {
    $other = thread_cell_send("{$fixture}?role=failing&sleep=0.3", 10.0);
    usleep(100_000); // hooked: its functions are declared, and its Fiber suspended
    $reader = thread_cell_send("{$fixture}?role=reader&sleep=0.5", 10.0);
} else {
    $reader = thread_cell_send("{$fixture}?role=reader&sleep=0.5", 10.0);
    usleep(100_000);
    $other = thread_cell_send("{$fixture}?role=neighbour", 10.0);
}
$other = thread_cell_read($other, 10.0);
$reader = json_decode(thread_cell_read($reader, 10.0)['body'], true);

$t->assertSame('the switch was refused', $reader['suspended'] ?? null, 'Cannot switch fibers in current execution context');
$t->assertSame('the file loaded whole', $reader['returned'] ?? null, 'ab');
$t->assertSame('and is cached', $reader['cached'] ?? null, true);
if ($beside === 'failing') {
    $t->assertContains('the other compile failed', $other['body'], "'break' not in the 'loop' or 'switch' context");
} else {
    $answer = json_decode($other['body'], true);
    $t->assertSame('the other request heard its own errors', $answer['heard'] ?? null, ['first', 'second']);
    $t->assertSame('and found its class ahead of the declaration', $answer['class'] ?? null, true);
}

$t->done();
