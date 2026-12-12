<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A request_parse_body() call made as a worker's request ends — from a read
// filter's onClose() on a php://input stream the request left open, with no
// request current — reads the urlencoded body again into a new stream in place
// of the request's own. The body has been read by then, so the new stream is
// empty and so is what the call returns. The body it replaces is still the
// ending request's, and is released with it rather than left open for the life
// of the worker.
//
// Two sightings on one worker (PHP_WORKERS=1), adjacent: a urlencoded POST
// that leaves such a stream open in worker-scope state and records its body's
// resource id, and a GET that checks the call ran and that id no longer names
// an open stream.

if (!class_exists('OxphpReparseBodyOnClose', false)) {
    final class OxphpReparseBodyOnClose extends php_user_filter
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
                $parsed = request_parse_body();
                self::$outcome = json_encode($parsed[0]);
            } catch (\Throwable $e) {
                self::$outcome = get_class($e) . ': ' . $e->getMessage();
            }
        }
    }
    stream_filter_register('oxphp.reparse_body_on_close', OxphpReparseBodyOnClose::class);
}

$t = new TestCase('request_parse_body_at_request_end_releases_body', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    OxphpReparseBodyOnClose::$outcome = null;
    $reader = fopen('php://input', 'r');
    stream_filter_append($reader, 'oxphp.reparse_body_on_close', STREAM_FILTER_READ);

    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $bodyId);
    $sharedState['reparse_on_close_reader'] = $reader;
    $sharedState['reparse_on_close_body_id'] = $bodyId;
} else {
    $t->assertKeyExists('the request before this one recorded its body', $sharedState, 'reparse_on_close_body_id');
    $id = (int) ($sharedState['reparse_on_close_body_id'] ?? 0);
    unset($sharedState['reparse_on_close_reader'], $sharedState['reparse_on_close_body_id']);

    $t->meta('outcome', OxphpReparseBodyOnClose::$outcome);
    $t->assertSame('the filter parsed the body again as that request ended', OxphpReparseBodyOnClose::$outcome, '[]');
    // Every resource, closed ones included: one the release closed but did
    // not let go of would still be listed, as a resource of no type.
    $t->assertFalse('and the body that call replaced was released with its request', isset(get_resources()[$id]));
}

$t->done();
