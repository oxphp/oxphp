<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// request_parse_body($options) puts its limits where every parse on the thread
// reads them, and takes them down again when it returns. A fatal from inside
// the call does not return: the limits stay up, and a request parked on the
// same worker at that moment parses under them when it resumes. This request
// parks while an inner one makes that call with max_input_vars at 1 and
// fatals, then parses two variables of its own.

$t = new TestCase('request_parse_body_fatal_leaves_no_options', 'hooks');

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
$t->assertTrue('inner self-request socket connected', $sock !== false);

$innerBody = 'a=1&b=2&c=3';
fwrite($sock, "PUT /tests/hooks/fixture_inner_parse_body_fatal.php HTTP/1.0\r\n"
    . "Host: 127.0.0.1\r\n"
    . "Content-Type: application/x-www-form-urlencoded\r\n"
    . "Content-Length: " . strlen($innerBody) . "\r\n"
    . "Connection: close\r\n\r\n"
    . $innerBody);
stream_set_timeout($sock, 5);

sleep(2);                                   // hooked: suspends this request fiber

$resp = (string) stream_get_contents($sock);
fclose($sock);
$t->meta('inner_status_line', strtok($resp, "\r\n"));
$t->assertNotContains('the inner request fatalled inside the call', $resp, 'INNER-NOT-FATAL');
$t->assertMatch('and was answered', $resp, '#^HTTP/1\.[01] 500#');

$warnings = [];
set_error_handler(static function (int $errno, string $errstr) use (&$warnings): bool {
    $warnings[] = $errstr;
    return true;
});
parse_str('a=1&b=2', $out);
restore_error_handler();

$t->meta('warnings', $warnings);
$t->assertCount('this request parses under its own limits', $out, 2);

$t->done();
