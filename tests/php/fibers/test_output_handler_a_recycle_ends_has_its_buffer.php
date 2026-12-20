<?php

declare(strict_types=1);

// A worker that exits has each request parked on it go on, to its end. One that waits
// again each time is left for the Fiber's destructor at last. If it is in an output
// handler then, PHP goes back into the code that takes the topmost handler off the stack
// and frees this one: with the request's buffers not there, it is freed twice. And what it
// returned goes to the handler below, with &rewrites=1 PHP's own URL rewriter, which reads
// what the request gave it to append: with that not there, the server crashes.
//
// ?action=trigger parks a request and has its worker exit. ?action=check runs on
// the worker that replaced it.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/frames_at_recycle_probe.php';

$t = new TestCase('output_handler_a_recycle_ends_has_its_buffer', 'fibers');
$rewrites = isset($_GET['rewrites']);

if (($_GET['action'] ?? '') === 'trigger') {
    file_put_contents(OxphpFramesAtRecycle::MARKER, '');
    OxphpFramesAtRecycle::$parked = false;
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('the request was sent', $sock !== false);
    if ($sock !== false) {
        fwrite($sock, "GET /tests/fibers/fixture_waits_in_output_handlers_at_a_recycle.php"
            . ($rewrites ? '?rewrites=1' : '') . " HTTP/1.0\r\n"
            . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
        OxphpFramesAtRecycle::$connection = $sock;
    }
    $until = hrtime(true) + 2_000_000_000;
    while (!OxphpFramesAtRecycle::$parked && hrtime(true) < $until) {
        oxphp_usleep(10_000);
    }
    $t->assertTrue('and parks', OxphpFramesAtRecycle::$parked);

    OxPHP\Server\Worker::current()->scheduleExit();
    $t->done();
}

$t->assertSame(
    'the handler ended last had its own buffer on the stack, and what was below it',
    json_decode((string) file_get_contents(OxphpFramesAtRecycle::MARKER), true),
    ['outermost' => $rewrites ? 2 : 1],
);

$t->done();
