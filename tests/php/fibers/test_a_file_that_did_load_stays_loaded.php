<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// The other side of fibers/test_a_file_that_failed_to_load_loads_once_corrected: what a
// file has declared is not taken off a worker for an error that file got over, or for one
// in a second include of it.

// Null when the inner request could not be sent.
$get = static function (string $query): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_file_that_did_load.php?{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('a_file_that_did_load_stays_loaded', 'fibers');

$t->assertContains('twice: it loads', (string) $get('how=twice&step=load'), "\nLOADED");
$t->assertContains('twice: a second include of it fails', (string) $get('how=twice&step=fail'), 'Cannot redeclare class');
$t->assertContains('twice: and takes nothing off what the first declared', (string) $get('how=twice&step=ask'), 'THERE INCLUDED');

$t->assertContains('caught: it gets to its end past its error', (string) $get('how=caught&step=load'), 'CAUGHT:LOADED');
$t->assertContains('caught: and stays', (string) $get('how=caught&step=ask'), 'THERE INCLUDED');

$t->assertContains('retried: it loads the second time', (string) $get('how=retried&step=load'), 'CAUGHT:LOADED');
$t->assertContains('retried: and stays', (string) $get('how=retried&step=ask'), 'THERE INCLUDED');

$t->done();
