<?php

declare(strict_types=1);

// An oxphp_async() task ended inside a cURL transfer by a fatal raised in one of
// the transfer's callbacks leaves the handle it ran on usable, and the next task
// on that thread runs a transfer on it. The handle outlives the task, as what a
// task leaves on its thread does: here in a static variable.
//
// ?via=debug fails in CURLOPT_DEBUGFUNCTION instead, which no answer of the
// callback can stop, and the transfer ends at its next wait. ?via=stream fails
// in a stream wrapper the transfer writes to as CURLOPT_FILE, which is no
// callback: the bailout then leaves through libcurl, and the thread is replaced
// before the next task, which finds a new handle.

require_once __DIR__ . '/../test_helper.php';

$via = $_GET['via'] ?? 'write';
$t = new TestCase('curl_bailout_in_a_task_callback_leaves_the_handle_usable_' . $via, 'fibers');
$fixture = __DIR__ . '/fixture_curl_task_handle.php';

// The count an earlier test left on the thread: the pool has one.
$before = oxphp_async_await(oxphp_async(static function () use ($fixture): int {
    require_once $fixture;

    return oxphp_test_task_curl()[1];
}));
$failure = '';
try {
    oxphp_async_await(oxphp_async(static function () use ($fixture, $via): void {
        require_once $fixture;
        [$h] = oxphp_test_task_curl();
        curl_setopt($h, CURLOPT_URL, 'http://127.0.0.1:9090/metrics');
        $fatal = static function (): void {
            // E_COMPILE_ERROR: the second declaration of a name, or the first on
            // a thread an earlier run of this test left the class on.
            eval('final class OxphpCurlTaskFatal {}');
            eval('final class OxphpCurlTaskFatal {}');
        };
        if ($via === 'stream') {
            if (!in_array('oxphpcurltaskfail', stream_get_wrappers(), true)) {
                stream_wrapper_register('oxphpcurltaskfail', OxphpCurlTaskFailingStream::class);
            }
            OxphpCurlTaskFailingStream::$fatal = $fatal;
            curl_setopt($h, CURLOPT_FILE, fopen('oxphpcurltaskfail://body', 'w'));
        } elseif ($via === 'debug') {
            curl_setopt($h, CURLOPT_VERBOSE, true);
            curl_setopt($h, CURLOPT_RETURNTRANSFER, true);
            curl_setopt($h, CURLOPT_DEBUGFUNCTION, static function ($h, int $type) use ($fatal): void {
                if ($type === CURLINFO_HEADER_IN) {
                    $fatal();
                }
            });
        } else {
            curl_setopt($h, CURLOPT_WRITEFUNCTION, static function () use ($fatal): int {
                $fatal();

                return 0;
            });
        }
        curl_exec($h);
    }));
} catch (\Throwable $e) {
    $failure = $e::class . ': ' . $e->getMessage();
}
$t->assertContains('the task failed on the fatal in its callback', $failure, 'OxphpCurlTaskFatal');

$after = oxphp_async_await(oxphp_async(static function () use ($fixture): array {
    require_once $fixture;
    [$h, $asked] = oxphp_test_task_curl();
    $reset = 'no-throw';
    try {
        curl_reset($h);
    } catch (\Throwable $e) {
        $reset = $e::class . ': ' . $e->getMessage();
    }
    curl_setopt($h, CURLOPT_URL, 'http://127.0.0.1:9090/metrics');
    curl_setopt($h, CURLOPT_RETURNTRANSFER, true);
    $body = curl_exec($h);

    return ['asked' => $asked, 'reset' => $reset, 'ran' => is_string($body) && $body !== '', 'error' => curl_error($h)];
}));
if ($via === 'stream') {
    $t->assertSame('the next task runs on a thread that replaced the one the task failed on', $after['asked'], 1);
} else {
    $t->assertSame('the next task runs on the thread the task failed on', $after['asked'], $before + 2);
}
$t->assertSame('the handle there can be reset', $after['reset'], 'no-throw');
$t->assertTrue('and runs a transfer: ' . $after['error'], $after['ran']);

$t->done();
