<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// php://temp is a stream over a memory stream of its own, and both are
// registered resources, so get_resources() hands the inner one out. Freeing the
// inner one alone would leave the outer stream using it, and closing it a
// second time when it is closed itself. fclose() — and gzclose(), which is the
// same function — close the outer stream instead, which closes the inner one
// with it, as pclose() and the end of a request already do.
//
// Route flush closes the inner stream from inside the close of the outer one: a
// write filter on it runs as the outer stream's close flushes it, and calls
// fclose() on it there. The outer stream is closed by then, so the call is left
// to fclose(), which refuses it with a warning and false: PHP marks a stream as
// one fclose() must refuse while a user filter on it runs
// (ext/standard/user_filters.c, 8.4.28 / 8.5.13 / 8.6.0).

$t = new TestCase('temp_inner_stream_fclose', 'input');

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);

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

if ($inner !== null && $via === 'flush') {
    if (!class_exists('OxphpCloseInnerOnFlush', false)) {
        final class OxphpCloseInnerOnFlush extends php_user_filter
        {
            /** @var resource|null */
            public static $target = null;
            public static mixed $result = null;
            public static ?string $warning = null;

            public function filter($in, $out, &$consumed, bool $closing): int
            {
                while ($bucket = stream_bucket_make_writeable($in)) {
                    $consumed += $bucket->datalen;
                    stream_bucket_append($out, $bucket);
                }
                if ($closing && self::$target !== null) {
                    $target = self::$target;
                    self::$target = null;
                    set_error_handler(static function (int $errno, string $errstr): bool {
                        self::$warning = $errstr;
                        return true;
                    });
                    try {
                        self::$result = fclose($target);
                    } catch (\Throwable $e) {
                        self::$result = get_class($e) . ': ' . $e->getMessage();
                    } finally {
                        restore_error_handler();
                    }
                }
                return PSFS_PASS_ON;
            }
        }
        stream_filter_register('oxphp.close_inner_on_flush', OxphpCloseInnerOnFlush::class);
    }
    OxphpCloseInnerOnFlush::$target = $inner;
    stream_filter_append($inner, 'oxphp.close_inner_on_flush', STREAM_FILTER_WRITE);
    $t->assertTrue('fclose() of the outer stream succeeds', fclose($outer));
    $t->meta('result', OxphpCloseInnerOnFlush::$result);
    $t->meta('warning', OxphpCloseInnerOnFlush::$warning);
    $t->assertTrue('the filter ran on the inner stream as the outer one closed', OxphpCloseInnerOnFlush::$target === null);
    $t->assertSame('its fclose() of the inner stream was refused', OxphpCloseInnerOnFlush::$result, false);
    $t->assertNotNull('with a warning', OxphpCloseInnerOnFlush::$warning);
} elseif ($inner !== null) {
    $closed = $via === 'gzclose' ? gzclose($inner) : fclose($inner);
    $t->assertTrue("{$via}() of the inner stream succeeds", $closed);
    $t->assertFalse('and closes the stream it is inside of', is_resource($outer));
}

$t->done();
