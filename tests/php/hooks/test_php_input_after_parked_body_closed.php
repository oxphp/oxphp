<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A worker's resource list is shared by every request on it, so one request
// can close the body of another that is paused. fclose() takes a body out of
// SG(request_info) only for the request that is running; the paused one gets
// its own SG() back on resume, still naming the stream that was freed. A
// php://input it then opens must not rewind that pointer: by then the block
// can belong to a stream the other request opened since.
//
// This request finds its own body, hands its resource id to an inner request
// and parks. The inner request closes that body, opens php://temp streams
// holding a marker so that one of them takes the freed block, and keeps them
// open in worker-scope state. Back here, php://input must not read the marker.

$t = new TestCase('php_input_after_parked_body_closed', 'hooks');

$bodyId = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
        $bodyId = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $bodyId);

if ($bodyId !== null) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    fwrite($sock, "GET /tests/hooks/fixture_inner_close_body.php?id={$bodyId} HTTP/1.1\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    stream_set_timeout($sock, 5);

    sleep(2);                                   // hooked: suspends this request fiber

    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('the inner request closed this request\'s body', $resp, 'INNER-CLOSED');

    $input = fopen('php://input', 'r');
    $read = (string) stream_get_contents($input);
    fclose($input);
    $t->meta('read', substr($read, 0, 64));
    $t->assertNotContains('php://input does not read a stream opened after the body was closed', $read, 'FILLER-MARK-9c1e');

    foreach ((array) ($sharedState['parked_body_fillers'] ?? []) as $filler) {
        fclose($filler);
    }
    unset($sharedState['parked_body_fillers']);
}

$t->done();
