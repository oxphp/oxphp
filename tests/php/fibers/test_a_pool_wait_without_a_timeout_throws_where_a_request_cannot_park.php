<?php

declare(strict_types=1);

// Shared\Pool::acquire() and with(), which wait without a timeout, throw where a
// worker-mode request cannot park instead of waiting on the worker thread: the slot's
// holder could be a request parked on the same worker, which cannot run until the call
// returns, and the wait would never end. They throw only when they would have to wait,
// and at once; the forms with a timeout wait on the thread until it is up.
//
// The holder here is an oxphp_async() task, which destroys the slot after 500 ms, so
// that a call that waits on the thread returns with a slot of its own rather than
// hanging the worker.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

use OxPHP\Shared\Pool;

$fixture = '/tests/fibers/fixture_pool_wait_without_a_timeout_where_a_request_cannot_park.php';
$cases = ['eval', 'eval-with', 'eval-timeout', 'eval-free', 'highlight', 'highlight-with', 'highlight-free', 'filter'];
$results = [];
$held = [];
foreach ($cases as $case) {
    unset($sharedState["pool_forever_$case"]);
    $pool = new Pool(factory: static fn (): \stdClass => new \stdClass(), maxSize: 1);
    $sharedState['forever_pool'] = $pool;
    $holder = null;
    if (!str_ends_with($case, '-free')) {
        $holder = oxphp_async(static function () use ($pool): string {
            $handle = $pool->acquire();
            oxphp_usleep(500_000);
            $handle->release();
            $pool->evict();

            return 'let go';
        });
        $deadline = microtime(true) + 5.0;
        while ($pool->stats()->inUse() === 0 && microtime(true) < $deadline) {
            oxphp_usleep(10_000);
        }
    }

    thread_cell_read(thread_cell_send("$fixture?case=$case&k=1"));
    $results[$case] = $sharedState["pool_forever_$case"] ?? null;
    if ($holder !== null) {
        $held[$case] = oxphp_async_await($holder, 5.0);
    }
    unset($sharedState['forever_pool']);
}

$t = new TestCase('a_pool_wait_without_a_timeout_throws_where_a_request_cannot_park', 'fibers');
$t->meta('results', $results);
$t->meta('held', $held);

$refused = 'OxPHP\Shared\SharedException: the pool has no free slot, and acquire() and with() cannot wait without a timeout where the code running cannot be suspended; use acquireTimeout() or withTimeout()';
foreach (['eval', 'eval-with', 'highlight', 'highlight-with', 'filter'] as $case) {
    $t->assertSame("$case: the call throws", $results[$case]['outcome'] ?? null, $refused);
    $t->assertTrue("$case: without waiting", ($results[$case]['elapsed'] ?? 1.0) < 0.1);
}
$t->assertContains('eval-timeout: acquireTimeout() waits', $results['eval-timeout']['outcome'] ?? '', 'OperationTimeoutException');
$t->assertTrue('eval-timeout: until its time is up', ($results['eval-timeout']['elapsed'] ?? 0.0) >= 0.1);
foreach (['eval-free', 'highlight-free'] as $case) {
    $t->assertSame("$case: a free slot is handed out", $results[$case]['outcome'] ?? null, 'a slot');
}

$t->done();
