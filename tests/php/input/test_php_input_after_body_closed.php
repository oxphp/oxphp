<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// php://input opened after the script has closed the request body with fclose().
// The opener rewinds whatever SG(request_info).request_body names, and PHP
// leaves that pointer naming the freed body. Streams opened after the close take
// the freed blocks, so the rewind and every read land in one of them: here a
// php://temp holding a marker. The read must not return that marker.

$t = new TestCase('php_input_after_body_closed', 'input');

$body = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($body === null || $id > $body)) {
        $body = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $body);

if ($body !== null) {
    fclose(get_resources('stream')[$body]);

    $fillers = [];
    for ($i = 0; $i < 8; $i++) {
        $filler = fopen('php://temp', 'w+');
        fwrite($filler, 'FILLER-MARK-7f3a');
        $fillers[] = $filler;
    }

    $read = file_get_contents('php://input');
    $t->meta('read', is_string($read) ? substr($read, 0, 64) : $read);
    $t->assertTrue(
        'php://input does not read a stream opened after the body was closed',
        is_string($read) && !str_contains($read, 'FILLER-MARK-7f3a')
    );
}

$t->done();
