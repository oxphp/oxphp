<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// php://temp is a stream over a memory stream of its own, and both are
// registered resources, so get_resources() hands the inner one out. Freeing the
// inner one alone would leave the outer stream using it, and closing it a
// second time when it is closed itself. On 8.4 and 8.5 fclose() — and
// gzclose(), which is the same function — close the outer stream instead,
// which closes the inner one with it, as pclose() and the end of a request
// already do. From 8.6.0 PHP marks every enclosed stream as one fclose() must
// refuse (main/streams/streams.c php_stream_encloses()), and it is refused.
//
// The other routes close a stream from a user filter's callback, which marks
// the stream it runs on the same way while it runs (ext/standard/user_filters.c,
// 8.4.28 / 8.5.13 / 8.6.0). Each close is refused with a warning, false from
// fclose() and -1 from pclose(), and the outer stream stays usable:
//   flush        a filter on the inner stream fcloses it as the outer one's
//                close flushes it — the outer resource is closed by then;
//   write        the same filter fcloses it as a write to the open outer stream
//                reaches it, which would free it under the running filter;
//   pclose       likewise with pclose();
//   pclose_self  a filter on the outer stream pcloses that stream;
//   pclose_outer a filter on the outer stream pcloses the inner one, which
//                pclose() would pass on to the outer stream.
// pclose() refuses a stream a filter runs on itself only from 8.4.29 / 8.5.14 /
// 8.6.1 (ext/standard/file.c); before, these closes freed the stream under the
// filter.

$t = new TestCase('temp_inner_stream_fclose', 'input');

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);
$t->assertTrue('the suite line names a known route', in_array(
    $via,
    ['fclose', 'gzclose', 'flush', 'write', 'pclose', 'pclose_self', 'pclose_outer'],
    true
));

if (!class_exists('OxphpCloseFromFilter', false)) {
    final class OxphpCloseFromFilter extends php_user_filter
    {
        /** @var resource|null */
        public static $target = null;
        public static string $call = 'fclose';
        public static bool $onClosing = false;
        public static mixed $result = null;
        public static ?string $warning = null;

        public function filter($in, $out, &$consumed, bool $closing): int
        {
            while ($bucket = stream_bucket_make_writeable($in)) {
                $consumed += $bucket->datalen;
                stream_bucket_append($out, $bucket);
            }
            if (self::$target !== null && $closing === self::$onClosing) {
                $target = self::$target;
                self::$target = null;
                self::$result = OxphpCloseFromFilter::attempt(self::$call, $target, self::$warning);
            }
            return PSFS_PASS_ON;
        }

        /** @param resource $stream */
        public static function attempt(string $call, $stream, ?string &$warning): mixed
        {
            set_error_handler(static function (int $errno, string $errstr) use (&$warning): bool {
                $warning = $errstr;
                return true;
            });
            try {
                return $call($stream);
            } catch (\Throwable $e) {
                return get_class($e) . ': ' . $e->getMessage();
            } finally {
                restore_error_handler();
            }
        }
    }
    stream_filter_register('oxphp.close_from_filter', OxphpCloseFromFilter::class);
}
OxphpCloseFromFilter::$target = null;
OxphpCloseFromFilter::$result = null;
OxphpCloseFromFilter::$warning = null;

$before = array_keys(get_resources('stream'));
$outer = fopen('php://temp', 'r+');
fwrite($outer, 'outer');
$inner = null;
foreach (get_resources('stream') as $id => $res) {
    if (!in_array($id, $before, true) && stream_get_meta_data($res)['stream_type'] === 'MEMORY') {
        $inner = $res;
    }
}
$t->assertNotNull('the inner memory stream is reachable as a resource', $inner);

if ($inner !== null && ($via === 'fclose' || $via === 'gzclose')) {
    $warning = null;
    $closed = OxphpCloseFromFilter::attempt($via, $inner, $warning);
    $t->meta('result', $closed);
    $t->meta('warning', $warning);
    if (PHP_VERSION_ID >= 80600) {
        $t->assertSame("{$via}() of the inner stream is refused", $closed, false);
        $t->assertNotNull('with a warning', $warning);
        $t->assertTrue('and the stream it is inside of stays open', is_resource($outer));
        $t->assertTrue('which closes as usual', fclose($outer));
    } else {
        $t->assertSame("{$via}() of the inner stream succeeds", $closed, true);
        $t->assertFalse('and closes the stream it is inside of', is_resource($outer));
    }
} elseif ($inner !== null) {
    $refused = $via === 'flush' || $via === 'write' ? false : -1;
    OxphpCloseFromFilter::$call = $via === 'flush' || $via === 'write' ? 'fclose' : 'pclose';
    OxphpCloseFromFilter::$onClosing = $via === 'flush';
    OxphpCloseFromFilter::$target = $via === 'pclose_self' ? $outer : $inner;
    $filtered = $via === 'pclose_self' || $via === 'pclose_outer' ? $outer : $inner;
    stream_filter_append($filtered, 'oxphp.close_from_filter', STREAM_FILTER_WRITE);

    if ($via === 'flush') {
        $t->assertTrue('fclose() of the outer stream succeeds', fclose($outer));
    } else {
        $t->assertSame('the write that ran the filter completes', fwrite($outer, '+more'), 5);
    }
    $t->meta('result', OxphpCloseFromFilter::$result);
    $t->meta('warning', OxphpCloseFromFilter::$warning);
    $t->assertTrue('the filter ran and made its call', OxphpCloseFromFilter::$target === null);
    $t->assertSame('the call from the filter was refused', OxphpCloseFromFilter::$result, $refused);
    $t->assertNotNull('with a warning', OxphpCloseFromFilter::$warning);
    if ($via !== 'flush') {
        $t->assertTrue('the outer stream is still open', is_resource($outer));
        rewind($outer);
        $t->assertSame('and holds what was written to it', stream_get_contents($outer), 'outer+more');
        $t->assertTrue('and closes as usual', fclose($outer));
    }
}

$t->done();
