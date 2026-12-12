<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// request_parse_body() is refused while a multipart parse is in progress. A
// fatal error from the error handler inside the multipart parse of a
// request_parse_body() call ends the parse without the parser's own end, and a
// call made after it in the same request — from a shutdown function, which
// still runs — must not be refused for a parse that is over.
//
// Two sightings. The first is a chunked multipart PUT, so there is no
// Content-Length to check the limit against before the parse, and rfc1867
// warns that the body exceeds it at the end of the parse, still inside it. The
// error handler fatals on that warning, and a shutdown function records what a
// second call does. The second sighting reads the record. No TestCase in the
// first: its own shutdown function would answer for the fatal.

$record = sys_get_temp_dir() . '/oxphp-rpb-bailout-parse-usable.txt';
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    @unlink($record);
    register_shutdown_function(static function () use ($record): void {
        try {
            request_parse_body();
            $outcome = 'returned';
        } catch (\Throwable $e) {
            $outcome = get_class($e) . ': ' . $e->getMessage();
        }
        file_put_contents($record, $outcome);
    });

    if (!function_exists('oxphp_rpb_bailout_classic_fatal')) {
        function oxphp_rpb_bailout_classic_fatal(): void
        {
            class OxphpRpbBailoutClassicFatal
            {
            }
        }
    }
    set_error_handler(static function (int $errno, string $errstr): bool {
        static $fired = false;
        if (!$fired && str_contains($errstr, 'Actual POST length does not match Content-Length')) {
            $fired = true;
            oxphp_rpb_bailout_classic_fatal();
            oxphp_rpb_bailout_classic_fatal();
        }
        return true;
    });
    request_parse_body(['post_max_size' => 64]);
    echo "NOT-FATAL\n";
    exit;
}

$t = new TestCase('request_parse_body_bailout_leaves_parse_usable', 'input');
$outcome = is_file($record) ? (string) file_get_contents($record) : null;
@unlink($record);
$t->meta('second_call', $outcome);
$t->assertNotNull('the request before this one fatalled inside the parse and ran its shutdown function', $outcome);
$t->assertTrue(
    'a call after a fatal inside a multipart parse is not refused as one inside it',
    is_string($outcome) && !str_contains($outcome, 'while a multipart body is being parsed')
);
$t->done();
