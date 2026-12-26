<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Whether mb_output_handler() is converting a response, and where in a character
// its input stopped, is that response's. PHP keeps both per thread: the handler
// switches the conversion on with a response's first piece and off with its last,
// so a response sent in pieces, paused between two of them, had the rest of its
// body leave unconverted once another request on the worker had finished its own.
//
// Two inner requests on the one PHP worker: `a` parks between its two pieces, `b`
// converts a whole body meanwhile.

$t = new TestCase('output_conversion_is_request_state', 'workerlocale');

$window = sys_get_temp_dir() . '/oxphp-workerlocale-conversion-window.json';
if (is_file($window)) {
    unlink($window);
}

$send = static function (string $part) use ($t) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue("the request for part $part connected", $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/workerlocale/fixture_converted_output.php?part=$part HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};
$body = static function ($sock): string {
    $response = (string) stream_get_contents($sock);
    fclose($sock);
    return substr($response, (int) strpos($response, "\r\n\r\n") + 4);
};

$a = $send('a');
usleep(400000);                             // hooked: `a` runs and parks
$b = json_decode($body($send('b')), true);
$converted = $body($a);
$parked = is_file($window) ? json_decode((string) file_get_contents($window), true) : null;
if (is_file($window)) {
    unlink($window);
}

$t->assertTrue(
    'one request converted its output while the other was parked between two pieces',
    is_array($parked) && is_array($b) && $b['at'] > $parked['from'] && $b['at'] < $parked['to']
);
$t->assertSame('a request that has not started converting gets its piece as it is', $b['unstarted'] ?? null, 'e38186');
$t->assertSame('and its own conversion runs', $b['whole'] ?? null, '82a4');
$t->assertSame(
    'the response sent in pieces is converted to its end',
    bin2hex($converted),
    bin2hex(mb_convert_encoding(str_repeat("\u{3042}", 512) . str_repeat("\u{3044}", 16), 'SJIS', 'UTF-8'))
);
$t->done();
