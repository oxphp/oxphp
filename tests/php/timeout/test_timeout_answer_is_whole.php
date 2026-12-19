<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// What a request ended by its time limit still has to say reaches the client, under
// the 504: what it had written, buffered or not, the error where errors are displayed,
// and what its shutdown functions write, each of which runs. The test is the client, so
// the request it makes runs on another worker, or on the same one while this waits.

$t = new TestCase('timeout_answer_is_whole', 'timeout');

foreach (['' => 'written straight out', '?buffered=1' => 'held in a buffer'] as $query => $label) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue("{$label}: connected", $sock !== false);
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/timeout/fixture_timeout_output.php{$query} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $resp = (string) stream_get_contents($sock);
    fclose($sock);

    $t->assertContains("{$label}: answered as a timeout", $resp, ' 504 ');
    $body = explode("\r\n\r\n", $resp, 2)[1] ?? '';
    $t->assertTrue(
        "{$label}: the output, the error and the shutdown functions in order: " . json_encode($body),
        preg_match('/^WRITTEN\n.*Maximum execution time of 1 second exceeded.*\nFIRST\nSECOND\n$/s', $body) === 1
    );
}

$t->done();
