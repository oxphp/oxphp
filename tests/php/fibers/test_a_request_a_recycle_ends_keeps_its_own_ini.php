<?php

declare(strict_types=1);

// A request whose Fiber is destroyed as its worker exits runs its last code under the ini
// it set, an open_basedir restriction included, and leaves none of it to the requests
// destroyed after it, nor to what the worker runs last.
//
// ?action=trigger parks four requests, the second and the last under ini of their own, the
// last to end with a fatal error, and has their worker exit, which holds an object until
// then. ?action=check runs on the worker that replaced it.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/frames_at_recycle_probe.php';

$t = new TestCase('a_request_a_recycle_ends_keeps_its_own_ini', 'fibers');
set_error_handler(null); // TestCase has one that throws, for @ too
$requests = ['first' => false, 'restricted' => true, 'free' => false, 'last' => true]; // of its own?

if (($_GET['action'] ?? '') === 'trigger') {
    OxphpFramesAtRecycle::$connection = [];
    foreach ($requests as $name => $restricted) {
        @unlink(OxphpFramesAtRecycle::MARKER . "-$name");
        OxphpFramesAtRecycle::$parked = false;
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        fwrite($sock, "GET /tests/fibers/fixture_waits_in_output_handlers_under_its_own_ini.php?name=$name"
            . ($restricted ? '&own=1' : '') . ($name === 'last' ? '&fatal=1' : '') . " HTTP/1.0\r\n"
            . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
        OxphpFramesAtRecycle::$connection[] = $sock;
        $until = hrtime(true) + 2_000_000_000;
        while (!OxphpFramesAtRecycle::$parked && hrtime(true) < $until) {
            oxphp_usleep(10_000);
        }
        $t->assertTrue("the $name request parks", OxphpFramesAtRecycle::$parked);
    }

    @unlink(OxphpFramesAtRecycle::MARKER . '-worker');
    $sharedState['ini_as_the_worker_ends'] = new class () {
        public function __destruct()
        {
            oxphp_write_down_its_ini('worker');
        }
    };
    OxPHP\Server\Worker::current()->scheduleExit();
    $t->done();
}

$own = static fn (string $name): array =>
    ['open_basedir' => sys_get_temp_dir() . ':/var/www/html', 'user_agent' => "of $name", 'reads outside' => false];
$none = ['open_basedir' => '', 'user_agent' => (string) ini_get('user_agent'), 'reads outside' => true];
foreach ($requests + ['worker' => false] as $name => $restricted) {
    for ($i = 0; $i < 100 && !is_file(OxphpFramesAtRecycle::MARKER . "-$name"); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $t->assertSame(
        "what the $name ran its last code under",
        json_decode((string) @file_get_contents(OxphpFramesAtRecycle::MARKER . "-$name"), true),
        $restricted ? $own($name) : $none
    );
}

$t->done();
