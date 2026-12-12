<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The end of a request closes the php://input handles it opened, and only
// those: a request parked on the same worker keeps its own. Telling them apart
// by the body a handle reads from fails once the script has closed its own
// body: the next body made on the worker is likely to take the same block, and
// with it the identity of the closed one.
//
// Two sightings on one worker (PHP_WORKERS=1):
//   1. POST — closes its body, then parks while an inner request opens
//            php://input on its own body and parks longer; this request ends in
//            between. The connection to the inner request is kept in
//            worker-scope state, so that the inner request is not cut off.
//   2. GET  — reads what the inner request answered.

$t = new TestCase('neighbour_input_survives_closed_body', 'hooks');

$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    // Before the body is closed, so that the socket's stream does not take the
    // block the body gives back.
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    $body = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($body === null || $id > $body)) {
            $body = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $body);

    $innerBody = 'neighbour-body-5c3d';
    fwrite($sock, "POST /tests/hooks/fixture_inner_input_parked.php HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\n"
        . "Content-Type: application/octet-stream\r\n"
        . "Content-Length: " . strlen($innerBody) . "\r\n"
        . "Connection: close\r\n\r\n"
        . $innerBody);
    if ($body !== null) {
        fclose(get_resources('stream')[$body]);
    }
    $sharedState['neighbour_input_sock'] = $sock;

    sleep(1);                               // hooked: the inner request opens its handle and parks
    $t->assertTrue('this request ends while the inner one is parked', true);
} else {
    $t->assertKeyExists('the request before this one kept its connection', $sharedState, 'neighbour_input_sock');
    $sock = $sharedState['neighbour_input_sock'] ?? null;
    unset($sharedState['neighbour_input_sock']);
    $resp = '';
    if (is_resource($sock)) {
        stream_set_timeout($sock, 5);
        $resp = (string) stream_get_contents($sock);
        fclose($sock);
    }
    $t->meta('inner_response', substr($resp, strpos($resp, "\r\n\r\n") ?: 0));
    $t->assertContains('the parked request read its own body through its own handle', $resp, 'INNER-OK');
}

$t->done();
