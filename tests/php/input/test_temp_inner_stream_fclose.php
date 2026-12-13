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
// ?via=spl: the outer stream belongs to an SplFileObject, which marks it the
// same way (ext/spl/spl_directory.c), so fclose() of the inner one is refused;
// on 8.4 the warning names the inner stream, the one the call was given.
//
// The other routes close a stream from a user filter's callback, which marks
// the stream it runs on the same way while it runs (ext/standard/user_filters.c,
// 8.4.28 / 8.5.13 / 8.6.0). Each close is refused with the warning fclose()
// gives for such a stream on the PHP version running (ext/standard/file.c),
// false from fclose() and gzclose() and -1 from pclose(), and an outer stream
// nothing is closing stays usable:
//   flush          a filter on the inner stream fcloses it as the outer one's
//                  close flushes it — the outer resource is closed by then;
//   write          the same filter fcloses it as a write to the open outer
//                  stream reaches it, which would free it under the running
//                  filter;
//   pclose         likewise with pclose();
//   pclose_self    a filter on the outer stream pcloses that stream;
//   pclose_outer   a filter on the outer stream pcloses the inner one, which
//                  pclose() would pass on to the outer stream;
//   outer_fclose   a filter on the inner stream fcloses the outer one, which
//   outer_gzclose  frees the inner one with it, under the filter — and so do
//   outer_pclose   gzclose() and pclose(), on every version;
//   closing_pclose a filter on the outer stream fcloses the inner one as the
//   closing_unset  outer one's close flushes it, the close made by pclose() or
//                  by its last reference going away: the outer resource is
//                  closed by then, and the outer stream frees the inner one
//                  itself once the flush is over.
// And ?via=unrelated: a filter on a stream of its own fcloses the outer stream,
// which nothing runs on, and the close goes through.
// pclose() refuses a stream a filter runs on itself only from 8.4.29 / 8.5.14 /
// 8.6.1 (ext/standard/file.c); before, these closes freed the stream under the
// filter. The closing_* routes end with streams opened after the close reading
// back what was written into them: a stream freed twice gives its block to two
// of them.

$t = new TestCase('temp_inner_stream_fclose', 'input');

// [the stream the filter runs on, the call it makes, the stream it closes,
//  whether it makes it on the closing flush, what runs the filter]
$routes = [
    'flush' => ['inner', 'fclose', 'inner', true, 'fclose'],
    'write' => ['inner', 'fclose', 'inner', false, 'write'],
    'pclose' => ['inner', 'pclose', 'inner', false, 'write'],
    'pclose_self' => ['outer', 'pclose', 'outer', false, 'write'],
    'pclose_outer' => ['outer', 'pclose', 'inner', false, 'write'],
    'outer_fclose' => ['inner', 'fclose', 'outer', false, 'write'],
    'outer_gzclose' => ['inner', 'gzclose', 'outer', false, 'write'],
    'outer_pclose' => ['inner', 'pclose', 'outer', false, 'write'],
    'closing_pclose' => ['outer', 'fclose', 'inner', true, 'pclose'],
    'closing_unset' => ['outer', 'fclose', 'inner', true, 'unset'],
    'unrelated' => ['other', 'fclose', 'outer', false, 'write_other'],
];

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);
$t->assertTrue('the suite line names a known route', in_array($via, ['fclose', 'gzclose', 'spl'], true)
    || isset($routes[$via]));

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

        /** The warning fclose() and pclose() refuse a stream with. @param resource $stream */
        public static function refusal(string $call, $stream): string
        {
            return PHP_VERSION_ID >= 80500
                ? "{$call}(): cannot close the provided stream, as it must not be manually closed"
                : "{$call}(): " . (int) $stream . ' is not a valid stream resource';
        }
    }
    stream_filter_register('oxphp.close_from_filter', OxphpCloseFromFilter::class);
}
OxphpCloseFromFilter::$target = null;
OxphpCloseFromFilter::$result = null;
OxphpCloseFromFilter::$warning = null;

$before = array_keys(get_resources('stream'));
if ($via === 'spl') {
    $spl = new SplFileObject('php://temp', 'r+');
    $spl->fwrite('spl');
    $outer = null;
} else {
    $outer = fopen('php://temp', 'r+');
    fwrite($outer, 'outer');
}
$inner = null;
foreach (get_resources('stream') as $id => $res) {
    if (!in_array($id, $before, true) && stream_get_meta_data($res)['stream_type'] === 'MEMORY') {
        $inner = $res;
    }
}
unset($res);
$t->assertNotNull('the inner memory stream is reachable as a resource', $inner);

if ($inner !== null && $via === 'spl') {
    $warning = null;
    $closed = OxphpCloseFromFilter::attempt('fclose', $inner, $warning);
    $t->meta('warning', $warning);
    $t->assertSame('fclose() of the inner stream is refused', $closed, false);
    $t->assertSame('with the warning for the stream it was given', $warning, OxphpCloseFromFilter::refusal('fclose', $inner));
    $spl->rewind();
    $t->assertSame('and the SplFileObject reads on', $spl->fgets(), 'spl');
} elseif ($inner !== null && ($via === 'fclose' || $via === 'gzclose')) {
    $warning = null;
    $closed = OxphpCloseFromFilter::attempt($via, $inner, $warning);
    $t->meta('result', $closed);
    $t->meta('warning', $warning);
    if (PHP_VERSION_ID >= 80600) {
        $t->assertSame("{$via}() of the inner stream is refused", $closed, false);
        $t->assertSame('with a warning', $warning, OxphpCloseFromFilter::refusal($via, $inner));
        $t->assertTrue('and the stream it is inside of stays open', is_resource($outer));
        $t->assertTrue('which closes as usual', fclose($outer));
    } else {
        $t->assertSame("{$via}() of the inner stream succeeds", $closed, true);
        $t->assertFalse('and closes the stream it is inside of', is_resource($outer));
    }
} elseif ($inner !== null) {
    [$filteredName, $call, $targetName, $onClosing, $trigger] = $routes[$via];
    $target = $targetName === 'outer' ? $outer : $inner;
    OxphpCloseFromFilter::$call = $call;
    OxphpCloseFromFilter::$onClosing = $onClosing;
    OxphpCloseFromFilter::$target = $target;
    $other = fopen('php://memory', 'w+');
    $filtered = ['outer' => $outer, 'inner' => $inner, 'other' => $other][$filteredName];
    stream_filter_append($filtered, 'oxphp.close_from_filter', STREAM_FILTER_WRITE);
    unset($filtered);

    if ($trigger === 'fclose') {
        $t->assertTrue('fclose() of the outer stream succeeds', fclose($outer));
    } elseif ($trigger === 'pclose') {
        $t->meta('pclose', pclose($outer));
        $t->assertFalse('pclose() closes the outer stream', is_resource($outer));
    } elseif ($trigger === 'write_other') {
        $t->assertSame('the write that ran the filter completes', fwrite($other, 'other'), 5);
    } elseif ($trigger === 'unset') {
        // The only reference left: the filter holds none, and the target is
        // the inner stream.
        $outer = null;
    } else {
        $t->assertSame('the write that ran the filter completes', fwrite($outer, '+more'), 5);
    }
    $t->meta('result', OxphpCloseFromFilter::$result);
    $t->meta('warning', OxphpCloseFromFilter::$warning);
    $t->assertTrue('the filter ran and made its call', OxphpCloseFromFilter::$target === null);
    if ($trigger === 'write_other') {
        $t->assertSame('the call from the filter closed the stream', OxphpCloseFromFilter::$result, true);
        $t->assertNull('without a warning', OxphpCloseFromFilter::$warning);
        $t->assertFalse('the outer stream is closed', is_resource($outer));
    } else {
        $t->assertSame('the call from the filter was refused', OxphpCloseFromFilter::$result, $call === 'pclose' ? -1 : false);
        $t->assertSame('with the warning for the stream it was given', OxphpCloseFromFilter::$warning,
            OxphpCloseFromFilter::refusal($call, $target));
    }
    if ($trigger === 'write') {
        $t->assertTrue('the outer stream is still open', is_resource($outer));
        rewind($outer);
        $t->assertSame('and holds what was written to it', stream_get_contents($outer), 'outer+more');
        $t->assertTrue('and closes as usual', fclose($outer));
    }
    if ($trigger === 'pclose' || $trigger === 'unset') {
        $probes = [];
        for ($i = 0; $i < 16; $i++) {
            $probe = fopen('php://memory', 'w+');
            fwrite($probe, "probe-{$i}-" . str_repeat(chr(65 + $i), 40));
            $probes[] = $probe;
        }
        $damaged = [];
        foreach ($probes as $i => $probe) {
            rewind($probe);
            $got = stream_get_contents($probe);
            if ($got !== "probe-{$i}-" . str_repeat(chr(65 + $i), 40)) {
                $damaged[$i] = $got;
            }
        }
        $t->meta('damaged', $damaged);
        $t->assertCount('streams opened after the close read back what they were given', $damaged, 0);
        foreach ($probes as $probe) {
            fclose($probe);
        }
    }
}

$t->done();
