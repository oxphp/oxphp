<?php

declare(strict_types=1);

// A response compressed by the zlib handler php.ini starts — zlib.output_compression's,
// or ob_gzhandler named in output_handler — ends whole. Once such a handler has
// compressed part of the response before its request ends, which a flush or
// more output than its chunk size makes it do, PHP marks it as one a script can
// no longer remove. PHP's request shutdown ends it all the same, and so must
// the end of a worker request: left on the stack, it keeps the end of the body
// and the end of the gzip stream.
//
// The suite sends it from a client that accepts gzip, with curl decoding the
// body, which shows what was lost but takes a stream without its end. With
// ?action=strict it fetches itself instead and checks that end with gzdecode(),
// which takes nothing short of a whole stream.

require_once __DIR__ . '/../test_helper.php';

if (($_GET['action'] ?? '') === 'strict') {
    require_once __DIR__ . '/../fibers/thread_cell_probe.php';

    $response = thread_cell_read(thread_cell_send(
        '/tests/worker/test_zlib_output_compression_finishes_a_long_response.php',
        8.0,
        "Accept-Encoding: gzip\r\n"
    ));
    // gzdecode() warns on a stream that is not whole, and an error handler an
    // earlier request's TestCase left on the worker would throw that warning.
    set_error_handler(static fn (): bool => true);
    $decoded = gzdecode($response['body']);
    restore_error_handler();
    $report = is_string($decoded) ? json_decode($decoded, true) : null;

    $t = new TestCase('zlib_output_compression_finishes_a_long_response_strict', 'worker');
    $t->meta('headers', $response['headers']);
    $t->assertTrue('the response came compressed', stripos($response['headers'], "\r\nContent-Encoding: gzip") !== false);
    $t->assertTrue('its gzip stream is whole', is_string($decoded));
    $t->assertSame('and carries the whole report', strlen($report['meta']['padding'] ?? ''), 20000);
    $t->done();
}

$handlers = ob_list_handlers();
// Ahead of the flush: with no buffer under the handler, as under output_handler,
// the flush sends the headers.
header('Content-Type: application/json');
ob_flush();

$t = new TestCase('zlib_output_compression_finishes_a_long_response', 'worker');
// The report's own header() call then warns that the headers are gone; any
// other warning still fails the test.
set_error_handler(static function (int $errno, string $errstr): bool {
    if (str_contains($errstr, 'headers already sent')) {
        return true;
    }
    throw new ErrorException($errstr, 0, $errno);
});

$t->meta('handlers', $handlers);
$t->meta('padding', str_repeat('A', 20000));
$t->assertTrue(
    'the request runs under a zlib handler',
    array_intersect($handlers, ['zlib output compression', 'ob_gzhandler']) !== []
);

$t->done();
