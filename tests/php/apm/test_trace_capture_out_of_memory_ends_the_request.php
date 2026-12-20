<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Running out of memory while the server writes down an exception's stack trace
// for a span ends the request, as it does anywhere else. Gone on from, the script
// would find every callback refused and no destructor run.

$t = new TestCase('trace_capture_out_of_memory_ends_the_request', 'apm');

foreach (['span', 'call'] as $by) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 20);
    fwrite($sock, "GET /tests/apm/fixture_trace_capture_out_of_memory.php?by=$by HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $raw = (string) stream_get_contents($sock);
    fclose($sock);

    $t->assertContains("$by: premise: the limit was set", $raw, "ARMED\n");
    $t->assertMatch("$by: the request is answered 500", $raw, '#^HTTP/\S+ 500 #');
    $t->assertContains("$by: its shutdown function ran", $raw, 'SHUTDOWN');
    $t->assertNotContains("$by: the exception was not handed to a catch", $raw, 'CAUGHT');
    $t->assertNotContains("$by: the script did not run on", $raw, 'RAN ON');
}

$t->done();
