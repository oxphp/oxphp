<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// In worker mode the body a request arrives with is parsed inside that request,
// before its script runs, with whatever error handler the worker has standing —
// one installed by an earlier request, or at bootstrap. That handler must not be
// able to close the body the parse is reading: sapi_read_standard_form_data()
// warns that a chunked body exceeds post_max_size and then rewinds
// SG(request_info).request_body without checking it.
//
// arm   — installs a handler that closes every request body it can find (TEMP
//         streams with no URI) on that warning and records what fclose()
//         answered; it is the last one installed, so the next request's parse
//         calls it.
// probe — a chunked POST over this profile's 16-byte post_max_size. Its script
//         runs only if the parse survived, and reads the record.
//
// And once a parse ends, its body closes again, even when the parse was ended
// by a fatal error from that handler:
// fatal-arm   — installs a handler that fatals on the same warning, once;
// fatal-probe — a chunked POST over the limit, whose parse it ends (500);
// after       — a POST under the limit, whose script closes its own body.
// PHP_WORKERS=1 (this profile) puts every phase on the same worker.

$phase = (string) ($_GET['phase'] ?? '');

if ($phase === 'fatal-probe') {
    echo "NOT-FATAL\n";
    exit;
}

$t = new TestCase('body_close_refused_during_input_build', 'mbtranslate');

if ($phase === 'fatal-arm') {
    if (!function_exists('oxphp_build_body_fatal')) {
        function oxphp_build_body_fatal(): void
        {
            class OxphpBuildBodyFatal
            {
            }
        }
    }
    set_error_handler(static function (int $errno, string $errstr): bool {
        static $fired = false;
        if (!$fired && str_contains($errstr, 'Actual POST length does not match')) {
            $fired = true;
            oxphp_build_body_fatal();
            oxphp_build_body_fatal();
        }
        return true;
    });
    $t->assertTrue('the fatal handler is installed for the next request', true);
    $t->done();
}

if ($phase === 'after') {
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
    $t->meta('closes', $closes);
    $t->assertTrue('the script found its body', $closes !== []);
    $t->assertSame(
        'and closed it once no parse was running',
        array_values(array_filter($closes, static fn ($c): bool => $c !== true)),
        []
    );
    $t->done();
}

if ($phase === 'arm') {
    $GLOBALS['ox_build_body_closes'] = null;
    set_error_handler(static function (int $errno, string $errstr): bool {
        if (str_contains($errstr, 'Actual POST length does not match')
            && $GLOBALS['ox_build_body_closes'] === null) {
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
            $GLOBALS['ox_build_body_closes'] = $closes;
        }
        return true;
    });
    $t->assertTrue('the closing handler is installed for the next request', true);
    $t->done();
}

$closes = $GLOBALS['ox_build_body_closes'] ?? null;
$t->meta('closes', $closes);
$t->assertTrue('the parse called the closing handler', is_array($closes) && $closes !== []);
$t->assertSame(
    'every close of the body being parsed was refused',
    is_array($closes) ? array_values(array_filter($closes)) : null,
    []
);
$t->assertSame('the parse read the body', $_POST, ['a' => '12345678901234567890']);
$t->done();
