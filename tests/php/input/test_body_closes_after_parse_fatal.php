<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// While request_parse_body() reads the body, a close of it is refused. A fatal
// error from the error handler inside that call ends the parse, and the body
// must close again afterwards: a close from a shutdown function of the same
// request, which still runs, is not refused for a parse that is over.
//
// Two sightings. The first is a chunked PUT, so the over-limit warning comes
// while the body is read; the error handler fatals on it, and a shutdown
// function closes the body and records what fclose() answered. The second
// sighting reads the record. No TestCase in the first: its own shutdown function
// would answer for the fatal.

$record = sys_get_temp_dir() . '/oxphp-body-closes-after-parse-fatal.txt';
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    if (is_file($record)) {
        unlink($record);
    }
    register_shutdown_function(static function () use ($record): void {
        $closes = [];
        foreach (get_resources('stream') as $res) {
            // A close of a body closes the stream inside it, listed after it.
            if (get_resource_type($res) !== 'stream') {
                continue;
            }
            $meta = stream_get_meta_data($res);
            if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri'])) {
                $closes[] = @fclose($res);
            }
        }
        file_put_contents($record, json_encode($closes));
    });

    if (!function_exists('oxphp_body_closes_after_parse_fatal')) {
        function oxphp_body_closes_after_parse_fatal(): void
        {
            class OxphpBodyClosesAfterParseFatal
            {
            }
        }
    }
    set_error_handler(static function (int $errno, string $errstr): bool {
        if (str_contains($errstr, 'Actual POST length does not match')) {
            oxphp_body_closes_after_parse_fatal();
            oxphp_body_closes_after_parse_fatal();
        }
        return true;
    });
    request_parse_body(['post_max_size' => '1']);
    echo "NOT-FATAL\n";
    exit;
}

$t = new TestCase('body_closes_after_parse_fatal', 'input');
$closes = is_file($record) ? json_decode((string) file_get_contents($record), true) : null;
if (is_file($record)) {
    unlink($record);
}
$t->meta('closes', $closes);
$t->assertTrue('the shutdown function of the request that fatalled found the body', is_array($closes) && $closes !== []);
$t->assertSame(
    'and closed it',
    is_array($closes) ? array_values(array_filter($closes, static fn ($c): bool => $c !== true)) : null,
    []
);
$t->done();
