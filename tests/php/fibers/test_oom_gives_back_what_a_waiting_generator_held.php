<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// PHP ends a request over its memory limit by unwinding its frames, and under the mark
// of a fatal error: a generator those frames let go of then keeps the frame it waits on,
// with the subject of its loop and the arguments of the call it had begun, and one that
// yields from another never lets go of it. PHP has them go with the heap. A worker's
// heap outlives the request.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('oom_gives_back_what_a_waiting_generator_held', 'fibers');

$resp = (string) $get('fixture_oom_with_a_waiting_generator.php');
$after = (string) $get('fixture_oom_with_a_waiting_generator.php?after=1');

$t->assertContains('the request went over its memory limit', $resp, 'Allowed memory size');
$t->assertNotContains('and did not run on', $resp, 'NOT-REACHED');
$t->assertContains('with the generator in place', $after, "MADE:variable,subject,argument\n");
$t->assertContains('nothing it held outlives the request', $after, "STANDING:\n");
$t->assertTrue('the worker still serves this request', oxphp_is_worker());

$t->done();
