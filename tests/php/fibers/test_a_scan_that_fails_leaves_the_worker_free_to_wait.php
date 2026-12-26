<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// Nothing parks while highlight_string() runs, and the count that holds it is the worker
// thread's. A fatal in the output handler under it leaves the call by a long jump: the count
// must come down with it, or no request on the worker parks again. This one waits for an
// inner request on the same worker after it: with the count left up its read could not park,
// and the inner request would not be served until the read timed out.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('a_scan_that_fails_leaves_the_worker_free_to_wait', 'fibers');

$t->assertContains('the scan fatals', (string) $get('fixture_scanner_waits.php?kind=fatal'), '500 Internal Server Error');
$t->assertContains('a request after it is served while this one waits for it', (string) $get('fixture_fatal.php'), 'FRAMES:');

$t->done();
