<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The end of a request closes every resource newest first, the request body
// among them, and a stream filter's onClose() on a stream opened before the
// body runs once the body is gone. What it reaches through SG(request_info)
// then must find no body rather than the freed one: a php://input it opens and
// a request_parse_body() it calls. A php://input stream already open is not
// such a route: it is newer than its body and is closed before it.
//
// Two sightings. The first is a PUT whose body the script reads through
// php://input only after it has put the filter on a php://memory stream, so
// that the body is newer and closes first. The filter fills the freed blocks of
// every small size before it reads, so that a read of the freed body faults
// rather than finds it intact, and records what it read. The second sighting
// reads the record.

$record = sys_get_temp_dir() . '/oxphp-body-freed-before-filter-close.json';
$sighting = (int) ($_GET['sighting'] ?? 0);
$route = (string) ($_GET['route'] ?? '');

$t = new TestCase('body_freed_before_filter_close', 'input');
$t->meta('route', $route);
$t->assertTrue('the suite line names a route', in_array($route, ['open', 'parse'], true));

if ($sighting === 1) {
    if (is_file($record)) {
        unlink($record);
    }

    final class OxphpBodyFreedBeforeFilterClose extends php_user_filter
    {
        public static string $route = '';
        public static string $record = '';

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
            $fill = [];
            for ($n = 1; $n <= 640; $n++) {
                for ($k = 0; $k < 4; $k++) {
                    $fill[] = str_repeat("\0", $n);
                }
            }
            try {
                if (self::$route === 'open') {
                    $seen = file_get_contents('php://input');
                } else {
                    set_error_handler(static fn (): bool => true);
                    try {
                        $seen = request_parse_body(['post_max_size' => '1'])[0];
                    } finally {
                        restore_error_handler();
                    }
                }
            } catch (\Throwable $e) {
                $seen = get_class($e) . ': ' . $e->getMessage();
            }
            file_put_contents(self::$record, json_encode(['seen' => $seen]));
        }
    }
    stream_filter_register('oxphp.body_freed_before_filter_close', OxphpBodyFreedBeforeFilterClose::class);
    OxphpBodyFreedBeforeFilterClose::$route = $route;
    OxphpBodyFreedBeforeFilterClose::$record = $record;

    $filtered = fopen('php://memory', 'w+');
    $filteredId = get_resource_id($filtered);
    stream_filter_append($filtered, 'oxphp.body_freed_before_filter_close', STREAM_FILTER_WRITE);

    $t->assertGreaterThan('the script read the body', strlen((string) file_get_contents('php://input')), 0);

    // The premise: the body is newer than the filtered stream. A body closes
    // in its own slot of the list: while the list closes, PHP ignores the
    // close the stream inside it passes on to it (main/streams/streams.c
    // _php_stream_free).
    $bodyId = null;
    foreach (get_resources('stream') as $id => $res) {
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
            $bodyId = $id;
        }
    }
    $t->meta('filtered', $filteredId);
    $t->meta('body', $bodyId);
    $t->assertTrue('the body is closed before the filtered stream', $bodyId !== null && $bodyId > $filteredId);
    $GLOBALS['oxphp_body_freed_filtered'] = $filtered;
} else {
    $seen = is_file($record) ? json_decode((string) file_get_contents($record), true) : null;
    if (is_file($record)) {
        unlink($record);
    }
    $t->meta('seen', $seen);
    $t->assertSame(
        'the filter found no body as the request before ended',
        $seen,
        ['seen' => $route === 'parse' ? [] : '']
    );
}

$t->done();
