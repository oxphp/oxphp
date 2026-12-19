<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/frames_at_recycle_probe.php';

// A worker that exits ends the requests still parked on it with a fatal, where
// they stand, and gives back what their frames held before their shutdown
// functions run — which is where this looks: the worker itself is gone by the
// time anything else could.
//
// ?action=trigger parks a request and has its worker exit. ?action=check runs on
// the worker that replaced it.

$t = new TestCase('frames_of_a_request_ended_by_a_recycle_are_released', 'fibers');

if (($_GET['action'] ?? '') === 'trigger') {
    file_put_contents(OxphpFramesAtRecycle::MARKER, '');
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('the request was sent', $sock !== false);
    if ($sock !== false) {
        fwrite($sock, "GET /tests/fibers/fixture_frames_held_at_a_recycle.php HTTP/1.0\r\n"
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

$report = json_decode((string) file_get_contents(OxphpFramesAtRecycle::MARKER), true);
$t->assertSame('the exit ended it', $report['message'] ?? null, 'Request cancelled (shutdown)');
$t->assertSame('where it was parked', $report['parked'] ?? null, true);
$t->assertSame('what its frame held had gone by its shutdown function', $report['freed'] ?? null, true);

$t->done();
