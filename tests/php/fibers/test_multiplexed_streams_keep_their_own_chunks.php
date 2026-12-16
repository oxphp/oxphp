<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Streams served side by side on one worker, each parked between its flushes
// while the others run, reach each its own client whole: every line it wrote,
// in order, and none of another's. PHP_WORKERS=1 in this profile.

$t = new TestCase('multiplexed_streams_keep_their_own_chunks', 'fibers');

$ids = ['sa', 'sb', 'sc', 'sd'];
$socks = [];
foreach ($ids as $id) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue("socket for $id connected", $sock !== false);
    if ($sock === false) {
        $t->done();
    }
    stream_set_timeout($sock, 20);
    fwrite($sock, "GET /tests/fibers/fixture_stream_multiplex.php?id=$id HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $socks[$id] = $sock;
}

sleep(1); // Hooked: parks this request's fiber while the streams run.

foreach ($socks as $id => $sock) {
    $response = (string) stream_get_contents($sock);
    fclose($sock);
    $body = explode("\r\n\r\n", $response, 2)[1] ?? '';
    $expected = '';
    for ($i = 0; $i < 5; $i++) {
        $expected .= "$id:$i\n";
    }
    $expected .= "$id:end\n";
    $t->assertContains("$id was served as a stream", $response, 'text/event-stream');
    $t->assertSame("$id received its own lines, whole and in order", $body, $expected);
}

$t->done();
