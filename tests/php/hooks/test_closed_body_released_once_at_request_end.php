<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A body the script has closed is still held by the request's claim on it, and
// by the record a request_parse_body() call keeps of the body it parses in
// place of. The end of the request releases it once: a second release takes a
// reference that belongs to the script, and frees the resource while a
// variable still names it.
//
// The second release came from the php:// opener. A php://input stream the
// request leaves open is closed as the request ends, and a read filter on it
// runs onClose(), which opens php://input with no request current — while the
// ending request's claim and records are still installed.
//
// Two sightings on one worker (PHP_WORKERS=1), adjacent:
//   1. PUT — opens php://input with that filter, calls request_parse_body()
//            (a JSON body is not one it parses, so it throws after recording
//            the body), keeps the body's resource and the reader in
//            worker-scope state, and closes the body.
//   2. GET — the kept resource must still be in the resource list. Asked of
//            the list rather than of the variable, which on a broken build
//            names freed memory.

if (!class_exists('OxphpReopenInputOnClose', false)) {
    final class OxphpReopenInputOnClose extends php_user_filter
    {
        public static ?bool $opened = null;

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
            self::$opened = is_resource(fopen('php://input', 'r'));
        }
    }
    stream_filter_register('oxphp.reopen_input_on_close', OxphpReopenInputOnClose::class);
}

$t = new TestCase('closed_body_released_once_at_request_end', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    OxphpReopenInputOnClose::$opened = null;
    $reader = fopen('php://input', 'r');
    stream_filter_append($reader, 'oxphp.reopen_input_on_close', STREAM_FILTER_READ);

    try {
        request_parse_body();
        $outcome = 'returned';
    } catch (\Throwable $e) {
        $outcome = get_class($e) . ': ' . $e->getMessage();
    }
    $t->assertContains('request_parse_body() refuses a JSON body', $outcome, 'is not supported');

    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $bodyId);

    if ($bodyId !== null) {
        $body = get_resources('stream')[$bodyId];
        $sharedState['closed_body_kept'] = $body;
        $sharedState['closed_body_kept_id'] = $bodyId;
        $sharedState['closed_body_reader'] = $reader;
        fclose($body);
        unset($body);
        $t->assertFalse('the body is closed', is_resource($sharedState['closed_body_kept']));
    }
} else {
    $t->assertKeyExists('the request before this one kept its body', $sharedState, 'closed_body_kept_id');
    $id = (int) ($sharedState['closed_body_kept_id'] ?? 0);

    $t->assertTrue(
        'the filter on the reader opened php://input as that request ended',
        OxphpReopenInputOnClose::$opened === true
    );
    $listed = isset(get_resources()[$id]);
    $t->assertTrue('the kept resource outlived the end of its request', $listed);

    if ($listed) {
        // Only with the list saying it is still there: otherwise the variable
        // names freed memory, and dropping it would free it again.
        unset($sharedState['closed_body_kept'], $sharedState['closed_body_reader']);
    }
    unset($sharedState['closed_body_kept_id']);
}

$t->done();
