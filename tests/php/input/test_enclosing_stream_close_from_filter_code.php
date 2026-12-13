<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// php://temp and data: streams are streams over a memory stream of their own,
// which get_resources() hands out, and closing the outer stream frees the
// inner one. Each route runs PHP code of a filter on the inner stream that
// closes the outer one while the inner one is still in use below that code:
//   bare_fclose     filter() of a class that does not extend php_user_filter,
//   bare_pclose     which stream_filter_register() accepts as well, fcloses or
//                   pcloses the outer php://temp stream as a write reaches it;
//   data_fclose     filter() fcloses a data: stream as a read reaches it;
//   fiber_fclose    filter() suspends the Fiber the write runs in, and the
//                   code that started the Fiber fcloses the outer stream;
//   onclose_fclose  onClose() fcloses the outer stream as a write moves it to
//                   a file and frees its memory stream with the filter on it;
//   oncreate_outer  onCreate() fcloses the outer stream while
//                   stream_filter_append() attaches the filter to the inner one;
//   oncreate_self   onCreate() fcloses or pcloses the php://memory stream the
//   oncreate_pclose filter is being attached to.
// Each close is refused with the warning fclose() gives for a stream it must
// not close on the PHP version running (ext/standard/file.c), false from
// fclose() and -1 from pclose(), and the stream goes on as if it had not been
// made. And ?via=idle_filter: with a user filter on the inner stream that runs
// nothing, a method of another object fcloses the outer stream, and the close
// goes through. Every route ends with streams opened afterwards reading back
// what was written into them.

$t = new TestCase('enclosing_stream_close_from_filter_code', 'input');

$routes = ['bare_fclose', 'bare_pclose', 'data_fclose', 'fiber_fclose', 'onclose_fclose',
    'oncreate_outer', 'oncreate_self', 'oncreate_pclose', 'idle_filter'];
$via = (string) ($_GET['via'] ?? '');
$t->meta('via', $via);
$t->assertTrue('the suite line names a known route', in_array($via, $routes, true));

if (!class_exists('OxphpFilterCodeClose', false)) {
    final class OxphpFilterCodeClose
    {
        /** Where the call is made: filter, fiber, onclose, oncreate, or null once made. */
        public static ?string $when = null;
        public static string $call = 'fclose';
        /** @var resource|null */
        public static $target = null;
        public static mixed $result = null;
        public static ?string $warning = null;

        public static function pass($in, $out, ?int &$consumed): void
        {
            while ($bucket = stream_bucket_make_writeable($in)) {
                $consumed += $bucket->datalen;
                stream_bucket_append($out, $bucket);
            }
        }

        public static function callIf(string $when): void
        {
            if (self::$when !== $when) {
                return;
            }
            self::$when = null;
            $target = self::$target;
            self::$target = null;
            self::$result = self::attempt(self::$call, $target, self::$warning);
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

        /** @param resource $stream */
        public static function refusal(string $call, $stream): string
        {
            return PHP_VERSION_ID >= 80500
                ? "{$call}(): cannot close the provided stream, as it must not be manually closed"
                : "{$call}(): " . (int) $stream . ' is not a valid stream resource';
        }
    }

    final class OxphpFilterCodeBare
    {
        public string $filtername = '';
        public mixed $params = '';

        public function filter($in, $out, &$consumed, bool $closing): int
        {
            OxphpFilterCodeClose::pass($in, $out, $consumed);
            OxphpFilterCodeClose::callIf('filter');
            return PSFS_PASS_ON;
        }
    }

    final class OxphpFilterCodeUser extends php_user_filter
    {
        public function filter($in, $out, &$consumed, bool $closing): int
        {
            if (OxphpFilterCodeClose::$when === 'fiber' && Fiber::getCurrent() !== null) {
                Fiber::suspend();
            }
            OxphpFilterCodeClose::pass($in, $out, $consumed);
            OxphpFilterCodeClose::callIf('filter');
            return PSFS_PASS_ON;
        }

        public function onCreate(): bool
        {
            OxphpFilterCodeClose::callIf('oncreate');
            return true;
        }

        public function onClose(): void
        {
            OxphpFilterCodeClose::callIf('onclose');
        }
    }

    final class OxphpFilterCodeCloser
    {
        /** @param resource $stream */
        public function close($stream): mixed
        {
            return OxphpFilterCodeClose::attempt('fclose', $stream, OxphpFilterCodeClose::$warning);
        }
    }

    stream_filter_register('oxphp.filter_code_bare', OxphpFilterCodeBare::class);
    stream_filter_register('oxphp.filter_code_user', OxphpFilterCodeUser::class);
}
OxphpFilterCodeClose::$when = null;
OxphpFilterCodeClose::$target = null;
OxphpFilterCodeClose::$result = null;
OxphpFilterCodeClose::$warning = null;

$before = array_keys(get_resources('stream'));
if ($via === 'data_fclose') {
    $outer = fopen('data:text/plain,data-stream', 'r');
} elseif ($via === 'onclose_fclose') {
    $outer = fopen('php://temp/maxmemory:64', 'r+');
    fwrite($outer, 'outer');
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

$call = str_ends_with($via, 'pclose') ? 'pclose' : 'fclose';
$refused = $call === 'pclose' ? -1 : false;
OxphpFilterCodeClose::$call = $call;

if ($inner !== null && in_array($via, $routes, true)) {
    $expected = 'outer+more';
    $stream = $outer;
    if ($via === 'bare_fclose' || $via === 'bare_pclose') {
        stream_filter_append($inner, 'oxphp.filter_code_bare', STREAM_FILTER_WRITE);
        [OxphpFilterCodeClose::$target, OxphpFilterCodeClose::$when] = [$outer, 'filter'];
        $t->assertSame('the write that ran the filter completes', fwrite($outer, '+more'), 5);
    } elseif ($via === 'data_fclose') {
        stream_filter_append($inner, 'oxphp.filter_code_user', STREAM_FILTER_READ);
        [OxphpFilterCodeClose::$target, OxphpFilterCodeClose::$when] = [$outer, 'filter'];
        $t->assertSame('the read that ran the filter completes', fread($outer, 64), 'data-stream');
        $expected = 'data-stream';
    } elseif ($via === 'fiber_fclose') {
        stream_filter_append($inner, 'oxphp.filter_code_user', STREAM_FILTER_WRITE);
        OxphpFilterCodeClose::$when = 'fiber';
        $fiber = new Fiber(static function () use ($outer): void {
            fwrite($outer, '+more');
        });
        $fiber->start();
        $t->assertTrue('the write is suspended inside the filter', $fiber->isSuspended());
        OxphpFilterCodeClose::$when = null;
        OxphpFilterCodeClose::$result = OxphpFilterCodeClose::attempt('fclose', $outer, OxphpFilterCodeClose::$warning);
        $fiber->resume();
        $t->assertTrue('the write finishes once resumed', $fiber->isTerminated());
    } elseif ($via === 'onclose_fclose') {
        stream_filter_append($inner, 'oxphp.filter_code_user', STREAM_FILTER_WRITE);
        [OxphpFilterCodeClose::$target, OxphpFilterCodeClose::$when] = [$outer, 'onclose'];
        $more = str_repeat('x', 200);
        $t->assertSame('the write that moved the stream to a file completes', fwrite($outer, $more), 200);
        $expected = 'outer' . $more;
    } elseif ($via === 'oncreate_outer') {
        [OxphpFilterCodeClose::$target, OxphpFilterCodeClose::$when] = [$outer, 'oncreate'];
        $t->assertTrue('the filter is attached', is_resource(
            stream_filter_append($inner, 'oxphp.filter_code_user', STREAM_FILTER_WRITE)));
        fwrite($outer, '+more');
    } elseif ($via === 'oncreate_self' || $via === 'oncreate_pclose') {
        $stream = fopen('php://memory', 'w+');
        fwrite($stream, 'outer');
        [OxphpFilterCodeClose::$target, OxphpFilterCodeClose::$when] = [$stream, 'oncreate'];
        $t->assertTrue('the filter is attached', is_resource(
            stream_filter_append($stream, 'oxphp.filter_code_user', STREAM_FILTER_WRITE)));
        fwrite($stream, '+more');
    } else {
        stream_filter_append($inner, 'oxphp.filter_code_user', STREAM_FILTER_WRITE);
        OxphpFilterCodeClose::$result = (new OxphpFilterCodeCloser())->close($outer);
    }
    $t->meta('result', OxphpFilterCodeClose::$result);
    $t->meta('warning', OxphpFilterCodeClose::$warning);
    $t->assertNull('the call was made', OxphpFilterCodeClose::$when);

    if ($via === 'idle_filter') {
        $t->assertSame('the close goes through', OxphpFilterCodeClose::$result, true);
        $t->assertNull('without a warning', OxphpFilterCodeClose::$warning);
        $t->assertFalse('and closes the outer stream', is_resource($outer));
    } else {
        $t->assertSame('the close was refused', OxphpFilterCodeClose::$result, $refused);
        $t->assertSame('with the warning for the stream it was given', OxphpFilterCodeClose::$warning,
            OxphpFilterCodeClose::refusal($call, $stream));
        $t->assertTrue('the stream is still open', is_resource($stream));
        rewind($stream);
        $t->assertSame('and holds what was written to it', stream_get_contents($stream), $expected);
        $t->assertTrue('and closes as usual', fclose($stream));
    }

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
    $t->assertCount('streams opened afterwards read back what they were given', $damaged, 0);
}

$t->done();
