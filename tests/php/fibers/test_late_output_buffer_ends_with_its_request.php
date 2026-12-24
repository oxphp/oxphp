<?php

declare(strict_types=1);

// An output buffer a request opens after its end has ended its buffers — here
// from the destructor of an object it left in $_GET, which goes as its
// superglobals are let go of — goes with that request, unsent. The request after
// it starts with no buffer and finds none of that output. (PHP-FPM runs such a
// destructor before its final flush, which sends that output.)
//
// ?action=leave leaves one and ends; ?action=check is the request after it.
// Without an action this request waits while two others run: the first leaves
// one and ends, the second says what it found. ?action=inner_* are those two.

require_once __DIR__ . '/../test_helper.php';

$action = (string) ($_GET['action'] ?? '');

// Closures rather than functions: the worker keeps a function declared by one
// request, and the next request to run this file would declare it again.
$leave = static function (): void {
    $_GET['late'] = new class {
        public function __destruct()
        {
            ob_start();
            echo 'LATE-OUTPUT-MARK';
        }
    };
};
$found = static fn (): array => ['level' => ob_get_level(), 'status' => ob_get_status(true)];

if ($action === 'inner_leave') {
    $leave();
    echo 'left';

    return;
}

if ($action === 'inner_check') {
    echo json_encode($found());

    return;
}

if ($action === 'leave') {
    $t = new TestCase('late_output_buffer_ends_with_its_request_leave', 'fibers');
    $leave();
    $t->assertTrue('left', isset($_GET['late']));
    $t->done();
}

if ($action === 'check') {
    $t = new TestCase('late_output_buffer_ends_with_its_request_check', 'fibers');
    // The runner fails a response that is not the report alone, which is
    // what this one is if the buffer the request before it left reaches it.
    $t->assertSame('the request after it starts with no buffer', $found(), ['level' => 0, 'status' => []]);
    $t->done();
}

require_once __DIR__ . '/thread_cell_probe.php';

$self = '/tests/fibers/test_late_output_buffer_ends_with_its_request.php';
$left = thread_cell_read(thread_cell_send("$self?action=inner_leave"));
$inner = thread_cell_read(thread_cell_send("$self?action=inner_check"));

$t = new TestCase('late_output_buffer_ends_with_its_request', 'fibers');
$t->assertSame('a request served meanwhile left one', $left['body'], 'left');
$t->assertSame(
    'the request after it, served while this one waits, starts with no buffer and none of its output',
    $inner['body'],
    json_encode(['level' => 0, 'status' => []])
);
$t->assertSame('nor does this one, resumed', $found(), ['level' => 0, 'status' => []]);
$t->done();
