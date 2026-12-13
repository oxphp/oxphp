<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A php://input stream reads the request body through a bare pointer, and the
// body is a stream resource like any other, which get_resources() hands out.
// Closing it from the script must not leave a php://input stream opened before
// the close reading freed memory: streams opened after the close take the
// freed blocks, here php://temp streams holding a marker, and a rewind and a
// read through the old pointer land in one of them. The stream reads nothing
// more instead.
//
// ?via= closes the body with fclose() (the default), with pclose(), or with
// fclose() of the memory stream the body encloses. From 8.6.0 PHP refuses that
// last one (main/streams/streams.c php_stream_encloses()), and the reader goes
// on reading the body.
//
// ?via=filter_fclose and ?via=filter_pclose close the body from a user filter
// on the memory stream inside it, as the reader's first read runs the filter:
// freeing the body there would free that memory stream under the filter and
// the reader under its own read. The close is refused with the warning
// fclose() gives for a stream it must not close on the PHP version running
// (ext/standard/file.c), and the reader reads the whole body.

$t = new TestCase('php_input_reader_after_body_closed', 'input');

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);

$reader = fopen('php://input', 'r');

if ($via === 'filter_fclose' || $via === 'filter_pclose') {
    if (!class_exists('OxphpBodyCloseFromFilter', false)) {
        final class OxphpBodyCloseFromFilter extends php_user_filter
        {
            /** @var resource|null */
            public static $body = null;
            public static string $call = 'fclose';
            public static mixed $result = null;
            public static ?string $warning = null;

            public function filter($in, $out, &$consumed, bool $closing): int
            {
                while ($bucket = stream_bucket_make_writeable($in)) {
                    $consumed += $bucket->datalen;
                    stream_bucket_append($out, $bucket);
                }
                if (self::$body !== null) {
                    $body = self::$body;
                    self::$body = null;
                    set_error_handler(static function (int $errno, string $errstr): bool {
                        OxphpBodyCloseFromFilter::$warning = $errstr;
                        return true;
                    });
                    try {
                        self::$result = (self::$call)($body);
                    } finally {
                        restore_error_handler();
                    }
                }
                return PSFS_PASS_ON;
            }
        }
    }
    if (!in_array('oxphp.body_close_from_filter', stream_get_filters(), true)) {
        stream_filter_register('oxphp.body_close_from_filter', OxphpBodyCloseFromFilter::class);
    }
    $body = null;
    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            [$bodyId, $body] = [$id, $res];
        }
    }
    unset($res);
    // php://temp makes its memory stream right after itself.
    $inner = $bodyId !== null ? (get_resources('stream')[$bodyId + 1] ?? null) : null;
    $t->assertSame(
        'the body encloses the memory stream registered after it',
        $inner !== null ? stream_get_meta_data($inner)['stream_type'] : null,
        'MEMORY'
    );
    if ($inner !== null) {
        $call = $via === 'filter_pclose' ? 'pclose' : 'fclose';
        OxphpBodyCloseFromFilter::$call = $call;
        OxphpBodyCloseFromFilter::$body = $body;
        stream_filter_append($inner, 'oxphp.body_close_from_filter', STREAM_FILTER_READ);
        $read = stream_get_contents($reader);
        $t->meta('result', OxphpBodyCloseFromFilter::$result);
        $t->meta('warning', OxphpBodyCloseFromFilter::$warning);
        $t->assertTrue('the filter ran and made its call', OxphpBodyCloseFromFilter::$body === null);
        $t->assertSame('the close was refused', OxphpBodyCloseFromFilter::$result, $call === 'pclose' ? -1 : false);
        $t->assertSame(
            'with the warning for a stream that must not be closed',
            OxphpBodyCloseFromFilter::$warning,
            PHP_VERSION_ID >= 80500
                ? "{$call}(): cannot close the provided stream, as it must not be manually closed"
                : "{$call}(): {$bodyId} is not a valid stream resource"
        );
        $t->assertSame('the reader reads the whole body', $read, 'probe=closed-reader');
        $t->assertTrue('and the body is still open', is_resource($body));
    }
    $t->done();
}

$t->assertSame('the reader starts on the body', fread($reader, 6), 'probe=');

$bodyId = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
        $bodyId = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $bodyId);

if ($bodyId !== null) {
    $streams = get_resources('stream');
    if ($via === 'inner') {
        // php://temp makes its memory stream right after itself.
        $inner = $streams[$bodyId + 1] ?? null;
        $t->assertSame(
            'the body encloses the memory stream registered after it',
            $inner !== null ? stream_get_meta_data($inner)['stream_type'] : null,
            'MEMORY'
        );
        if ($inner !== null && PHP_VERSION_ID >= 80600) {
            $warning = null;
            set_error_handler(static function (int $errno, string $errstr) use (&$warning): bool {
                $warning = $errstr;
                return true;
            });
            try {
                $closed = fclose($inner);
            } finally {
                restore_error_handler();
            }
            $t->assertSame('fclose() of the memory stream is refused', $closed, false);
            $t->assertNotNull('with a warning', $warning);
            rewind($reader);
            $t->assertSame('and the reader goes on reading the body', stream_get_contents($reader), 'probe=closed-reader');
            $t->done();
        }
        if ($inner !== null) {
            fclose($inner);
        }
    } elseif ($via === 'pclose') {
        pclose($streams[$bodyId]);
    } else {
        fclose($streams[$bodyId]);
    }
    unset($streams);

    $fillers = [];
    for ($i = 0; $i < 8; $i++) {
        $filler = fopen('php://temp', 'w+');
        fwrite($filler, 'FILLER-MARK-7f3a');
        $fillers[] = $filler;
    }

    rewind($reader);
    $rest = stream_get_contents($reader);
    $t->meta('rest', is_string($rest) ? substr($rest, 0, 64) : $rest);
    $t->assertSame('the reader reads nothing once the body is closed', $rest, '');
}

$t->done();
