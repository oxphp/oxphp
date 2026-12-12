<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A worker's resource list is shared by every request on it, so one request
// can close the body of another that is paused, and the paused one gets back
// an SG(request_info) still naming the freed stream. A request_parse_body()
// call made as it ends — from a read filter's onClose() on a php://input
// stream it left open, with no request current — must not read through that
// pointer, and the body the call makes in its place is released with the
// request rather than kept for the life of the worker.
//
// Two sightings on one worker (PHP_WORKERS=1), adjacent. The first leaves such
// a stream open, hands its body's resource id to an inner request and parks;
// the inner request closes that body and fills the freed block with php://temp
// streams holding a marker. Route over passes post_max_size 1, so the call
// buffers no body and the handler reads whatever the request names; route
// within lets the call buffer a body of its own. The second sighting reads what
// the call returned and whether the body it made is still open.

if (!class_exists('OxphpReparseAfterBodyClosed', false)) {
    final class OxphpReparseAfterBodyClosed extends php_user_filter
    {
        public static string $route = '';
        public static ?string $outcome = null;
        public static ?int $made = null;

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
            set_error_handler(static fn (): bool => true);
            try {
                $parsed = request_parse_body(self::$route === 'over' ? ['post_max_size' => '1'] : []);
                self::$outcome = json_encode($parsed[0]);
            } catch (\Throwable $e) {
                self::$outcome = get_class($e) . ': ' . $e->getMessage();
            } finally {
                restore_error_handler();
            }
            foreach (get_resources('stream') as $id => $res) {
                $meta = stream_get_meta_data($res);
                if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && (self::$made === null || $id > self::$made)) {
                    self::$made = $id;
                }
            }
        }
    }
    stream_filter_register('oxphp.reparse_after_body_closed', OxphpReparseAfterBodyClosed::class);
}

$t = new TestCase('request_parse_body_at_end_after_body_closed', 'hooks');
$sighting = (int) ($_GET['sighting'] ?? 0);
$route = (string) ($_GET['route'] ?? '');
$t->meta('route', $route);
$t->assertTrue('the suite line names a route', in_array($route, ['over', 'within'], true));

if ($sighting === 1) {
    OxphpReparseAfterBodyClosed::$route = $route;
    OxphpReparseAfterBodyClosed::$outcome = null;
    OxphpReparseAfterBodyClosed::$made = null;

    $reader = fopen('php://input', 'r');
    stream_filter_append($reader, 'oxphp.reparse_after_body_closed', STREAM_FILTER_READ);
    $sharedState['reparse_after_closed_reader'] = $reader;

    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $bodyId);
    $sharedState['reparse_after_closed_body_id'] = $bodyId;

    if ($bodyId !== null) {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        $t->assertTrue('inner self-request socket connected', $sock !== false);
        fwrite($sock, "GET /tests/hooks/fixture_inner_close_body.php?id={$bodyId} HTTP/1.1\r\n"
            . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
        stream_set_timeout($sock, 5);

        sleep(2);                               // hooked: suspends this request fiber

        $resp = (string) stream_get_contents($sock);
        fclose($sock);
        $t->assertContains('the inner request closed this request\'s body', $resp, 'INNER-CLOSED');
    }
} else {
    $bodyId = (int) ($sharedState['reparse_after_closed_body_id'] ?? 0);
    foreach ((array) ($sharedState['parked_body_fillers'] ?? []) as $filler) {
        fclose($filler);
    }
    unset($sharedState['parked_body_fillers'], $sharedState['reparse_after_closed_reader'],
        $sharedState['reparse_after_closed_body_id']);

    $made = OxphpReparseAfterBodyClosed::$made;
    $t->meta('outcome', OxphpReparseAfterBodyClosed::$outcome);
    $t->meta('made', $made);
    $t->assertSame('the call found no body standing', OxphpReparseAfterBodyClosed::$outcome, '[]');
    $t->assertTrue('the call made a body in place of the closed one', $made !== null && $made > $bodyId);
    // Every resource, closed ones included: one the release closed but did
    // not let go of would still be listed, as a resource of no type.
    $t->assertFalse('and that body was released with its request', $made !== null && isset(get_resources()[$made]));
}

$t->done();
