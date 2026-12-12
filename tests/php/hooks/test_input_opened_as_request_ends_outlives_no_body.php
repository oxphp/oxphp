<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A php://input stream opened as a worker's request ends — from a read
// filter's onClose() on a php://input stream the request left open — reads the
// request's body through a bare pointer. The body is closed after it, and a
// filter on the body runs PHP as it closes; that PHP must not find the stream
// still reading the body being freed. It reads nothing.
//
// Two sightings on one worker (PHP_WORKERS=1), adjacent: a urlencoded POST
// that sets the filters up and leaves the first stream open in worker-scope
// state, and a GET that reads what the filter on the body saw.

if (!class_exists('OxphpInputOpenedAsRequestEnds', false)) {
    final class OxphpInputOpenedAsRequestEnds
    {
        /** @var resource|null */
        public static $late = null;
        public static ?bool $opened = null;
        public static ?string $read = null;
    }

    final class OxphpOpenLateInputOnClose extends php_user_filter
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
            OxphpInputOpenedAsRequestEnds::$late = fopen('php://input', 'r');
            OxphpInputOpenedAsRequestEnds::$opened = is_resource(OxphpInputOpenedAsRequestEnds::$late);
        }
    }

    final class OxphpReadLateInputOnClose extends php_user_filter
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
            $late = OxphpInputOpenedAsRequestEnds::$late;
            try {
                OxphpInputOpenedAsRequestEnds::$read = is_resource($late)
                    ? (string) stream_get_contents($late, -1, 0)
                    : 'closed';
            } catch (\Throwable $e) {
                OxphpInputOpenedAsRequestEnds::$read = 'closed';
            }
        }
    }
    stream_filter_register('oxphp.open_late_input_on_close', OxphpOpenLateInputOnClose::class);
    stream_filter_register('oxphp.read_late_input_on_close', OxphpReadLateInputOnClose::class);
}

$t = new TestCase('input_opened_as_request_ends_outlives_no_body', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);

if ($sighting === 1) {
    OxphpInputOpenedAsRequestEnds::$late = null;
    OxphpInputOpenedAsRequestEnds::$opened = null;
    OxphpInputOpenedAsRequestEnds::$read = null;

    $reader = fopen('php://input', 'r');
    stream_filter_append($reader, 'oxphp.open_late_input_on_close', STREAM_FILTER_READ);

    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $bodyId);
    if ($bodyId !== null) {
        stream_filter_append(get_resources('stream')[$bodyId], 'oxphp.read_late_input_on_close', STREAM_FILTER_READ);
    }
    $sharedState['late_input_reader'] = $reader;
} else {
    unset($sharedState['late_input_reader']);
    $read = OxphpInputOpenedAsRequestEnds::$read;
    OxphpInputOpenedAsRequestEnds::$late = null;
    $t->meta('read', $read === null ? null : substr($read, 0, 64));
    $t->assertTrue('php://input opened as that request ended', OxphpInputOpenedAsRequestEnds::$opened === true);
    $t->assertNotNull('the filter on the body ran after it', $read);
    $t->assertTrue('and the stream opened as it ended read nothing of the body', $read === '' || $read === 'closed');
}

$t->done();
