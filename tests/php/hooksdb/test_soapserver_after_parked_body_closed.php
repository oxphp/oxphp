<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A worker's resource list is shared by every request on it, so one request can
// close the body of another that is paused, and the paused one gets its own
// SG(request_info) back on resume. SoapServer::handle() without an argument
// rewinds SG(request_info).request_body directly, without opening php://input
// (ext/soap/soap.c, 8.4.28 / 8.5.13 / 8.6.0): it must find no body there rather
// than the freed one.
//
// This request finds its own body, hands its resource id to an inner request
// and parks; the inner request closes that body and opens php://temp streams
// that take the freed blocks (hooks/fixture_inner_close_body.php). Back here,
// handle() runs with a Content-Encoding it does not know. It warns about that
// encoding only once it has found a body and rewound it; with no body it
// returns without a word.

$t = new TestCase('soapserver_after_parked_body_closed', 'hooksdb');
$t->assertTrue('the soap extension is loaded', class_exists(SoapServer::class, false));

$bodyId = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
        $bodyId = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $bodyId);

if ($bodyId !== null && class_exists(SoapServer::class, false)) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    fwrite($sock, "GET /tests/hooks/fixture_inner_close_body.php?id={$bodyId} HTTP/1.1\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    stream_set_timeout($sock, 5);

    sleep(2);                                   // hooked: suspends this request fiber

    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('the inner request closed this request\'s body', $resp, 'INNER-CLOSED');

    $warnings = [];
    set_error_handler(static function (int $errno, string $errstr) use (&$warnings): bool {
        $warnings[] = $errstr;
        return true;
    });
    $level = ob_get_level();
    try {
        (new SoapServer(null, ['uri' => 'urn:oxphp-test']))->handle();
    } finally {
        restore_error_handler();
    }
    $out = '';
    while (ob_get_level() > $level) {
        $out = (string) ob_get_clean() . $out;
    }
    $t->meta('warnings', $warnings);
    $t->meta('output', substr($out, 0, 120));
    $t->assertSame('handle() found no body to rewind', $warnings, []);
    $t->assertSame('and wrote nothing', $out, '');

    foreach ((array) ($sharedState['parked_body_fillers'] ?? []) as $filler) {
        fclose($filler);
    }
    unset($sharedState['parked_body_fillers']);
}

$t->done();
