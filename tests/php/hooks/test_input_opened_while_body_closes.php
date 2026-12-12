<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A filter on the request body runs its onClose() when the body is closed at
// the end of the request, after the request has let go of it. php://input
// opened there finds no body and makes a fresh, empty one, which belongs to no
// request: it has to be closed by the worker, not left in its resource list.
//
// Three sightings on one worker (PHP_WORKERS=1), adjacent:
//   1. GET  — the number of streams the worker holds;
//   2. POST — puts such a filter on the body;
//   3. GET  — the same number again.

$t = new TestCase('input_opened_while_body_closes', 'hooks');

$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if (!class_exists('OxPHPInputOnBodyCloseFilter', false)) {
    class OxPHPInputOnBodyCloseFilter extends php_user_filter
    {
        public static ?string $read = null;

        public function onClose(): void
        {
            $input = fopen('php://input', 'r');
            self::$read = $input === false ? null : (string) stream_get_contents($input);
        }

        /** @param resource $in @param resource $out */
        public function filter($in, $out, &$consumed, bool $closing): int
        {
            return PSFS_PASS_ON;
        }
    }
}

if (!in_array('oxphp-input-on-body-close', stream_get_filters(), true)) {
    stream_filter_register('oxphp-input-on-body-close', OxPHPInputOnBodyCloseFilter::class);
}

if ($sighting === 1) {
    $sharedState['input_on_body_close_streams'] = count(get_resources('stream'));
    OxPHPInputOnBodyCloseFilter::$read = null;
    $t->assertTrue('counted', true);
} elseif ($sighting === 2) {
    $body = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($body === null || $id > $body)) {
            $body = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $body);
    if ($body !== null) {
        stream_filter_append(get_resources('stream')[$body], 'oxphp-input-on-body-close', STREAM_FILTER_READ);
    }
} else {
    $before = $sharedState['input_on_body_close_streams'] ?? null;
    unset($sharedState['input_on_body_close_streams']);
    $t->assertSame('the filter ran and found an empty body', OxPHPInputOnBodyCloseFilter::$read, '');
    $t->meta('streams_before', $before);
    $t->assertSame(
        'the body made there was closed with its request',
        count(get_resources('stream')),
        $before
    );
}

$t->done();
