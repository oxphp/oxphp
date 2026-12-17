<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A php://input stream the script leaves open is closed with the request's
// resource list, after every module's request shutdown has run, and a read
// filter on it runs onClose() then. A request_parse_body() called there adds
// to the request's upload registry rather than replacing it (main/rfc1867.c,
// PHP 8.4.29 / 8.5.14 / 8.6.1); the registry is still the request's and has to
// have its files deleted with it.
//
// Two sightings: a multipart POST that leaves such a stream open and records
// its upload in a marker file, and a GET that checks the call ran and the
// upload is gone. Not by worker-scope state, since traditional routing keeps
// none.

if (!class_exists('OxphpParseBodyAsResourcesClose', false)) {
    final class OxphpParseBodyAsResourcesClose extends php_user_filter
    {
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
                $outcome = 'returned';
            } catch (\Throwable $e) {
                $outcome = get_class($e) . ': ' . $e->getMessage();
            }
            file_put_contents(sys_get_temp_dir() . '/oxphp-parse-body-as-resources-close-outcome', $outcome);
        }
    }
    stream_filter_register('oxphp.parse_body_as_resources_close', OxphpParseBodyAsResourcesClose::class);
}

$t = new TestCase('request_parse_body_as_resources_close_unlinks_uploads', 'input');

$marker = sys_get_temp_dir() . '/oxphp-parse-body-as-resources-close';
$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    if (is_file($marker . '-outcome')) {
        unlink($marker . '-outcome');
    }
    $tmp = (string) ($_FILES['doc']['tmp_name'] ?? '');
    $t->assertTrue('the request\'s own parse registered the upload', is_uploaded_file($tmp));
    file_put_contents($marker, $tmp);

    $GLOBALS['oxphp_left_open_input'] = fopen('php://input', 'r');
    stream_filter_append($GLOBALS['oxphp_left_open_input'], 'oxphp.parse_body_as_resources_close', STREAM_FILTER_READ);
} else {
    $tmp = is_file($marker) ? (string) file_get_contents($marker) : '';
    $outcome = is_file($marker . '-outcome') ? (string) file_get_contents($marker . '-outcome') : null;
    foreach ([$marker, $marker . '-outcome'] as $file) {
        if (is_file($file)) {
            unlink($file);
        }
    }

    $t->assertTrue('the POST before this request recorded its upload', $tmp !== '');
    $t->meta('outcome', $outcome);
    $t->assertSame('the filter called request_parse_body() as that request\'s streams closed', $outcome, 'returned');
    $t->meta('upload', $tmp);
    $t->assertFalse('and the end of that request deleted the upload', $tmp !== '' && file_exists($tmp));
}

$t->done();
