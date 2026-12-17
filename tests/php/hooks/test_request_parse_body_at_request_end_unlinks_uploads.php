<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A request_parse_body() call made as a worker's request ends — from a read
// filter's onClose() on a php://input stream the request left open, with no
// request current — adds to that request's upload registry rather than
// replacing it (main/rfc1867.c, PHP 8.4.29 / 8.5.14 / 8.6.1). The registry is
// still the ending request's, and its files go with it.
//
// Two sightings on one worker (PHP_WORKERS=1), adjacent: a multipart POST that
// leaves such a stream open in worker-scope state and records its upload, and
// a GET that checks the call ran and the upload is gone.

if (!class_exists('OxphpParseBodyOnClose', false)) {
    final class OxphpParseBodyOnClose extends php_user_filter
    {
        public static ?string $outcome = null;

        public function filter($in, $out, &$consumed, bool $closing): int
        {
            while ($bucket = stream_bucket_make_writeable($in)) {
                $consumed += $bucket->datalen;
                stream_bucket_append($out, $bucket);
            }
            return PSFS_PASS_ON;
        }

        public function onClose(): void
        {
            try {
                request_parse_body();
                self::$outcome = 'returned';
            } catch (\Throwable $e) {
                self::$outcome = get_class($e) . ': ' . $e->getMessage();
            }
        }
    }
    stream_filter_register('oxphp.parse_body_on_close', OxphpParseBodyOnClose::class);
}

$t = new TestCase('request_parse_body_at_request_end_unlinks_uploads', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    OxphpParseBodyOnClose::$outcome = null;
    $tmp = (string) ($_FILES['doc']['tmp_name'] ?? '');
    $t->assertTrue('the request\'s own parse registered the upload', is_uploaded_file($tmp));

    $reader = fopen('php://input', 'r');
    stream_filter_append($reader, 'oxphp.parse_body_on_close', STREAM_FILTER_READ);
    $sharedState['parse_on_close_reader'] = $reader;
    $sharedState['parse_on_close_upload'] = $tmp;
} else {
    $t->assertKeyExists('the request before this one recorded its upload', $sharedState, 'parse_on_close_upload');
    $tmp = (string) ($sharedState['parse_on_close_upload'] ?? '');
    unset($sharedState['parse_on_close_reader'], $sharedState['parse_on_close_upload']);

    $t->meta('outcome', OxphpParseBodyOnClose::$outcome);
    $t->assertSame('the filter called request_parse_body() as that request ended', OxphpParseBodyOnClose::$outcome, 'returned');
    $t->meta('upload', $tmp);
    $t->assertFalse('and the end of that request deleted the upload', $tmp !== '' && file_exists($tmp));
}

$t->done();
