<?php

declare(strict_types=1);

// A buffer opened without PHP_OUTPUT_HANDLER_REMOVABLE, which ob_end_*() cannot
// remove, ends with its request all the same, as PHP's request shutdown ends
// every buffer: what it holds reaches its own client, and nothing of it the
// next one.
//
// ?action=leave leaves such a buffer open with its whole report inside it;
// ?action=check is the request after it. Without an action, two requests run
// while this one is parked: the first leaves such a buffer open, the second
// writes plainly.

require_once __DIR__ . '/../test_helper.php';

$action = (string) ($_GET['action'] ?? '');

if ($action === 'leave') {
    $t = new TestCase('non_removable_buffer_ends_with_its_request_leave', 'fibers');
    ob_start(null, 0, PHP_OUTPUT_HANDLER_CLEANABLE | PHP_OUTPUT_HANDLER_FLUSHABLE);
    $t->assertSame('the report is written into the buffer', ob_get_level(), 1);
    $t->done();
}

if ($action === 'check') {
    $t = new TestCase('non_removable_buffer_ends_with_its_request_check', 'fibers');
    $t->assertSame('the request after it starts with no buffer', ob_get_level(), 0);
    $t->done();
}

require_once __DIR__ . '/thread_cell_probe.php';

$fixture = '/tests/fibers/fixture_non_removable_buffer.php';
$left = thread_cell_read(thread_cell_send("$fixture?leave=1"));
$next = thread_cell_read(thread_cell_send($fixture));

$t = new TestCase('non_removable_buffer_ends_with_its_request', 'fibers');
$t->assertSame('a request that left such a buffer open was answered with what it held', $left['body'], 'left');
$t->assertSame('the request after it was answered with its own output only', $next['body'], 'next');
$t->done();
