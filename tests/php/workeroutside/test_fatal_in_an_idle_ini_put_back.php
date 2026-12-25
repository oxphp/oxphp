<?php

declare(strict_types=1);

// A fatal in a destructor that runs as the worker puts an ini directive back with
// nothing in flight ends that worker, and costs nothing more: what the bootstrap
// made is destructed as the worker stops, and the server goes on with another.
//
// The directive is assert.callback, whose handler lets go of the callback it
// holds. It is set between two requests: by the onClose() of a stream filter on a
// php://input that outlived its request, which the worker closes as it finalizes
// the request, past the point where the request's own ini goes back.
//
//   ?step=leave&depth=N  leaves that stream; the destructor has its fatal N calls
//                        deep, which for a deep one is on a page of the VM stack
//                        past the one the worker's loop runs on
//   ?step=check          the next request, on the worker that took its place

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../engine_fatal.php';

$t = new TestCase('fatal_in_an_idle_ini_put_back', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

if (!class_exists('OxphpIdleFatal', false)) {
    final class OxphpIdleFatal
    {
        public function __construct(private int $depth, private string $record)
        {
        }

        public function __destruct()
        {
            file_put_contents($this->record, ' fatal', FILE_APPEND);
            $this->descend($this->depth);
        }

        private function descend(int $left): void
        {
            if ($left > 0) {
                $this->descend($left - 1);
            } else {
                engine_fatal('OxphpFatalAsAnIdleWorkerPutsIniBack');
            }
        }
    }

    final class OxphpIdleIniOnClose extends php_user_filter
    {
        /** @var resource|null the stream, kept past its request */
        public static mixed $kept = null;

        public function onClose(): void
        {
            [$depth, $record] = $this->params;
            file_put_contents($record, Fiber::getCurrent() === null ? ' between' : ' inside', FILE_APPEND);
            // Both calls are deprecated; the deprecations are not what this is about.
            @ini_set('assert.callback', 'strlen');
            $fatal = new OxphpIdleFatal($depth, $record);
            @assert_options(ASSERT_CALLBACK, static function () use ($fatal): void {
            });
        }
    }
}

$record = sys_get_temp_dir() . '/oxphp-workeroutside-idle-fatal';

if (($_GET['step'] ?? '') === 'leave') {
    file_put_contents($record, OxphpIniIdleProbe::$bootId);
    stream_filter_register('oxphp.idle_ini_on_close', OxphpIdleIniOnClose::class);
    OxphpIdleIniOnClose::$kept = fopen('php://input', 'r');
    $filter = stream_filter_append(OxphpIdleIniOnClose::$kept, 'oxphp.idle_ini_on_close',
        STREAM_FILTER_READ, [(int) ($_GET['depth'] ?? 0), $record]);
    $t->assertTrue('the filter is on the stream', is_resource($filter));
} else {
    $left = is_file($record) ? explode(' ', (string) file_get_contents($record)) : [];
    if (is_file($record)) {
        unlink($record);
    }
    $t->assertSame('the directive was set between requests, and the destructor ran',
        array_slice($left, 1), ['between', 'fatal']);
    $t->assertTrue('another worker serves this one', ($left[0] ?? null) !== OxphpIniIdleProbe::$bootId);

    $stopped = OxphpIniIdleFarewell::file($left[0] ?? 'none');
    // The worker that stops and the one that takes its place are two threads.
    for ($i = 0; $i < 100 && !is_file($stopped); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $t->assertTrue('what the bootstrap made was destructed as the worker stopped', is_file($stopped));
    if (is_file($stopped)) {
        unlink($stopped);
    }
}

$t->done();
