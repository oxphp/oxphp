<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// request_parse_body() is refused while a multipart parse is in progress on the
// worker. A fatal error from the error handler inside such a parse ends it
// without the parser's own end, and the worker has to know the parse is over:
// otherwise every later request_parse_body() on it is refused.
//
// Three sightings on one worker (PHP_WORKERS=1), in this order:
//   arm   — installs the error handler the next request's body parse calls,
//           which fatals once on the max_file_uploads warning;
//   probe — a multipart POST with more uploads than max_file_uploads, parsed
//           before the script runs: answered 500 by that fatal;
//   check — calls request_parse_body() itself; then parks while an inner
//           request fatals from its error handler inside the multipart parse
//           of its own request_parse_body(), and calls it again. With
//           ?in=shutdown the inner request makes that call from a shutdown
//           function, whose bailout the worker's handler arm does not catch.
// Each call here has no body to parse, so it throws; what is asserted is that
// it is not refused as a call made inside a multipart parse.

$t = new TestCase('multipart_bailout_leaves_parse_usable', 'hooks');

$phase = (string) ($_GET['phase'] ?? '');
$refused = 'while a multipart body is being parsed';

$parseOutcome = static function (): string {
    try {
        request_parse_body();
        return 'returned';
    } catch (\Throwable $e) {
        return get_class($e) . ': ' . $e->getMessage();
    }
};

if ($phase === 'arm') {
    $fired = false;
    set_error_handler(static function (int $errno, string $errstr) use (&$fired): bool {
        if (!$fired && str_contains($errstr, 'Maximum number of allowable file uploads')) {
            $fired = true;
            if (!function_exists('oxphp_multipart_bailout_fatal')) {
                function oxphp_multipart_bailout_fatal(): void
                {
                    class OxphpMultipartBailoutFatal
                    {
                    }
                }
            }
            oxphp_multipart_bailout_fatal();
            oxphp_multipart_bailout_fatal();
        }
        return true;
    });
    $t->assertTrue('armed', true);
} elseif ($phase === 'check') {
    $first = $parseOutcome();
    $t->meta('after_input_parse_fatal', $first);
    $t->assertNotContains('a fatal inside the request\'s own multipart parse ends the parse', $first, $refused);

    $part = "--oxphpMultipartBailout\r\n"
        . "Content-Disposition: form-data; name=\"field\"\r\n\r\n"
        . str_repeat('x', 200) . "\r\n"
        . "--oxphpMultipartBailout--\r\n";

    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    $in = (string) ($_GET['in'] ?? '');
    fwrite($sock, "PUT /tests/hooks/fixture_inner_multipart_fatal.php?in={$in} HTTP/1.1\r\n"
        . "Host: 127.0.0.1\r\n"
        . "Content-Type: multipart/form-data; boundary=oxphpMultipartBailout\r\n"
        . "Transfer-Encoding: chunked\r\n"
        . "Connection: close\r\n\r\n"
        . dechex(strlen($part)) . "\r\n" . $part . "\r\n0\r\n\r\n");
    stream_set_timeout($sock, 5);

    sleep(2);                                   // hooked: suspends this request fiber

    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->meta('inner_status_line', strtok($resp, "\r\n"));
    $t->assertNotContains('the inner request fatalled inside the call', $resp, 'INNER-NOT-FATAL');
    // A fatal in a shutdown function comes after the response status is set.
    $t->assertMatch('and was answered', $resp, $in === 'shutdown' ? '#^HTTP/1\.[01] \d{3}#' : '#^HTTP/1\.[01] 500#');

    $second = $parseOutcome();
    $t->meta('after_request_parse_body_fatal', $second);
    $t->assertNotContains('a fatal inside request_parse_body()\'s multipart parse ends the parse', $second, $refused);
}

$t->done();
