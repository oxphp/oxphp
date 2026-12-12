<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// While the end of a request closes its resources, PHP closes a stream only
// from its own resource's destructor (main/streams/streams.c _php_stream_free,
// 8.4.28 / 8.5.13 / 8.6.0). fclose() of the body from a stream filter's
// onClose() then closes nothing, and neither does pclose() of the memory stream
// inside it, which passes the close on to the body. The body must stay the
// request's body: a php://input opened after either call reads it. pclose() of
// the body itself does close it, through its resource, and a php://input stream
// opened on it before then must read nothing rather than the freed body.
//
// Two sightings. The first is a PUT whose body the script opens php://input on
// before it puts the filter on a php://memory stream, so that the filtered
// stream is the newest and closes first, with the body and the reader still
// open. The filter's onClose() makes the route's call and records what it read
// then. The second sighting reads the record.

$record = sys_get_temp_dir() . '/oxphp-body-close-from-filter-as-request-ends.json';
$sighting = (int) ($_GET['sighting'] ?? 0);
$route = (string) ($_GET['route'] ?? '');

$t = new TestCase('body_close_from_filter_as_request_ends', 'input');
$t->meta('route', $route);
$t->assertTrue('the suite line names a route', in_array($route, ['fclose', 'pclose_inner', 'pclose'], true));

if ($sighting === 1) {
    if (is_file($record)) {
        unlink($record);
    }

    final class OxphpBodyCloseFromFilterAsRequestEnds extends php_user_filter
    {
        public static string $route = '';
        public static string $record = '';
        /** @var resource|null */
        public static $body = null;
        /** @var resource|null */
        public static $inner = null;
        /** @var resource|null */
        public static $reader = null;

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
                if (self::$route === 'fclose') {
                    $closed = fclose(self::$body);
                    $seen = file_get_contents('php://input');
                } elseif (self::$route === 'pclose_inner') {
                    $closed = pclose(self::$inner);
                    $seen = file_get_contents('php://input');
                } else {
                    $closed = pclose(self::$body);
                    // Fill the freed blocks of every small size, so that a read of
                    // the freed body faults rather than finds it intact.
                    $fill = [];
                    for ($n = 1; $n <= 640; $n++) {
                        for ($k = 0; $k < 4; $k++) {
                            $fill[] = str_repeat("\0", $n);
                        }
                    }
                    rewind(self::$reader);
                    $seen = stream_get_contents(self::$reader);
                }
            } catch (\Throwable $e) {
                $closed = null;
                $seen = get_class($e) . ': ' . $e->getMessage();
            } finally {
                restore_error_handler();
            }
            file_put_contents(self::$record, json_encode(['closed' => $closed, 'seen' => $seen]));
        }
    }
    stream_filter_register('oxphp.body_close_from_filter_as_request_ends', OxphpBodyCloseFromFilterAsRequestEnds::class);

    $reader = fopen('php://input', 'r');
    $t->assertSame('the reader starts on the body', fread($reader, 4), 'a=1&');

    $bodyId = null;
    $streams = get_resources('stream');
    foreach ($streams as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->assertNotNull('the request body is reachable as a stream resource', $bodyId);
    // php://temp makes its memory stream right after itself.
    $inner = $bodyId !== null ? ($streams[$bodyId + 1] ?? null) : null;
    $t->assertSame(
        'the body encloses the memory stream registered after it',
        $inner !== null ? stream_get_meta_data($inner)['stream_type'] : null,
        'MEMORY'
    );

    OxphpBodyCloseFromFilterAsRequestEnds::$route = $route;
    OxphpBodyCloseFromFilterAsRequestEnds::$record = $record;
    OxphpBodyCloseFromFilterAsRequestEnds::$body = $bodyId !== null ? $streams[$bodyId] : null;
    OxphpBodyCloseFromFilterAsRequestEnds::$inner = $inner;
    OxphpBodyCloseFromFilterAsRequestEnds::$reader = $reader;
    unset($streams);

    $filtered = fopen('php://memory', 'w+');
    stream_filter_append($filtered, 'oxphp.body_close_from_filter_as_request_ends', STREAM_FILTER_WRITE);
    $t->meta('reader', get_resource_id($reader));
    $t->meta('filtered', get_resource_id($filtered));
    $t->assertTrue(
        'the filtered stream is closed before the reader and the body',
        get_resource_id($filtered) > get_resource_id($reader) && get_resource_id($reader) > (int) $bodyId
    );
    $GLOBALS['oxphp_body_close_from_filter_filtered'] = $filtered;
} else {
    $seen = is_file($record) ? json_decode((string) file_get_contents($record), true) : null;
    if (is_file($record)) {
        unlink($record);
    }
    $t->meta('seen', $seen);
    $t->assertTrue('the filter ran as the request before ended', is_array($seen));
    if ($route === 'pclose') {
        $t->assertSame('the reader read nothing once the body was closed', $seen['seen'] ?? null, '');
    } else {
        $t->assertSame('php://input read the body, which stayed open', $seen['seen'] ?? null, 'a=1&b=2');
    }
}

$t->done();
