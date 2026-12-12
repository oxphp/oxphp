<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A body PHP makes between requests belongs to no request, and the worker
// releases it at the points where it lets go of what belongs to no request.
// Releasing one runs its filters, which can make another, so each such point
// goes a bounded number of rounds; and a body still standing when the next
// request is installed cannot be released there. It is released at the next
// such point instead of being left open for the life of the worker.
//
// A filter on a body opens php://input as the body closes, which makes the next
// body, and puts itself on that one — a chain of bodies, each made as the one
// before is released, longer than the rounds the points between two requests
// go together.
//
// Sightings on one worker (PHP_WORKERS=1), adjacent:
//   1. GET  — the number of streams the worker holds;
//   2. POST — puts the filter on its own body, which starts the chain as the
//             request ends;
//   3-5. GET — the chain runs on between them;
//   6. GET  — it ran to its end, and the worker holds what it held at 1.

if (!class_exists('OxphpStrayBodyChain', false)) {
    final class OxphpStrayBodyChain extends php_user_filter
    {
        public const LENGTH = 16;
        public static int $made = 0;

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
            if (self::$made >= self::LENGTH) {
                return;
            }
            $known = array_keys(get_resources('stream'));
            $input = fopen('php://input', 'r');
            if ($input === false) {
                return;
            }
            foreach (get_resources('stream') as $id => $res) {
                if (in_array($id, $known, true) || $res === $input) {
                    continue;
                }
                $meta = stream_get_meta_data($res);
                if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri'])) {
                    self::$made++;
                    stream_filter_append($res, 'oxphp.stray_body_chain', STREAM_FILTER_READ);
                    return;
                }
            }
        }
    }
    stream_filter_register('oxphp.stray_body_chain', OxphpStrayBodyChain::class);
}

$t = new TestCase('stray_input_body_released', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    OxphpStrayBodyChain::$made = 0;
    $sharedState['stray_body_streams'] = count(get_resources('stream'));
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
        stream_filter_append(get_resources('stream')[$body], 'oxphp.stray_body_chain', STREAM_FILTER_READ);
    }
} elseif ($sighting < 6) {
    $t->meta('made', OxphpStrayBodyChain::$made);
    $t->assertTrue('the chain runs on', true);
} else {
    $before = $sharedState['stray_body_streams'] ?? null;
    unset($sharedState['stray_body_streams']);
    $t->meta('made', OxphpStrayBodyChain::$made);
    $t->meta('streams_before', $before);
    $t->assertSame('the chain ran to its end', OxphpStrayBodyChain::$made, OxphpStrayBodyChain::LENGTH);
    $t->assertSame('and every body it made was released', count(get_resources('stream')), $before);
}

$t->done();
