<?php

declare(strict_types=1);

// oxphp_async_await() and the rest of its family, given no timeout, throw where a task
// cannot park and the task they wait for has not finished, instead of waiting on the
// async thread: that task can be one only this thread runs, and the wait would never
// end. Given a timeout they wait on the thread, and a finished task's value is handed
// over either way. A single await, a race and an any leave the promise to be awaited.
//
// Each case awaits in the error handler a deprecation calls in the middle of a compile.
// The profile runs four async threads, so a wait that is not refused gets its answer
// from another thread rather than hanging this one.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('an_await_without_a_timeout_throws_where_a_task_cannot_park', 'async');

$results = [];
foreach (['await', 'all', 'race', 'any', 'timeout', 'finished'] as $case) {
    $results[$case] = oxphp_async_await(oxphp_async(static function () use ($case): array {
        $child = oxphp_async(static function () use ($case): string {
            oxphp_usleep($case === 'finished' ? 1 : 300_000);

            return 'child';
        });
        if ($case === 'finished') {
            oxphp_usleep(200_000);
        }

        $said = null;
        set_error_handler(static function () use ($case, $child, &$said): bool {
            $start = microtime(true);
            try {
                $outcome = match ($case) {
                    'await', 'finished' => oxphp_async_await($child),
                    'all' => oxphp_async_await_all([$child])[$child],
                    'race' => oxphp_async_await_race([$child])['value'],
                    'any' => oxphp_async_await_any([$child])['value'],
                    'timeout' => oxphp_async_await($child, 5.0),
                };
            } catch (\Throwable $e) {
                $outcome = get_class($e) . ': ' . $e->getMessage();
            }
            $said = ['outcome' => $outcome, 'elapsed' => microtime(true) - $start];

            return true;
        });
        eval('function oxphp_await_wait_' . bin2hex(random_bytes(4)) . '($a = 1, $b) {}');
        restore_error_handler();

        if (in_array($case, ['await', 'race', 'any'], true)) {
            try {
                $said['later'] = oxphp_async_await($child, 5.0);
            } catch (\Throwable $e) {
                $said['later'] = get_class($e) . ': ' . $e->getMessage();
            }
        }

        return $said ?? [];
    }), 10.0);
}
$t->meta('results', $results);

$refused = 'OxPHP\Async\AsyncException: Async task failed: [OxPHP\Async\AsyncException] the task has not finished, and an await made in a task cannot wait without a timeout where the code running cannot be suspended; pass a timeout';
foreach (['await', 'all', 'race', 'any'] as $case) {
    $t->assertSame("$case: throws", $results[$case]['outcome'] ?? null, $refused);
    $t->assertTrue("$case: without waiting", ($results[$case]['elapsed'] ?? 1.0) < 0.1);
}
foreach (['await', 'race', 'any'] as $case) {
    $t->assertSame("$case: the promise can still be awaited", $results[$case]['later'] ?? null, 'child');
}
$t->assertSame('timeout: waits for the value', $results['timeout']['outcome'] ?? null, 'child');
$t->assertSame('finished: hands the value over', $results['finished']['outcome'] ?? null, 'child');

$t->done();
